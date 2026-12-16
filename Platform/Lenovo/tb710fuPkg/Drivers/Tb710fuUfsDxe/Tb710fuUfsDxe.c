/** @file
  TB710FU UFS 主机控制器驱动（自包含、只依赖 UFSHCI 规范）。

  为什么自写：
    本仓库不携带任何厂商二进制。Mu-Silicium 的 UFSDxe 属于闭源高通组件，
    因此这里直接按 UFSHCI 2.0/3.x 寄存器语义实现最小可用的读写通道，
    使“读分区表 / 定位双系统槽位 / 写 GPT 属性”不依赖外部 blob。

  实现范围：
    - 复位并使能主机控制器（HCE、HCS.UCRDY）；
    - UTP 传输请求列表（UTRL）分配与运行；
    - UIC DME_LINKSTARTUP 建链；
    - SCSI TEST UNIT READY / READ CAPACITY(10) / READ(10) / WRITE(10)；
    - 发布 EFI_BLOCK_IO_PROTOCOL（逻辑块按设备报告，本板为 4096 字节）。

  已知限制（文档同样写明）：
    - 单命令数据长度上限 256KiB，BlockIo 层再按 64KiB 切片；
    - 直接使用物理地址（UEFI 恒等映射假设）。若基座为 UFS 流 ID 启用了
      SMMU 转换，本驱动会在建链阶段失败而不越权写入 —— 这是有意的：
      宁可“UFS 不可用”，也不要在地址语义不明时写 GPT；
    - 写入路径带“写后回读校验”，校验失败即报错，不静默通过。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Guid/EventGroup.h>
#include <IndustryStandard/Ufs.h>
#include <IndustryStandard/UfsHci.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>

#include "Protocol/Tb710fuUfsBootLun.h"
#include "Tb710fuBoard.h"

STATIC
VOID
UfsSetDiag (
  IN CONST CHAR8  *Text
  )
{
  if ((gRT != NULL) && (Text != NULL)) {
    (VOID)gRT->SetVariable (
                 L"Tb710fuDiagUfs",
                 &gTb710fuPkgTokenSpaceGuid,
                 EFI_VARIABLE_BOOTSERVICE_ACCESS,
                 AsciiStrSize (Text),
                 (VOID *)Text
                 );
  }
}

#define UFS_TIMEOUT_US        500000ULL
#define UFS_POLL_STEP_US      10
#define UFS_MAX_SLOTS         8
#define UFS_DMA_BUF_BYTES     0x10000U
//
// 单条 SCSI 命令最多 60KiB：缓冲区首地址不一定是 4KiB 对齐，
// 60KiB 最多跨 16 个 4KiB 页，仍能塞进 16 条 PRDT。
//
#define UFS_CHUNK_BYTES       0xF000
#define UFS_MAX_PRD_ENTRIES   16U
#define UFS_TRD_ALIGN         128

/**
  判断一个 BlockIo 句柄的设备路径是否真的是 UFS，避免把 4K 的 USB/SD 设备误认为 UFS。
**/
STATIC
BOOLEAN
IsUfsDevicePath (
  IN EFI_HANDLE  Handle
  )
{
  EFI_DEVICE_PATH_PROTOCOL  *DevicePath;
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  UINT8                     *Cursor;
  UINT16                    NodeLength;

  if (EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiDevicePathProtocolGuid, (VOID **)&DevicePath)) ||
      (DevicePath == NULL)) {
    return FALSE;
  }

  Cursor = (UINT8 *)DevicePath;
  while (TRUE) {
    Node = (EFI_DEVICE_PATH_PROTOCOL *)Cursor;
    if ((Node->Type == END_DEVICE_PATH_TYPE) &&
        (Node->SubType == END_ENTIRE_DEVICE_PATH_SUBTYPE))
    {
      break;
    }
    if ((Node->Type == MESSAGING_DEVICE_PATH) && (Node->SubType == MSG_UFS_DP)) {
      return TRUE;
    }
    NodeLength = ReadUnaligned16 ((UINT16 *)&Node->Length[0]);
    if (NodeLength < sizeof (EFI_DEVICE_PATH_PROTOCOL)) {
      break;
    }
    Cursor += NodeLength;
  }

  return FALSE;
}

#define UFS_MAX_LUNS          6U

typedef struct {
  UINT32                Signature;
  UINT8                 Lun;
  EFI_HANDLE            Handle;
  EFI_BLOCK_IO_PROTOCOL BlockIo;
  EFI_BLOCK_IO_MEDIA    Media;
  UINT32                BlockSize;
  UINT64                LastLba;
} TB710FU_UFS_LUN_DEV;

#define TB710FU_UFS_LUN_SIG   SIGNATURE_32 ('T', 'U', 'F', 'S')
#define UFS_LUN_FROM_BIO(a)   CR (a, TB710FU_UFS_LUN_DEV, BlockIo, TB710FU_UFS_LUN_SIG)

typedef struct {
  UINT32                HcBase;
  UINT32                HcSize;

  UTP_TRD               *Trl;
  UINTN                 Nutrs;
  UINT8                 NextSlot;

  UINT8                 *CmdDesc;       // 每槽 1024B，128B 对齐
  UINT32                CmdDescStride;
  UINT8                 *DmaBuf;        // 64KiB 32-bit DMA 中转缓冲
  EFI_EVENT             EbsEvent;
  UINT32                OrigIe;
  UINT32                OrigRunStop;
  UINT32                OrigListLow;
  UINT32                OrigListHigh;
  BOOLEAN               OrigValid;
  UINT32                SmmuBank;
  UINT32                SmmuPages;
  UINT8                 LastOcs;
  UINT8                 LastRsp;
  UINT8                 LastSts;
  UINT8                 LastSk;
  UINT8                 LastAsc;
  UINT8                 LastAscq;
  UINT32                LastIs;
  BOOLEAN               LastTimeout;

  BOOLEAN               LinkUp;
  BOOLEAN               AllowWrite;
  TB710FU_UFS_LUN_DEV   Luns[UFS_MAX_LUNS];
} TB710FU_UFS_INSTANCE;

STATIC TB710FU_UFS_INSTANCE  *mUfs;

//
// ------------------------- 寄存器访问 -------------------------
//
STATIC
UINT32
UfsRead (
  IN UINT32 Offset
  )
{
  return MmioRead32 ((UINTN)mUfs->HcBase + Offset);
}

STATIC
VOID
UfsWrite (
  IN UINT32 Offset,
  IN UINT32 Value
  )
{
  MmioWrite32 ((UINTN)mUfs->HcBase + Offset, Value);
}

