/** @file
  TB710FU 触控 DXE（NT36532 / SPI4，轮询方式）。

  硬件事实：
    - SPI4 基址 0x00A90000，pinmux MISO gpio48 / MOSI gpio49 / CLK gpio50 /
      CS gpio51（qup1_se4）；
    - 触控 IRQ 为 TLMM gpio162（本驱动不读该 GPIO，改成定时轮询，
      避免在缺少 TLMM 引脚配置时误判）；
    - 固件名 novatek/novatek_nt36532_fw.bin。

  协议：Novatek NT36xxx 通用记录格式（与 Linux novatek-nvt-ts.c 一致的
  6 字节/点：byte0 bit7..3 = slot、bit2..0 = 类型(1 新增/2 更新/3 抬起)，
  x = (b1 << 4) | (b3 >> 4)，y = (b2 << 4) | (b3 & 0x0F)，12 位量程）。
  由于厂家 SPI 帧头长度存在差异，这里对“记录区起始偏移”做兼容扫描，
  只有解析出合法记录才认为有触点；任何异常都返回“无触点”，
  菜单仍可用音量键/电源键操作。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>

#include "Library/Tb710fuSpiLib.h"
#include "Protocol/Tb710fuTouch.h"
#include "Tb710fuBoard.h"

//
// Novatek 记录
//
#define NVT_RECORD_SIZE        6U
#define NVT_MAX_POINTS         10U
#define NVT_RECORD_BYTES       (NVT_MAX_POINTS * NVT_RECORD_SIZE)
#define NVT_INVALID            0xFFU
#define NVT_SLOT_SHIFT         3U
#define NVT_TYPE_MASK          0x07U
#define NVT_TYPE_NEW           1U
#define NVT_TYPE_UPDATE        2U
#define NVT_TYPE_RELEASE       3U
#define NVT_COORD_MAX          4095U

#define NVT_CMD_READ_IRQ       0x01U
#define NVT_CMD_READ_ABD       0x02U
#define NVT_CMD_READ_ID        0x04U

//
// 抓取长度：给帧头留足余量（最多 8 字节头部 + 60 字节记录）
//
#define NVT_RX_BYTES           (NVT_RECORD_BYTES + 8U)

STATIC TB710FU_TOUCH_PROTOCOL  mTouchProtocol;
STATIC UINTN                   mSpiBase;
STATIC BOOLEAN                 mControllerReady;

/**
  发一条命令并把数据读回来。
**/
STATIC
EFI_STATUS
NvtRead (
  IN  UINT8 Cmd,
  OUT UINT8 *Buffer,
  IN  UINTN Length
  )
{
  return Tb710fuSpiTransfer (mSpiBase, &Cmd, 1, Buffer, Length);
}

/**
  尝试按给定偏移解析记录区，返回有效记录数。
**/
STATIC
UINTN
CountValidRecords (
  IN CONST UINT8 *Buffer,
  IN UINTN       BufferLength,
  IN UINTN       Start
  )
{
  UINTN Index;
  UINTN Valid;
  UINT8 Slot;
  UINT8 Type;

  Valid = 0;
  for (Index = 0; Index < NVT_MAX_POINTS; Index++) {
    UINTN Offset = Start + Index * NVT_RECORD_SIZE;
    if (Offset + NVT_RECORD_SIZE > BufferLength) {
      break;
    }
    if (Buffer[Offset] == NVT_INVALID) {
      continue;
    }
    Slot = (UINT8)(Buffer[Offset] >> NVT_SLOT_SHIFT);
    Type = (UINT8)(Buffer[Offset] & NVT_TYPE_MASK);
    if ((Slot < 1) || (Slot > NVT_MAX_POINTS)) {
      continue;
    }
    if ((Type != NVT_TYPE_NEW) && (Type != NVT_TYPE_UPDATE) && (Type != NVT_TYPE_RELEASE)) {
      continue;
    }
    Valid++;
  }

  return Valid;
}

/**
  选择解析起点：优先“记录区在尾部”的厂家帧，其次“记录区在开头”。
**/
STATIC
UINTN
PickRecordStart (
  IN CONST UINT8 *Buffer,
  IN UINTN       BufferLength
  )
{
  UINTN TailStart;
  UINTN TailValid;
  UINTN HeadValid;

  TailStart = BufferLength - NVT_RECORD_BYTES;
  TailValid = CountValidRecords (Buffer, BufferLength, TailStart);
  HeadValid = CountValidRecords (Buffer, BufferLength, 0);

  if (TailValid >= HeadValid) {
    return TailStart;
  }
  return 0;
}

