/** @file
  TB710FU SPMI 仲裁器 v7 只读传输实现。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>

#include "Library/Tb710fuPmicLib.h"

//
// 仲裁器 core 寄存器
//
#define SPMI_CORE_VERSION          0x0000U
#define SPMI_CORE_FEATURES         0x0004U
#define SPMI_APID_MAP_OFFSET(N)    (0x2000U + 4U * (N))

//
// 仲裁器 cnfg（所有权）寄存器
//
#define SPMI_CNFG_APID_OWNER(N)    (0x0000U + 4U * (N))

//
// 观查者通道内寄存器（相对 observer 通道起点）
//
#define SPMI_OBS_CMD               0x0000U
#define SPMI_OBS_STATUS            0x0008U
#define SPMI_OBS_RDATA0            0x0018U
#define SPMI_OBS_RDATA1            0x001CU

//
// 状态位
//
#define SPMI_STATUS_DONE           BIT0
#define SPMI_STATUS_FAILED         BIT1
#define SPMI_STATUS_DENIED         BIT2
#define SPMI_STATUS_DROPPED        BIT3

//
// 命令行编码（SPMI arbiter v7: EXT_READL = 1, EXT_WRITEL = 0）
//
#define SPMI_OP_READ               0x01U
#define SPMI_OP_WRITE              0x00U
#define SPMI_OBS_WDATA0            0x0010U
#define SPMI_OBS_WDATA1            0x0014U

//
// 版本与规模
//
#define SPMI_VERSION_V7_MIN        0x70000000U
#define SPMI_VERSION_V8_MIN        0x80000000U
#define SPMI_MAX_PERIPHS_V7        1024U
#define SPMI_FEATURES_PERIPH_MASK  0x000007FFU
#define SPMI_PPID_MASK             0x00000FFFU
#define SPMI_IRQ_OWNER_MASK        BIT24
#define SPMI_APID_INVALID          0xFFFFU
#define SPMI_OWNER_EE_MASK         0x7U

#define SPMI_POLL_LIMIT            100000U

//
// 模块状态
//
typedef struct {
  BOOLEAN     Ready;
  UINT32      Version;
  UINT32      ApidCount;
  UINT16      *PpidToApid;      // SPMI_PPID_MASK + 1 项
  UINT8       ApidWritable[SPMI_MAX_PERIPHS_V7];
} TB710FU_SPMI_STATE;

STATIC TB710FU_SPMI_STATE  mSpmi = { FALSE, 0, 0, NULL, { 0 } };

/**
  由 APID 求读写通道内寄存器地址（v7：0x1000 * APID）。
**/
STATIC
UINTN
WriteChannelBase (
  IN UINT32 Apid
  )
{
  return (UINTN)PcdGet64 (PcdSpmiChannelsBase) + (UINTN)(0x1000U * Apid);
}


/**
  由 APID 求观查者通道内寄存器地址。
**/
STATIC
UINTN
ObserverChannelBase (
  IN UINT32 Apid
  )
{
  return (UINTN)PcdGet64 (PcdSpmiArbiterObsBase)
         + (UINTN)(0x8000U * PcdGet8 (PcdSpmiExecutionEnvironment))
         + (UINTN)(0x20U * Apid);
}

