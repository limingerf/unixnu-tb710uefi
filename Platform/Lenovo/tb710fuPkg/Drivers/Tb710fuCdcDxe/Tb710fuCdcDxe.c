/** @file
  TB710FU 独立 DWC3 USB CDC-ACM 串口 DXE（EFI_SERIAL_IO_PROTOCOL）。

  直接复用本板已在实机验证的 DWC3 设备模式状态机（CdcDwc3.c + CdcAcmProtocol.c），
  不依赖闭源 EFI_USB_DEVICE_PROTOCOL。
  - 若 ABL 移交时 DWC3 GSNPSID 不可读或时钟未开启，安全退出不阻断启动；
  - 正常启动后以 5ms 定时轮询驱动枚举与 Bulk IN/OUT 收发，并提供 SerialIo；
  - 在 ExitBootServices 时主动调用 tb710fu_dwc3_stop()，将控制器干净交还给 OS。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Guid/EventGroup.h>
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
#include <Protocol/SerialIo.h>

#include "CdcDwc3.h"

STATIC
VOID
CdcSetDiag (
  IN CONST CHAR8  *Text
  )
{
  if ((gRT != NULL) && (Text != NULL)) {
    (VOID)gRT->SetVariable (
                 L"Tb710fuDiagCdc",
                 &gTb710fuPkgTokenSpaceGuid,
                 EFI_VARIABLE_BOOTSERVICE_ACCESS,
                 AsciiStrSize (Text),
                 (VOID *)Text
                 );
  }
}

#define DWC3_GSNPSID_OFFSET   0xC120U
#define DWC3_GSNPSID_MASK     0xFFFF0000U
#define DWC3_GSNPSID_USB3     0x55330000U
#define DWC3_GSNPSID_USB31    0x33310000U
#define DWC3_GSNPSID_USB32    0x33320000U

#define CDC_TX_RING_SIZE      8192U
#define CDC_RX_RING_SIZE      4096U
#define CDC_POLL_PERIOD_100NS (1000U * 10U)  // 1 ms

STATIC UINTN                   mDwc3Base;
STATIC struct tb710fu_dwc3     mDwc3;
STATIC UINT8                   *mDmaBuf;
STATIC BOOLEAN                 mActive;
STATIC BOOLEAN                 mInPoll;
STATIC EFI_EVENT               mPollTimer;
STATIC EFI_EVENT               mEbsEvent;

STATIC EFI_SERIAL_IO_PROTOCOL  mSerialIo;
STATIC EFI_SERIAL_IO_MODE      mSerialMode;

// TX 环形缓冲（单调游标，兼容 tb710fu_dwc3_ops.log_read / log_commit）
STATIC UINT8                   mTxRing[CDC_TX_RING_SIZE];
STATIC UINT64                  mTxHead;
STATIC UINT64                  mTxTail;

// RX 环形缓冲
STATIC UINT8                   mRxRing[CDC_RX_RING_SIZE];
STATIC UINTN                   mRxHead;
STATIC UINTN                   mRxTail;

//
// -------------------- DWC3 底层回调 --------------------
//
STATIC
uint32_t
Dwc3Read32 (
  void      *Ctx,
  unsigned  Offset
  )
{
  (VOID)Ctx;
  return MmioRead32 (mDwc3Base + Offset);
}

STATIC
void
Dwc3Write32 (
  void      *Ctx,
  unsigned  Offset,
  uint32_t  Value
  )
{
  (VOID)Ctx;
  MmioWrite32 (mDwc3Base + Offset, Value);
}

STATIC
void
Dwc3DelayUs (
  void      *Ctx,
  unsigned  Us
  )
{
  (VOID)Ctx;
  MicroSecondDelay (Us);
}

STATIC
void
Dwc3SyncForCpu (
  void      *Ctx,
  unsigned  Offset,
  unsigned  Length
  )
{
  (VOID)Ctx;
  if ((mDmaBuf != NULL) && (Length != 0) && ((UINT64)Offset + Length <= TB710FU_DWC3_DMA_SIZE)) {
    InvalidateDataCacheRange (mDmaBuf + Offset, Length);
    MemoryFence ();
  }
}

STATIC
void
Dwc3SyncForDevice (
  void      *Ctx,
  unsigned  Offset,
  unsigned  Length
  )
{
  (VOID)Ctx;
  if ((mDmaBuf != NULL) && (Length != 0) && ((UINT64)Offset + Length <= TB710FU_DWC3_DMA_SIZE)) {
    WriteBackInvalidateDataCacheRange (mDmaBuf + Offset, Length);
    MemoryFence ();
  }
}

STATIC
size_t
Dwc3LogRead (
  void      *Ctx,
  uint8_t   *Out,
  size_t    Capacity,
  uint64_t  *EndOut
  )
{
  UINT64  Avail;
  UINTN   Count;
  UINTN   Index;

  (VOID)Ctx;
  if (mTxHead <= mTxTail) {
    *EndOut = mTxTail;
    return 0;
  }

  Avail = mTxHead - mTxTail;
  if (Avail > CDC_TX_RING_SIZE) {
    mTxTail = mTxHead - CDC_TX_RING_SIZE;
    Avail   = CDC_TX_RING_SIZE;
  }

  Count = (Avail > Capacity) ? Capacity : (UINTN)Avail;
  for (Index = 0; Index < Count; Index++) {
    Out[Index] = mTxRing[(mTxTail + Index) % CDC_TX_RING_SIZE];
  }

  *EndOut = mTxTail + Count;
  return Count;
}

STATIC
void
Dwc3LogCommit (
  void      *Ctx,
  uint64_t  EndPos
  )
{
  (VOID)Ctx;
  if (EndPos > mTxTail) {
    mTxTail = (EndPos > mTxHead) ? mTxHead : EndPos;
  }
}

STATIC
void
Dwc3OnRx (
  void           *Ctx,
  const uint8_t  *Data,
  unsigned       Length
  )
{
  UINTN  Index;

  (VOID)Ctx;
  for (Index = 0; Index < Length; Index++) {
    UINTN  Next = (mRxHead + 1) % CDC_RX_RING_SIZE;
    if (Next == mRxTail) {
      break;
    }
    mRxRing[mRxHead] = Data[Index];
    mRxHead          = Next;
  }
}

STATIC
VOID
CdcPollSafe (
  VOID
  )
{
  EFI_TPL  OldTpl;

  if (!mActive || !mDwc3.running) {
    return;
  }

  OldTpl = gBS->RaiseTPL (TPL_CALLBACK);
  if (!mInPoll) {
    mInPoll = TRUE;
    tb710fu_dwc3_poll (&mDwc3);
    if (mDwc3.failed && (mDwc3.failure != NULL)) {
      CdcSetDiag (mDwc3.failure);
    }
    mInPoll = FALSE;
  }
  gBS->RestoreTPL (OldTpl);
}

STATIC
VOID
EFIAPI
CdcPollCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  (VOID)Event;
  (VOID)Context;
  CdcPollSafe ();
}

STATIC
VOID
EFIAPI
CdcExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  (VOID)Event;
  (VOID)Context;
  if (mPollTimer != NULL) {
    gBS->SetTimer (mPollTimer, TimerCancel, 0);
  }
  if (mActive) {
    tb710fu_dwc3_stop (&mDwc3, "ebs");
    mActive = FALSE;
  }
}

//
// -------------------- EFI_SERIAL_IO_PROTOCOL --------------------
//
STATIC
EFI_STATUS
EFIAPI
CdcSerialReset (
  IN EFI_SERIAL_IO_PROTOCOL  *This
  )
{
  EFI_TPL  OldTpl;

  (VOID)This;
  OldTpl  = gBS->RaiseTPL (TPL_CALLBACK);
  mRxHead = 0;
  mRxTail = 0;
  gBS->RestoreTPL (OldTpl);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
CdcSerialSetAttributes (
  IN EFI_SERIAL_IO_PROTOCOL  *This,
  IN UINT64                  BaudRate,
  IN UINT32                  ReceiveFifoDepth,
  IN UINT32                  Timeout,
  IN EFI_PARITY_TYPE         Parity,
  IN UINT8                   DataBits,
  IN EFI_STOP_BITS_TYPE      StopBits
  )
{
  (VOID)This;
  if (BaudRate != 0) {
    mSerialMode.BaudRate = BaudRate;
  }
  if (ReceiveFifoDepth != 0) {
    mSerialMode.ReceiveFifoDepth = ReceiveFifoDepth;
  }
  if (Timeout != 0) {
    mSerialMode.Timeout = Timeout;
  }
  if (Parity != DefaultParity) {
    mSerialMode.Parity = Parity;
  }
  if (DataBits != 0) {
    mSerialMode.DataBits = DataBits;
  }
  if (StopBits != DefaultStopBits) {
    mSerialMode.StopBits = StopBits;
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
CdcSerialSetControl (
  IN EFI_SERIAL_IO_PROTOCOL  *This,
  IN UINT32                  Control
  )
{
  (VOID)This;
  (VOID)Control;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
CdcSerialGetControl (
  IN  EFI_SERIAL_IO_PROTOCOL  *This,
  OUT UINT32                  *Control
  )
{
  UINT32  Bits;

  (VOID)This;
  if (Control == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  CdcPollSafe ();

  Bits = 0;
  if (mRxHead == mRxTail) {
    Bits |= EFI_SERIAL_INPUT_BUFFER_EMPTY;
  }
  if (mTxHead == mTxTail) {
    Bits |= EFI_SERIAL_OUTPUT_BUFFER_EMPTY;
  }
  if (mDwc3.configured && mDwc3.dtr) {
    Bits |= EFI_SERIAL_DATA_SET_READY | EFI_SERIAL_CLEAR_TO_SEND | EFI_SERIAL_CARRIER_DETECT;
  }
  *Control = Bits;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
CdcSerialWrite (
  IN     EFI_SERIAL_IO_PROTOCOL  *This,
  IN OUT UINTN                   *BufferSize,
  IN     VOID                    *Buffer
  )
{
  CONST UINT8  *Bytes;
  UINTN        Len;
  UINTN        Index;
  UINTN        Poll;

  EFI_TPL      OldTpl;

  (VOID)This;
  if ((BufferSize == NULL) || (Buffer == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  Len   = *BufferSize;
  Bytes = (CONST UINT8 *)Buffer;
  OldTpl = gBS->RaiseTPL (TPL_CALLBACK);
  for (Index = 0; Index < Len; Index++) {
    mTxRing[mTxHead % CDC_TX_RING_SIZE] = Bytes[Index];
    mTxHead++;
    if ((mTxHead - mTxTail) > CDC_TX_RING_SIZE) {
      mTxTail = mTxHead - CDC_TX_RING_SIZE;
    }
  }
  gBS->RestoreTPL (OldTpl);

  if (mActive && mDwc3.running) {
    for (Poll = 0; Poll < 32; Poll++) {
      CdcPollSafe ();
      if (!mDwc3.configured || !mDwc3.dtr || (mTxHead == mTxTail)) {
        break;
      }
      MicroSecondDelay (200);
    }
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
CdcSerialRead (
  IN     EFI_SERIAL_IO_PROTOCOL  *This,
  IN OUT UINTN                   *BufferSize,
  OUT    VOID                    *Buffer
  )
{
  UINT8    *Out;
  UINTN    Want;
  UINTN    Got;
  EFI_TPL  OldTpl;

  (VOID)This;
  if ((BufferSize == NULL) || (Buffer == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  CdcPollSafe ();

  Out  = (UINT8 *)Buffer;
  Want = *BufferSize;
  Got  = 0;

  OldTpl = gBS->RaiseTPL (TPL_CALLBACK);
  while ((Got < Want) && (mRxTail != mRxHead)) {
    Out[Got++] = mRxRing[mRxTail];
    mRxTail    = (mRxTail + 1) % CDC_RX_RING_SIZE;
  }
  gBS->RestoreTPL (OldTpl);

  *BufferSize = Got;
  return (Got > 0) ? EFI_SUCCESS : EFI_TIMEOUT;
}

// SM8650 USB30_PRIM RPMh / SPMI / GCC / TCSR / eUSB2 PHY / QSCRATCH / SMMU（同 CdcXnu.c）
#define CDC_CMD_DB_BASE        0x81C60000U
#define CDC_CMD_DB_BYTES       0x20000U
#define CDC_CMD_DB_MAGIC       0x0C0330DBU
#define CDC_RSC_DRV2_BASE      0x17A20000U
#define CDC_SPMI_CORE_BASE     0x0C400000U
#define CDC_SPMI_CONFIG_BASE   0x0C42D000U
#define CDC_SPMI_OBS_BASE      0x0C440000U
#define CDC_SPMI_CHAN_BASE     0x0C500000U
#define CDC_SPMI_OBS_STRIDE    0x20U
#define CDC_SPMI_CHAN_STRIDE   0x1000U
#define CDC_REPEATER_PPID      0x7FDU
#define CDC_GCC_USB30_BASE     0x00139000U
#define CDC_GCC_BCR            0x00U
#define CDC_GCC_GDSCR          0x04U
#define CDC_GCC_GDSCR_STATUS   0x08U
#define CDC_GCC_MASTER         0x18U
#define CDC_GCC_SLEEP          0x24U
#define CDC_GCC_MOCK_UTMI      0x28U
#define CDC_GCC_MASTER_SRC     0x2CU
#define CDC_GCC_MOCK_UTMI_SRC  0x44U
#define CDC_GCC_CFG_NOC        0x88U
#define CDC_GCC_AGGRE_NOC      0x8CU
#define CDC_GCC_PHY_RESET      0x00112000U
#define CDC_TCSR_CLKREF_BASE   0x01FF1000U
#define CDC_TCSR_WRAPPER_XO    0x108U
#define CDC_TCSR_PHY_XO        0x118U
#define CDC_EUSB2_PHY_BASE     0x088E3000U
#define CDC_QSCRATCH_BASE      0x0A6F8800U
#define CDC_APPS_SMMU_BASE     0x15000000U
#define CDC_DWC3_STREAM_ID     0x40U

typedef struct {
  UINT32  Address;
  UINT16  Aux[8];
  UINTN   AuxCount;
} CDC_CMD_DB_RES;

typedef struct {
  UINT32  TcsStride;
  UINT32  CmdStride;
  UINT32  IrqEnable;
  UINT32  IrqClear;
  UINT32  WaitCmpl;
  UINT32  Control;
  UINT32  CmdEnable;
  UINT32  CmdMsgId;
  UINT32  CmdAddr;
  UINT32  CmdData;
} CDC_RSC_LAYOUT;

typedef struct {
  UINT16  Offset;
  UINT32  Mask;
  UINT32  Value;
} CDC_MASKED_WRITE;

STATIC CONST CDC_MASKED_WRITE mEusb2PhyInit[] = {
  { 0x094, 0x02, 0x02 }, { 0x050, 0x02, 0x02 }, { 0x054, 0x09, 0x09 },
  { 0x130, 0x04, 0x04 }, { 0x098, 0x40, 0x00 }, { 0x0B8, 0x01, 0x01 },
  { 0x054, 0x70, 0x40 }, { 0x05C, 0xFF, 0xC8 }, { 0x060, 0x0F, 0x00 },
  { 0x058, 0xFE, 0x00 }, { 0x068, 0xFC, 0x20 }, { 0x068, 0x03, 0x01 },
  { 0x06C, 0x1F, 0x10 }, { 0x070, 0x07, 0x00 }, { 0x06C, 0xC0, 0x40 },
  { 0x064, 0x10, 0x10 }, { 0x07C, 0x07, 0x00 }, { 0x07C, 0x60, 0x40 },
  { 0x07C, 0x18, 0x08 }, { 0x078, 0x38, 0x18 }, { 0x078, 0xC0, 0x00 },
  { 0x064, 0x0C, 0x0C }, { 0x03C, 0x01, 0x01 }, { 0x054, 0x02, 0x02 },
  { 0x054, 0x04, 0x00 }, { 0x050, 0x02, 0x00 }, { 0x064, 0x08, 0x00 },
  { 0x094, 0x02, 0x00 }
};

STATIC
UINT16
CdcLe16 (
  IN CONST UINT8  *P
  )
{
  return (UINT16)(P[0] | ((UINT16)P[1] << 8));
}

STATIC
UINT32
CdcLe32 (
  IN CONST UINT8  *P
  )
{
  return (UINT32)CdcLe16 (P) | ((UINT32)CdcLe16 (P + 2) << 16);
}

STATIC
BOOLEAN
CdcCmdDbFind (
  IN  CONST UINT8     *Db,
  IN  CONST CHAR8     *Name,
  OUT CDC_CMD_DB_RES  *Out
  )
{
  UINT8   Id[8];
  UINTN   Idx;
  UINTN   SlaveIdx;
  UINTN   EntryIdx;

  if (CdcLe32 (Db + 4) != CDC_CMD_DB_MAGIC) {
    return FALSE;
  }
  ZeroMem (Id, sizeof (Id));
  for (Idx = 0; (Idx < 8) && (Name[Idx] != '\0'); Idx++) {
    Id[Idx] = (UINT8)Name[Idx];
  }

  for (SlaveIdx = 0; SlaveIdx < 8; SlaveIdx++) {
    CONST UINT8  *Slave   = Db + 8U + 16U * SlaveIdx;
    UINTN        Headers;
    UINTN        Data;
    UINTN        Count;
    if (CdcLe16 (Slave) == 0) {
      break;
    }
    Headers = 144U + CdcLe16 (Slave + 2);
    Data    = 144U + CdcLe16 (Slave + 4);
    Count   = CdcLe16 (Slave + 6);
    if ((Headers + Count * 24U) > CDC_CMD_DB_BYTES) {
      return FALSE;
    }
    for (EntryIdx = 0; EntryIdx < Count; EntryIdx++) {
      CONST UINT8  *Entry = Db + Headers + 24U * EntryIdx;
      UINTN        AuxLen;
      UINTN        AuxOff;
      UINTN        Off;
      if (CompareMem (Entry, Id, 8) != 0) {
        continue;
      }
      ZeroMem (Out, sizeof (*Out));
      Out->Address = CdcLe32 (Entry + 16);
      AuxLen       = CdcLe16 (Entry + 20);
      AuxOff       = Data + CdcLe16 (Entry + 22);
      if ((Out->Address == 0) || ((AuxOff + AuxLen) > CDC_CMD_DB_BYTES)) {
        return FALSE;
      }
      for (Off = 0; ((Off + 1U) < AuxLen) && (Out->AuxCount < 8); Off += 2U) {
        UINT16  Val = CdcLe16 (Db + AuxOff + Off);
        if ((Out->AuxCount != 0) && (Val == 0)) {
          break;
        }
        Out->Aux[Out->AuxCount++] = Val;
      }
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
VOID
CdcRpmhIssueOne (
  IN CONST CDC_RSC_LAYOUT  *L,
  IN UINT32                Addr,
  IN UINT32                Val
  )
{
  UINTN   Rsc  = CDC_RSC_DRV2_BASE + 0xD00U;
  UINT32  Base = L->TcsStride * 2U;

  MmioWrite32 (Rsc + Base + L->Control, 0);
  MmioWrite32 (Rsc + L->IrqClear, BIT2);
  MmioWrite32 (Rsc + Base + L->CmdMsgId, 8U | (1U << 8) | (1U << 16));
  MmioWrite32 (Rsc + Base + L->CmdAddr, Addr);
  MmioWrite32 (Rsc + Base + L->CmdData, Val);
  MmioWrite32 (Rsc + Base + L->WaitCmpl, 1U);
  MmioWrite32 (Rsc + Base + L->CmdEnable, 1U);
  MmioWrite32 (Rsc + Base + L->Control, 1U << 16);
  MmioWrite32 (Rsc + Base + L->Control, (1U << 16) | (1U << 24));
  MemoryFence ();
  MicroSecondDelay (2000);
  MmioWrite32 (Rsc + L->IrqClear, BIT2);
  MmioWrite32 (Rsc + Base + L->Control, 0);
  MmioWrite32 (Rsc + Base + L->CmdEnable, 0);
  MemoryFence ();
}

STATIC
UINT64
CdcBcmDiv (
  IN UINT64  Num,
  IN UINT64  Den
  )
{
  if (Den == 0) {
    return 0;
  }
  if ((Num != 0) && (Num < Den)) {
    return 1;
  }
  return Num / Den;
}

STATIC
BOOLEAN
CdcBcmVote (
  IN CONST CDC_RSC_LAYOUT  *L,
  IN CONST UINT8           *Db,
  IN CONST CHAR8           *Name,
  IN UINT64                Avg,
  IN UINT64                Peak,
  IN UINT32                BusWidth,
  IN UINT32                Channels,
  IN BOOLEAN               EnableOnly
  )
{
  CDC_CMD_DB_RES  Res;
  UINT32          Data;

  if (!CdcCmdDbFind (Db, Name, &Res)) {
    return FALSE;
  }
  if (EnableOnly) {
    Data = (1U << 30) | (1U << 29) | 1U;
  } else {
    UINT64  Unit;
    UINT64  Width;
    UINT64  AvgNode;
    UINT64  PeakNode;
    UINT64  VoteX;
    UINT64  VoteY;
    if (Res.AuxCount < 3) {
      return FALSE;
    }
    Unit  = (UINT64)Res.Aux[0] | ((UINT64)Res.Aux[1] << 16);
    Width = Res.Aux[2];
    if ((Unit == 0) || (Width == 0)) {
      return FALSE;
    }
    AvgNode  = CdcBcmDiv (Avg * Width, (UINT64)BusWidth * Channels);
    PeakNode = CdcBcmDiv (Peak * Width, BusWidth);
    VoteX    = CdcBcmDiv (AvgNode * 1000U, Unit);
    VoteY    = CdcBcmDiv (PeakNode * 1000U, Unit);
    if (VoteX > 0x3FFFU) {
      VoteX = 0x3FFFU;
    }
    if (VoteY > 0x3FFFU) {
      VoteY = 0x3FFFU;
    }
    Data = (1U << 30) | (1U << 29) | ((UINT32)VoteX << 14) | (UINT32)VoteY;
  }
  CdcRpmhIssueOne (L, Res.Address, Data);
  return TRUE;
}

STATIC
BOOLEAN
CdcPowerRails (
  VOID
  )
{
  STATIC CONST CHAR8  *CONST RailNames[4] = { "ldoi1", "ldoi3", "ldob15", "ldob5" };
  STATIC CONST UINT32 RailMv[4]           = { 880, 1200, 1800, 3104 };
  UINT8               *Db;
  UINTN               Off;
  UINT32              DrvId;
  CDC_RSC_LAYOUT      L;
  CDC_CMD_DB_RES      Res;
  UINTN               Idx;
  BOOLEAN             Ok;
  UINTN               IrqReg;

  Db = AllocatePool (CDC_CMD_DB_BYTES);
  if (Db == NULL) {
    return FALSE;
  }
  for (Off = 0; Off < CDC_CMD_DB_BYTES; Off += 4U) {
    UINT32  W = MmioRead32 (CDC_CMD_DB_BASE + Off);
    Db[Off]     = (UINT8)W;
    Db[Off + 1] = (UINT8)(W >> 8);
    Db[Off + 2] = (UINT8)(W >> 16);
    Db[Off + 3] = (UINT8)(W >> 24);
  }
  MemoryFence ();

  DrvId       = MmioRead32 (CDC_RSC_DRV2_BASE);
  L.TcsStride = 672U;
  L.IrqEnable = 0x00U;
  L.IrqClear  = 0x08U;
  if (((DrvId >> 16) & 0xFFU) >= 3U) {
    L.CmdStride = 24U;
    L.WaitCmpl  = 0x20U;
    L.Control   = 0x24U;
    L.CmdEnable = 0x2CU;
    L.CmdMsgId  = 0x34U;
    L.CmdAddr   = 0x38U;
    L.CmdData   = 0x3CU;
  } else {
    L.CmdStride = 20U;
    L.WaitCmpl  = 0x10U;
    L.Control   = 0x14U;
    L.CmdEnable = 0x1CU;
    L.CmdMsgId  = 0x30U;
    L.CmdAddr   = 0x34U;
    L.CmdData   = 0x38U;
  }

  IrqReg = CDC_RSC_DRV2_BASE + 0xD00U + L.IrqEnable;
  MmioWrite32 (IrqReg, MmioRead32 (IrqReg) | BIT2);
  MemoryFence ();

  Ok = TRUE;
  for (Idx = 0; (Idx < 4) && Ok; Idx++) {
    if (!CdcCmdDbFind (Db, RailNames[Idx], &Res)) {
      Ok = FALSE;
      break;
    }
    CdcRpmhIssueOne (&L, Res.Address + 8U, 7U);
    CdcRpmhIssueOne (&L, Res.Address, RailMv[Idx]);
    CdcRpmhIssueOne (&L, Res.Address + 4U, 1U);
  }
  if (Ok && CdcCmdDbFind (Db, "xo.lvl", &Res)) {
    CdcRpmhIssueOne (&L, Res.Address, 3U);
  }
  if (Ok) {
    Ok = CdcBcmVote (&L, Db, "CN0", 0, 40000, 4, 1, TRUE) &&
         CdcBcmVote (&L, Db, "SN2", 240000, 700000, 16, 1, FALSE) &&
         CdcBcmVote (&L, Db, "ACV", 0, 700000, 4, 4, TRUE) &&
         CdcBcmVote (&L, Db, "MC0", 240000, 700000, 4, 4, FALSE);
  }

  MmioWrite32 (IrqReg, MmioRead32 (IrqReg) & ~BIT2);
  MemoryFence ();
  FreePool (Db);
  return Ok;
}

STATIC
BOOLEAN
CdcSpmiWait (
  IN UINTN  Base
  )
{
  UINTN  Try;

  for (Try = 0; Try < 1000; Try++) {
    UINT32  St = MmioRead32 (Base + 8U);
    if ((St & 1U) != 0) {
      return ((St & 0xEU) == 0);
    }
    MicroSecondDelay (10);
  }
  return FALSE;
}

STATIC
BOOLEAN
CdcSpmiWrite (
  IN UINTN  Apid,
  IN UINT8  Addr,
  IN UINT8  Val
  )
{
  UINTN  Ch = CDC_SPMI_CHAN_BASE + CDC_SPMI_CHAN_STRIDE * Apid;

  MmioWrite32 (Ch + 16U, Val);
  MmioWrite32 (Ch + 0U, ((UINT32)Addr << 4));
  MemoryFence ();
  return CdcSpmiWait (Ch);
}

STATIC
BOOLEAN
CdcSpmiRead (
  IN  UINTN  Apid,
  IN  UINT8  Addr,
  OUT UINT8  *Val
  )
{
  UINTN  Obs = CDC_SPMI_OBS_BASE + CDC_SPMI_OBS_STRIDE * Apid;

  MmioWrite32 (Obs + 0U, (1U << 27) | ((UINT32)Addr << 4));
  MemoryFence ();
  if (!CdcSpmiWait (Obs)) {
    return FALSE;
  }
  *Val = (UINT8)MmioRead32 (Obs + 24U);
  return TRUE;
}

STATIC
BOOLEAN
CdcRepeaterStart (
  VOID
  )
{
  UINTN  Count;
  UINTN  Idx;
  INTN   Apid;
  UINTN  Try;
  UINT8  St;

  Count = MmioRead32 (CDC_SPMI_CORE_BASE + 4U) & 0x7FFU;
  if ((Count == 0) || (Count > 1024U)) {
    return FALSE;
  }
  Apid = -1;
  for (Idx = 0; Idx < Count; Idx++) {
    UINT32  Map   = MmioRead32 (CDC_SPMI_CORE_BASE + 0x2000U + 4U * Idx);
    UINT32  Owner = MmioRead32 (CDC_SPMI_CONFIG_BASE + 4U * Idx) & 7U;
    if ((((Map >> 8) & 0xFFFU) == CDC_REPEATER_PPID) && (Owner == 0)) {
      Apid = (INTN)Idx;
      break;
    }
  }
  if (Apid < 0) {
    return FALSE;
  }

  if (!CdcSpmiWrite ((UINTN)Apid, 0x46, 0x80) ||
      !CdcSpmiWrite ((UINTN)Apid, 0x51, 0x08) ||
      !CdcSpmiWrite ((UINTN)Apid, 0x54, 0x03) ||
      !CdcSpmiWrite ((UINTN)Apid, 0x57, 0x05) ||
      !CdcSpmiWrite ((UINTN)Apid, 0xE8, 0x00) ||
      !CdcSpmiWrite ((UINTN)Apid, 0xED, 0x00))
  {
    return FALSE;
  }

  for (Try = 0; Try < 100; Try++) {
    if (!CdcSpmiRead ((UINTN)Apid, 0x08, &St)) {
      return FALSE;
    }
    if ((St & BIT7) != 0) {
      return TRUE;
    }
    MicroSecondDelay (100);
  }
  return FALSE;
}

STATIC
BOOLEAN
CdcEnsureSmmuIdentity (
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
  UINTN    StopGroup;
  UINTN    StartBank;
  UINTN    Idx;
  INTN     MatchSlot;
  BOOLEAN  BankUsed[128];
  UINTN    Bank;
  UINTN    Slot;
  UINTN    CbOff;

  Smmu = CDC_APPS_SMMU_BASE;
  Scr0 = MmioRead32 (Smmu + 0x00U);
  if ((Scr0 & BIT0) != 0) {
    return TRUE;
  }

  Id0    = MmioRead32 (Smmu + 0x20U);
  Id1    = MmioRead32 (Smmu + 0x24U);
  Groups = Id0 & 0xFFU;
  Banks  = Id1 & 0xFFU;
  Pages  = 1U << (((Id1 >> 28) & 7U) + 1U);
  if (((Id0 & BIT27) == 0) || (Groups < 2U) || (Groups > 128U) ||
      (Banks < 2U) || (Banks > 128U) || (Pages > 128U))
  {
    return FALSE;
  }

  // 保留顶槽 (Groups-1) 与顶部 8 个 CB 给 UFS，确保 UEFI/XNU 中 CDC 与 UFS 互不冲突
  StopGroup = (Groups > 2U) ? (Groups - 1U) : Groups;
  StartBank = (Banks > 9U) ? (Banks - 9U) : (Banks - 2U);

  ZeroMem (BankUsed, sizeof (BankUsed));
  MatchSlot = -1;
  for (Idx = 0; Idx < Groups; Idx++) {
    UINT32  Smr = MmioRead32 (Smmu + 0x800U + 4U * Idx);
    if ((Smr & BIT31) == 0) {
      continue;
    }
    if ((Idx < StopGroup) &&
        ((Smr & 0x7FFFU) == CDC_DWC3_STREAM_ID) &&
        (((Smr >> 16) & 0x7FFFU) == 0))
    {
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
    UINT32  Type = (S2cr >> 16) & 3U;
    if (Type == 1U) {
      return TRUE;
    }
    if (Type == 0U) {
      Bank  = S2cr & 0xFFU;
      CbOff = (Pages + Bank) * 4096U;
      if ((Bank < Banks) &&
          ((MmioRead32 (Smmu + CbOff) & BIT0) == 0) &&
          (((MmioRead32 (Smmu + 0x1000U + 4U * Bank) >> 16) & 3U) == 1U) &&
          ((MmioRead32 (Smmu + 0x1800U + 4U * Bank) & 1U) == 1U))
      {
        return TRUE;
      }
      // 已被活动页表接管时绝不强拆
      return FALSE;
    }
  }

  // SM8650 QHEE 拒绝 S2CR.TYPE=BYPASS(1)，使用与 CdcHardware.h 一致的禁用 VA64 Stage-1 CB 恒等通路
  for (Idx = 0; Idx <= StartBank; Idx++) {
    UINT32  SavedSctlr;
    UINT32  SavedCbar;
    UINT32  SavedCba2r;
    UINTN   FirstSlot;
    UINTN   LastSlot;

    Bank = StartBank - Idx;
    if (BankUsed[Bank]) {
      continue;
    }
    CbOff      = (Pages + Bank) * 4096U;
    SavedSctlr = MmioRead32 (Smmu + CbOff);
    if ((SavedSctlr & BIT0) != 0) {
      continue;
    }
    SavedCbar  = MmioRead32 (Smmu + 0x1000U + 4U * Bank);
    SavedCba2r = MmioRead32 (Smmu + 0x1800U + 4U * Bank);

    MmioWrite32 (Smmu + CbOff, 0);
    MemoryFence ();
    if (MmioRead32 (Smmu + CbOff) != 0) {
      MmioWrite32 (Smmu + CbOff, SavedSctlr);
      MemoryFence ();
      continue;
    }
    MmioWrite32 (Smmu + 0x1800U + 4U * Bank, 1U);
    MemoryFence ();
    MmioWrite32 (Smmu + 0x1000U + 4U * Bank, 0x10000U);
    MemoryFence ();
    if ((MmioRead32 (Smmu + 0x1800U + 4U * Bank) != 1U) ||
        (MmioRead32 (Smmu + 0x1000U + 4U * Bank) != 0x10000U) ||
        (MmioRead32 (Smmu + CbOff) != 0))
    {
      MmioWrite32 (Smmu + CbOff, 0);
      MmioWrite32 (Smmu + 0x1800U + 4U * Bank, SavedCba2r);
      MmioWrite32 (Smmu + 0x1000U + 4U * Bank, SavedCbar);
      MmioWrite32 (Smmu + CbOff, SavedSctlr);
      MemoryFence ();
      continue;
    }

    FirstSlot = (MatchSlot >= 0) ? (UINTN)MatchSlot : 0U;
    LastSlot  = (MatchSlot >= 0) ? ((UINTN)MatchSlot + 1U) : StopGroup;
    for (Slot = FirstSlot; Slot < LastSlot; Slot++) {
      UINT32   SavedSmr  = MmioRead32 (Smmu + 0x800U + 4U * Slot);
      UINT32   SavedS2cr = MmioRead32 (Smmu + 0xC00U + 4U * Slot);
      BOOLEAN  Ok;

      if (((SavedSmr & BIT31) != 0) && ((INTN)Slot != MatchSlot)) {
        continue;
      }
      MmioWrite32 (Smmu + 0xC00U + 4U * Slot, (UINT32)Bank);
      MemoryFence ();
      Ok = (MmioRead32 (Smmu + 0xC00U + 4U * Slot) == (UINT32)Bank);
      if (Ok) {
        MmioWrite32 (Smmu + 0x800U + 4U * Slot, BIT31 | CDC_DWC3_STREAM_ID);
        MemoryFence ();
        Ok = (MmioRead32 (Smmu + 0x800U + 4U * Slot) == (BIT31 | CDC_DWC3_STREAM_ID));
      }
      if (Ok) {
        return TRUE;
      }
      MmioWrite32 (Smmu + 0x800U + 4U * Slot, SavedSmr & ~BIT31);
      MmioWrite32 (Smmu + 0xC00U + 4U * Slot, SavedS2cr);
      MmioWrite32 (Smmu + 0x800U + 4U * Slot, SavedSmr);
      MemoryFence ();
    }

    MmioWrite32 (Smmu + CbOff, 0);
    MmioWrite32 (Smmu + 0x1800U + 4U * Bank, SavedCba2r);
    MmioWrite32 (Smmu + 0x1000U + 4U * Bank, SavedCbar);
    MmioWrite32 (Smmu + CbOff, SavedSctlr);
    MemoryFence ();
  }

  return FALSE;
}

STATIC
BOOLEAN
CdcBranchActive (
  IN UINT32   Val,
  IN BOOLEAN  HwGated
  )
{
  return ((Val & 1U) != 0) &&
         (((Val & BIT31) == 0) || (HwGated && ((Val & 2U) != 0)));
}

STATIC
BOOLEAN
CdcBranchOn (
  IN UINT32   Offset,
  IN BOOLEAN  HwGated
  )
{
  UINT32  Val;
  UINTN   Wait;

  Val = MmioRead32 (CDC_GCC_USB30_BASE + Offset);
  if (CdcBranchActive (Val, HwGated)) {
    return TRUE;
  }
  if ((Val & 1U) == 0) {
    MmioWrite32 (CDC_GCC_USB30_BASE + Offset, Val | 1U);
    MemoryFence ();
  }
  for (Wait = 0; Wait < 50; Wait++) {
    Val = MmioRead32 (CDC_GCC_USB30_BASE + Offset);
    if (CdcBranchActive (Val, HwGated)) {
      return TRUE;
    }
    MicroSecondDelay (10);
  }
  return FALSE;
}

STATIC
BOOLEAN
CdcRcgSet (
  IN UINT32  Offset,
  IN UINT32  Cfg
  )
{
  UINT32  Cur;
  UINTN   Wait;

  Cur = MmioRead32 (CDC_GCC_USB30_BASE + Offset + 4U);
  if ((Cur & 0x71FU) == Cfg) {
    return TRUE;
  }
  MmioWrite32 (CDC_GCC_USB30_BASE + Offset + 4U, (Cur & ~0x71FU) | (Cfg & 0x71FU));
  MmioWrite32 (CDC_GCC_USB30_BASE + Offset, MmioRead32 (CDC_GCC_USB30_BASE + Offset) | 1U);
  MemoryFence ();
  for (Wait = 0; Wait < 1000; Wait++) {
    if ((MmioRead32 (CDC_GCC_USB30_BASE + Offset) & 1U) == 0) {
      return TRUE;
    }
    MicroSecondDelay (10);
  }
  return FALSE;
}

STATIC
BOOLEAN
CdcEnsureUsbClocksAndPhy (
  VOID
  )
{
  UINT32  Val;
  UINTN   Wait;
  UINTN   Idx;
  UINT32  Ctrl0;
  UINT32  Ctrl5;
  UINT32  Comm0;
  UINT32  Ctrl2;

  // 0) 上电 RPMh USB 电源轨 + PM8550B eUSB2 中继器（冷启动必需）
  if (!CdcPowerRails ()) {
    CdcSetDiag ("rpmh");
    return FALSE;
  }
  if (!CdcRepeaterStart ()) {
    CdcSetDiag ("rptr");
    return FALSE;
  }

  // 1) 使能 USB30_PRIM GDSC 与 5 路分支时钟 + Wrapper XO
  Val = MmioRead32 (CDC_GCC_USB30_BASE + CDC_GCC_BCR);
  if ((Val & 1U) != 0) {
    MmioWrite32 (CDC_GCC_USB30_BASE + CDC_GCC_BCR, Val & ~1U);
    MemoryFence ();
    MicroSecondDelay (5);
  }

  if ((MmioRead32 (CDC_GCC_USB30_BASE + CDC_GCC_GDSCR_STATUS) & BIT16) == 0) {
    MmioWrite32 (
      CDC_GCC_USB30_BASE + CDC_GCC_GDSCR,
      MmioRead32 (CDC_GCC_USB30_BASE + CDC_GCC_GDSCR) & ~1U
      );
    MemoryFence ();
    for (Wait = 0; Wait < 100; Wait++) {
      if ((MmioRead32 (CDC_GCC_USB30_BASE + CDC_GCC_GDSCR_STATUS) & BIT16) != 0) {
        break;
      }
      MicroSecondDelay (10);
    }
  }
  if ((MmioRead32 (CDC_GCC_USB30_BASE + CDC_GCC_GDSCR_STATUS) & BIT16) == 0) {
    CdcSetDiag ("gdsc");
    return FALSE;
  }

  if (!CdcRcgSet (CDC_GCC_MASTER_SRC, (1U << 8) | 5U) ||
      !CdcRcgSet (CDC_GCC_MOCK_UTMI_SRC, 0U) ||
      !CdcBranchOn (CDC_GCC_MASTER, FALSE) ||
      !CdcBranchOn (CDC_GCC_SLEEP, FALSE) ||
      !CdcBranchOn (CDC_GCC_MOCK_UTMI, FALSE) ||
      !CdcBranchOn (CDC_GCC_CFG_NOC, TRUE) ||
      !CdcBranchOn (CDC_GCC_AGGRE_NOC, TRUE))
  {
    CdcSetDiag ("clk");
    return FALSE;
  }

  Val = MmioRead32 (CDC_TCSR_CLKREF_BASE + CDC_TCSR_WRAPPER_XO);
  if ((Val & 1U) == 0) {
    MmioWrite32 (CDC_TCSR_CLKREF_BASE + CDC_TCSR_WRAPPER_XO, Val | 1U);
    MemoryFence ();
    MicroSecondDelay (10);
  }
  if ((MmioRead32 (CDC_TCSR_CLKREF_BASE + CDC_TCSR_WRAPPER_XO) & 1U) == 0) {
    CdcSetDiag ("wxo");
    return FALSE;
  }

  // 2) 冷启动 eUSB2 PHY：开 38.4MHz 参考时钟 -> 复位脉冲 -> 28 步初始化序列
  Val = MmioRead32 (CDC_TCSR_CLKREF_BASE + CDC_TCSR_PHY_XO);
  if ((Val & 1U) == 0) {
    MmioWrite32 (CDC_TCSR_CLKREF_BASE + CDC_TCSR_PHY_XO, Val | 1U);
    MemoryFence ();
    MicroSecondDelay (10);
  }
  if ((MmioRead32 (CDC_TCSR_CLKREF_BASE + CDC_TCSR_PHY_XO) & 1U) == 0) {
    CdcSetDiag ("pxo");
    return FALSE;
  }

  MmioWrite32 (CDC_GCC_PHY_RESET, MmioRead32 (CDC_GCC_PHY_RESET) | 1U);
  MemoryFence ();
  MicroSecondDelay (125);
  MmioWrite32 (CDC_GCC_PHY_RESET, MmioRead32 (CDC_GCC_PHY_RESET) & ~1U);
  MemoryFence ();
  MicroSecondDelay (10);

  for (Idx = 0; Idx < ARRAY_SIZE (mEusb2PhyInit); Idx++) {
    UINTN   Addr = CDC_EUSB2_PHY_BASE + mEusb2PhyInit[Idx].Offset;
    UINT32  Old  = MmioRead32 (Addr);
    MmioWrite32 (Addr, (Old & ~mEusb2PhyInit[Idx].Mask) | (mEusb2PhyInit[Idx].Value & mEusb2PhyInit[Idx].Mask));
    MemoryFence ();
    (VOID)MmioRead32 (Addr);
  }
  MicroSecondDelay (2000);

  Ctrl0 = MmioRead32 (CDC_EUSB2_PHY_BASE + 0x3CU);
  Ctrl5 = MmioRead32 (CDC_EUSB2_PHY_BASE + 0x50U);
  Comm0 = MmioRead32 (CDC_EUSB2_PHY_BASE + 0x54U);
  Ctrl2 = MmioRead32 (CDC_EUSB2_PHY_BASE + 0x64U);
  if (((Comm0 & 9U) != 9U) || ((Comm0 & 4U) != 0) ||
      ((Ctrl5 & 2U) != 0) || ((Ctrl0 & 1U) == 0) ||
      ((Ctrl0 & (3U << 3)) != 0) ||
      (((Ctrl2 & 8U) != 0) && ((Ctrl2 & 4U) == 0)))
  {
    CdcSetDiag ("phy");
    return FALSE;
  }

  return TRUE;
}

EFI_STATUS
EFIAPI
InitializeTb710fuCdc (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS              Status;
  UINT32                  Id;
  UINT32                  Gctl;
  UINT32                  CoreTag;
  EFI_PHYSICAL_ADDRESS    DmaAddr;
  EFI_PHYSICAL_ADDRESS    DmaAligned;
  struct tb710fu_dwc3_ops Ops;

  if (PcdGet8 (PcdUsbCdcEnable) == 0) {
    DEBUG ((DEBUG_INFO, "Tb710fuCdc: PcdUsbCdcEnable=0，已禁用\n"));
    return EFI_SUCCESS;
  }

  mDwc3Base = (UINTN)PcdGet64 (PcdDwc3Base);
  if (mDwc3Base == 0) {
    return EFI_SUCCESS;
  }

  if (!CdcEnsureUsbClocksAndPhy ()) {
    return EFI_SUCCESS;
  }

  Id      = MmioRead32 (mDwc3Base + DWC3_GSNPSID_OFFSET);
  Gctl    = MmioRead32 (mDwc3Base + 0xC110U);
  CoreTag = Id & DWC3_GSNPSID_MASK;
  if (((CoreTag != DWC3_GSNPSID_USB3) &&
       (CoreTag != DWC3_GSNPSID_USB31) &&
       (CoreTag != DWC3_GSNPSID_USB32)) ||
      (((Gctl >> 12) & 3U) != 2U))
  {
    CHAR8  Diag[48];
    AsciiSPrint (Diag, sizeof (Diag), "core:%x/%x", Id, Gctl);
    CdcSetDiag (Diag);
    return EFI_SUCCESS;
  }

  if (!CdcEnsureSmmuIdentity ()) {
    CdcSetDiag ("smmu");
    return EFI_SUCCESS;
  }

  // QSCRATCH 切 UTMI 时钟 + VBUS 会话覆盖（USB2-only 必需）
  MmioWrite32 (CDC_QSCRATCH_BASE + 0x08U, MmioRead32 (CDC_QSCRATCH_BASE + 0x08U) | BIT8);
  MemoryFence ();
  MicroSecondDelay (200);
  MmioWrite32 (CDC_QSCRATCH_BASE + 0x08U, MmioRead32 (CDC_QSCRATCH_BASE + 0x08U) | BIT0 | BIT3);
  MemoryFence ();
  MicroSecondDelay (200);
  MmioWrite32 (CDC_QSCRATCH_BASE + 0x08U, MmioRead32 (CDC_QSCRATCH_BASE + 0x08U) & ~BIT8);
  MemoryFence ();
  MicroSecondDelay (200);
  MmioWrite32 (CDC_QSCRATCH_BASE + 0x10U, MmioRead32 (CDC_QSCRATCH_BASE + 0x10U) | BIT20 | BIT28);
  MemoryFence ();

  // CdcDwc3.c 要求 DMA 缓冲与物理地址严格按 TB710FU_DWC3_DMA_SIZE (16 KiB) 对齐；
  // AllocatePages 仅保证 4 KiB 对齐，因此申请 2 倍空间后向上取整到 16 KiB 边界。
  DmaAddr = 0xFFFFFFFFULL;
  Status  = gBS->AllocatePages (
                   AllocateMaxAddress,
                   EfiBootServicesData,
                   EFI_SIZE_TO_PAGES (TB710FU_DWC3_DMA_SIZE * 2U),
                   &DmaAddr
                   );
  if (EFI_ERROR (Status)) {
    CdcSetDiag ("dma");
    return EFI_SUCCESS;
  }

  DmaAligned = ALIGN_VALUE (DmaAddr, (UINT64)TB710FU_DWC3_DMA_SIZE);
  mDmaBuf    = (UINT8 *)(UINTN)DmaAligned;
  ZeroMem (mDmaBuf, TB710FU_DWC3_DMA_SIZE);
  WriteBackInvalidateDataCacheRange (mDmaBuf, TB710FU_DWC3_DMA_SIZE);

  ZeroMem (&mDwc3, sizeof (mDwc3));
  ZeroMem (&Ops, sizeof (Ops));
  Ops.read32          = Dwc3Read32;
  Ops.write32         = Dwc3Write32;
  Ops.delay_us        = Dwc3DelayUs;
  Ops.sync_for_cpu    = Dwc3SyncForCpu;
  Ops.sync_for_device = Dwc3SyncForDevice;
  Ops.log_read        = Dwc3LogRead;
  Ops.log_commit      = Dwc3LogCommit;
  Ops.on_rx           = Dwc3OnRx;

  // tb710fu_dwc3_start() 成功返回 1，失败返回 0
  if (tb710fu_dwc3_start (
        &mDwc3,
        &Ops,
        mDmaBuf,
        (UINT64)DmaAligned,
        PcdGet16 (PcdUsbCdcVendorId),
        PcdGet16 (PcdUsbCdcProductId),
        "TB710FUUEFI001"
        ) == 0)
  {
    CdcSetDiag ((mDwc3.failure != NULL) ? mDwc3.failure : "dwc3");
    return EFI_SUCCESS;
  }

  // 与 CdcXnu.c 一致：若启动后事件环基址回读不匹配，在运行态补写一次
  if ((MmioRead32 (mDwc3Base + 0xC400U) != (UINT32)DmaAligned) ||
      (MmioRead32 (mDwc3Base + 0xC404U) != (UINT32)RShiftU64 ((UINT64)DmaAligned, 32)))
  {
    MmioWrite32 (mDwc3Base + 0xC400U, (UINT32)DmaAligned);
    MmioWrite32 (mDwc3Base + 0xC404U, (UINT32)RShiftU64 ((UINT64)DmaAligned, 32));
    MmioWrite32 (mDwc3Base + 0xC408U, TB710FU_DWC3_EVENT_BYTES | BIT31);
    MmioWrite32 (mDwc3Base + 0xC40CU, 0);
    MemoryFence ();
  }

  CdcSetDiag ("OK");
  mActive = TRUE;

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  CdcPollCallback,
                  NULL,
                  &mPollTimer
                  );
  if (!EFI_ERROR (Status)) {
    gBS->SetTimer (mPollTimer, TimerPeriodic, CDC_POLL_PERIOD_100NS);
  }

  gBS->CreateEventEx (
         EVT_NOTIFY_SIGNAL,
         TPL_CALLBACK,
         CdcExitBootServices,
         NULL,
         &gEfiEventExitBootServicesGuid,
         &mEbsEvent
         );

  ZeroMem (&mSerialMode, sizeof (mSerialMode));
  mSerialMode.ControlMask      = EFI_SERIAL_DATA_SET_READY | EFI_SERIAL_CLEAR_TO_SEND | EFI_SERIAL_CARRIER_DETECT;
  mSerialMode.Timeout          = 100000;
  mSerialMode.BaudRate         = 115200;
  mSerialMode.ReceiveFifoDepth = CDC_RX_RING_SIZE;
  mSerialMode.DataBits         = 8;
  mSerialMode.Parity           = NoParity;
  mSerialMode.StopBits         = OneStopBit;

  mSerialIo.Revision      = EFI_SERIAL_IO_PROTOCOL_REVISION;
  mSerialIo.Reset         = CdcSerialReset;
  mSerialIo.SetAttributes = CdcSerialSetAttributes;
  mSerialIo.SetControl    = CdcSerialSetControl;
  mSerialIo.GetControl    = CdcSerialGetControl;
  mSerialIo.Write         = CdcSerialWrite;
  mSerialIo.Read          = CdcSerialRead;
  mSerialIo.Mode          = &mSerialMode;

  Status = gBS->InstallProtocolInterface (
                  &ImageHandle,
                  &gEfiSerialIoProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mSerialIo
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuCdc: 安装 SerialIo 失败 (%r)\n", Status));
    return EFI_SUCCESS;
  }

  DEBUG ((DEBUG_INFO, "Tb710fuCdc: DWC3 CDC-ACM 就绪 (GSNPSID=0x%08x VID=0x%04x PID=0x%04x)\n",
          Id, PcdGet16 (PcdUsbCdcVendorId), PcdGet16 (PcdUsbCdcProductId)));
  return EFI_SUCCESS;
}