STATIC
EFI_STATUS
EFIAPI
Tb710fuTouchPoll (
  IN  TB710FU_TOUCH_PROTOCOL *This,
  OUT TB710FU_TOUCH_STATE    *State
  )
{
  EFI_STATUS  Status;
  UINT8       Buffer[NVT_RX_BYTES];
  UINT8       IrqFlag;
  UINTN       Start;
  UINTN       Index;
  UINTN       BestSlot;
  UINT32      BestX;
  UINT32      BestY;
  BOOLEAN     Found;
  UINT8       Points;

  if ((This == NULL) || (State == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (State, sizeof (*State));
  State->MaxX = PcdGet32 (PcdTouchMaxX);
  State->MaxY = PcdGet32 (PcdTouchMaxY);

  if (!mControllerReady) {
    return EFI_NOT_READY;
  }

  // 先读中断标志；读回 0x00 表示没有新数据，直接返回“无触点”。
  IrqFlag = 0;
  Status  = NvtRead (NVT_CMD_READ_IRQ, &IrqFlag, 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  if (IrqFlag == 0x00) {
    return EFI_SUCCESS;
  }

  ZeroMem (Buffer, sizeof (Buffer));
  Status = NvtRead (NVT_CMD_READ_ABD, Buffer, NVT_RX_BYTES);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Start  = PickRecordStart (Buffer, NVT_RX_BYTES);
  Found  = FALSE;
  Points = 0;
  BestSlot = 0;

  for (Index = 0; Index < NVT_MAX_POINTS; Index++) {
    UINTN Offset = Start + Index * NVT_RECORD_SIZE;
    UINT8 Raw     = Buffer[Offset];
    UINT8 Type;
    UINT8 Slot;
    UINT32 X;
    UINT32 Y;

    if (Raw == NVT_INVALID) {
      continue;
    }

    Slot = (UINT8)(Raw >> NVT_SLOT_SHIFT);
    Type = (UINT8)(Raw & NVT_TYPE_MASK);
    if ((Slot < 1) || (Slot > NVT_MAX_POINTS)) {
      continue;
    }
    if ((Type != NVT_TYPE_NEW) && (Type != NVT_TYPE_UPDATE)) {
      continue;
    }

    X = (UINT32)(((UINT32)Buffer[Offset + 1] << 4) | ((UINT32)Buffer[Offset + 3] >> 4));
    Y = (UINT32)(((UINT32)Buffer[Offset + 2] << 4) | ((UINT32)Buffer[Offset + 3] & 0x0F));

    if (X > NVT_COORD_MAX) {
      X = NVT_COORD_MAX;
    }
    if (Y > NVT_COORD_MAX) {
      Y = NVT_COORD_MAX;
    }

    Points++;
    if (!Found || (Slot < BestSlot)) {
      Found    = TRUE;
      BestSlot = Slot;
      BestX    = X;
      BestY    = Y;
    }
  }

  if (!Found) {
    return EFI_SUCCESS;
  }

  State->Down   = TRUE;
  State->Points = Points;
  State->X      = MultU64x32 ((UINT64)BestX, State->MaxX) / NVT_COORD_MAX;
  State->Y      = MultU64x32 ((UINT64)BestY, State->MaxY) / NVT_COORD_MAX;

  return EFI_SUCCESS;
}

/**
  探测控制器：读芯片 ID，全 0 / 全 1 视为未连接。
**/
STATIC
BOOLEAN
ProbeController (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT8       Id[2];

  Id[0] = 0;
  Id[1] = 0;

  Status = NvtRead (NVT_CMD_READ_ID, Id, 2);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuTouch: 读芯片 ID 失败 (%r)\n", Status));
    return FALSE;
  }

  if (((Id[0] == 0x00) && (Id[1] == 0x00)) || ((Id[0] == 0xFF) && (Id[1] == 0xFF))) {
    DEBUG ((DEBUG_WARN, "Tb710fuTouch: 芯片 ID 无响应 (0x%02x 0x%02x)\n", Id[0], Id[1]));
    return FALSE;
  }

  DEBUG ((DEBUG_INFO, "Tb710fuTouch: 控制器 ID 0x%02x%02x\n", Id[0], Id[1]));
  return TRUE;
}

EFI_STATUS
EFIAPI
InitializeTb710fuTouch (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  mSpiBase = (UINTN)PcdGet64 (PcdTouchSpiBase);

  Status = Tb710fuSpiInitialize (mSpiBase, PcdGet32 (PcdTouchSpiFrequencyHz));
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuTouch: SPI 初始化失败 (%r)，触控不可用\n", Status));
    return EFI_SUCCESS;   // 触控不可用不阻止固件启动
  }

  if (!ProbeController ()) {
    DEBUG ((DEBUG_WARN, "Tb710fuTouch: 未检测到 NT36532，触控不可用\n"));
    return EFI_SUCCESS;
  }

  mControllerReady = TRUE;

  mTouchProtocol.Poll           = Tb710fuTouchPoll;
  mTouchProtocol.MaxX           = PcdGet32 (PcdTouchMaxX);
  mTouchProtocol.MaxY           = PcdGet32 (PcdTouchMaxY);
  mTouchProtocol.ControllerName = L"Novatek NT36532";
  mTouchProtocol.FirmwareName   = L"novatek_nt36532_fw.bin";

  Status = gBS->InstallProtocolInterface (
                  &ImageHandle,
                  &gTb710fuTouchProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mTouchProtocol
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuTouch: 安装协议失败 (%r)\n", Status));
    return Status;
  }

  DEBUG ((DEBUG_INFO, "Tb710fuTouch: 触控就绪，%ux%u\n", mTouchProtocol.MaxX, mTouchProtocol.MaxY));
  return EFI_SUCCESS;
}