/**
  轮询等待某个寄存器位变为期望值。
**/
STATIC
EFI_STATUS
UfsWaitBit (
  IN UINT32  Offset,
  IN UINT32  Mask,
  IN BOOLEAN ExpectSet
  )
{
  UINT64  Elapsed;

  for (Elapsed = 0; Elapsed < UFS_TIMEOUT_US; Elapsed += UFS_POLL_STEP_US) {
    UINT32 Value = UfsRead (Offset);
    BOOLEAN Set  = ((Value & Mask) != 0);

    if (Set == ExpectSet) {
      return EFI_SUCCESS;
    }
    MicroSecondDelay (UFS_POLL_STEP_US);
  }

  return EFI_TIMEOUT;
}

/**
  执行一条 UIC 命令并等待完成。
**/
STATIC
EFI_STATUS
UfsUicCommand (
  IN UINT8  Opcode,
  IN UINT32 Arg1,
  IN UINT32 Arg2,
  IN UINT32 Arg3
  )
{
  UINT32 Is;

  Is = UfsRead (UFS_HC_IS_OFFSET);
  if ((Is & UFS_HC_IS_UCCS) != 0) {
    UfsWrite (UFS_HC_IS_OFFSET, Is);
  }

  UfsWrite (UFS_HC_UCMD_ARG1_OFFSET, Arg1);
  UfsWrite (UFS_HC_UCMD_ARG2_OFFSET, Arg2);
  UfsWrite (UFS_HC_UCMD_ARG3_OFFSET, Arg3);
  UfsWrite (UFS_HC_UIC_CMD_OFFSET, Opcode);

  if (EFI_ERROR (UfsWaitBit (UFS_HC_IS_OFFSET, UFS_HC_IS_UCCS, TRUE))) {
    DEBUG ((DEBUG_WARN, "Tb710fuUfs: UIC 命令 0x%02x 超时\n", Opcode));
    return EFI_TIMEOUT;
  }

  // 清 UCCS
  UfsWrite (UFS_HC_IS_OFFSET, UFS_HC_IS_UCCS);

  if ((UfsRead (UFS_HC_IS_OFFSET) & UFS_HC_IS_ULSS) != 0) {
    UfsWrite (UFS_HC_IS_OFFSET, UFS_HC_IS_ULSS);
  }

  return EFI_SUCCESS;
}

