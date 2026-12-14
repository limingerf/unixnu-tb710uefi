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

#include <IndustryStandard/Ufs.h>
#include <IndustryStandard/UfsHci.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>

#include "Tb710fuBoard.h"

#define UFS_TIMEOUT_US        2000000ULL
#define UFS_POLL_STEP_US      10
#define UFS_MAX_SLOTS         8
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

typedef struct {
  EFI_HANDLE            Handle;
  EFI_BLOCK_IO_PROTOCOL BlockIo;
  EFI_BLOCK_IO_MEDIA    Media;
  UINT32                HcBase;
  UINT32                HcSize;

  UTP_TRD               *Trl;
  UINTN                 Nutrs;
  UINT8                 NextSlot;

  UINT8                 *CmdDesc;       // 每槽 512B，128B 对齐
  UINT32                CmdDescStride;

  UINT32                BlockSize;
  UINT64                LastLba;
  BOOLEAN               LinkUp;
  BOOLEAN               AllowWrite;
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

  if (Length > UFS_MAX_DATA_LEN_PER_PRD) {
    return EFI_INVALID_PARAMETER;
  }

  Slot = (UINT8)(mUfs->NextSlot % mUfs->Nutrs);
  mUfs->NextSlot++;
  Desc = mUfs->CmdDesc + Slot * mUfs->CmdDescStride;
  ZeroMem (Desc, mUfs->CmdDescStride);

  Trd     = &mUfs->Trl[Slot];
  CmdUpiu = (UTP_COMMAND_UPIU *)Desc;
  RspUpiu = (UTP_RESPONSE_UPIU *)(Desc + 32);              // RuO = 0x20 / 4 = 8
  Prdt    = (UTP_TR_PRD *)(Desc + 32 + 56);                 // PrdtO = (32+56)/4 = 22

  // 命令 UPIU
  CmdUpiu->TransCode = 0x01;
  CmdUpiu->Flags     = (UINT8)(BIT0 |
                               ((Dir == UfsDataIn)  ? BIT6 : 0) |
                               ((Dir == UfsDataOut) ? BIT5 : 0));
  CmdUpiu->Lun       = 0;
  CmdUpiu->TaskTag   = Slot;
  CmdUpiu->CmdSet    = 0;

  ExpLen = Length;
  ExpLen = SwapBytes32 (ExpLen);
  CmdUpiu->ExpDataTranLen = ExpLen;
  CopyMem (CmdUpiu->Cdb, Cdb, CdbLen);

  // PRDT：按 4 KiB 页边界切分（最多 16 条），不假设缓冲区物理连续。
  // 注意不能只按长度切：首地址未 4KiB 对齐时，第一条 PRD 会跨页。
  PrdtCount = 0;
  if ((Dir != UfsNoData) && (Length != 0)) {
    UINTN Offset = 0;
    while ((Offset < Length) && (PrdtCount < UFS_MAX_PRD_ENTRIES)) {
      UINT64 Addr = (UINT64)(UINTN)Buffer + Offset;
      UINTN  PageRemain = EFI_PAGE_SIZE - (UINTN)(Addr & (EFI_PAGE_SIZE - 1));
      UINTN  This = MIN (PageRemain, Length - Offset);

      Prdt[PrdtCount].DbCount  = (UINT16)(This - 1);
      Prdt[PrdtCount].DbAddr   = (UINT32)RShiftU64 (Addr, 2);
      Prdt[PrdtCount].DbAddrU  = (UINT32)RShiftU64 (Addr, 32);
      Offset += This;
      PrdtCount++;
    }
    if (Offset < Length) {
      DEBUG ((DEBUG_ERROR, "Tb710fuUfs: PRDT 不足，长度 0x%x 只覆盖 0x%lx\n", Length, Offset));
      return EFI_BAD_BUFFER_SIZE;
    }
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

  // DMA 一致性：命令描述符、TRD 和数据缓冲区都必须先写回 D-cache。
  // 只 flush 数据 buffer 不够，控制器读的是 Desc/Trl 里的旧副本。
  WriteBackInvalidateDataCacheRange (Desc, mUfs->CmdDescStride);
  WriteBackInvalidateDataCacheRange (Trd, sizeof (UTP_TRD));
  if ((Buffer != NULL) && (Length != 0)) {
    WriteBackInvalidateDataCacheRange (Buffer, Length);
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

  if (Deadline >= UFS_TIMEOUT_US) {
    DEBUG ((DEBUG_ERROR, "Tb710fuUfs: 槽 %u 命令超时\n", Slot));
    // 清该槽，避免后续命令永远挂住
    UfsWrite (UFS_HC_UTRLCLR_OFFSET, (UINT32)(BIT0 << Slot));
    UfsWrite (UFS_HC_UTRLDBR_OFFSET, (UINT32)(BIT0 << Slot));
    return EFI_TIMEOUT;
  }

  // 控制器写完响应后，CPU 必须先失效对应 cache line，再读 Ocs/Response/Residual。
  // 否则可能读到命令发出前的旧值，把失败当成功。
  InvalidateDataCacheRange (RspUpiu, sizeof (UTP_RESPONSE_UPIU));
  InvalidateDataCacheRange (Trd, sizeof (UTP_TRD));
  if ((Dir == UfsDataIn) && (Buffer != NULL) && (Length != 0)) {
    InvalidateDataCacheRange (Buffer, Length);
  }
  MemoryFence ();

  if (Residual != NULL) {
    *Residual = SwapBytes32 (RspUpiu->ResTranCount);
  }

  if (Trd->Ocs != 0) {
    DEBUG ((DEBUG_WARN, "Tb710fuUfs: 命令 OCS=0x%x 响应=0x%x 状态=0x%x\n",
            Trd->Ocs, RspUpiu->Response, RspUpiu->Status));
    return EFI_DEVICE_ERROR;
  }

  if (RspUpiu->Response != 0) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  TEST UNIT READY。
**/
STATIC
EFI_STATUS
UfsTestUnitReady (
  )
{
  UINT8 Cdb[6] = { 0x00, 0, 0, 0, 0, 0 };
  return UfsScsiCommand (Cdb, sizeof (Cdb), UfsNoData, NULL, 0, NULL);
}

/**
  READ CAPACITY(10)，返回最后的 LBA 与块大小。
**/
STATIC
EFI_STATUS
UfsReadCapacity (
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
  Status = UfsScsiCommand (Cdb, sizeof (Cdb), UfsDataIn, Data, sizeof (Data), NULL);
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
  IN BOOLEAN IsWrite,
  IN UINT64  Lba,
  IN UINT32  Blocks,
  IN VOID    *Buffer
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
             Cdb,
             sizeof (Cdb),
             IsWrite ? UfsDataOut : UfsDataIn,
             Buffer,
             Blocks * mUfs->BlockSize,
             &Residual
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Residual != 0) {
    DEBUG ((DEBUG_ERROR, "Tb710fuUfs: %a 短传输，LBA=0x%lx 块数=%u 剩余=%u\n",
            IsWrite ? "WRITE" : "READ", Lba, Blocks, Residual));
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

/**
  以 64KiB 为单位完成一次较大的读/写。
**/
STATIC
EFI_STATUS
UfsTransfer (
  IN BOOLEAN IsWrite,
  IN UINT64  Lba,
  IN UINT8   *Buffer,
  IN UINTN   Length
  )
{
  EFI_STATUS Status;
  UINTN      ChunkBytes;
  UINT32     ChunkBlocks;
  UINTN      Offset;

  ChunkBytes  = (UFS_CHUNK_BYTES / mUfs->BlockSize) * mUfs->BlockSize;
  if (ChunkBytes == 0) {
    ChunkBytes = mUfs->BlockSize;
  }
  ChunkBlocks = (UINT32)(ChunkBytes / mUfs->BlockSize);

  for (Offset = 0; Offset < Length; Offset += ChunkBytes) {
    UINTN This = MIN (ChunkBytes, Length - Offset);
    UINT32 Blocks = (UINT32)((This + mUfs->BlockSize - 1) / mUfs->BlockSize);

    Status = UfsRw (IsWrite, Lba + (Offset / mUfs->BlockSize), Blocks, Buffer + Offset);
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
  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (MediaId != mUfs->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if ((BufferSize % mUfs->BlockSize) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }
  if ((Lba + (BufferSize / mUfs->BlockSize)) > (mUfs->LastLba + 1)) {
    return EFI_INVALID_PARAMETER;
  }
  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }

  return UfsTransfer (FALSE, Lba, Buffer, BufferSize);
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
  EFI_STATUS  Status;
  UINT8       *Verify;

  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (!mUfs->AllowWrite) {
    return EFI_WRITE_PROTECTED;
  }
  if (MediaId != mUfs->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if ((BufferSize % mUfs->BlockSize) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }
  if ((Lba + (BufferSize / mUfs->BlockSize)) > (mUfs->LastLba + 1)) {
    return EFI_INVALID_PARAMETER;
  }
  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }

  Status = UfsTransfer (TRUE, Lba, Buffer, BufferSize);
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

  if (EFI_ERROR (UfsTransfer (FALSE, Lba, Verify, BufferSize))) {
    FreePool (Verify);
    return EFI_DEVICE_ERROR;
  }

  if (CompareMem (Verify, Buffer, BufferSize) != 0) {
    FreePool (Verify);
    DEBUG ((DEBUG_ERROR, "Tb710fuUfs: 写入回读不一致，LBA=0x%lx\n", (UINT64)Lba));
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
  UINT8       Cdb[10];
  EFI_STATUS  Status;

  if (mUfs == NULL) {
    return EFI_NOT_READY;
  }

  //
  // SCSI SYNCHRONIZE CACHE(10)：LBA=0、块数=0 表示刷整个设备。
  // BlockIo 的写完成只代表数据进了 UFS 设备缓存，GPT/BCB 要落盘必须再发这条命令。
  //
  ZeroMem (Cdb, sizeof (Cdb));
  Cdb[0] = 0x35;

  Status = UfsScsiCommand (Cdb, sizeof (Cdb), UfsNoData, NULL, 0, NULL);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuUfs: SYNCHRONIZE CACHE 失败 (%r)\n", Status));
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

  // 清中断状态与所有门铃
  Is = UfsRead (UFS_HC_IS_OFFSET);
  UfsWrite (UFS_HC_IS_OFFSET, Is);

  for (Index = 0; Index < mUfs->Nutrs; Index++) {
    if ((UfsRead (UFS_HC_UTRLDBR_OFFSET) & (BIT0 << Index)) != 0) {
      UfsWrite (UFS_HC_UTRLCLR_OFFSET, (UINT32)(BIT0 << Index));
      UfsWrite (UFS_HC_UTRLDBR_OFFSET, (UINT32)(BIT0 << Index));
    }
  }

  return EFI_SUCCESS;
}

//
// ------------------------- 初始化 -------------------------
//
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
    DEBUG ((DEBUG_ERROR, "Tb710fuUfs: CAP 读取异常 0x%x，控制器不存在\n", Cap));
    return EFI_NOT_FOUND;
  }

  Nutrs = ((Cap & UFS_HC_CAP_NUTRS) + 1);
  if (Nutrs > UFS_MAX_SLOTS) {
    Nutrs = UFS_MAX_SLOTS;
  }
  mUfs->Nutrs = Nutrs;
  DEBUG ((DEBUG_INFO, "Tb710fuUfs: CAP=0x%08x VER=0x%08x 槽数=%u\n",
          Cap, UfsRead (UFS_HC_VER_OFFSET), Nutrs));

  // 若 ABL 已使能控制器且 UFS 链路已建好（HCE=1 且 DP=1），保留现成链路，
  // 避免在无 QMP PHY 初始化的情况下关闭 HCE 导致链路永久断开。
  Data = UfsRead (UFS_HC_ENABLE_OFFSET);
  if (((Data & UFS_HC_HCE_EN) == 0) ||
      ((UfsRead (UFS_HC_STATUS_OFFSET) & UFS_HC_HCS_DP) == 0))
  {
    if ((Data & UFS_HC_HCE_EN) != 0) {
      UfsWrite (UFS_HC_ENABLE_OFFSET, 0);
      if (EFI_ERROR (UfsWaitBit (UFS_HC_ENABLE_OFFSET, UFS_HC_HCE_EN, FALSE))) {
        DEBUG ((DEBUG_ERROR, "Tb710fuUfs: 关闭 HCE 超时\n"));
        return EFI_DEVICE_ERROR;
      }
    }

    UfsWrite (UFS_HC_ENABLE_OFFSET, UFS_HC_HCE_EN);
    if (EFI_ERROR (UfsWaitBit (UFS_HC_ENABLE_OFFSET, UFS_HC_HCE_EN, TRUE))) {
      DEBUG ((DEBUG_ERROR, "Tb710fuUfs: 使能 HCE 超时\n"));
      return EFI_DEVICE_ERROR;
    }
    if (EFI_ERROR (UfsWaitBit (UFS_HC_STATUS_OFFSET, UFS_HC_HCS_UCRDY, TRUE))) {
      DEBUG ((DEBUG_ERROR, "Tb710fuUfs: UCRDY 未就绪\n"));
      return EFI_DEVICE_ERROR;
    }
  }

  // UTRL：多分配一个对齐余量页，但只清零实际表大小，避免对齐后越界清零。
  TrlSize = Nutrs * sizeof (UTP_TRD);
  Pages   = EFI_SIZE_TO_PAGES (TrlSize + UFS_TRD_ALIGN);
  Status  = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, Pages, (EFI_PHYSICAL_ADDRESS *)&mUfs->Trl);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  ZeroMem (mUfs->Trl, Pages * EFI_PAGE_SIZE);
  // 128 字节对齐
  mUfs->Trl = (UTP_TRD *)ALIGN_VALUE ((UINTN)mUfs->Trl, UFS_TRD_ALIGN);
  ZeroMem (mUfs->Trl, TrlSize);

  // 命令描述符区：每槽 1KB（128 对齐）
  mUfs->CmdDescStride = 1024;
  Pages = EFI_SIZE_TO_PAGES (Nutrs * mUfs->CmdDescStride + UFS_TRD_ALIGN);
  Status = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, Pages, (EFI_PHYSICAL_ADDRESS *)&mUfs->CmdDesc);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  ZeroMem (mUfs->CmdDesc, Pages * EFI_PAGE_SIZE);
  mUfs->CmdDesc = (UINT8 *)ALIGN_VALUE ((UINTN)mUfs->CmdDesc, UFS_TRD_ALIGN);
  ZeroMem (mUfs->CmdDesc, Nutrs * mUfs->CmdDescStride);

  UfsWrite (UFS_HC_UTRLRSR_OFFSET, 0);
  UfsWrite (UFS_HC_UTRLBA_OFFSET, (UINT32)(UINTN)mUfs->Trl);
  UfsWrite (UFS_HC_UTRLBAU_OFFSET, (UINT32)RShiftU64 ((UINT64)(UINTN)mUfs->Trl, 32));
  UfsWrite (UFS_HC_UTRLRSR_OFFSET, UFS_HC_UTRLRSR);

  // 中断全部关闭，纯轮询
  UfsWrite (UFS_HC_IE_OFFSET, 0);
  UfsWrite (UFS_HC_IS_OFFSET, UfsRead (UFS_HC_IS_OFFSET));

  // 建链（若基座已经建好则 DP 已置位）
  if ((UfsRead (UFS_HC_STATUS_OFFSET) & UFS_HC_HCS_DP) == 0) {
    for (Retry = 0; Retry < 3; Retry++) {
      if (!EFI_ERROR (UfsUicCommand (UfsUicDmeLinkStartup, 0, 0, 0))) {
        if ((UfsRead (UFS_HC_STATUS_OFFSET) & UFS_HC_HCS_DP) != 0) {
          break;
        }
      }
      MicroSecondDelay (1000);
    }

    if ((UfsRead (UFS_HC_STATUS_OFFSET) & UFS_HC_HCS_DP) == 0) {
      DEBUG ((DEBUG_ERROR, "Tb710fuUfs: 建链失败（HCS=0x%x）\n", UfsRead (UFS_HC_STATUS_OFFSET)));
      return EFI_NOT_FOUND;
    }
  }

  mUfs->LinkUp = TRUE;
  return EFI_SUCCESS;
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

  Status = UfsTestUnitReady ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuUfs: TEST UNIT READY 失败 (%r)\n", Status));
    FreePool (mUfs);
    mUfs = NULL;
    return EFI_SUCCESS;
  }

  Status = UfsReadCapacity (&LastLba, &BlockSize);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuUfs: READ CAPACITY 失败 (%r)\n", Status));
    FreePool (mUfs);
    mUfs = NULL;
    return EFI_SUCCESS;
  }

  mUfs->BlockSize = BlockSize;
  mUfs->LastLba   = LastLba;

  mUfs->Media.MediaId          = 1;
  mUfs->Media.RemovableMedia   = FALSE;
  mUfs->Media.MediaPresent     = TRUE;
  mUfs->Media.LogicalPartition = FALSE;
  mUfs->Media.ReadOnly         = !mUfs->AllowWrite;
  mUfs->Media.WriteCaching     = TRUE;
  mUfs->Media.BlockSize        = BlockSize;
  mUfs->Media.IoAlign          = 4;   // PRDT 数据缓冲区要求字对齐
  mUfs->Media.LastBlock        = LastLba;

  mUfs->BlockIo.Revision    = EFI_BLOCK_IO_PROTOCOL_REVISION;
  mUfs->BlockIo.Media       = &mUfs->Media;
  mUfs->BlockIo.Reset       = UfsReset;
  mUfs->BlockIo.ReadBlocks  = UfsReadBlocks;
  mUfs->BlockIo.WriteBlocks = UfsWriteBlocks;
  mUfs->BlockIo.FlushBlocks = UfsFlushBlocks;

  DevicePath = AllocateZeroPool (sizeof (UFS_DEVICE_PATH) + 4);
  if (DevicePath != NULL) {
    Node          = (UFS_DEVICE_PATH *)DevicePath;
    Node->Header.Type    = MESSAGING_DEVICE_PATH;
    Node->Header.SubType = MSG_UFS_DP;
    WriteUnaligned16 ((UINT16 *)&Node->Header.Length[0], (UINT16)sizeof (UFS_DEVICE_PATH));
    Node->Pun = 0;
    Node->Lun = 0;
    DevicePath[sizeof (UFS_DEVICE_PATH)]     = 0x7F;
    DevicePath[sizeof (UFS_DEVICE_PATH) + 1] = 0xFF;
    DevicePath[sizeof (UFS_DEVICE_PATH) + 2] = 0x04;
    DevicePath[sizeof (UFS_DEVICE_PATH) + 3] = 0x00;
  }

  //
  // BlockIo 必须无条件安装：DevicePath 只是辅助信息，不能因为它分配失败
  // 就让整块盘消失。InstallMultipleProtocolInterfaces 不允许 NULL Guid，
  // 所以这里拆成两次安装。
  //
  Status = gBS->InstallProtocolInterface (
                  &mUfs->Handle,
                  &gEfiBlockIoProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mUfs->BlockIo
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuUfs: 安装 BlockIo 失败 (%r)\n", Status));
    if (DevicePath != NULL) {
      FreePool (DevicePath);
    }
    FreePool (mUfs);
    mUfs = NULL;
    return Status;
  }

  if (DevicePath != NULL) {
    Status = gBS->InstallProtocolInterface (
                    &mUfs->Handle,
                    &gEfiDevicePathProtocolGuid,
                    EFI_NATIVE_INTERFACE,
                    DevicePath
                    );
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "Tb710fuUfs: DevicePath 安装失败 (%r)，BlockIo 仍可用\n", Status));
      FreePool (DevicePath);
    }
  }

  DEBUG ((DEBUG_INFO, "Tb710fuUfs: 块大小 %u 字节，容量 %lu MB，写%s\n",
          BlockSize,
          MultU64x32 (LastLba + 1, BlockSize) / (1024 * 1024),
          mUfs->AllowWrite ? L"已启用（带回读校验）" : L"已禁用"));

  return EFI_SUCCESS;
}