/**
  扫描仲裁器映射表，建立 PPID -> APID 索引，只保留本 EE 可写的 APID。
**/
STATIC
EFI_STATUS
BuildApidMap (
  VOID
  )
{
  UINTN   Core;
  UINTN   Cnfg;
  UINT32  Index;
  UINT32  RegVal;
  UINT32  Ppid;
  UINT32  Owner;
  UINT8   Ee;

  Core = (UINTN)PcdGet64 (PcdSpmiArbiterCoreBase);
  Cnfg = (UINTN)PcdGet64 (PcdSpmiOwnershipWindowBase);
  Ee   = PcdGet8 (PcdSpmiExecutionEnvironment);
  ZeroMem (mSpmi.ApidWritable, sizeof (mSpmi.ApidWritable));

  for (Index = 0; Index < mSpmi.ApidCount; Index++) {
    RegVal = MmioRead32 (Core + SPMI_APID_MAP_OFFSET (Index));
    if (RegVal == 0) {
      continue;
    }

    Ppid  = (RegVal >> 8) & SPMI_PPID_MASK;
    Owner = MmioRead32 (Cnfg + SPMI_CNFG_APID_OWNER (Index));
    if ((Owner & SPMI_OWNER_EE_MASK) == Ee) {
      if (Index < SPMI_MAX_PERIPHS_V7) {
        mSpmi.ApidWritable[Index] = 1;
      }
      if (((RegVal & SPMI_IRQ_OWNER_MASK) != 0) || (mSpmi.PpidToApid[Ppid] == SPMI_APID_INVALID)) {
        // 中断归属或所有权属于本 EE 时优先采用
        mSpmi.PpidToApid[Ppid] = (UINT16)Index;
      }
    } else if (mSpmi.PpidToApid[Ppid] == SPMI_APID_INVALID) {
      // 观测者通道支持只读访问其他 EE 的外设（如 PON / GPIO6）
      mSpmi.PpidToApid[Ppid] = (UINT16)Index;
    }
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
Tb710fuPmicInitialize (
  VOID
  )
{
  UINTN        Core;
  UINT32       Version;
  UINT32       ApidCount;
  EFI_STATUS   Status;

  if (mSpmi.Ready) {
    return EFI_SUCCESS;
  }

  Core    = (UINTN)PcdGet64 (PcdSpmiArbiterCoreBase);
  Version = MmioRead32 (Core + SPMI_CORE_VERSION);
  mSpmi.Version = Version;

  if ((Version < SPMI_VERSION_V7_MIN) || (Version >= SPMI_VERSION_V8_MIN)) {
    DEBUG ((DEBUG_WARN, "Tb710fuPmic: 仲裁器版本 0x%08x 不是 v7，拒绝访问\n", Version));
    return (Version == 0) ? EFI_NOT_READY : EFI_UNSUPPORTED;
  }

  ApidCount = MmioRead32 (Core + SPMI_CORE_FEATURES) & SPMI_FEATURES_PERIPH_MASK;
  if ((ApidCount == 0) || (ApidCount > SPMI_MAX_PERIPHS_V7)) {
    DEBUG ((DEBUG_WARN, "Tb710fuPmic: APID 数量 %u 不合法\n", ApidCount));
    return EFI_NOT_READY;
  }

  mSpmi.PpidToApid = AllocateZeroPool ((SPMI_PPID_MASK + 1) * sizeof (UINT16));
  if (mSpmi.PpidToApid == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  SetMem16 (mSpmi.PpidToApid, (SPMI_PPID_MASK + 1) * sizeof (UINT16), SPMI_APID_INVALID);
  mSpmi.ApidCount = ApidCount;

  Status = BuildApidMap ();
  if (EFI_ERROR (Status)) {
    FreePool (mSpmi.PpidToApid);
    mSpmi.PpidToApid = NULL;
    return Status;
  }

  mSpmi.Ready = TRUE;
  DEBUG ((
    DEBUG_INFO,
    "Tb710fuPmic: 仲裁器 v7 就绪，版本 0x%08x，APID %u\n",
    Version,
    ApidCount
    ));

  return EFI_SUCCESS;
}

BOOLEAN
EFIAPI
Tb710fuPmicIsReady (
  VOID
  )
{
  return mSpmi.Ready;
}

UINT32
EFIAPI
Tb710fuPmicVersion (
  VOID
  )
{
  return mSpmi.Version;
}

UINT32
EFIAPI
Tb710fuPmicApidCount (
  VOID
  )
{
  return mSpmi.ApidCount;
}

/**
  按 (Sid, 外设) 查找本 EE 的 APID。
**/
STATIC
EFI_STATUS
LookupApid (
  IN  UINT8  Sid,
  IN  UINT16 Addr,
  OUT UINT32 *Apid
  )
{
  UINT32 Ppid;

  if (!mSpmi.Ready) {
    return EFI_NOT_READY;
  }

  Ppid = ((UINT32)(Sid & 0x0F) << 8) | ((UINT32)Addr >> 8);
  if (Ppid > SPMI_PPID_MASK) {
    return EFI_INVALID_PARAMETER;
  }

  if (mSpmi.PpidToApid[Ppid] == SPMI_APID_INVALID) {
    return EFI_NOT_FOUND;
  }

  *Apid = mSpmi.PpidToApid[Ppid];
  return EFI_SUCCESS;
}

/**
  发起一次观测者读并等待完成。
**/
STATIC
EFI_STATUS
ObserverRead (
  IN  UINT32 Apid,
  IN  UINT8  Sid,
  IN  UINT16 Addr,
  IN  UINT8  ByteCount,     // 1..4
  OUT UINT8  *Buffer
  )
{
  UINTN   Channel;
  UINT32  Command;
  UINT32  Status;
  UINTN   Poll;
  UINT32  Data;

  Channel = ObserverChannelBase (Apid);

  Command = ((UINT32)SPMI_OP_READ << 27)
            | ((UINT32)(Addr & 0xFF) << 4)
            | ((UINT32)(ByteCount - 1) & 0x7);

  MemoryFence ();
  MmioWrite32 (Channel + SPMI_OBS_CMD, Command);
  MemoryFence ();

  for (Poll = 0; Poll < SPMI_POLL_LIMIT; Poll++) {
    Status = MmioRead32 (Channel + SPMI_OBS_STATUS);
    if ((Status & SPMI_STATUS_DONE) != 0) {
      break;
    }
    if ((Status & (SPMI_STATUS_FAILED | SPMI_STATUS_DENIED | SPMI_STATUS_DROPPED)) != 0) {
      break;
    }
    MicroSecondDelay (1);
  }

  if ((Status & SPMI_STATUS_DONE) == 0) {
    DEBUG ((DEBUG_WARN, "Tb710fuPmic: SID%u 地址 0x%04x 传输超时，状态 0x%x\n", Sid, Addr, Status));
    return EFI_TIMEOUT;
  }

  if ((Status & SPMI_STATUS_FAILED) != 0) {
    return EFI_DEVICE_ERROR;
  }

  if ((Status & SPMI_STATUS_DENIED) != 0) {
    return EFI_ACCESS_DENIED;
  }

  if ((Status & SPMI_STATUS_DROPPED) != 0) {
    return EFI_DEVICE_ERROR;
  }

  if (ByteCount <= 4) {
    Data = MmioRead32 (Channel + SPMI_OBS_RDATA0);
  } else {
    return EFI_INVALID_PARAMETER;
  }

  CopyMem (Buffer, &Data, ByteCount);
  return EFI_SUCCESS;
}


/**
  发起一次 1..4 字节写并等待完成。
**/
STATIC
EFI_STATUS
WriteChannel (
  IN UINT32       Apid,
  IN UINT8        Sid,
  IN UINT16       Addr,
  IN UINT8        ByteCount,
  IN CONST UINT8  *Buffer
  )
{
  UINTN   Channel;
  UINT32  Command;
  UINT32  Status;
  UINTN   Poll;
  UINT32  Data;

  if ((Apid >= SPMI_MAX_PERIPHS_V7) || (mSpmi.ApidWritable[Apid] == 0)) {
    return EFI_ACCESS_DENIED;
  }

  Channel = WriteChannelBase (Apid);
  if (ByteCount > 4) {
    return EFI_INVALID_PARAMETER;
  }
  Data = 0;
  CopyMem (&Data, Buffer, ByteCount);
  MmioWrite32 (Channel + SPMI_OBS_WDATA0, Data);

  Command = ((UINT32)SPMI_OP_WRITE << 27)
            | ((UINT32)(Addr & 0xFF) << 4)
            | ((UINT32)(ByteCount - 1) & 0x7);
  MemoryFence ();
  MmioWrite32 (Channel + SPMI_OBS_CMD, Command);
  MemoryFence ();

  for (Poll = 0; Poll < SPMI_POLL_LIMIT; Poll++) {
    Status = MmioRead32 (Channel + SPMI_OBS_STATUS);
    if ((Status & SPMI_STATUS_DONE) != 0) {
      break;
    }
    if ((Status & (SPMI_STATUS_FAILED | SPMI_STATUS_DENIED | SPMI_STATUS_DROPPED)) != 0) {
      break;
    }
    MicroSecondDelay (1);
  }

  if ((Status & SPMI_STATUS_DONE) == 0) {
    return EFI_TIMEOUT;
  }
  if ((Status & SPMI_STATUS_FAILED) != 0) {
    return EFI_DEVICE_ERROR;
  }
  if ((Status & SPMI_STATUS_DENIED) != 0) {
    return EFI_ACCESS_DENIED;
  }
  if ((Status & SPMI_STATUS_DROPPED) != 0) {
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
Tb710fuPmicWrite8 (
  IN UINT8  Sid,
  IN UINT16 Addr,
  IN UINT8  Value
  )
{
  EFI_STATUS  Status;
  UINT32      Apid;

  Status = LookupApid (Sid, Addr, &Apid);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  return WriteChannel (Apid, Sid, Addr, 1, &Value);
}

EFI_STATUS
EFIAPI
Tb710fuPmicWrite16 (
  IN UINT8  Sid,
  IN UINT16 Addr,
  IN UINT16 Value
  )
{
  EFI_STATUS  Status;
  UINT32      Apid;
  UINT8       Bytes[2];

  Bytes[0] = (UINT8)(Value & 0xFF);
  Bytes[1] = (UINT8)((Value >> 8) & 0xFF);
  Status   = LookupApid (Sid, Addr, &Apid);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  return WriteChannel (Apid, Sid, Addr, 2, Bytes);
}

EFI_STATUS
EFIAPI
Tb710fuPmicRead8 (
  IN  UINT8  Sid,
  IN  UINT16 Addr,
  OUT UINT8  *Value
  )
{
  EFI_STATUS  Status;
  UINT32      Apid;

  if (Value == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = LookupApid (Sid, Addr, &Apid);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return ObserverRead (Apid, Sid, Addr, 1, Value);
}

EFI_STATUS
EFIAPI
Tb710fuPmicRead16 (
  IN  UINT8  Sid,
  IN  UINT16 Addr,
  OUT UINT16 *Value
  )
{
  EFI_STATUS  Status;
  UINT32      Apid;
  UINT8       Bytes[2];

  if (Value == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = LookupApid (Sid, Addr, &Apid);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ObserverRead (Apid, Sid, Addr, 2, Bytes);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  *Value = (UINT16)((UINT16)Bytes[0] | ((UINT16)Bytes[1] << 8));
  return EFI_SUCCESS;
}