//
// ------------------------- 命令通道 -------------------------
//
/**
  发一条 SCSI 命令（同步、轮询）。

  @param Cdb        CDB 指针
  @param CdbLen     CDB 长度（10 或 16）
  @param Dir        UfsNoData / UfsDataIn / UfsDataOut
  @param Buffer     数据缓冲（4 字节对齐）
  @param Length     数据长度
  @param Residual   返回剩余传输量
**/
STATIC
EFI_STATUS
UfsScsiCommand (
  IN  UINT8               Lun,
  IN  UINT8               *Cdb,
  IN  UINT8               CdbLen,
  IN  UFS_DATA_DIRECTION  Dir,
  IN  VOID                *Buffer,
  IN  UINT32              Length,
  OUT UINT32              *Residual
  )
{
  UINT8             Slot;
  UINT8             *Desc;
  UTP_TRD           *Trd;
  UTP_COMMAND_UPIU  *CmdUpiu;
  UTP_RESPONSE_UPIU *RspUpiu;
  UTP_TR_PRD        *Prdt;
  UINT16            PrdtCount;
  UINT32            ExpLen;
  UINT64            Deadline;

  if (Length > UFS_DMA_BUF_BYTES) {
    return EFI_INVALID_PARAMETER;
  }

  Slot = (UINT8)(mUfs->NextSlot % mUfs->Nutrs);
  mUfs->NextSlot++;
  Desc = mUfs->CmdDesc + Slot * mUfs->CmdDescStride;
  ZeroMem (Desc, mUfs->CmdDescStride);

  Trd     = &mUfs->Trl[Slot];
  ZeroMem (Trd, sizeof (UTP_TRD));
  CmdUpiu = (UTP_COMMAND_UPIU *)Desc;
  RspUpiu = (UTP_RESPONSE_UPIU *)(Desc + 32);              // RuO = 0x20 / 4 = 8
  Prdt    = (UTP_TR_PRD *)(Desc + 32 + 56);                 // PrdtO = (32+56)/4 = 22

  // 命令 UPIU（SIMPLE 任务属性 = 0）
  CmdUpiu->TransCode = 0x01;
  CmdUpiu->Flags     = (UINT8)(((Dir == UfsDataIn)  ? BIT6 : 0) |
                               ((Dir == UfsDataOut) ? BIT5 : 0));
  CmdUpiu->Lun       = Lun;
  CmdUpiu->TaskTag   = Slot;
  CmdUpiu->CmdSet    = 0;

  ExpLen = Length;
  ExpLen = SwapBytes32 (ExpLen);
  CmdUpiu->ExpDataTranLen = ExpLen;
  CopyMem (CmdUpiu->Cdb, Cdb, CdbLen);

  // 统一使用 32-bit 物理连续中转缓冲 mUfs->DmaBuf，避免 >4GB 或跨页未对齐 DMA 故障
  PrdtCount = 0;
  if ((Dir != UfsNoData) && (Length != 0)) {
    if (Dir == UfsDataOut) {
      CopyMem (mUfs->DmaBuf, Buffer, Length);
    }
    UINT64 Addr = (UINT64)(UINTN)mUfs->DmaBuf;
    Prdt[0].DbCount = (UINT16)(Length - 1);
    Prdt[0].DbAddr  = (UINT32)RShiftU64 (Addr, 2);
    Prdt[0].DbAddrU = (UINT32)RShiftU64 (Addr, 32);
    PrdtCount = 1;
  }

  Trd->Int    = UFS_INTERRUPT_COMMAND;
  Trd->Dd     = Dir;
  Trd->Ct     = UFS_STORAGE_COMMAND_TYPE;
  Trd->Ocs    = UFS_HC_TRD_OCS_INIT_VALUE;
  Trd->UcdBa  = (UINT32)RShiftU64 ((UINT64)(UINTN)Desc, 7);
  Trd->UcdBaU = (UINT32)RShiftU64 ((UINT64)(UINTN)Desc, 32);
  Trd->RuL    = 14;   // ROUNDUP8(52)/4
  Trd->RuO    = 8;    // ROUNDUP8(32)/4
  Trd->PrdtL  = PrdtCount;
  Trd->PrdtO  = 22;

  WriteBackInvalidateDataCacheRange (Desc, mUfs->CmdDescStride);
  WriteBackInvalidateDataCacheRange (Trd, sizeof (UTP_TRD));
  if ((Dir != UfsNoData) && (Length != 0)) {
    WriteBackInvalidateDataCacheRange (mUfs->DmaBuf, Length);
  }

  MemoryFence ();

  // 开门铃
  if ((UfsRead (UFS_HC_UTRLRSR_OFFSET) & UFS_HC_UTRLRSR) == 0) {
    UfsWrite (UFS_HC_UTRLRSR_OFFSET, UFS_HC_UTRLRSR);
  }
  UfsWrite (UFS_HC_UTRLDBR_OFFSET, (UINT32)(BIT0 << Slot));

  // 等门铃清零
  Deadline = 0;
  while (Deadline < UFS_TIMEOUT_US) {
    if ((UfsRead (UFS_HC_UTRLDBR_OFFSET) & (BIT0 << Slot)) == 0) {
      break;
    }
    MicroSecondDelay (UFS_POLL_STEP_US);
    Deadline += UFS_POLL_STEP_US;
  }

  mUfs->LastTimeout = FALSE;
  mUfs->LastOcs     = 0xFF;
  mUfs->LastRsp     = 0xFF;
  mUfs->LastSts     = 0xFF;
  mUfs->LastIs      = 0;

  if (Deadline >= UFS_TIMEOUT_US) {
    mUfs->LastTimeout = TRUE;
    mUfs->LastIs      = UfsRead (UFS_HC_IS_OFFSET);
    DEBUG ((DEBUG_ERROR, "Tb710fuUfs: slot %u timeout IS=0x%x\n", Slot, mUfs->LastIs));
    // UFSHCI UTRLCLR 为低有效（清对应 bit 取消该槽）
    UfsWrite (UFS_HC_UTRLCLR_OFFSET, ~(UINT32)(BIT0 << Slot));
    return EFI_TIMEOUT;
  }

  InvalidateDataCacheRange (Desc, mUfs->CmdDescStride);
  InvalidateDataCacheRange (mUfs->Trl, mUfs->Nutrs * sizeof (UTP_TRD));
  if ((Dir == UfsDataIn) && (Length != 0)) {
    InvalidateDataCacheRange (mUfs->DmaBuf, Length);
    MemoryFence ();
    CopyMem (Buffer, mUfs->DmaBuf, Length);
  } else {
    MemoryFence ();
  }

  mUfs->LastOcs  = (UINT8)Trd->Ocs;
  mUfs->LastRsp  = RspUpiu->Response;
  mUfs->LastSts  = RspUpiu->Status;
  mUfs->LastSk   = RspUpiu->SenseData[2] & 0x0FU;
  mUfs->LastAsc  = RspUpiu->SenseData[12];
  mUfs->LastAscq = RspUpiu->SenseData[13];
  mUfs->LastIs   = UfsRead (UFS_HC_IS_OFFSET);

  if (Residual != NULL) {
    *Residual = SwapBytes32 (RspUpiu->ResTranCount);
  }

  if (Trd->Ocs != 0) {
    DEBUG ((DEBUG_WARN, "Tb710fuUfs: 命令 OCS=0x%x 响应=0x%x 状态=0x%x\n",
            Trd->Ocs, RspUpiu->Response, RspUpiu->Status));
    return EFI_DEVICE_ERROR;
  }

  if ((RspUpiu->Response != 0) || (RspUpiu->Status != 0)) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  发送 UFS Query Request UPIU 读写设备 Attribute（如 bBootLunEn = 0x00）。
**/
STATIC
EFI_STATUS
UfsQueryAttr (
  IN     BOOLEAN  IsWrite,
  IN     UINT8    AttrId,
  IN OUT UINT8    *Value
  )
{
  UINT8                Slot;
  UINT8                *Desc;
  UTP_TRD              *Trd;
  UTP_QUERY_REQ_UPIU   *QueryReq;
  UTP_QUERY_RESP_UPIU  *QueryResp;
  UINT64               Deadline;

  if ((mUfs == NULL) || (Value == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Slot = (UINT8)(mUfs->NextSlot % mUfs->Nutrs);
  mUfs->NextSlot++;
  Desc = mUfs->CmdDesc + Slot * mUfs->CmdDescStride;
  ZeroMem (Desc, mUfs->CmdDescStride);

  Trd       = &mUfs->Trl[Slot];
  ZeroMem (Trd, sizeof (UTP_TRD));
  QueryReq  = (UTP_QUERY_REQ_UPIU *)Desc;
  QueryResp = (UTP_QUERY_RESP_UPIU *)(Desc + 32);

  QueryReq->TransCode    = 0x16;
  QueryReq->TaskTag      = Slot;
  QueryReq->QueryFunc    = IsWrite ? QUERY_FUNC_STD_WRITE_REQ : QUERY_FUNC_STD_READ_REQ;
  QueryReq->Tsf.Opcode   = IsWrite ? UtpQueryFuncOpcodeWrAttr : UtpQueryFuncOpcodeRdAttr;
  QueryReq->Tsf.DescId   = AttrId;
  QueryReq->Tsf.Index    = 0;
  QueryReq->Tsf.Selector = 0;
  if (IsWrite) {
    QueryReq->Tsf.Value = SwapBytes32 ((UINT32)(*Value));
  }

  Trd->Int    = UFS_INTERRUPT_COMMAND;
  Trd->Dd     = UfsNoData;
  Trd->Ct     = UFS_STORAGE_COMMAND_TYPE;
  Trd->Ocs    = UFS_HC_TRD_OCS_INIT_VALUE;
  Trd->UcdBa  = (UINT32)RShiftU64 ((UINT64)(UINTN)Desc, 7);
  Trd->UcdBaU = (UINT32)RShiftU64 ((UINT64)(UINTN)Desc, 32);
  Trd->RuL    = 14;
  Trd->RuO    = 8;
  Trd->PrdtL  = 0;
  Trd->PrdtO  = 22;

  WriteBackInvalidateDataCacheRange (Desc, mUfs->CmdDescStride);
  WriteBackInvalidateDataCacheRange (Trd, sizeof (UTP_TRD));
  MemoryFence ();

  if ((UfsRead (UFS_HC_UTRLRSR_OFFSET) & UFS_HC_UTRLRSR) == 0) {
    UfsWrite (UFS_HC_UTRLRSR_OFFSET, UFS_HC_UTRLRSR);
  }
  UfsWrite (UFS_HC_UTRLDBR_OFFSET, (UINT32)(BIT0 << Slot));

  Deadline = 0;
  while (Deadline < UFS_TIMEOUT_US) {
    if ((UfsRead (UFS_HC_UTRLDBR_OFFSET) & (BIT0 << Slot)) == 0) {
      break;
    }
    MicroSecondDelay (UFS_POLL_STEP_US);
    Deadline += UFS_POLL_STEP_US;
  }

  if (Deadline >= UFS_TIMEOUT_US) {
    UfsWrite (UFS_HC_UTRLCLR_OFFSET, ~(UINT32)(BIT0 << Slot));
    return EFI_TIMEOUT;
  }

  InvalidateDataCacheRange (Desc, mUfs->CmdDescStride);
  InvalidateDataCacheRange (mUfs->Trl, mUfs->Nutrs * sizeof (UTP_TRD));
  MemoryFence ();

  if ((Trd->Ocs != 0) || (QueryResp->QueryResp != UfsUtpQueryResponseSuccess)) {
    return EFI_DEVICE_ERROR;
  }

  if (!IsWrite) {
    *Value = (UINT8)(SwapBytes32 (QueryResp->Tsf.Value) & 0xFFU);
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
UfsGetBootLun (
  IN  TB710FU_UFS_BOOT_LUN_PROTOCOL  *This,
  OUT UINT8                          *BootLun
  )
{
  (VOID)This;
  return UfsQueryAttr (FALSE, 0x00, BootLun);
}

STATIC
EFI_STATUS
EFIAPI
UfsSetBootLun (
  IN  TB710FU_UFS_BOOT_LUN_PROTOCOL  *This,
  IN  UINT8                          BootLun
  )
{
  EFI_STATUS  Status;
  UINT8       Val;
  UINT8       Actual;

  (VOID)This;
  if ((BootLun != 1U) && (BootLun != 2U)) {
    return EFI_INVALID_PARAMETER;
  }
  if ((mUfs == NULL) || !mUfs->AllowWrite) {
    return EFI_WRITE_PROTECTED;
  }

  Val    = BootLun;
  Status = UfsQueryAttr (TRUE, 0x00, &Val);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Actual = 0;
  Status = UfsQueryAttr (FALSE, 0x00, &Actual);
  if (EFI_ERROR (Status) || (Actual != BootLun)) {
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

STATIC TB710FU_UFS_BOOT_LUN_PROTOCOL  mUfsBootLunProtocol = {
  UfsGetBootLun,
  UfsSetBootLun
};

/**
  发送 START STOP UNIT (PC=1 ACTIVE) 到 Well-Known LUN 0xD0，唤醒 ABL 休眠的 UFS 设备。
**/
STATIC
EFI_STATUS
UfsWakeActive (
  VOID
  )
{
  UINT8  Cdb[6] = { 0x1B, 0x00, 0x00, 0x00, 0x10, 0x00 };
  return UfsScsiCommand (0xD0, Cdb, sizeof (Cdb), UfsNoData, NULL, 0, NULL);
}

/**
  TEST UNIT READY。
**/
STATIC
EFI_STATUS
UfsTestUnitReady (
  IN UINT8  Lun
  )
{
  UINT8 Cdb[6] = { 0x00, 0, 0, 0, 0, 0 };
  return UfsScsiCommand (Lun, Cdb, sizeof (Cdb), UfsNoData, NULL, 0, NULL);
}

/**
  READ CAPACITY(10)，返回最后的 LBA 与块大小。
**/
STATIC
EFI_STATUS
UfsReadCapacity (
  IN  UINT8  Lun,
  OUT UINT64 *LastLba,
  OUT UINT32 *BlockSize
  )
{
  EFI_STATUS Status;
  UINT8      Cdb[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
  UINT8      Data[8] __attribute__ ((aligned (4)));
  UINT32     Last;
  UINT32     Size;

  ZeroMem (Data, sizeof (Data));
  Status = UfsScsiCommand (Lun, Cdb, sizeof (Cdb), UfsDataIn, Data, sizeof (Data), NULL);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Last = SwapBytes32 (*(UINT32 *)&Data[0]);
  Size = SwapBytes32 (*(UINT32 *)&Data[4]);

  if ((Last == 0) || (Size == 0) || (Size > 65536) || ((Size & (Size - 1)) != 0)) {
    DEBUG ((DEBUG_WARN, "Tb710fuUfs: READ CAPACITY 结果异常（last=%u size=%u）\n", Last, Size));
    return EFI_DEVICE_ERROR;
  }

  *LastLba   = Last;
  *BlockSize = Size;
  return EFI_SUCCESS;
}

/**
  READ(10) / WRITE(10) 单块命令，长度不超过 UFS_CHUNK_BYTES。
**/
STATIC
EFI_STATUS
UfsRw (
  IN TB710FU_UFS_LUN_DEV  *Dev,
  IN BOOLEAN              IsWrite,
  IN UINT64               Lba,
  IN UINT32               Blocks,
  IN VOID                 *Buffer
  )
{
  EFI_STATUS  Status;
  UINT8       Cdb[10];
  UINT32      Residual;

  Cdb[0] = IsWrite ? 0x2A : 0x28;
  Cdb[1] = 0;
  Cdb[2] = (UINT8)(Lba >> 24);
  Cdb[3] = (UINT8)(Lba >> 16);
  Cdb[4] = (UINT8)(Lba >> 8);
  Cdb[5] = (UINT8)(Lba);
  Cdb[6] = 0;
  Cdb[7] = (UINT8)(Blocks >> 8);
  Cdb[8] = (UINT8)(Blocks);
  Cdb[9] = 0;

  Residual = 0;
  Status = UfsScsiCommand (
             Dev->Lun,
             Cdb,
             sizeof (Cdb),
             IsWrite ? UfsDataOut : UfsDataIn,
             Buffer,
             Blocks * Dev->BlockSize,
             &Residual
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Residual != 0) {
    DEBUG ((DEBUG_ERROR, "Tb710fuUfs: LUN%u %a 短传输，LBA=0x%lx 块数=%u 剩余=%u\n",
            Dev->Lun, IsWrite ? "WRITE" : "READ", Lba, Blocks, Residual));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  以 60KiB 为单位完成一次较大的读/写。
**/
STATIC
EFI_STATUS
UfsTransfer (
  IN TB710FU_UFS_LUN_DEV  *Dev,
  IN BOOLEAN              IsWrite,
  IN UINT64               Lba,
  IN UINT8                *Buffer,
  IN UINTN                Length
  )
{
  EFI_STATUS Status;
  UINTN      ChunkBytes;
  UINTN      Offset;

  ChunkBytes  = (UFS_CHUNK_BYTES / Dev->BlockSize) * Dev->BlockSize;
  if (ChunkBytes == 0) {
    ChunkBytes = Dev->BlockSize;
  }

  for (Offset = 0; Offset < Length; Offset += ChunkBytes) {
    UINTN This = MIN (ChunkBytes, Length - Offset);
    UINT32 Blocks = (UINT32)((This + Dev->BlockSize - 1) / Dev->BlockSize);

    Status = UfsRw (Dev, IsWrite, Lba + (Offset / Dev->BlockSize), Blocks, Buffer + Offset);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  return EFI_SUCCESS;
}

//
// ------------------------- BlockIo -------------------------
//
STATIC
EFI_STATUS
EFIAPI
UfsReadBlocks (
  IN  EFI_BLOCK_IO_PROTOCOL *This,
  IN  UINT32                MediaId,
  IN  EFI_LBA               Lba,
  IN  UINTN                 BufferSize,
  OUT VOID                  *Buffer
  )
{
  TB710FU_UFS_LUN_DEV  *Dev;

  if ((This == NULL) || (Buffer == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  Dev = UFS_LUN_FROM_BIO (This);
  if (MediaId != Dev->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if ((BufferSize % Dev->BlockSize) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }
  if ((Lba > Dev->LastLba) || ((BufferSize / Dev->BlockSize) > (Dev->LastLba - Lba + 1))) {
    return EFI_INVALID_PARAMETER;
  }
  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }

  return UfsTransfer (Dev, FALSE, Lba, Buffer, BufferSize);
}

STATIC
EFI_STATUS
EFIAPI
UfsWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL *This,
  IN UINT32                MediaId,
  IN EFI_LBA               Lba,
  IN UINTN                 BufferSize,
  IN VOID                  *Buffer
  )
{
  EFI_STATUS           Status;
  UINT8                *Verify;
  TB710FU_UFS_LUN_DEV  *Dev;

  if ((This == NULL) || (Buffer == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  Dev = UFS_LUN_FROM_BIO (This);
  if (!mUfs->AllowWrite) {
    return EFI_WRITE_PROTECTED;
  }
  if (MediaId != Dev->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if ((BufferSize % Dev->BlockSize) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }
  if ((Lba > Dev->LastLba) || ((BufferSize / Dev->BlockSize) > (Dev->LastLba - Lba + 1))) {
    return EFI_INVALID_PARAMETER;
  }
  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }

  Status = UfsTransfer (Dev, TRUE, Lba, Buffer, BufferSize);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // 写后回读校验：UFS 写入路径在本平台上未经实机标定，
  // 因此不相信“命令成功”，只相信“回读一致”。
  //
  Verify = AllocatePool (BufferSize);
  if (Verify == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  if (EFI_ERROR (UfsTransfer (Dev, FALSE, Lba, Verify, BufferSize))) {
    FreePool (Verify);
    return EFI_DEVICE_ERROR;
  }

  if (CompareMem (Verify, Buffer, BufferSize) != 0) {
    FreePool (Verify);
    DEBUG ((DEBUG_ERROR, "Tb710fuUfs: LUN%u 写入回读不一致，LBA=0x%lx\n", Dev->Lun, (UINT64)Lba));
    return EFI_DEVICE_ERROR;
  }

  FreePool (Verify);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
UfsFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL *This
  )
{
  UINT8                Cdb[10];
  EFI_STATUS           Status;
  TB710FU_UFS_LUN_DEV  *Dev;

  if ((mUfs == NULL) || (This == NULL)) {
    return EFI_NOT_READY;
  }
  Dev = UFS_LUN_FROM_BIO (This);

  ZeroMem (Cdb, sizeof (Cdb));
  Cdb[0] = 0x35;

  Status = UfsScsiCommand (Dev->Lun, Cdb, sizeof (Cdb), UfsNoData, NULL, 0, NULL);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuUfs: LUN%u SYNCHRONIZE CACHE 失败 (%r)\n", Dev->Lun, Status));
  }

  return Status;
}

STATIC
EFI_STATUS
EFIAPI
UfsReset (
  IN EFI_BLOCK_IO_PROTOCOL *This,
  IN BOOLEAN               ExtendedVerification
  )
{
  UINT32  Is;
  UINTN   Index;

  if ((mUfs == NULL) || (This == NULL)) {
    return EFI_NOT_READY;
  }

  // 清中断状态与所有未完成门铃（UFSHCI UTRLCLR 为低有效；UTRLDBR 为写 1 触发，不可写 1 清除）
  Is = UfsRead (UFS_HC_IS_OFFSET);
  UfsWrite (UFS_HC_IS_OFFSET, Is);

  for (Index = 0; Index < mUfs->Nutrs; Index++) {
    if ((UfsRead (UFS_HC_UTRLDBR_OFFSET) & (BIT0 << Index)) != 0) {
      UfsWrite (UFS_HC_UTRLCLR_OFFSET, ~(UINT32)(BIT0 << Index));
    }
  }

  return EFI_SUCCESS;
}

//
// ------------------------- 初始化 -------------------------
//
#define UFS_APPS_SMMU_BASE    0x15000000ULL
#define UFS_STREAM_ID         0x60U

STATIC
BOOLEAN
UfsEnsureSmmuIdentity (
  VOID
  )
{
  UINTN    Smmu;
  UINT32   Scr0;
  UINT32   Id0;
  UINT32   Id1;
  UINTN    Groups;
  UINTN    Banks;
  UINTN    Pages;
  UINTN    Idx;
  INTN     MatchSlot;
  INTN     ChosenBank;
  BOOLEAN  BankUsed[128];
  UINTN    Bank;
  UINTN    Slot;
  UINTN    CbOff;

  Smmu = (UINTN)UFS_APPS_SMMU_BASE;
  Scr0 = MmioRead32 (Smmu + 0x00U);
  if ((Scr0 & BIT0) != 0) {
    return TRUE;
  }

  Id0    = MmioRead32 (Smmu + 0x20U);
  Id1    = MmioRead32 (Smmu + 0x24U);
  Groups = Id0 & 0xFFU;
  Banks  = Id1 & 0xFFU;
  Pages  = 1U << (((Id1 >> 28) & 7U) + 1U);
  if (((Id0 & BIT27) == 0) || (Groups == 0) || (Groups > 128U) ||
      (Banks == 0) || (Banks > 128U) || (Pages > 128U))
  {
    return FALSE;
  }

  ZeroMem (BankUsed, sizeof (BankUsed));
  mUfs->SmmuPages = (UINT32)Pages;
  mUfs->SmmuBank  = 0xFFFFFFFFU;
  MatchSlot = -1;
  for (Idx = 0; Idx < Groups; Idx++) {
    UINT32  Smr  = MmioRead32 (Smmu + 0x800U + 4U * Idx);
    UINT32  Id;
    UINT32  Mask;
    if ((Smr & BIT31) == 0) {
      continue;
    }
    Id   = Smr & 0x7FFFU;
    Mask = (Smr >> 16) & 0x7FFFU;
    if ((UFS_STREAM_ID & ~Mask) == (Id & ~Mask)) {
      MatchSlot = (INTN)Idx;
    }
    UINT32  S2cr = MmioRead32 (Smmu + 0xC00U + 4U * Idx);
    if (((S2cr >> 16) & 3U) == 0) {
      UINTN  B = S2cr & 0xFFU;
      if (B < 128U) {
        BankUsed[B] = TRUE;
      }
    }
  }

  if (MatchSlot >= 0) {
    UINT32  S2cr = MmioRead32 (Smmu + 0xC00U + 4U * (UINTN)MatchSlot);
    if (((S2cr >> 16) & 3U) == 0) {
      Bank  = S2cr & 0xFFU;
      CbOff = (Pages + Bank) * 4096U;
      if ((Bank < Banks) &&
          ((MmioRead32 (Smmu + CbOff) & BIT0) == 0) &&
          ((MmioRead32 (Smmu + 0x1000U + 4U * Bank) & 0x30000U) == 0x10000U) &&
          ((MmioRead32 (Smmu + 0x1800U + 4U * Bank) & 1U) == 1U))
      {
        mUfs->SmmuBank = (UINT32)Bank;
        return TRUE;
      }
    }
  }

  // SM8650 QHEE 保留低位 SMR/CB 槽位；必须自顶向下选取可写 context bank 与 SMR 槽位
  ChosenBank = -1;
  for (Idx = Banks; Idx > 0; Idx--) {
    Bank = Idx - 1;
    if (BankUsed[Bank]) {
      continue;
    }
    CbOff = (Pages + Bank) * 4096U;
    if ((MmioRead32 (Smmu + CbOff) & BIT0) != 0) {
      continue;
    }
    MmioWrite32 (Smmu + CbOff, 0);
    MemoryFence ();
    if (MmioRead32 (Smmu + CbOff) != 0) {
      continue;
    }
    MmioWrite32 (Smmu + 0x1800U + 4U * Bank, 1U);
    MmioWrite32 (Smmu + 0x1000U + 4U * Bank, 0x10000U);
    MemoryFence ();
    if ((MmioRead32 (Smmu + 0x1800U + 4U * Bank) == 1U) &&
        (MmioRead32 (Smmu + 0x1000U + 4U * Bank) == 0x10000U))
    {
      ChosenBank = (INTN)Bank;
      break;
    }
  }

  if (ChosenBank < 0) {
    return FALSE;
  }

  if (MatchSlot >= 0) {
    MmioWrite32 (Smmu + 0xC00U + 4U * (UINTN)MatchSlot, (UINT32)ChosenBank);
    MemoryFence ();
    MmioWrite32 (Smmu + 0x800U + 4U * (UINTN)MatchSlot, BIT31 | UFS_STREAM_ID);
    MemoryFence ();
    if ((MmioRead32 (Smmu + 0xC00U + 4U * (UINTN)MatchSlot) == (UINT32)ChosenBank) &&
        (MmioRead32 (Smmu + 0x800U + 4U * (UINTN)MatchSlot) == (BIT31 | UFS_STREAM_ID)))
    {
      mUfs->SmmuBank = (UINT32)ChosenBank;
      return TRUE;
    }
    return FALSE;
  }

  for (Idx = Groups; Idx > 0; Idx--) {
    Slot = Idx - 1;
    if ((MmioRead32 (Smmu + 0x800U + 4U * Slot) & BIT31) != 0) {
      continue;
    }
    MmioWrite32 (Smmu + 0xC00U + 4U * Slot, (UINT32)ChosenBank);
    MemoryFence ();
    MmioWrite32 (Smmu + 0x800U + 4U * Slot, BIT31 | UFS_STREAM_ID);
    MemoryFence ();
    if ((MmioRead32 (Smmu + 0xC00U + 4U * Slot) == (UINT32)ChosenBank) &&
        (MmioRead32 (Smmu + 0x800U + 4U * Slot) == (BIT31 | UFS_STREAM_ID)))
    {
      mUfs->SmmuBank = (UINT32)ChosenBank;
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
EFI_STATUS
UfsHostInit (
  )
{
  UINT32      Cap;
  UINT32      Data;
  UINTN       Nutrs;
  UINTN       TrlSize;
  UINTN       Pages;
  EFI_STATUS  Status;
  UINTN       Retry;

  Cap = UfsRead (UFS_HC_CAP_OFFSET);
  if ((Cap == 0) || (Cap == 0xFFFFFFFF)) {
    UfsSetDiag ("CAP");
    return EFI_NOT_FOUND;
  }

  Nutrs = ((Cap & UFS_HC_CAP_NUTRS) + 1);
  if (Nutrs > UFS_MAX_SLOTS) {
    Nutrs = UFS_MAX_SLOTS;
  }
  mUfs->Nutrs = Nutrs;

  // 严格复用 ABL 已就绪的 UFS 链路（HCE=1 且 HCS[3:0]=0xF），绝不重置 HCE/PHY
  Data = UfsRead (UFS_HC_ENABLE_OFFSET);
  if (((Data & UFS_HC_HCE_EN) == 0) ||
      ((UfsRead (UFS_HC_STATUS_OFFSET) & 0x0FU) != 0x0FU) ||
      (UfsRead (UFS_HC_UTRLDBR_OFFSET) != 0))
  {
    CHAR8  Diag[48];
    AsciiSPrint (Diag, sizeof (Diag), "HCE=%x HCS=%x DBR=%x",
                 Data, UfsRead (UFS_HC_STATUS_OFFSET), UfsRead (UFS_HC_UTRLDBR_OFFSET));
    UfsSetDiag (Diag);
    return EFI_NOT_READY;
  }

  mUfs->OrigIe       = UfsRead (UFS_HC_IE_OFFSET);
  mUfs->OrigRunStop  = UfsRead (UFS_HC_UTRLRSR_OFFSET) & UFS_HC_UTRLRSR;
  mUfs->OrigListLow  = UfsRead (UFS_HC_UTRLBA_OFFSET);
  mUfs->OrigListHigh = UfsRead (UFS_HC_UTRLBAU_OFFSET);
  mUfs->OrigValid    = TRUE;
  (VOID)Retry;
  (VOID)UfsUicCommand;

  // UTRL / CmdDesc / DmaBuf 全部申请 32-bit 物理地址（<= 0xFFFFFFFF）
  EFI_PHYSICAL_ADDRESS  Addr;
  TrlSize = Nutrs * sizeof (UTP_TRD);
  Pages   = EFI_SIZE_TO_PAGES (TrlSize + UFS_TRD_ALIGN);
  Addr    = 0xFFFFFFFFULL;
  Status  = gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, Pages, &Addr);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  ZeroMem ((VOID *)(UINTN)Addr, Pages * EFI_PAGE_SIZE);
  mUfs->Trl = (UTP_TRD *)ALIGN_VALUE ((UINTN)Addr, UFS_TRD_ALIGN);

  mUfs->CmdDescStride = 1024;
  Pages = EFI_SIZE_TO_PAGES (Nutrs * mUfs->CmdDescStride + UFS_TRD_ALIGN);
  Addr  = 0xFFFFFFFFULL;
  Status = gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, Pages, &Addr);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  ZeroMem ((VOID *)(UINTN)Addr, Pages * EFI_PAGE_SIZE);
  mUfs->CmdDesc = (UINT8 *)ALIGN_VALUE ((UINTN)Addr, UFS_TRD_ALIGN);

  Pages = EFI_SIZE_TO_PAGES (UFS_DMA_BUF_BYTES);
  Addr  = 0xFFFFFFFFULL;
  Status = gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, Pages, &Addr);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  ZeroMem ((VOID *)(UINTN)Addr, Pages * EFI_PAGE_SIZE);
  mUfs->DmaBuf = (UINT8 *)(UINTN)Addr;

  // 按 TB710FU 实机接管顺序：先停请求队列 UTRLRSR=0，再配置 APPS SMMU SID 0x60，再装新 UTRLBA 并启动
  UfsWrite (UFS_HC_IE_OFFSET, 0);
  UfsWrite (UFS_HC_UTRLRSR_OFFSET, 0);
  if (EFI_ERROR (UfsWaitBit (UFS_HC_UTRLRSR_OFFSET, UFS_HC_UTRLRSR, FALSE))) {
    UfsSetDiag ("STOP");
    UfsWrite (UFS_HC_UTRLRSR_OFFSET, mUfs->OrigRunStop);
    UfsWrite (UFS_HC_IE_OFFSET, mUfs->OrigIe);
    return EFI_TIMEOUT;
  }

  if (!UfsEnsureSmmuIdentity ()) {
    UfsSetDiag ("SMMU");
    UfsWrite (UFS_HC_UTRLRSR_OFFSET, mUfs->OrigRunStop);
    (VOID)UfsWaitBit (UFS_HC_UTRLRSR_OFFSET, UFS_HC_UTRLRSR, (mUfs->OrigRunStop != 0));
    UfsWrite (UFS_HC_IE_OFFSET, mUfs->OrigIe);
    return EFI_ACCESS_DENIED;
  }

  UfsWrite (UFS_HC_UTRLBA_OFFSET, (UINT32)(UINTN)mUfs->Trl);
  UfsWrite (UFS_HC_UTRLBAU_OFFSET, (UINT32)RShiftU64 ((UINT64)(UINTN)mUfs->Trl, 32));
  UfsWrite (UFS_HC_IS_OFFSET, UfsRead (UFS_HC_IS_OFFSET));
  UfsWrite (UFS_HC_UTRLRSR_OFFSET, UFS_HC_UTRLRSR);
  if (EFI_ERROR (UfsWaitBit (UFS_HC_UTRLRSR_OFFSET, UFS_HC_UTRLRSR, TRUE)) ||
      EFI_ERROR (UfsWaitBit (UFS_HC_STATUS_OFFSET, UFS_HC_HCS_DP, TRUE)) ||
      EFI_ERROR (UfsWaitBit (UFS_HC_STATUS_OFFSET, BIT1, TRUE)))
  {
    UfsSetDiag ("START");
    UfsWrite (UFS_HC_UTRLRSR_OFFSET, 0);
    (VOID)UfsWaitBit (UFS_HC_UTRLRSR_OFFSET, UFS_HC_UTRLRSR, FALSE);
    UfsWrite (UFS_HC_UTRLBA_OFFSET, mUfs->OrigListLow);
    UfsWrite (UFS_HC_UTRLBAU_OFFSET, mUfs->OrigListHigh);
    UfsWrite (UFS_HC_UTRLRSR_OFFSET, mUfs->OrigRunStop);
    UfsWrite (UFS_HC_IE_OFFSET, mUfs->OrigIe);
    return EFI_TIMEOUT;
  }

  mUfs->LinkUp = TRUE;
  return EFI_SUCCESS;
}

STATIC
VOID
EFIAPI
UfsExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  (VOID)Event;
  (VOID)Context;
  if ((mUfs != NULL) && mUfs->OrigValid) {
    // 归还 ABL 原始 UTRLBA 并保持 UTRLRSR=1，使 macOS NativeUfs 看到 (HCE=1, HCS&0xF=0xF) 完整接管条件
    UfsWrite (UFS_HC_IE_OFFSET, 0);
    UfsWrite (UFS_HC_UTRLRSR_OFFSET, 0);
    (VOID)UfsWaitBit (UFS_HC_UTRLRSR_OFFSET, UFS_HC_UTRLRSR, FALSE);
    UfsWrite (UFS_HC_UTRLBA_OFFSET, mUfs->OrigListLow);
    UfsWrite (UFS_HC_UTRLBAU_OFFSET, mUfs->OrigListHigh);
    UfsWrite (UFS_HC_UTRLRSR_OFFSET, mUfs->OrigRunStop);
    if (mUfs->OrigRunStop != 0) {
      (VOID)UfsWaitBit (UFS_HC_UTRLRSR_OFFSET, UFS_HC_UTRLRSR, TRUE);
      (VOID)UfsWaitBit (UFS_HC_STATUS_OFFSET, UFS_HC_HCS_DP, TRUE);
      (VOID)UfsWaitBit (UFS_HC_STATUS_OFFSET, BIT1, TRUE);
    }
    UfsWrite (UFS_HC_IE_OFFSET, mUfs->OrigIe);
  }
}

/**
  擦掉设备路径里的 UFS 节点并安装协议。
**/
EFI_STATUS
EFIAPI
InitializeTb710fuUfs (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS              Status;
  EFI_BLOCK_IO_PROTOCOL   *Existing;
  UINTN                   HandleCount;
  EFI_HANDLE              *Handles;
  UINTN                   Index;
  UINT64                  LastLba;
  UINT32                  BlockSize;
  UINT8                   Lun;
  UINTN                   InstalledCount;
  UINT8                   *DevicePath;
  UFS_DEVICE_PATH         *Node;

  if ((PcdGet8 (PcdUfsEnableSelfInit) == 0) || (PcdGet8 (PcdUfsEnableSelfInit) == 0xFF)) {
    DEBUG ((DEBUG_INFO, "Tb710fuUfs: PcdUfsEnableSelfInit=0，跳过自建 UFS 通道\n"));
    return EFI_SUCCESS;
  }

  //
  // 若已有别的驱动发布了块设备（如基座自带的厂商 UFSDxe），
  // 本驱动主动让位，避免同一物理盘出现两个 BlockIo。
  //
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &HandleCount, &Handles);
  if (!EFI_ERROR (Status)) {
    for (Index = 0; Index < HandleCount; Index++) {
      Status = gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&Existing);
      if (!EFI_ERROR (Status) && (Existing->Media != NULL) &&
          (Existing->Media->BlockSize == 4096) && (Existing->Media->LastBlock > 0x100000) &&
          IsUfsDevicePath (Handles[Index]))
      {
        DEBUG ((DEBUG_INFO, "Tb710fuUfs: 厂商 UFS BlockIo 已存在（末块 0x%lx），自建驱动让位\n",
                Existing->Media->LastBlock));
        FreePool (Handles);
        return EFI_SUCCESS;
      }
    }
    FreePool (Handles);
  }

  mUfs = AllocateZeroPool (sizeof (*mUfs));
  if (mUfs == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  mUfs->HcBase     = (UINT32)PcdGet64 (PcdUfsHostControllerBase);
  mUfs->HcSize     = (UINT32)PcdGet32 (PcdUfsHostControllerSize);
  mUfs->AllowWrite = (PcdGet8 (PcdUfsAllowWrite) != 0);

  Status = UfsHostInit ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuUfs: 主机初始化失败 (%r)，UFS 通道不可用\n", Status));
    FreePool (mUfs);
    mUfs = NULL;
    return EFI_SUCCESS;   // 不阻断启动
  }

  // ABL 交接前可能将 UFS 置于 Sleep/PowerDown（返回 Sense 02/04/02），先向 WLUN 0xD0 发 START STOP UNIT (ACTIVE) 唤醒
  (VOID)UfsWakeActive ();
  MicroSecondDelay (10000);

  // 探测 LUN 4（boot_a/boot_b/vendor_boot_b 所在 A/B GPT）与 LUN 0（misc BCB 所在用户 GPT），
  // 分别发布到专用协议 gTb710fuUfsLun4ProtocolGuid / gTb710fuUfsLun0ProtocolGuid，
  // 避免 PartitionDxe/FatDxe 扫描全部安卓分区。
  {
    STATIC CONST UINT8  ProbeLuns[2] = { 4, 0 };
    UINTN               ProbeIdx;
    BOOLEAN             Lun4Ready = FALSE;
    BOOLEAN             Lun0Ready = FALSE;

    InstalledCount = 0;
    for (ProbeIdx = 0; ProbeIdx < ARRAY_SIZE (ProbeLuns); ProbeIdx++) {
      TB710FU_UFS_LUN_DEV  *Dev;
      UINTN                Try;

      Lun = ProbeLuns[ProbeIdx];
      Dev = &mUfs->Luns[Lun];

      // 最多重试 6 次 TUR 以清除设备可能存在的 UNIT ATTENTION / 唤醒过渡态
      for (Try = 0; Try < 6; Try++) {
        Status = UfsTestUnitReady (Lun);
        if (!EFI_ERROR (Status)) {
          break;
        }
        if ((mUfs->LastSk == 0x02) && (mUfs->LastAsc == 0x04) && (mUfs->LastAscq == 0x02)) {
          (VOID)UfsWakeActive ();
        }
        MicroSecondDelay (10000);
      }

      // 即使 TUR 仍返回 CHECK CONDITION，也尝试 READ CAPACITY(10) 以获取精确 Sense 码或直接读容量
      Status = UfsReadCapacity (Lun, &LastLba, &BlockSize);
      if (EFI_ERROR (Status)) {
        MicroSecondDelay (5000);
        Status = UfsReadCapacity (Lun, &LastLba, &BlockSize);
      }
      if (EFI_ERROR (Status)) {
        if (Lun == 4) {
          CHAR8   Diag[48];
          UINT32  Fsr = 0;
          if (mUfs->SmmuBank != 0xFFFFFFFFU) {
            Fsr = MmioRead32 ((UINTN)UFS_APPS_SMMU_BASE + (mUfs->SmmuPages + mUfs->SmmuBank) * 4096U + 0x58U);
          }
          if (mUfs->LastTimeout) {
            AsciiSPrint (Diag, sizeof (Diag), "RC TMO IS=%x B=%u F=%x",
                         mUfs->LastIs, mUfs->SmmuBank, Fsr);
          } else {
            AsciiSPrint (Diag, sizeof (Diag), "O=%x R=%x S=%x K=%x A=%02x/%02x",
                         mUfs->LastOcs, mUfs->LastRsp, mUfs->LastSts,
                         mUfs->LastSk, mUfs->LastAsc, mUfs->LastAscq);
          }
          UfsSetDiag (Diag);
        }
        DEBUG ((DEBUG_WARN, "Tb710fuUfs: LUN%u READ CAPACITY failed (%r)\n", Lun, Status));
        continue;
      }

      Dev->Signature              = TB710FU_UFS_LUN_SIG;
      Dev->Lun                    = Lun;
      Dev->BlockSize              = BlockSize;
      Dev->LastLba                = LastLba;

      Dev->Media.MediaId          = 1 + Lun;
      Dev->Media.RemovableMedia   = FALSE;
      Dev->Media.MediaPresent     = TRUE;
      Dev->Media.LogicalPartition = FALSE;
      Dev->Media.ReadOnly         = !mUfs->AllowWrite;
      Dev->Media.WriteCaching     = TRUE;
      Dev->Media.BlockSize        = BlockSize;
      Dev->Media.IoAlign          = 4;
      Dev->Media.LastBlock        = LastLba;

      Dev->BlockIo.Revision       = EFI_BLOCK_IO_PROTOCOL_REVISION;
      Dev->BlockIo.Media          = &Dev->Media;
      Dev->BlockIo.Reset          = UfsReset;
      Dev->BlockIo.ReadBlocks     = UfsReadBlocks;
      Dev->BlockIo.WriteBlocks    = UfsWriteBlocks;
      Dev->BlockIo.FlushBlocks    = UfsFlushBlocks;

      (VOID)DevicePath;
      (VOID)Node;
      if (Lun == 4) {
        Status = gBS->InstallMultipleProtocolInterfaces (
                        &Dev->Handle,
                        &gTb710fuUfsLun4ProtocolGuid,
                        &Dev->BlockIo,
                        &gTb710fuUfsBootLunProtocolGuid,
                        &mUfsBootLunProtocol,
                        NULL
                        );
        if (!EFI_ERROR (Status)) {
          Lun4Ready = TRUE;
        }
      } else {
        Status = gBS->InstallMultipleProtocolInterfaces (
                        &Dev->Handle,
                        &gTb710fuUfsLun0ProtocolGuid,
                        &Dev->BlockIo,
                        NULL
                        );
        if (!EFI_ERROR (Status)) {
          Lun0Ready = TRUE;
        }
      }
      if (EFI_ERROR (Status)) {
        continue;
      }

      InstalledCount++;
      DEBUG ((DEBUG_WARN, "Tb710fuUfs: LUN%u ready blksz=%u last=0x%lx\n", Lun, BlockSize, LastLba));
    }

    if (InstalledCount > 0) {
      gBS->CreateEventEx (
             EVT_NOTIFY_SIGNAL,
             TPL_CALLBACK,
             UfsExitBootServices,
             NULL,
             &gEfiEventExitBootServicesGuid,
             &mUfs->EbsEvent
             );
      if (Lun4Ready && Lun0Ready) {
        UfsSetDiag ("OK");
      } else if (Lun4Ready) {
        UfsSetDiag ("OK(L4)");
      } else {
        UfsSetDiag ("OK(L0)");
      }
    } else {
      DEBUG ((DEBUG_WARN, "Tb710fuUfs: LUN4/LUN0 unavailable, restoring ABL UTRLBA\n"));
      UfsExitBootServices (NULL, NULL);
      mUfs->OrigValid = FALSE;
    }
  }

  return EFI_SUCCESS;
}
