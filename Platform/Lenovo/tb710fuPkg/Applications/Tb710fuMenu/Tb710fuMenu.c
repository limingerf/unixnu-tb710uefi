/** @file
  TB710FU 单槽 ESP 菜单。所有交互入口共用编译选定的 Linux 或 macOS 引导路径。
  仅在用户选择 Android 后返回 boot_a 第一级执行直接交接。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Tb710fuAndroidHandoff.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Protocol/GraphicsOutput.h>
#include <Protocol/SerialIo.h>
#include <Protocol/SimpleFileSystem.h>
#include <Library/DevicePathLib.h>

#include "Library/Tb710fuBootSlotLib.h"
#include "Library/Tb710fuAdc5.h"
#include "Tb710fuChargerBoot.h"
#include "Protocol/Tb710fuBattery.h"
#include "Protocol/Tb710fuKey.h"
#include "Protocol/Tb710fuTouch.h"
#include "Protocol/Tb710fuPanelPower.h"
#include "Protocol/Tb710fuUfsBootLun.h"
#include "Tb710fuMenuUi.h"
#include "Tb710fuTarget.h"
#include "Tb710fuMenuReturn.h"
#include "Tb710fuMenuConfig.h"
#include "Tb710fuEdlCookie.h"

typedef enum {
  ACTION_BOOT,
  ACTION_ANDROID,
  ACTION_FASTBOOTD,
  ACTION_FASTBOOT,
  ACTION_EDL,
  ACTION_SLOT_INFO,
  ACTION_CDC,
  ACTION_TOGGLE_CHARGER,
  ACTION_REBOOT,
  ACTION_SHUTDOWN,
  ACTION_BACK,
  ACTION_OPEN_TOOLS
} TB710FU_MENU_ACTION;

STATIC EFI_HANDLE mBootVolume;
STATIC BOOLEAN    mTargetReady;
STATIC INTN       mTargetTimeout;
STATIC TB_MENU_PATH mBootPath;
STATIC BOOLEAN    mChargerEnabled = TRUE;
STATIC TB_CHARGER_CONFIG mChargerConfig = TbCfgAbsent;

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL  *mGop;
STATIC TB710FU_UI_SURFACE            mSurface;
STATIC TB710FU_UI_STATE              mUiState;

STATIC TB710FU_KEY_PROTOCOL          *mKeys;
STATIC TB710FU_TOUCH_PROTOCOL        *mTouch;
STATIC TB710FU_BATTERY_PROTOCOL      *mBattery;
STATIC TB710FU_PANEL_POWER_PROTOCOL  *mPanelPower;
STATIC EFI_SERIAL_IO_PROTOCOL        *mSerial;

STATIC TB710FU_SLOT_INFO             mSlotInfo;
STATIC BOOLEAN                       mSlotOk;
STATIC UINT8                         mAndroidSlot;
STATIC BOOLEAN                       mAndroidSlotOk;
STATIC BOOLEAN                       mAndroidHandoffReady;
STATIC BOOLEAN                       mTouchReady;
STATIC CHAR16                        mTouchLabel[48];
STATIC CHAR16                        mSubBuf[6][64];

STATIC UINT8                         mSerialLine[64];
STATIC UINTN                         mSerialLineLen;
STATIC BOOLEAN                       mSerialPolling;
STATIC BOOLEAN                       mSerialRequestedBoot;
STATIC BOOLEAN                       mSerialRequestedAndroid;
STATIC BOOLEAN                       mAndroidHandoffRequested;

STATIC BOOLEAN                       mTouchDownLatch;
STATIC UINT32                        mTouchDownX;
STATIC UINT32                        mTouchDownY;

typedef struct {
  BOOLEAN  Power;
  BOOLEAN  VolumeUp;
  BOOLEAN  VolumeDown;
} EDGES;

STATIC EDGES  mLastEdges;

STATIC VOID SerialPrint (IN CHAR8 *Text);
STATIC VOID DoCdcTest (VOID);
STATIC VOID ShowSystemInfoModal (VOID);
STATIC BOOLEAN UsbCdcCore (VOID);
STATIC BOOLEAN UsbSessionOverride (UINT32 Bits);
STATIC CONST CHAR16 *QuiesceAndroidUsb (VOID);

STATIC
VOID
QuiesceUsbForReset (VOID)
{
  CONST CHAR16  *Err;

  if ((mSerial == NULL) && !UsbCdcCore ()) {
    return;
  }
  Err = QuiesceAndroidUsb ();
  if ((Err != NULL) && UsbCdcCore ()) {
    // A reset or EDL handoff is already committed; never leave the USB2 PHY
    // session override latched across a warm reset into PBL/9008 or Fastboot.
    (VOID)UsbSessionOverride (0);
  }
  MicroSecondDelay (50000);
}

//
// ------------------------- 底层复位与 SMC -------------------------
//
STATIC
INT64
MenuSmc4 (
  IN  UINT64  Fn,
  IN  UINT64  A1,
  IN  UINT64  A2,
  IN  UINT64  A3,
  OUT UINT64  *R1 OPTIONAL
  )
{
  register UINT64  X0 __asm__ ("x0") = Fn;
  register UINT64  X1 __asm__ ("x1") = A1;
  register UINT64  X2 __asm__ ("x2") = A2;
  register UINT64  X3 __asm__ ("x3") = A3;
  register UINT64  X4 __asm__ ("x4") = 0;
  register UINT64  X5 __asm__ ("x5") = 0;
  register UINT64  X6 __asm__ ("x6") = 0;
  register UINT64  X7 __asm__ ("x7") = 0;

  __asm__ volatile (
    "smc #0"
    : "+r" (X0), "+r" (X1), "+r" (X2), "+r" (X3),
      "+r" (X4), "+r" (X5), "+r" (X6), "+r" (X7)
    :
    : "memory"
  );
  if (R1 != NULL) {
    *R1 = X1;
  }
  return (INT64)X0;
}

STATIC
VOID
StopGaugeForReset (VOID)
{
  TB_DSP_STAGE Stage = TbChargeStage ();
  CONST CHAR8 *Reason;
  CHAR8 Line[96];

  // Fastboot, fastbootd and manual resets do not pass through PrepareHandoff.
  // Release only a session this menu owns. Keep a failed start latched and
  // never arm an OS retry or repeat PAS shutdown on the reset path.
  if ((Stage != TbDspReading) && (Stage != TbDspWaiting) && (Stage != TbDspRunning)) {
    return;
  }
  Reason = TbChargeStop ();
  AsciiSPrint (Line, sizeof (Line), "ADSP: reset stage=%u stop=%a\r\n",
               (UINT32)Stage, Reason == NULL ? "clean" : Reason);
  SerialPrint (Line);
}

STATIC
VOID
MenuPsciColdReset (
  VOID
  )
{
  StopGaugeForReset ();
  QuiesceUsbForReset ();
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  (VOID)MenuSmc4 (0x84000009ULL, 0, 0, 0, NULL);
}

//
// SM8650 PMK8550 SDAM2 reboot-reason@48（SPMI v7, PPID 0x071, bits [7:1]）
//   mode = 0x00: 正常启动（清除）
//   mode = 0x01: Recovery
//   mode = 0x02: Bootloader Fastboot
// 与同板 XNU CdcXnu.c 实机验证路径完全一致。
//
#define MENU_SPMI_CORE_BASE    0x0C400000U
#define MENU_SPMI_CONFIG_BASE  0x0C42D000U
#define MENU_SPMI_OBS_BASE     0x0C440000U
#define MENU_SPMI_CHAN_BASE    0x0C500000U
#define MENU_SPMI_OBS_STRIDE   0x20U
#define MENU_SPMI_CHAN_STRIDE  0x1000U
#define MENU_SDAM2_PPID        0x071U
#define MENU_SDAM2_REBOOT_OFF  0x48U

STATIC
BOOLEAN
MenuSpmiWait (
  IN UINTN  Base
  )
{
  UINTN  Try;

  for (Try = 0; Try < 1000U; Try++) {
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
MenuSetPmk8550RebootMode (
  IN UINT8  Mode
  )
{
  UINTN  Count;
  UINTN  Idx;
  INTN   Apid;
  UINTN  Obs;
  UINTN  Ch;
  UINT8  OldVal;
  UINT8  Want;

  Count = MmioRead32 (MENU_SPMI_CORE_BASE + 4U) & 0x7FFU;
  if ((Count == 0) || (Count > 1024U)) {
    return FALSE;
  }

  Apid = -1;
  for (Idx = 0; Idx < Count; Idx++) {
    UINT32  Map   = MmioRead32 (MENU_SPMI_CORE_BASE + 0x2000U + 4U * Idx);
    UINT32  Owner = MmioRead32 (MENU_SPMI_CONFIG_BASE + 4U * Idx) & 7U;
    if ((((Map >> 8) & 0xFFFU) == MENU_SDAM2_PPID) && (Owner == 0)) {
      Apid = (INTN)Idx;
      break;
    }
  }
  if (Apid < 0) {
    return FALSE;
  }

  Obs    = MENU_SPMI_OBS_BASE + MENU_SPMI_OBS_STRIDE * (UINTN)Apid;
  Ch     = MENU_SPMI_CHAN_BASE + MENU_SPMI_CHAN_STRIDE * (UINTN)Apid;
  OldVal = 0;

  MmioWrite32 (Obs + 0U, (1U << 27) | ((UINT32)MENU_SDAM2_REBOOT_OFF << 4));
  MemoryFence ();
  if (MenuSpmiWait (Obs)) {
    OldVal = (UINT8)MmioRead32 (Obs + 24U);
  }

  Want = (UINT8)((OldVal & 0x01U) | (UINT8)((Mode & 0x7FU) << 1));
  MmioWrite32 (Ch + 16U, Want);
  MmioWrite32 (Ch + 0U, ((UINT32)MENU_SDAM2_REBOOT_OFF << 4));
  MemoryFence ();
  return MenuSpmiWait (Ch);
}

//
// ------------------------- 图形初始化与状态构建 -------------------------
//
STATIC
EFI_STATUS
InitGraphics (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       ShadowBytes;

  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mGop);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (&mSurface, sizeof (mSurface));
  if (mGop->Mode->Info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
    mSurface.BgrOrder = FALSE;
  } else if (mGop->Mode->Info->PixelFormat == PixelRedGreenBlueReserved8BitPerColor) {
    mSurface.BgrOrder = TRUE;
  } else {
    return EFI_UNSUPPORTED;
  }

  mSurface.Fb     = (UINT32 *)(UINTN)mGop->Mode->FrameBufferBase;
  mSurface.Stride = mGop->Mode->Info->PixelsPerScanLine;
  mSurface.Width  = mGop->Mode->Info->HorizontalResolution;
  mSurface.Height = mGop->Mode->Info->VerticalResolution;

  if ((mSurface.Width > 0) && (mSurface.Height > 0)) {
    ShadowBytes       = (UINTN)mSurface.Width * (UINTN)mSurface.Height * sizeof (UINT32);
    mSurface.ShadowFb = AllocatePool (ShadowBytes);
  }

  DEBUG ((DEBUG_INFO, "Tb710fuMenu: GOP %ux%u stride %u shadow=%a\n",
          mSurface.Width, mSurface.Height, mSurface.Stride,
          (mSurface.ShadowFb != NULL) ? "on" : "off"));
  return EFI_SUCCESS;
}

STATIC
VOID
CleanupGraphics (
  VOID
  )
{
  if ((mSurface.Fb != NULL) && (mSurface.Stride > 0) && (mSurface.Height > 0)) {
    ZeroMem (mSurface.Fb, (UINTN)mSurface.Stride * (UINTN)mSurface.Height * sizeof (UINT32));
    MemoryFence ();
  }
  if (mSurface.ShadowFb != NULL) {
    FreePool (mSurface.ShadowFb);
    mSurface.ShadowFb = NULL;
  }
}

// Both pages use the same epoch. Entering or leaving the charger never
// resets the request timeout, cached SOC age or PD freshness clock.
STATIC UINT64 mGaugeStart;
STATIC BOOLEAN mWaitKeyRelease;
STATIC BOOLEAN mWaitTouchRelease;

STATIC
UINT32
GaugeMs (VOID)
{
  return (UINT32)(GetTimeInNanoSecond (GetPerformanceCounter () - mGaugeStart) / 1000000U);
}

STATIC
BOOLEAN
StartGauge (VOID)
{
  if (TbChargeStage () == TbDspIdle) {
    mGaugeStart = GetPerformanceCounter ();
  }
  return TbChargeStart ();
}

STATIC
BOOLEAN
GaugeSession (VOID)
{
  TB_DSP_STAGE Stage = TbChargeStage ();
  return (Stage == TbDspReading) || (Stage == TbDspWaiting) ||
         (Stage == TbDspRunning) || (Stage == TbDspUnsafe);
}

STATIC
BOOLEAN
ApplyGauge (CONST TB_CHARGE_VIEW *View)
{
  BOOLEAN Valid = View->Percent <= 100;
  UINT8 Percent = Valid ? (UINT8)View->Percent : 0;
  BOOLEAN Changed = !mUiState.BatteryGauge || (mUiState.HasBattery != Valid) ||
                    (mUiState.BatteryPercent != Percent) ||
                    (mUiState.BatteryCharging != View->Charging) ||
                    (mUiState.BatteryFull != View->Full) ||
                    (mUiState.BatteryPd != View->Pd) ||
                    (mUiState.BatterySource != View->PowerSource) ||
                    (mUiState.BatteryTenths != View->PowerTenths);

  mUiState.HasBattery = Valid;
  mUiState.BatteryGauge = TRUE;
  mUiState.BatteryPercent = Percent;
  mUiState.BatteryMv = 0;
  mUiState.BatteryCharging = View->Charging;
  mUiState.BatteryFull = View->Full;
  mUiState.BatteryPd = View->Pd;
  mUiState.BatterySource = View->PowerSource;
  mUiState.BatteryTenths = View->PowerTenths;
  // Unplugged is a shutdown policy only while still on the charger page.
  return Changed;
}

STATIC
VOID
RefreshBatteryState (
  VOID
  )
{
  TB710FU_BATTERY_INFO  Info;

  mUiState.HasBattery      = FALSE;
  mUiState.BatteryPercent  = 0;
  mUiState.BatteryMv       = 0;
  mUiState.BatteryCharging = FALSE;
  mUiState.BatteryFull     = FALSE;
  mUiState.BatteryGauge    = FALSE;
  mUiState.BatteryPd       = FALSE;
  mUiState.BatterySource   = TbPowerUnknown;
  mUiState.BatteryTenths   = 0;

  if (mBattery != NULL) {
    ZeroMem (&Info, sizeof (Info));
    if (!EFI_ERROR (mBattery->GetInfo (mBattery, &Info))) {
      mUiState.HasBattery      = TRUE;
      mUiState.BatteryPercent  = Info.Percent;
      mUiState.BatteryMv       = Info.VoltageMv;
      mUiState.BatteryCharging = (Info.ChargeState == Tb710fuChargeCharging);
      mUiState.BatteryFull     = (Info.ChargeState == Tb710fuChargeFull);
    }
  }
}

// Only the picker may briefly retain a percentage. Never use a cached
// sample for the charge decision, input power or the unplug timer.
STATIC
VOID
RefreshPickerBattery (VOID)
{
  STATIC UINT64 LastSample;
  BOOLEAN       HadBattery = mUiState.HasBattery && !mUiState.BatteryGauge;
  UINT8         Percent = mUiState.BatteryPercent;
  UINT32        Millivolts = mUiState.BatteryMv;
  BOOLEAN       Sampled;
  CHAR8         Trace[88];

  if (GaugeSession ()) {
    TB_CHARGE_VIEW View;
    TbChargePoll (GaugeMs (), &View);
    if (GaugeSession ()) {
      ApplyGauge (&View);
      return;
    }
  }
  RefreshBatteryState ();
  Sampled = mUiState.HasBattery;
  if (mUiState.HasBattery) {
    LastSample = GetPerformanceCounter ();
  } else {
    if (HadBattery && (mBattery != NULL) &&
        (GetTimeInNanoSecond (GetPerformanceCounter () - LastSample) < 15000000000ULL)) {
      mUiState.BatteryPercent = Percent;
      mUiState.BatteryMv = Millivolts;
      mUiState.HasBattery = TRUE;
    }
  }
  AsciiSPrint (Trace, sizeof (Trace), "ENTRY: battery fresh=%u shown=%u mv=%u pct=%u\r\n",
               Sampled, mUiState.HasBattery, mUiState.BatteryMv, mUiState.BatteryPercent);
  SerialPrint (Trace);
}

STATIC
BOOLEAN
PollPickerGauge (VOID)
{
  TB_CHARGE_VIEW View;
  if (!GaugeSession ()) {
    return FALSE;
  }
  TbChargePoll (GaugeMs (), &View);
  if (TbChargeStage () == TbDspUnavailable) {
    RefreshPickerBattery ();
    return TRUE;
  }
  return ApplyGauge (&View);
}

STATIC
VOID
FormatBatteryRow (TB710FU_UI_INFO_ROW *Row)
{
  CHAR16 Text[48];
  UiFormatBattery (Text, &mUiState);
  if (mUiState.BatteryGauge) {
    UnicodeSPrint (Row->Value, sizeof (Row->Value), L"ADSP · %s", Text);
  } else if (mUiState.HasBattery) {
    UnicodeSPrint (Row->Value, sizeof (Row->Value), L"ADC · %s · %u mV", Text, mUiState.BatteryMv);
  } else {
    UnicodeSPrint (Row->Value, sizeof (Row->Value), L"%s", Text);
  }
  Row->ValueColor = !mUiState.HasBattery ? UI_COLOR_WARN :
                    ((mUiState.BatteryPercent < 15U) ? UI_COLOR_DANGER : UI_COLOR_OK);
}

STATIC
VOID
RefreshHardwareStatus (
  VOID
  )
{
  TB710FU_TOUCH_STATE  TouchProbe;

  mTargetReady   = Tb710fuTargetReady (mBootVolume, &mTargetTimeout);
  mSlotOk        = !EFI_ERROR (Tb710fuSlotQuery (&mSlotInfo, NULL, NULL, NULL));
  // ABL and both OS choices use A. Query GPT without changing its attributes.
  mAndroidSlotOk = mSlotOk && (mSlotInfo.ActiveSlot == TB710FU_SLOT_A);
  mAndroidSlot = mAndroidSlotOk ? TB710FU_SLOT_A : TB710FU_SLOT_UNKNOWN;
  mAndroidHandoffReady =
    (TB_HANDOFF->Dtb != 0) &&
    Tb710fuPayloadPresent (mBootVolume, TB_ANDROID_PATH);

  mTouchReady = FALSE;
  if (mTouch != NULL) {
    mTouchReady = !EFI_ERROR (mTouch->Poll (mTouch, &TouchProbe));
    UnicodeSPrint (
      mTouchLabel,
      sizeof (mTouchLabel),
      L"%s",
      (mTouch->FirmwareName != NULL) ? mTouch->FirmwareName : L"待检测"
      );
  } else {
    UnicodeSPrint (mTouchLabel, sizeof (mTouchLabel), L"未检测到");
  }

  RefreshPickerBattery ();

  UnicodeSPrint (
    mUiState.TopLeft,
    sizeof (mUiState.TopLeft),
    L"TB710FU UEFI  ·  活动槽 %s  ·  触控 %s  ·  CDC %s",
    mSlotOk ? Tb710fuSlotName (mSlotInfo.ActiveSlot) : L"未知",
    mTouchLabel,
    (mSerial != NULL) ? L"就绪" : L"未启用"
    );
}

STATIC
TB710FU_MENU_ACTION
GetCardAction (
  IN UINT8  Page,
  IN UINTN  Index
  )
{
  STATIC CONST TB710FU_MENU_ACTION  Page0[6] = {
    ACTION_BOOT,
    ACTION_ANDROID,
    ACTION_FASTBOOT,
    ACTION_OPEN_TOOLS,
    ACTION_REBOOT,
    ACTION_SHUTDOWN
  };
  STATIC CONST TB710FU_MENU_ACTION  Page1[6] = {
    ACTION_FASTBOOTD,
    ACTION_EDL,
    ACTION_SLOT_INFO,
    ACTION_CDC,
    ACTION_TOGGLE_CHARGER,
    ACTION_BACK
  };

  if (Index >= 6U) {
    return ACTION_BOOT;
  }
  return (Page == 0) ? Page0[Index] : Page1[Index];
}

STATIC
VOID
BuildPageCards (
  VOID
  )
{
  BOOLEAN  SlotAIsAndroid = mAndroidHandoffReady;
  CONST TB710FU_BOOT_STATUS  *BootA = &mSlotInfo.Boot[TB710FU_SLOT_A];
  BOOLEAN  Hold = Tb710fuHoldForAndroid (BootA);

  if (mUiState.ActivePage == 0) {
    if (Hold && mTargetReady) {
      if (BootA->Unbootable) {
        UnicodeSPrint (mSubBuf[0], sizeof (mSubBuf[0]), L"A 槽不可用 · 请检查");
      } else {
        UnicodeSPrint (mSubBuf[0], sizeof (mSubBuf[0]), L"A 未确认 · 试启动计数 %u/7", BootA->Tries);
      }
    } else {
      UnicodeSPrint (mSubBuf[0], sizeof (mSubBuf[0]), L"%s",
                     !mTargetReady ? L"不可用 · 请检查启动项" :
                     (mBootPath == TbMenuNormal ? L"就绪 · 默认启动" : L"就绪"));
    }
    mUiState.Cards[0].Title     = TB_TARGET_LABEL;
    mUiState.Cards[0].Subtitle  = mSubBuf[0];
    mUiState.Cards[0].Icon      = UI_ICON_UNIXNU;
    mUiState.Cards[0].IconColor = UI_COLOR_ACCENT_SOFT;
    mUiState.Cards[0].Tone      = !mTargetReady ? UI_STATUS_DIM : (Hold ? UI_STATUS_WARN : UI_STATUS_READY);
    mUiState.Cards[0].Available = mTargetReady;

    // 1: Android
    if (mAndroidHandoffReady) {
      UnicodeSPrint (mSubBuf[1], sizeof (mSubBuf[1]), L"%s",
                     (Hold && !BootA->Unbootable) ? L"请先启动安卓确认 A 槽" : L"就绪 · 启动安卓");
    } else {
      UnicodeSPrint (mSubBuf[1], sizeof (mSubBuf[1]), L"不可用 · 检查启动项");
    }
    mUiState.Cards[1].Title     = L"Android";
    mUiState.Cards[1].Subtitle  = mSubBuf[1];
    mUiState.Cards[1].Icon      = UI_ICON_ANDROID;
    mUiState.Cards[1].IconColor = UI_COLOR_OK;
    mUiState.Cards[1].Tone      = mAndroidHandoffReady ? UI_STATUS_READY : UI_STATUS_DIM;
    mUiState.Cards[1].Available = mAndroidHandoffReady;

    // 2: Fastboot (Bootloader)
    UnicodeSPrint (mSubBuf[2], sizeof (mSubBuf[2]), L"%s", mSlotOk ? L"就绪 · 引导器模式" : L"不可用 · 无分区表");
    mUiState.Cards[2].Title     = L"Fastboot";
    mUiState.Cards[2].Subtitle  = mSubBuf[2];
    mUiState.Cards[2].Icon      = UI_ICON_FASTBOOT;
    mUiState.Cards[2].IconColor = UI_COLOR_INDIGO;
    mUiState.Cards[2].Tone      = mSlotOk ? UI_STATUS_READY : UI_STATUS_DIM;
    mUiState.Cards[2].Available = mSlotOk;

    // 3: 高级工具（第二排顺序：高级菜单、重启、关机）
    UnicodeSPrint (mSubBuf[3], sizeof (mSubBuf[3]), L"充电设置 · EDL · Fastbootd · 信息");
    mUiState.Cards[3].Title     = L"高级工具";
    mUiState.Cards[3].Subtitle  = mSubBuf[3];
    mUiState.Cards[3].Icon      = UI_ICON_TOOLS;
    mUiState.Cards[3].IconColor = UI_COLOR_CYAN;
    mUiState.Cards[3].Tone      = UI_STATUS_READY;
    mUiState.Cards[3].Available = TRUE;

    // 4: 重启
    UnicodeSPrint (mSubBuf[4], sizeof (mSubBuf[4]), L"就绪 · 热重启设备");
    mUiState.Cards[4].Title     = L"重启";
    mUiState.Cards[4].Subtitle  = mSubBuf[4];
    mUiState.Cards[4].Icon      = UI_ICON_REBOOT;
    mUiState.Cards[4].IconColor = UI_COLOR_CORAL;
    mUiState.Cards[4].Tone      = UI_STATUS_READY;
    mUiState.Cards[4].Available = TRUE;

    // 5: 关机（Recovery 已废止）
    UnicodeSPrint (mSubBuf[5], sizeof (mSubBuf[5]), L"%s", L"就绪 · 断电关机");
    mUiState.Cards[5].Title     = L"关机";
    mUiState.Cards[5].Subtitle  = mSubBuf[5];
    mUiState.Cards[5].Icon      = UI_ICON_SHUTDOWN;
    mUiState.Cards[5].IconColor = UI_COLOR_WARN;
    mUiState.Cards[5].Tone      = UI_STATUS_WARN;
    mUiState.Cards[5].Available = TRUE;
  } else {
    // Page 1: 高级工具与电源管理
    // 0: Fastbootd
    UnicodeSPrint (mSubBuf[0], sizeof (mSubBuf[0]), L"%s",
                   SlotAIsAndroid ? L"就绪 · 用户模式" : L"不可用 · 检查启动项");
    mUiState.Cards[0].Title     = L"Fastbootd";
    mUiState.Cards[0].Subtitle  = mSubBuf[0];
    mUiState.Cards[0].Icon      = UI_ICON_FASTBOOTD;
    mUiState.Cards[0].IconColor = UI_COLOR_INDIGO;
    mUiState.Cards[0].Tone      = SlotAIsAndroid ? UI_STATUS_READY : UI_STATUS_DIM;
    mUiState.Cards[0].Available = SlotAIsAndroid;

    // 1: EDL 9008
    UnicodeSPrint (mSubBuf[1], sizeof (mSubBuf[1]), L"高通紧急下载模式");
    mUiState.Cards[1].Title     = L"EDL 9008";
    mUiState.Cards[1].Subtitle  = mSubBuf[1];
    mUiState.Cards[1].Icon      = UI_ICON_EDL;
    mUiState.Cards[1].IconColor = UI_COLOR_DANGER;
    mUiState.Cards[1].Tone      = UI_STATUS_WARN;
    mUiState.Cards[1].Available = TRUE;

    // 2: 系统与硬件信息
    UnicodeSPrint (mSubBuf[2], sizeof (mSubBuf[2]), L"电池 · 触控 · 面板");
    mUiState.Cards[2].Title     = L"系统信息";
    mUiState.Cards[2].Subtitle  = mSubBuf[2];
    mUiState.Cards[2].Icon      = UI_ICON_SYSINFO;
    mUiState.Cards[2].IconColor = UI_COLOR_CYAN;
    mUiState.Cards[2].Tone      = UI_STATUS_READY;
    mUiState.Cards[2].Available = TRUE;

    // 3: 串口诊断
    UnicodeSPrint (mSubBuf[3], sizeof (mSubBuf[3]), L"%s",
                   (mSerial != NULL) ? L"就绪 · 输出至 CDC-ACM" : L"未启用 · CDC 不可用");
    mUiState.Cards[3].Title     = L"串口诊断";
    mUiState.Cards[3].Subtitle  = mSubBuf[3];
    mUiState.Cards[3].Icon      = UI_ICON_SERIAL;
    mUiState.Cards[3].IconColor = UI_COLOR_OK;
    mUiState.Cards[3].Tone      = (mSerial != NULL) ? UI_STATUS_READY : UI_STATUS_DIM;
    mUiState.Cards[3].Available = (mSerial != NULL);

    // 4: 关机充电开关（持久化于 ESP \EFI\TB710FU\STATE\MENU.CFG）
    UnicodeSPrint (mSubBuf[4], sizeof (mSubBuf[4]), L"%s",
                   mChargerEnabled ? L"已开启 · 接线进入充电" : L"已关闭 · 接线自动启动");
    mUiState.Cards[4].Title     = L"关机充电";
    mUiState.Cards[4].Subtitle  = mSubBuf[4];
    mUiState.Cards[4].Icon      = UI_ICON_CHARGER;
    mUiState.Cards[4].IconColor = mChargerEnabled ? UI_COLOR_OK : UI_COLOR_WARN;
    mUiState.Cards[4].Tone      = mChargerEnabled ? UI_STATUS_READY : UI_STATUS_WARN;
    mUiState.Cards[4].Available = TRUE;

    UnicodeSPrint (mSubBuf[5], sizeof (mSubBuf[5]), L"返回启动菜单");
    mUiState.Cards[5].Title     = L"返回";
    mUiState.Cards[5].Subtitle  = mSubBuf[5];
    mUiState.Cards[5].Icon      = UI_ICON_RESET_SLOT;
    mUiState.Cards[5].IconColor = UI_COLOR_WARN;
    mUiState.Cards[5].Tone      = UI_STATUS_READY;
    mUiState.Cards[5].Available = TRUE;
  }
}

STATIC
UINT32
TimeoutLeft (
  IN UINT32  ElapsedMs,
  IN UINT32  TimeoutMs
  )
{
  if (TimeoutMs == 0U) {
    return 0xFFFFFFFFU;
  }
  if (ElapsedMs >= TimeoutMs) {
    return 0U;
  }
  return (TimeoutMs - ElapsedMs + 999U) / 1000U;
}

STATIC
VOID
FullRedraw (
  IN UINT32  SecondsLeft
  )
{
  mUiState.SecondsLeft = SecondsLeft;
  UnicodeSPrint (mUiState.DefaultLabel, sizeof (mUiState.DefaultLabel), L"%s",
                 mBootPath == TbMenuChargeWindow ? L"关机充电" : TB_TARGET_LABEL);
  BuildPageCards ();
  UiRenderFull (&mSurface, &mUiState);
}

STATIC
VOID
ResetInputLatch (
  VOID
  )
{
  TB710FU_KEY_STATE  Keys;

  mTouchDownLatch = FALSE;
  ZeroMem (&Keys, sizeof (Keys));
  if ((mKeys != NULL) && !EFI_ERROR (mKeys->Poll (mKeys, &Keys))) {
    mLastEdges.Power      = Keys.Power;
    mLastEdges.VolumeUp   = Keys.VolumeUp;
    mLastEdges.VolumeDown = Keys.VolumeDown;
  }
}

STATIC
VOID
ShowToastAndWait (
  IN CONST CHAR16  *Text,
  IN UINT32        Color,
  IN UINTN         DelayMs
  )
{
  if (mSurface.Fb != NULL) {
    UiRenderToast (&mSurface, Text, Color);
  }
  gBS->Stall (DelayMs * 1000U);
  ResetInputLatch ();
}

//
// ------------------------- 输入采样 -------------------------
//
STATIC
BOOLEAN
PollEdges (
  OUT EDGES    *Now,
  OUT BOOLEAN  *TouchTap,
  OUT INT32    *TapX,
  OUT INT32    *TapY
  )
{
  TB710FU_KEY_STATE    Keys;
  TB710FU_TOUCH_STATE  Touch;
  BOOLEAN              KeysReady = FALSE;

  ZeroMem (Now, sizeof (*Now));
  *TouchTap = FALSE;
  *TapX     = 0;
  *TapY     = 0;

  if (mKeys != NULL) {
    if (!EFI_ERROR (mKeys->Poll (mKeys, &Keys))) {
      KeysReady       = TRUE;
      if (mWaitKeyRelease) {
        mWaitKeyRelease = Keys.Power || Keys.VolumeUp || Keys.VolumeDown;
      } else {
        Now->Power      = Keys.Power;
        Now->VolumeUp   = Keys.VolumeUp;
        Now->VolumeDown = Keys.VolumeDown;
      }
    }
  }

  if (mTouch != NULL) {
    if (!EFI_ERROR (mTouch->Poll (mTouch, &Touch))) {
      if (!mTouchReady) {
        mTouchReady = TRUE;
        UnicodeSPrint (
          mTouchLabel,
          sizeof (mTouchLabel),
          L"%s",
          (mTouch->FirmwareName != NULL) ? mTouch->FirmwareName : L"已就绪"
          );
        UnicodeSPrint (
          mUiState.TopLeft,
          sizeof (mUiState.TopLeft),
          L"TB710FU UEFI  ·  活动槽 %s  ·  触控 %s  ·  CDC %s",
          mSlotOk ? Tb710fuSlotName (mSlotInfo.ActiveSlot) : L"未知",
          mTouchLabel,
          (mSerial != NULL) ? L"就绪" : L"未启用"
          );
        UiRedrawTopBar (&mSurface, &mUiState);
      }

      if (mWaitTouchRelease) {
        mWaitTouchRelease = Touch.Down;
        mTouchDownLatch = FALSE;
      } else if (Touch.Down) {
        mTouchDownX     = Touch.X;
        mTouchDownY     = Touch.Y;
        mTouchDownLatch = TRUE;
      } else if (mTouchDownLatch) {
        UINT32  MaxX = (Touch.MaxX != 0U) ? Touch.MaxX : mSurface.Width;
        UINT32  MaxY = (Touch.MaxY != 0U) ? Touch.MaxY : mSurface.Height;

        mTouchDownLatch = FALSE;
        *TouchTap       = TRUE;
        *TapX           = (INT32)(((UINT64)mTouchDownX * mSurface.Width) / MaxX);
        *TapY           = (INT32)(((UINT64)mTouchDownY * mSurface.Height) / MaxY);
      }
    }
  }
  return KeysReady;
}

STATIC
BOOLEAN
RisingEdge (
  IN BOOLEAN  Now,
  IN BOOLEAN  Before
  )
{
  return Now && !Before;
}

//
// ------------------------- 业务动作 -------------------------
//
STATIC
BOOLEAN
CheckAndroidSlotA (
  VOID
  )
{
  /* The ESP route needs both the ABL DTB and the ESP ARM64 Image. */
  if (!mAndroidHandoffReady) {
    ShowToastAndWait (L"安卓不可用", UI_COLOR_DANGER, 2200);
    return FALSE;
  }
  return TRUE;
}

/** Fastbootd via misc BCB only: single-slot boot never touches GPT or bBootLunEn. */
STATIC
EFI_STATUS
BootToFastbootd (
  VOID
  )
{
  EFI_STATUS  Status;

  if (!CheckAndroidSlotA ()) {
    return EFI_NOT_FOUND;
  }
  Status = Tb710fuBootSlotWriteBcb ("boot-fastboot", NULL);
  if (EFI_ERROR (Status)) {
    CHAR16  Msg[80];
    UnicodeSPrint (Msg, sizeof (Msg), L"写入 misc BCB 失败 (%r)", Status);
    ShowToastAndWait (Msg, UI_COLOR_DANGER, 2200);
    return Status;
  }
  (VOID)MenuSetPmk8550RebootMode (0x00U);
  ShowToastAndWait (L"重启进入 Fastbootd（A 槽，不切槽）", UI_COLOR_OK, 1000);
  MenuPsciColdReset ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
BootToBootloaderFastboot (
  VOID
  )
{
  EFI_STATUS  Status;
  BOOLEAN     SdamOk;

  Status = Tb710fuBootSlotWriteBcb ("bootonce-bootloader", NULL);
  SdamOk = MenuSetPmk8550RebootMode (0x02U);
  if (EFI_ERROR (Status) && !SdamOk) {
    CHAR16  Msg[80];
    UnicodeSPrint (Msg, sizeof (Msg), L"写入 misc BCB 失败 (%r)", Status);
    ShowToastAndWait (Msg, UI_COLOR_DANGER, 2200);
    return Status;
  }
  ShowToastAndWait (L"重启进入引导器 Fastboot", UI_COLOR_OK, 1000);
  MenuPsciColdReset ();
  return EFI_SUCCESS;
}

STATIC
INT64
MenuDisableSdi (
  VOID
  )
{
  INT64  Rc;

  // qcom_scm_disable_sdi: QCOM_SCM_SVC_BOOT(0x01), cmd=0x09, 2 value args (1, 0).
  Rc = MenuSmc4 (0xC2000109ULL, 2ULL, 1ULL, 0ULL, NULL);
  if (Rc != 0) {
    Rc = MenuSmc4 (0x82000109ULL, 2ULL, 1ULL, 0ULL, NULL);
  }
  return Rc;
}

STATIC
VOID
MenuPrepareTargetResetState (
  VOID
  )
{
  UINT64  OldVal  = 0;
  UINT64  NewVal  = 0;
  UINT64  ReadFn  = 0xC2000501ULL;
  UINT64  WriteFn = 0xC2000502ULL;
  UINT32  Want;
  INT64   Rc;
  INT64   SdiRc;
  CHAR8   Line[96];

  // Stock uefi_a arms SDI (SkipDBISetup=0) and may leave ramdump bits in
  // TCSR_BOOT_MISC_DETECT. Retail Android clears both via qcom-dload-mode;
  // macOS/Linux do not, so clear them before launching the target OS.
  SdiRc = MenuDisableSdi ();
  if (SdiRc == 0) {
    SerialPrint ("DLOAD: disabled SDI for target OS\r\n");
  }

  Rc = MenuSmc4 (ReadFn, 1ULL, TB_TCSR_BOOT_MISC_DETECT, 0, &OldVal);
  if (Rc != 0) {
    ReadFn  = 0x82000501ULL;
    WriteFn = 0x82000502ULL;
    Rc      = MenuSmc4 (ReadFn, 1ULL, TB_TCSR_BOOT_MISC_DETECT, 0, &OldVal);
  }
  if ((Rc != 0) || ((OldVal & TB_TCSR_DLOAD_CLEAR_MASK) == 0)) {
    return;
  }

  Want = TbDloadClearWant ((UINT32)OldVal);
  if (MenuSmc4 (WriteFn, 2ULL, TB_TCSR_BOOT_MISC_DETECT, (UINT64)Want, NULL) == 0) {
    if (MenuSmc4 (ReadFn, 1ULL, TB_TCSR_BOOT_MISC_DETECT, 0, &NewVal) != 0) {
      NewVal = Want;
    }
    AsciiSPrint (Line, sizeof (Line), "DLOAD: cleared tcsr=0x%08x->0x%08x\r\n",
                 (UINT32)OldVal, (UINT32)NewVal);
    SerialPrint (Line);
  }
}

STATIC
EFI_STATUS
BootToEdl (
  VOID
  )
{
  UINT64  OldVal  = 0;
  UINT64  NewVal  = 0;
  UINT64  ReadFn  = 0xC2000501ULL;
  UINT64  WriteFn = 0xC2000502ULL;
  UINT32  Want;
  INT64   Rc;
  INT64   Wrc;
  INT64   Rrc;
  INT64   SdiRc;
  CHAR8   Line[112];

  Rc = MenuSmc4 (ReadFn, 1ULL, TB_TCSR_BOOT_MISC_DETECT, 0, &OldVal);
  if (Rc != 0) {
    ReadFn  = 0x82000501ULL;
    WriteFn = 0x82000502ULL;
    Rc      = MenuSmc4 (ReadFn, 1ULL, TB_TCSR_BOOT_MISC_DETECT, 0, &OldVal);
  }
  if (Rc != 0) {
    ShowToastAndWait (L"SCM 拒绝 EDL 请求，留在菜单", UI_COLOR_DANGER, 2500);
    return EFI_DEVICE_ERROR;
  }

  // Clear ramdump bits (0x10/0x20) and EDL timeout bit (0x1000) while setting
  // bit 0 (USB EDL), matching stock qcom-dload-mode and xbl boot_ramdump.c.
  Want = TbEdlCookieWant ((UINT32)OldVal);
  Wrc  = MenuSmc4 (WriteFn, 2ULL, TB_TCSR_BOOT_MISC_DETECT, (UINT64)Want, NULL);
  Rrc  = MenuSmc4 (ReadFn, 1ULL, TB_TCSR_BOOT_MISC_DETECT, 0, &NewVal);
  if ((Wrc != 0) || (Rrc != 0) || !TbEdlCookieValid ((UINT32)NewVal)) {
    ShowToastAndWait (L"SCM 拒绝 EDL 请求，留在菜单", UI_COLOR_DANGER, 2500);
    return EFI_DEVICE_ERROR;
  }

  // Disable SDI before warm reset so stock uefi_a's armed SDI does not
  // intercept the reset for ~15 s and stall xbl_s_devprg Firehose startup.
  SdiRc = MenuDisableSdi ();
  AsciiSPrint (Line, sizeof (Line), "EDL: tcsr=0x%08x->0x%08x sdi=%Ld\r\n",
               (UINT32)OldVal, (UINT32)NewVal, SdiRc);
  SerialPrint (Line);
  (VOID)MenuSetPmk8550RebootMode (0x00U);
  ShowToastAndWait (L"EDL 已置位，正在进入 9008", UI_COLOR_OK, 800);
  StopGaugeForReset ();
  QuiesceUsbForReset ();
  // Match stock SM8650 qcom_scm_do_restart (priority 130: owner=OEM, svc=0x09,
  // cmd=0x22) followed by architectural PSCI SYSTEM_RESET2(0, 0) fallback.
  DisableInterrupts ();
  (VOID)MenuSmc4 (0xC3000922ULL, 0ULL, 0ULL, 0ULL, NULL);
  (VOID)MenuSmc4 (0x83000922ULL, 0ULL, 0ULL, 0ULL, NULL);
  (VOID)MenuSmc4 (0xC4000012ULL, 0ULL, 0ULL, 0ULL, NULL);
  (VOID)MenuSmc4 (0xC4000012ULL, 0x80000000ULL, 1ULL, 0ULL, NULL);
  (VOID)MenuSmc4 (0xC4000012ULL, 0x80000001ULL, 1ULL, 0ULL, NULL);
  EnableInterrupts ();
  MenuPsciColdReset ();
  return EFI_SUCCESS;
}

STATIC
VOID
ShowSystemInfoModal (
  VOID
  )
{
  TB710FU_UI_INFO_ROW            Rows[12];
  UINTN                          Count = 0;
  UINTN                          BatteryRow;
  UINT8                          Other;
  UINT8                          BootLun = 0;
  TB710FU_UFS_BOOT_LUN_PROTOCOL  *BootLunProto;
  TB710FU_PANEL_POWER_INFO       Panel;
  EDGES                          Now;
  BOOLEAN                        TouchTap;
  INT32                          TapX;
  INT32                          TapY;

  RefreshHardwareStatus ();
  ZeroMem (Rows, sizeof (Rows));

  // 1. 机型与处理器
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"机型 / 芯片");
  UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"Lenovo TB710FU · SM8650Q-AB (6 核)");
  Rows[Count].ValueColor = UI_COLOR_TEXT;
  Count++;

  // 2. 活动槽位
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"当前活动槽");
  if (mSlotOk) {
    Other = (mSlotInfo.ActiveSlot == TB710FU_SLOT_A) ? TB710FU_SLOT_B :
            ((mSlotInfo.ActiveSlot == TB710FU_SLOT_B) ? TB710FU_SLOT_A : TB710FU_SLOT_UNKNOWN);
    if (!EFI_ERROR (gBS->LocateProtocol (&gTb710fuUfsBootLunProtocolGuid, NULL, (VOID **)&BootLunProto)) &&
        (BootLunProto != NULL))
    {
      (VOID)BootLunProto->GetBootLun (BootLunProto, &BootLun);
    }
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value),
                   L"槽位 %s（另一槽 %s · A/B 分区 %u · Boot LUN %u）",
                   Tb710fuSlotName (mSlotInfo.ActiveSlot),
                   Tb710fuSlotName (Other),
                   mSlotInfo.AbPartitionCount,
                   BootLun);
    Rows[Count].ValueColor = UI_COLOR_OK;
  } else {
    CHAR8  UfsDiag[48];
    UINTN  DiagSize = sizeof (UfsDiag);
    if ((gRT != NULL) &&
        !EFI_ERROR (gRT->GetVariable (L"Tb710fuDiagUfs", &gTb710fuPkgTokenSpaceGuid, NULL, &DiagSize, UfsDiag)))
    {
      UfsDiag[sizeof (UfsDiag) - 1] = '\0';
      UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"未找到 A/B 分区表 (%a)", UfsDiag);
    } else {
      UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"未找到 A/B 分区表");
    }
    Rows[Count].ValueColor = UI_COLOR_WARN;
  }
  Count++;

  // An already successful slot can retain any counter, including zero.
  {
    CHAR16  State[2][32];
    UINTN   Index;
    for (Index = 0; Index < 2; Index++) {
      CONST TB710FU_BOOT_STATUS  *Boot = &mSlotInfo.Boot[Index];
      if (Boot->Matches != 1) {
        UnicodeSPrint (State[Index], sizeof (State[Index]), L"未知");
      } else if (Boot->Unbootable) {
        UnicodeSPrint (State[Index], sizeof (State[Index]), L"不可启动");
      } else if (Boot->Successful) {
        UnicodeSPrint (State[Index], sizeof (State[Index]), L"已确认");
      } else {
        UnicodeSPrint (State[Index], sizeof (State[Index]), L"未确认 %u/7", Boot->Tries);
      }
    }
    UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"试启动计数");
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"A %s  ·  B %s", State[0], State[1]);
    Rows[Count].ValueColor = Tb710fuHoldForAndroid (&mSlotInfo.Boot[TB710FU_SLOT_A]) ? UI_COLOR_WARN : UI_COLOR_TEXT;
    Count++;
  }

  // 3. Android target
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"安卓启动");
  if (mAndroidHandoffReady) {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"ESP · DTB 0x%lx",
                   TB_HANDOFF->Dtb);
    Rows[Count].ValueColor = UI_COLOR_OK;
  } else {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"安卓不可用");
    Rows[Count].ValueColor = UI_COLOR_WARN;
  }
  Count++;

  BatteryRow = Count++;
  UnicodeSPrint (Rows[BatteryRow].Label, sizeof (Rows[BatteryRow].Label), L"电池状态");
  FormatBatteryRow (&Rows[BatteryRow]);

  // 5. 关机充电设置
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"关机充电");
  if (mChargerConfig == TbCfgError) {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"已开启（读取失败）");
    Rows[Count].ValueColor = UI_COLOR_WARN;
  } else if (mChargerEnabled) {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"已开启（接线进入充电）");
    Rows[Count].ValueColor = UI_COLOR_OK;
  } else {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"已关闭（接线自动启动）");
    Rows[Count].ValueColor = UI_COLOR_WARN;
  }
  Count++;

  // 5. 触控状态
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"触控芯片");
  if (mTouch != NULL) {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"%s · %s",
                   (mTouch->ControllerName != NULL) ? mTouch->ControllerName : L"Novatek NT36532",
                   mTouchLabel);
    Rows[Count].ValueColor = mTouchReady ? UI_COLOR_OK : UI_COLOR_WARN;
  } else {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"未检测到控制器");
    Rows[Count].ValueColor = UI_COLOR_WARN;
  }
  Count++;

  // 6. 面板背光与偏压
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"显示 / 面板");
  if ((mPanelPower != NULL) && !EFI_ERROR (mPanelPower->GetInfo (mPanelPower, &Panel))) {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value),
                   L"%ux%u · 背光 0x%02x · 偏压 %s",
                   mSurface.Width, mSurface.Height,
                   Panel.BacklightId,
                   Panel.BiasPresent ? L"在线" : L"未识别");
    Rows[Count].ValueColor = Panel.BacklightPresent ? UI_COLOR_OK : UI_COLOR_SUBTEXT;
  } else {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"%ux%u · GOP 已发布",
                   mSurface.Width, mSurface.Height);
    Rows[Count].ValueColor = UI_COLOR_SUBTEXT;
  }
  Count++;

  // 7. 物理按键
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"物理按键");
  UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"%s",
                 (mKeys != NULL) ? L"SPMI 采样就绪" : L"不可用");
  Rows[Count].ValueColor = (mKeys != NULL) ? UI_COLOR_OK : UI_COLOR_WARN;
  Count++;

  // 8. USB CDC 串口
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"USB CDC 串口");
  if (mSerial != NULL) {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"已注册 CDC-ACM (TB710FUUEFI001)");
    Rows[Count].ValueColor = UI_COLOR_OK;
  } else {
    CHAR8  CdcDiag[48];
    UINTN  DiagSize = sizeof (CdcDiag);
    if ((gRT != NULL) &&
        !EFI_ERROR (gRT->GetVariable (L"Tb710fuDiagCdc", &gTb710fuPkgTokenSpaceGuid, NULL, &DiagSize, CdcDiag)))
    {
      CdcDiag[sizeof (CdcDiag) - 1] = '\0';
      UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"未启用 (%a)", CdcDiag);
    } else {
      UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"未启用");
    }
    Rows[Count].ValueColor = UI_COLOR_MUTED;
  }
  Count++;

  // 9. 固件构建信息
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"固件构建");
  UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"TB710FU · %u GiB · Android + %s", (UINT32)TB710FU_RAM_GIB, TB_TARGET_LABEL);
  Rows[Count].ValueColor = UI_COLOR_SUBTEXT;
  Count++;

  // 10. ABL 现场诊断（Tb710fuHandoffDxe 写入 UEFI_Log 0x81CE4000）
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"ABL 交接现场");
  {
    CHAR8  Handoff[96];
    UINTN  Idx;
    for (Idx = 0; Idx < sizeof (Handoff) - 1; Idx++) {
      Handoff[Idx] = ((volatile CHAR8 *)0x81CE4000ULL)[Idx];
      if (Handoff[Idx] == '\0' || Handoff[Idx] == '\n') {
        break;
      }
    }
    Handoff[Idx] = '\0';
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"%a", Handoff);
    Rows[Count].ValueColor = (Handoff[0] == 'T') ? UI_COLOR_OK : UI_COLOR_WARN;
  }
  Count++;

  UiRenderInfoModal (&mSurface, L"系统与硬件信息", Rows, Count, L"按任意物理键或轻触屏幕任意位置返回");
  ResetInputLatch ();

  // 立即响应任意按键或触摸关闭弹窗
  while (TRUE) {
    PollEdges (&Now, &TouchTap, &TapX, &TapY);
    if (TouchTap ||
        RisingEdge (Now.Power, mLastEdges.Power) ||
        RisingEdge (Now.VolumeUp, mLastEdges.VolumeUp) ||
        RisingEdge (Now.VolumeDown, mLastEdges.VolumeDown))
    {
      mLastEdges = Now;
      break;
    }
    mLastEdges = Now;
    if (PollPickerGauge ()) {
      FormatBatteryRow (&Rows[BatteryRow]);
      UiRedrawInfoRow (&mSurface, Rows, Count, BatteryRow);
    }
    gBS->Stall (15000);
  }
  ResetInputLatch ();
}

//
// ------------------------- USB CDC 串口交互 -------------------------
//
STATIC
VOID
SerialPrint (
  IN CHAR8  *Text
  )
{
  UINTN       Size;
  EFI_STATUS  Status;

  if ((mSerial == NULL) || (Text == NULL)) {
    return;
  }
  Size = AsciiStrLen (Text);
  if (Size != 0) {
    Status = mSerial->Write (mSerial, &Size, Text);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "Tb710fuMenu: CDC 写失败 (%r)\n", Status));
    }
  }
}

STATIC
VOID
PrintBootStatus (
  VOID
  )
{
  CHAR8  Line[96];
  UINTN  Index;

  for (Index = 0; Index < 2; Index++) {
    CONST TB710FU_BOOT_STATUS  *Boot = &mSlotInfo.Boot[Index];
    if (Boot->Matches == 1) {
      AsciiSPrint (Line, sizeof (Line), "boot_%c active=%u successful=%u unbootable=%u retry_raw=%u\r\n",
                   'a' + Index, Boot->Active, Boot->Successful, Boot->Unbootable, Boot->Tries);
    } else {
      AsciiSPrint (Line, sizeof (Line), "boot_%c unknown\r\n", 'a' + Index);
    }
    SerialPrint (Line);
  }
}

STATIC
VOID
DoCdcTest (
  VOID
  )
{
  EFI_STATUS                     Status;
  CHAR8                          Buffer[4096];
  UINTN                          Size;
  TB710FU_BATTERY_INFO           Battery;
  TB710FU_PANEL_POWER_INFO       Panel;
  TB710FU_UFS_BOOT_LUN_PROTOCOL  *BootLunProto;
  UINT8                          BootLun = 0;

  if (mSerial == NULL) {
    ShowToastAndWait (L"未找到串口协议（CDC 未启用）", UI_COLOR_WARN, 2000);
    return;
  }

  SerialPrint ("\r\n== TB710FU UEFI DIAG ==\r\n");
  if (mSlotOk) {
    if (!EFI_ERROR (gBS->LocateProtocol (&gTb710fuUfsBootLunProtocolGuid, NULL, (VOID **)&BootLunProto)) &&
        (BootLunProto != NULL))
    {
      (VOID)BootLunProto->GetBootLun (BootLunProto, &BootLun);
    }
    AsciiSPrint (
      Buffer, sizeof (Buffer),
      "slot active=%u count=%u ab_parts=%u boot_lun=%u android_slot=%u\r\n",
      mSlotInfo.ActiveSlot, mSlotInfo.SlotCount, mSlotInfo.AbPartitionCount,
      BootLun, mAndroidSlotOk ? mAndroidSlot : 0xFFU
      );
  } else {
    AsciiSPrint (Buffer, sizeof (Buffer), "slot unavailable\r\n");
  }
  SerialPrint (Buffer);
  PrintBootStatus ();

  if (!mSlotOk && (gRT != NULL)) {
    CHAR8  UfsDiag[64];
    UINTN  DiagSize = sizeof (UfsDiag);
    if (!EFI_ERROR (gRT->GetVariable (L"Tb710fuDiagUfs", &gTb710fuPkgTokenSpaceGuid, NULL, &DiagSize, UfsDiag))) {
      UfsDiag[sizeof (UfsDiag) - 1] = '\0';
      AsciiSPrint (Buffer, sizeof (Buffer), "ufs_diag: %a\r\n", UfsDiag);
      SerialPrint (Buffer);
    }
  }

  AsciiSPrint (Buffer, sizeof (Buffer), "touch: ready=%u\r\n", mTouchReady ? 1U : 0U);
  SerialPrint (Buffer);
  AsciiSPrint (Buffer, sizeof (Buffer), "charger_cfg: enabled=%u state=%u\r\n",
               mChargerEnabled ? 1U : 0U, (UINT32)mChargerConfig);
  SerialPrint (Buffer);

  if (mPanelPower != NULL) {
    Size   = sizeof (Buffer);
    Status = mPanelPower->GetDiag (mPanelPower, Buffer, &Size);
    if (!EFI_ERROR (Status)) {
      SerialPrint (Buffer);
    } else {
      SerialPrint ("panel diag failed\r\n");
    }
    if (!EFI_ERROR (mPanelPower->GetInfo (mPanelPower, &Panel))) {
      AsciiSPrint (
        Buffer, sizeof (Buffer),
        "panel: backlight=%u id=0x%02x bias=%u voutp=0x%02x voutn=0x%02x\r\n",
        Panel.BacklightPresent, Panel.BacklightId,
        Panel.BiasPresent, Panel.BiasVoutP, Panel.BiasVoutN
        );
      SerialPrint (Buffer);
    }
  } else {
    SerialPrint ("panel power protocol not found\r\n");
  }

  if (GaugeSession ()) {
    (VOID)PollPickerGauge ();
    AsciiSPrint (Buffer, sizeof (Buffer),
      "ADSP: stage=%u valid=%u soc=%u charging=%u pd=%u source=%u tenths=%u\r\n",
      (UINT32)TbChargeStage (), mUiState.HasBattery, mUiState.BatteryPercent,
      mUiState.BatteryCharging, mUiState.BatteryPd, (UINT32)mUiState.BatterySource,
      mUiState.BatteryTenths);
    SerialPrint (Buffer);
  } else if (mBattery != NULL) {
    ZeroMem (&Battery, sizeof (Battery));
    if (!EFI_ERROR (mBattery->GetInfo (mBattery, &Battery))) {
      AsciiSPrint (
        Buffer, sizeof (Buffer),
        "battery: %u mV %u%% estimated=%u state=%u adapter=%u\r\n",
        Battery.VoltageMv, Battery.Percent,
        Battery.Estimated, Battery.ChargeState, Battery.AdapterPresent
        );
      SerialPrint (Buffer);
    } else {
      SerialPrint ("battery: unavailable\r\n");
    }
    Size = sizeof (Buffer);
    if (!EFI_ERROR (mBattery->GetDiag (mBattery, Buffer, &Size))) {
      SerialPrint (Buffer);
    }
  }

  {
    CHAR8  Handoff[256];
    UINTN  Idx;
    for (Idx = 0; Idx < sizeof (Handoff) - 1; Idx++) {
      Handoff[Idx] = ((volatile CHAR8 *)0x81CE4000ULL)[Idx];
      if (Handoff[Idx] == 0 || Handoff[Idx] == '\n') {
        break;
      }
    }
    Handoff[Idx] = '\0';
    AsciiSPrint (Buffer, sizeof (Buffer), "abl_handoff: %a\r\n", Handoff);
    SerialPrint (Buffer);
  }
  {
    CHAR8  Android[256];
    UINTN  Idx;
    for (Idx = 0; Idx < sizeof (Android) - 1; Idx++) {
      Android[Idx] = ((volatile CHAR8 *)0x81CE4100ULL)[Idx];
      if (Android[Idx] == 0 || Android[Idx] == '\n') {
        break;
      }
    }
    Android[Idx] = '\0';
    AsciiSPrint (Buffer, sizeof (Buffer), "abl_android: %a\r\n", Android);
    SerialPrint (Buffer);
  }
  {
    CHAR8  Launcher[256];
    UINTN  Idx;
    for (Idx = 0; Idx < sizeof (Launcher) - 1; Idx++) {
      Launcher[Idx] = ((volatile CHAR8 *)0x81CE4300ULL)[Idx];
      if (Launcher[Idx] == 0 || Launcher[Idx] == '\n') {
        break;
      }
    }
    Launcher[Idx] = '\0';
    AsciiSPrint (Buffer, sizeof (Buffer), "launcher: %a\r\n", Launcher);
    SerialPrint (Buffer);
  }
  AsciiSPrint (Buffer, sizeof (Buffer),
    "android_req: magic=0x%lx entry=0x%lx dtb=0x%lx\r\n",
    TB_REQUEST->Magic,
    TB_REQUEST->Entry,
    TB_REQUEST->Dtb);
  SerialPrint (Buffer);
  SerialPrint ("== END DIAG ==\r\n");
  ShowToastAndWait (L"诊断结果已发送到串口", UI_COLOR_OK, 1600);
}

// Keep the inherited framebuffer intact while the menu's one DSP session
// starts. Log after polling, never add serial traffic to the critical path.
// Times are the first observations in this loop, not modem timestamps.
STATIC CHAR8 mGaugeTrace[192];

STATIC
BOOLEAN
PreparePickerGauge (VOID)
{
  INT32 DspMs = -1;
  INT32 LinkMs = -1;
  INT32 SocMs = -1;
  BOOLEAN Cancel = FALSE;
  TB_CHARGE_VIEW View;
  TB_GAUGE_PROGRESS Progress;
  TB_DSP_STAGE Stage;
  UINT32 Now;
  UINT32 LastInput = MAX_UINT32 - 50U;

  (VOID)StartGauge ();
  for (;;) {
    Now = GaugeMs ();
    Stage = TbChargeStage ();
    if ((Now >= TB_GAUGE_INIT_MS) || (Stage == TbDspUnavailable) ||
        (Stage == TbDspUnsafe) || (Stage == TbDspStopped)) {
      break;
    }

    // Don't call PollEdges here. It is allowed to draw the top bar.
    if (Now - LastInput >= 50U) {
      TB710FU_KEY_STATE Keys;
      TB710FU_TOUCH_STATE Touch;
      LastInput = Now;
      if ((mKeys != NULL) && !EFI_ERROR (mKeys->Poll (mKeys, &Keys))) {
        mWaitKeyRelease = Keys.Power || Keys.VolumeUp || Keys.VolumeDown;
        Cancel = Cancel || mWaitKeyRelease;
      }
      if ((mTouch != NULL) && !EFI_ERROR (mTouch->Poll (mTouch, &Touch))) {
        mWaitTouchRelease = Touch.Down;
        Cancel = Cancel || mWaitTouchRelease;
      }
    }
    TbChargePoll (GaugeMs (), &View);
    Now = GaugeMs ();
    Stage = TbChargeStage ();
    Progress = TbChargeProgress ();
    if ((DspMs < 0) && (Stage == TbDspRunning)) {
      DspMs = (INT32)Now;
    }
    if ((LinkMs < 0) && Progress.Link) {
      LinkMs = (INT32)Now;
    }
    if (Progress.Capacity && (View.Percent <= 100U)) {
      SocMs = (INT32)Now;
      (VOID)ApplyGauge (&View);
      break;
    }
    if ((Stage == TbDspUnavailable) || (Stage == TbDspUnsafe)) {
      break;
    }
    gBS->Stall (10000);
  }

  // A slow file must not start hardware after a degraded menu is visible.
  // Once the hardware was touched, keep the real stop/error path intact.
  if (Stage == TbDspReading) {
    (VOID)TbChargeStop ();
  }
  AsciiSPrint (mGaugeTrace, sizeof (mGaugeTrace),
               "ADSP: init dsp_ms=%d link_ms=%d soc_ms=%d wait_ms=%u stage=%u cancel=%u\r\n",
               DspMs, LinkMs, SocMs, Now, (UINT32)Stage, (UINT32)Cancel);
  SerialPrint (mGaugeTrace);
  return (SocMs >= 0) && (Now < TB_GAUGE_INIT_MS) && !Cancel;
}

// All dispatch paths (touch, buttons, serial and timeout) meet here after
// the selected payload has passed its preflight. Never publish an Android
// request, run an EFI child or silently choose another OS with a dirty DSP.
STATIC
BOOLEAN
PrepareHandoff (TB_RETURN_STATE Choice)
{
  TB_DSP_STAGE Before = TbChargeStage ();
  TB_GAUGE_PROGRESS Progress = TbChargeProgress ();
  CONST CHAR8 *Reason = TbChargeStop ();
  CHAR8 Line[112];

  // Repeat the timing after USB enumeration, even on the earliest selection.
  if (mGaugeTrace[0] != 0) {
    SerialPrint (mGaugeTrace);
  }
  if ((Progress.DtbSmc != 0) || (Progress.DtbStatus != 0) || (Progress.DtbBusyRetries != 0)) {
    AsciiSPrint (Line, sizeof (Line), "PIL: dtb-init smc=%08x status=%08x busy=%u\r\n",
                 Progress.DtbSmc, Progress.DtbStatus, Progress.DtbBusyRetries);
    SerialPrint (Line);
  }
  AsciiSPrint (Line, sizeof (Line), "ADSP: before stop desc=%u link=%u sample=%u\r\n",
               (UINT32)Progress.Descriptor, (UINT32)Progress.Link, (UINT32)Progress.Capacity);
  SerialPrint (Line);
  if (Reason == NULL) {
    AsciiSPrint (Line, sizeof (Line), "ADSP: handoff clean stage=%u\r\n", (UINT32)Before);
    SerialPrint (Line);
    return TRUE;
  }

  AsciiSPrint (Line, sizeof (Line), "ADSP: stop failed=%a retry=%a stage=%u\r\n",
               Reason, Choice == TbReturnAndroid ? "android" : TB_TARGET_NAME, (UINT32)Before);
  SerialPrint (Line);
  if (TbArmReturn (mBootVolume, Choice)) {
    CHAR16 Message[96];
    SerialPrint ("ADSP: one-shot verified, cold reset\r\n");
    // Make the fallback distinguishable from a crash in the selected OS.
    UnicodeSPrint (Message, sizeof (Message), L"ADSP %a · 重启进入 %s",
                   Reason, Choice == TbReturnAndroid ? L"Android" : TB_TARGET_LABEL);
    ShowToastAndWait (Message, UI_COLOR_WARN, 2200);
    MenuPsciColdReset ();
    SerialPrint ("ADSP: reset returned\r\n");
  } else {
    SerialPrint ("ADSP: cannot arm one-shot; no reset\r\n");
  }
  // The write may have succeeded even if flush/close/readback failed.
  // Disarm only the requested record, never overwrite a different choice.
  if (!TbClearReturn (mBootVolume, Choice) && (TbReadReturn (mBootVolume) != TbReturnIdle)) {
    SerialPrint ("ADSP: could not confirm idle MENU.RTN\r\n");
  }
  ShowToastAndWait (L"ADSP · 启动失败", UI_COLOR_DANGER, 2400);
  return FALSE;
}

STATIC
EFI_STATUS
BootDefaultSystem (VOID)
{
  EFI_STATUS Status;
  CHAR16 Message[96];
  CHAR8 Log[128];

  SerialPrint ("booting " TB_TARGET_NAME "...\r\n");
  if (!Tb710fuTargetReady (mBootVolume, NULL)) {
    Status = EFI_NOT_FOUND;
  } else if (!PrepareHandoff (TbReturnTarget)) {
    return EFI_ABORTED;
  } else {
    MenuPrepareTargetResetState ();
    Status = Tb710fuStartTarget (mBootVolume);
  }
  AsciiSPrint (Log, sizeof (Log), TB_TARGET_NAME " returned %r; staying in menu\r\n", Status);
  SerialPrint (Log);
  UnicodeSPrint (Message, sizeof (Message), L"%s 启动失败 · %r", TB_TARGET_LABEL, Status);
  ShowToastAndWait (Message, UI_COLOR_DANGER, 2400);
  return Status;
}

STATIC
EFI_STATUS
LoadEspAndroidImage (
  OUT UINT64  *Entry,
  OUT UINT64  *ImageBytes,
  OUT UINTN   *Pages
  )
{
  EFI_FILE_PROTOCOL     *File;
  EFI_PHYSICAL_ADDRESS  Base = TB_ANDROID_LOAD_ADDR;
  UINT32                Head[16];
  UINT64                Bytes;
  UINTN                 Size;
  UINTN                 Offset;
  UINTN                 Span;
  EFI_STATUS            Status;
  BOOLEAN               Legacy = (TB_REQUEST->Base != TB_ANDROID_LOAD_ADDR);

  Status = Tb710fuOpenPayload (mBootVolume, TB_ANDROID_PATH, &File, &Bytes);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // Read the header once. Reserve the full memory footprint before copying
  // anything to RAM_Low0, including space not present in the file (BSS).
  if ((Bytes < sizeof (Head)) || (Bytes > TB_ANDROID_LOAD_MAX)) {
    File->Close (File);
    return EFI_BAD_BUFFER_SIZE;
  }
  Size = sizeof (Head);
  Status = File->Read (File, &Size, Head);
  if (EFI_ERROR (Status) || (Size != sizeof (Head)) ||
      !TbAndroidImageLayout (Head, Bytes, &Offset, &Span)) {
    File->Close (File);
    return EFI_LOAD_ERROR;
  }
  if (Legacy && (Offset != 4)) {
    File->Close (File);
    return EFI_UNSUPPORTED;
  }
  if (!TbAndroidRangesFit (TB_HANDOFF->Dtb, TB_HANDOFF->DtbBytes,
                           TB_HANDOFF->InitrdStart, TB_HANDOFF->InitrdEnd, Span)) {
    File->Close (File);
    return EFI_BAD_BUFFER_SIZE;
  }

  *Pages = EFI_SIZE_TO_PAGES (Span);
  Status = gBS->AllocatePages (AllocateAddress, EfiLoaderData, *Pages, &Base);
  if (EFI_ERROR (Status)) {
    File->Close (File);
    return Status;
  }
  CopyMem ((VOID *)(UINTN)Base, Head, sizeof (Head));
  Size = (UINTN)Bytes - sizeof (Head);
  Status = File->Read (File, &Size, (VOID *)(UINTN)(Base + sizeof (Head)));
  File->Close (File);
  if (EFI_ERROR (Status) || (Size != Bytes - sizeof (Head))) {
    gBS->FreePages (Base, *Pages);
    return EFI_LOAD_ERROR;
  }

  // An installed v1 launcher only cleans the first 36 MiB. The allocated
  // tail is immutable from here until the launcher disables the MMU.
  if (Legacy && (Span > TB_ANDROID_LEGACY_BYTES)) {
    WriteBackDataCacheRange ((VOID *)(UINTN)(Base + TB_ANDROID_LEGACY_BYTES),
                             Span - TB_ANDROID_LEGACY_BYTES);
  }
  *Entry = Base + Offset;
  *ImageBytes = Bytes;
  return EFI_SUCCESS;
}

// The resident TB710FU CDC driver owns DMA, endpoint resource numbers and
// ENDTRANSFER. Its GetControl polls device_event(DISCONNECT), which retires
// data transfers, clears DCFG.DevAddr and leaves only EP0 enabled. Request
// that disconnect through the USB2 session override installed by CdcDxe.
// Never change the Type-C port, charger, PHY clocks, SMMU or DMA buffers.
#define TB_USB_BASE        0x0A600000U
#define TB_USB_HS_CTRL     0x0A6F8810U
#define TB_USB_OVERRIDE    (BIT28 | BIT20)
#define TB_USB_DCFG        (TB_USB_BASE + 0xC700U)
#define TB_USB_DCTL        (TB_USB_BASE + 0xC704U)
#define TB_USB_DEVTEN      (TB_USB_BASE + 0xC708U)
#define TB_USB_DSTS        (TB_USB_BASE + 0xC70CU)
#define TB_USB_DALEPENA    (TB_USB_BASE + 0xC720U)
#define TB_USB_EVENT_COUNT (TB_USB_BASE + 0xC40CU)

STATIC
BOOLEAN
UsbCdcCore (VOID)
{
  UINT32 Id = MmioRead32 (TB_USB_BASE + 0xC120U) & 0xFFFF0000U;
  return ((Id == 0x33310000U) || (Id == 0x55330000U) || (Id == 0x33320000U)) &&
         ((MmioRead32 (TB_USB_BASE + 0xC110U) & 0x3000U) == 0x2000U) &&
         (MmioRead32 (TB_USB_BASE + 0xC408U) == 0x80001000U);
}

STATIC
BOOLEAN
UsbDataDetached (VOID)
{
  return ((MmioRead32 (TB_USB_DCFG) & 0x3F8U) == 0) &&
         (MmioRead32 (TB_USB_DALEPENA) == 3U);
}

STATIC
BOOLEAN
UsbSessionOverride (UINT32 Bits)
{
  UINT32 Old = MmioRead32 (TB_USB_HS_CTRL);
  MmioWrite32 (TB_USB_HS_CTRL, (Old & ~TB_USB_OVERRIDE) | Bits);
  MemoryFence ();
  return (MmioRead32 (TB_USB_HS_CTRL) & TB_USB_OVERRIDE) == Bits;
}

STATIC
BOOLEAN
DisconnectAndroidCdc (VOID)
{
  UINTN Poll;
  UINT32 Flags;

  // Give the last CDC packet a bounded drain. Do not wait for DTR when
  // the host enumerated a data port but nobody opened the terminal.
  for (Poll = 0; Poll < 12; Poll++) {
    if (EFI_ERROR (mSerial->GetControl (mSerial, &Flags))) {
      return FALSE;
    }
    if (((Flags & EFI_SERIAL_OUTPUT_BUFFER_EMPTY) != 0) ||
        ((Flags & EFI_SERIAL_DATA_SET_READY) == 0)) {
      break;
    }
    MicroSecondDelay (1000);
  }
  // Keep SW_SESSVLD_SEL asserted, drive UTMI_OTG_VBUS_VALID low. The
  // resident poller must be allowed to run at TPL_CALLBACK in this phase.
  if (!UsbSessionOverride (BIT28)) {
    return FALSE;
  }
  for (Poll = 0; Poll < 200; Poll++) {
    MicroSecondDelay (1000);
    if (EFI_ERROR (mSerial->GetControl (mSerial, &Flags))) {
      break;
    }
    if (((Flags & EFI_SERIAL_DATA_SET_READY) == 0) && UsbDataDetached ()) {
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
CONST CHAR16 *
QuiesceAndroidUsb (VOID)
{
  // Remember an incomplete hardware operation, never a permanent failure.
  // A subsequent selection must verify the halt again even without SerialIo.
  STATIC BOOLEAN HaltPending = FALSE;
  CONST CHAR16 *Failure = L"USB U4 请断开数据线重试";
  BOOLEAN VerifyStop;
  EFI_TPL OldTpl;
  UINT32 Control;
  UINT32 Pending;
  UINTN Poll;

  VerifyStop = HaltPending;
  if (!VerifyStop) {
    if ((mSerial == NULL) || !UsbCdcCore ()) {
      return NULL;
    }
    // USBRESET and DISCONNECT both leave address zero and EP0 enabled.
    // RUN_STOP can still be set. Let the CDC poller finish in that case,
    // even with no DTR or no host. If the resident driver already requested
    // a stop, verify the halt and drain any remaining events below.
    Control = MmioRead32 (TB_USB_DCTL);
    VerifyStop = ((Control & (BIT31 | BIT30)) == 0) &&
                 (MmioRead32 (TB_USB_DEVTEN) == 0) && UsbDataDetached ();
  }
  if (!VerifyStop) {
    if ((mSerial->GetControl == NULL) ||
        (MmioRead32 (TB_USB_DEVTEN) != 0xA07U) ||
        ((MmioRead32 (TB_USB_DCTL) & (BIT31 | BIT30)) != BIT31) ||
        ((MmioRead32 (TB_USB_HS_CTRL) & TB_USB_OVERRIDE) != TB_USB_OVERRIDE)) {
      return L"USB U1 请断开数据线重试";
    }
    if (!DisconnectAndroidCdc ()) {
      // Still running. Return control to the resident driver and permit a
      // physical unplug or another menu attempt. Never guess resource IDs.
      (VOID)UsbSessionOverride (TB_USB_OVERRIDE);
      return L"USB U2 请断开数据线重试";
    }
  }

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  Control = MmioRead32 (TB_USB_DCTL);
  if (!UsbCdcCore () || !UsbDataDetached () || ((Control & BIT30) != 0) ||
      (MmioRead32 (TB_USB_DEVTEN) != (VerifyStop ? 0U : 0xA07U)) ||
      (VerifyStop && !HaltPending && ((Control & BIT31) != 0)) ||
      (!VerifyStop && (((Control & BIT31) == 0) ||
                      ((MmioRead32 (TB_USB_HS_CTRL) & TB_USB_OVERRIDE) != BIT28)))) {
    if (!VerifyStop) {
      (VOID)UsbSessionOverride (TB_USB_OVERRIDE);
    }
    gBS->RestoreTPL (OldTpl);
    return L"USB U3 请断开数据线重试";
  }

  HaltPending = TRUE;
  mSerial = NULL;
  MmioWrite32 (TB_USB_DEVTEN, 0);
  MmioWrite32 (TB_USB_DCTL, Control & ~BIT31);
  MemoryFence ();
  for (Poll = 0; Poll < 2000; Poll++) {
    Pending = MmioRead32 (TB_USB_EVENT_COUNT) & 0xFFFFU;
    if (((Pending & 3U) != 0) || (Pending > 4096U)) {
      Failure = L"USB U5 请断开数据线重启";
      break;
    }
    if (Pending != 0) {
      MmioWrite32 (TB_USB_EVENT_COUNT, Pending);
    }
    if (((MmioRead32 (TB_USB_DSTS) & BIT22) != 0) &&
        ((MmioRead32 (TB_USB_EVENT_COUNT) & 0xFFFFU) == 0) &&
        ((MmioRead32 (TB_USB_DCTL) & (BIT31 | BIT30)) == 0)) {
      // Release only the two CDC overrides, after RUN_STOP is down. The
      // OS will establish its own session using the actual cable state.
      if (UsbSessionOverride (0)) {
        HaltPending = FALSE;
        Failure = NULL;
      } else {
        Failure = L"USB U6 请重试";
      }
      break;
    }
    MicroSecondDelay (100);
  }
  MemoryFence ();
  gBS->RestoreTPL (OldTpl);
  return Failure;
}

/** Request direct Android handoff from the first-stage MenuLauncher in boot_a.
  MENU.EFI runs from ESP-allocated memory; the actual MMU/cache teardown and
  branch into the Android kernel must execute from boot_a's identity-mapped
  FD (same environment as the proven in-FD menu). Publish the request and return.
**/
STATIC
EFI_STATUS
BootAndroidHandoff (
  VOID
  )
{
  UINT64        Entry = 0;
  UINT64        Dtb = TB_HANDOFF->Dtb;
  UINT64        ImageBytes;
  UINTN         Pages;
  EFI_STATUS    Status;
  CONST CHAR16  *UsbError;

  if (!TbAndroidRangesValid (Dtb, TB_HANDOFF->DtbBytes, TB_HANDOFF->InitrdStart, TB_HANDOFF->InitrdEnd)) {
    ShowToastAndWait (L"安卓不可用", UI_COLOR_DANGER, 2500);
    return EFI_NOT_FOUND;
  }
  Status = LoadEspAndroidImage (&Entry, &ImageBytes, &Pages);
  if (EFI_ERROR (Status)) {
    CHAR8 Msg[80];

    AsciiSPrint (Msg, sizeof (Msg), "ANDROID: ANDROID.IMG load failed: %r\r\n", Status);
    SerialPrint (Msg);
    ShowToastAndWait ((Status == EFI_UNSUPPORTED) ? L"Android +0 · 请检查 UEFI" :
                      L"请检查 ANDROID.IMG", UI_COLOR_DANGER, 2500);
    return Status;
  }

  if (!PrepareHandoff (TbReturnAndroid)) {
    gBS->FreePages (TB_ANDROID_LOAD_ADDR, Pages);
    return EFI_ABORTED;
  }
  {
    CHAR8  Msg[192];

    AsciiSPrint (Msg, sizeof (Msg),
      "ANDROID: ENTRY=0x%lx DTB=0x%lx BASE=0x%lx INITRD=0x%lx\r\n",
      Entry, Dtb, (UINT64)TB_ANDROID_LOAD_ADDR, TB_HANDOFF->InitrdStart);
    SerialPrint (Msg);
  }
  UsbError = QuiesceAndroidUsb ();
  if (UsbError != NULL) {
    gBS->FreePages (TB_ANDROID_LOAD_ADDR, Pages);
    ShowToastAndWait (UsbError, UI_COLOR_DANGER, 3000);
    return EFI_DEVICE_ERROR;
  }
  if (TB_REQUEST->Base == TB_ANDROID_LOAD_ADDR) {
    TB_REQUEST->ImageBytes = ImageBytes;
  }
  TB_REQUEST->Entry = Entry;
  TB_REQUEST->Dtb   = Dtb;
  TB_REQUEST->Base  = TB_ANDROID_LOAD_ADDR;
  MemoryFence ();
  TB_REQUEST->Magic = TB_ANDROID_REQ_MAGIC;
  mAndroidHandoffRequested = TRUE;
  CleanupGraphics ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SetChargerConfig (
  IN BOOLEAN  Enable,
  IN BOOLEAN  ShowToast
  )
{
  CHAR8  Line[64];

  if (TbWriteChargerConfig (mBootVolume, Enable)) {
    mChargerEnabled = Enable;
    mChargerConfig  = Enable ? TbCfgChargerOn : TbCfgChargerOff;
    AsciiSPrint (Line, sizeof (Line), "CFG: charger=%u\r\n", Enable ? 1U : 0U);
    SerialPrint (Line);
    if (ShowToast) {
      ShowToastAndWait (
        Enable ? L"关机充电已开启 · 接线进入充电" : L"关机充电已关闭 · 接线自动启动",
        Enable ? UI_COLOR_OK : UI_COLOR_WARN,
        1600
        );
    }
    return EFI_SUCCESS;
  }
  mChargerConfig  = TbReadChargerConfig (mBootVolume);
  mChargerEnabled = (mChargerConfig != TbCfgChargerOff);
  AsciiSPrint (Line, sizeof (Line), "CFG: charger write failed (state=%u)\r\n", (UINT32)mChargerConfig);
  SerialPrint (Line);
  if (ShowToast) {
    ShowToastAndWait (L"写入关机充电设置失败", UI_COLOR_DANGER, 2200);
  }
  return EFI_DEVICE_ERROR;
}

STATIC
EFI_STATUS
ExecuteAction (
  IN TB710FU_MENU_ACTION  Action
  )
{
  switch (Action) {
    case ACTION_BOOT:
      return BootDefaultSystem ();
    case ACTION_ANDROID:
      return BootAndroidHandoff ();
    case ACTION_FASTBOOTD:
      return BootToFastbootd ();
    case ACTION_FASTBOOT:
      return BootToBootloaderFastboot ();
    case ACTION_EDL:
      return BootToEdl ();
    case ACTION_SLOT_INFO:
      ShowSystemInfoModal ();
      return EFI_SUCCESS;
    case ACTION_BACK:
      mUiState.ActivePage = 0;
      mUiState.SelectedIndex = 0;
      return EFI_SUCCESS;
    case ACTION_CDC:
      DoCdcTest ();
      return EFI_SUCCESS;
    case ACTION_TOGGLE_CHARGER:
      return SetChargerConfig (!mChargerEnabled, TRUE);
    case ACTION_REBOOT:
      MenuPsciColdReset ();
      return EFI_SUCCESS;
    case ACTION_SHUTDOWN:
      StopGaugeForReset ();
      QuiesceUsbForReset ();
      gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
      (VOID)MenuSmc4 (0x84000008ULL, 0, 0, 0, NULL);
      return EFI_SUCCESS;
    default:
      return EFI_UNSUPPORTED;
  }
}

STATIC
BOOLEAN
SerialDispatch (
  IN CONST CHAR8  *Command
  )
{
  if ((AsciiStrCmp (Command, "help") == 0) || (AsciiStrCmp (Command, "?") == 0)) {
    SerialPrint ("commands: boot | " TB_TARGET_NAME " | android | charger [on|off] | fastbootd | fastboot | edl | diag | slot | reboot | shutdown | help\r\n");
    return FALSE;
  } else if (AsciiStrCmp (Command, "charger") == 0) {
    CHAR8  Buf[64];
    AsciiSPrint (Buf, sizeof (Buf), "charger: %a (state=%u)\r\n",
                 mChargerEnabled ? "on" : "off", (UINT32)mChargerConfig);
    SerialPrint (Buf);
    return FALSE;
  } else if (AsciiStrCmp (Command, "charger on") == 0) {
    (VOID)SetChargerConfig (TRUE, TRUE);
    return TRUE;
  } else if (AsciiStrCmp (Command, "charger off") == 0) {
    (VOID)SetChargerConfig (FALSE, TRUE);
    return TRUE;
  } else if ((AsciiStrCmp (Command, "boot") == 0) ||
#if TB710FU_MACOS
             (AsciiStrCmp (Command, "xnu") == 0) ||
#endif
             (AsciiStrCmp (Command, TB_TARGET_NAME) == 0)) {
    mSerialRequestedBoot = TRUE;
    return FALSE;
  } else if (AsciiStrCmp (Command, "android") == 0) {
    SerialPrint ("handoff to stock Android...\r\n");
    mSerialRequestedAndroid = TRUE;
    return FALSE;
  } else if (AsciiStrCmp (Command, "fastbootd") == 0) {
    SerialPrint ("writing boot-fastboot BCB (no slot switch)...\r\n");
    (VOID)BootToFastbootd ();
    return TRUE;
  } else if ((AsciiStrCmp (Command, "fastboot") == 0) || (AsciiStrCmp (Command, "bootloader") == 0)) {
    SerialPrint ("entering fastboot...\r\n");
    (VOID)BootToBootloaderFastboot ();
    return TRUE;
  } else if ((AsciiStrCmp (Command, "edl") == 0) || (AsciiStrCmp (Command, "9008") == 0)) {
    SerialPrint ("entering EDL...\r\n");
    (VOID)BootToEdl ();
    return TRUE;
  } else if (AsciiStrCmp (Command, "diag") == 0) {
    DoCdcTest ();
    return TRUE;
  } else if (AsciiStrCmp (Command, "slot") == 0) {
    CHAR8  Buf[96];
    if (mSlotOk) {
      AsciiSPrint (Buf, sizeof (Buf), "slot active=%u ab_parts=%u android=%u\r\n",
                   mSlotInfo.ActiveSlot, mSlotInfo.AbPartitionCount,
                   mAndroidSlotOk ? mAndroidSlot : 0xFFU);
    } else {
      AsciiSPrint (Buf, sizeof (Buf), "slot unavailable\r\n");
    }
    SerialPrint (Buf);
    PrintBootStatus ();
    ShowSystemInfoModal ();
    return TRUE;
  } else if ((AsciiStrCmp (Command, "reboot") == 0) || (AsciiStrCmp (Command, "reset") == 0)) {
    SerialPrint ("rebooting...\r\n");
    MenuPsciColdReset ();
    return TRUE;
  } else if ((AsciiStrCmp (Command, "shutdown") == 0) || (AsciiStrCmp (Command, "poweroff") == 0)) {
    SerialPrint ("shutting down...\r\n");
    (VOID)ExecuteAction (ACTION_SHUTDOWN);
    return TRUE;
  } else if (Command[0] != '\0') {
    SerialPrint ("unknown command; type help\r\n");
  }
  return FALSE;
}

STATIC
VOID
SerialPoll (
  OUT BOOLEAN  *HandledCommand OPTIONAL,
  OUT BOOLEAN  *NeedRedraw OPTIONAL
  )
{
  UINT8  Ch;
  UINTN  Size;

  if (HandledCommand != NULL) {
    *HandledCommand = FALSE;
  }
  if (NeedRedraw != NULL) {
    *NeedRedraw = FALSE;
  }

  if ((mSerial == NULL) || mSerialPolling) {
    return;
  }
  mSerialPolling = TRUE;

  for (;;) {
    Size = 1;
    if (EFI_ERROR (mSerial->Read (mSerial, &Size, &Ch)) || (Size == 0)) {
      break;
    }
    if ((Ch == '\r') || (Ch == '\n')) {
      if (mSerialLineLen > 0) {
        BOOLEAN  Drew;
        mSerialLine[mSerialLineLen] = '\0';
        Drew                        = SerialDispatch ((CHAR8 *)mSerialLine);
        mSerialLineLen              = 0;
        if (HandledCommand != NULL) {
          *HandledCommand = TRUE;
        }
        if (Drew && (NeedRedraw != NULL)) {
          *NeedRedraw = TRUE;
        }
        if (mSerialRequestedBoot || mSerialRequestedAndroid) {
          break;
        }
      }
    } else if ((Ch == 0x08) || (Ch == 0x7F)) {
      if (mSerialLineLen > 0) {
        mSerialLineLen--;
      }
    } else if ((Ch >= 0x20) && (Ch < 0x7F) && (mSerialLineLen + 1 < sizeof (mSerialLine))) {
      mSerialLine[mSerialLineLen++] = Ch;
    }
  }

  mSerialPolling = FALSE;
}

STATIC
VOID
UpdateSelectionVisual (
  IN UINTN  Prev,
  IN UINTN  Next
  )
{
  if (Prev == Next) {
    return;
  }
  mUiState.SelectedIndex = Next;
  if (Prev < 6U) {
    UiRedrawCard (&mSurface, &mUiState, Prev);
  } else {
    UiRedrawTabs (&mSurface, &mUiState);
  }
  if (Next < 6U) {
    UiRedrawCard (&mSurface, &mUiState, Next);
  } else {
    UiRedrawTabs (&mSurface, &mUiState);
  }
}

//
// ------------------------- 主入口 -------------------------
//
#define TB_CHARGER_MODE_ADDR  0x81CE4500ULL
#define TB_CHARGER_MODE_MAGIC 0x4745524843415247ULL  /* "CHARGERG" */

#include "Tb710fuChargerBacklight.h"

// Older menus could leave a request in DDR. It can only hold the picker.
#define TB_MENU_ONCE  ((volatile UINT64 *)(UINTN)(TB_CHARGER_MODE_ADDR + 8U))
#define TB_MENU_ONCE_MAGIC  0x54424D454E553031ULL

STATIC
BOOLEAN
ConsumeMenuRequest (VOID)
{
  BOOLEAN Requested = (TB_MENU_ONCE[0] == TB_MENU_ONCE_MAGIC) &&
                      (TB_MENU_ONCE[1] == ~TB_MENU_ONCE_MAGIC);
  TB_MENU_ONCE[0] = 0;
  TB_MENU_ONCE[1] = 0;
  MemoryFence ();
  return Requested;
}

STATIC
VOID
ChargerFlushFrame (
  IN CONST TB_CHARGE_VIEW *View,
  IN UINT32               PhaseMs
  )
{
  UINTN Pass;
  for (Pass = 0; Pass < 3U; Pass++) {
    UiRenderCharger (&mSurface, View, TRUE, FALSE, PhaseMs);
    MemoryFence ();
    gBS->Stall (20000);
  }
}

STATIC
VOID
ChargerFlushBlack (
  VOID
  )
{
  UINTN  Bytes = (UINTN)mSurface.Stride * (UINTN)mSurface.Height * sizeof (UINT32);
  UINTN  Pass;

  for (Pass = 0; Pass < 3U; Pass++) {
    ZeroMem (mSurface.Fb, Bytes);
    MemoryFence ();
    gBS->Stall (20000);
  }
}

// Only log the failing check, never the contents of the boot parameters.
STATIC
TB_BOOT_INTENT
MenuAblBootIntent (OUT CONST CHAR8 **Failure)
{
  VOID           *Dtb = (VOID *)(UINTN)TB_HANDOFF->Dtb;
  UINT8          *Initrd = (UINT8 *)(UINTN)TB_HANDOFF->InitrdStart;
  INT32          Chosen;
  INT32          Length = 0;
  UINTN          Bytes;
  CONST CHAR8    *Args;
  TB_BOOT_INTENT Config;
  TB_BOOT_INTENT Result;

  if (!TbAndroidRangesValid (TB_HANDOFF->Dtb, TB_HANDOFF->DtbBytes,
                             TB_HANDOFF->InitrdStart, TB_HANDOFF->InitrdEnd)) {
    *Failure = (Dtb == NULL) ? "handoff" : "ranges";
    return TbBootInvalid;
  }
  if (CalculateCrc32 (Dtb, (UINTN)TB_HANDOFF->DtbBytes) != TB_HANDOFF->DtbCrc) {
    *Failure = "dtb_crc";
    return TbBootInvalid;
  }
  if ((FdtCheckHeader (Dtb) != 0) || (FdtTotalSize (Dtb) != TB_HANDOFF->DtbBytes)) {
    *Failure = "fdt";
    return TbBootInvalid;
  }
  Chosen = FdtPathOffset (Dtb, "/chosen");
  if (Chosen < 0) {
    *Failure = "chosen";
    return TbBootInvalid;
  }
  Bytes = (UINTN)(TB_HANDOFF->InitrdEnd - TB_HANDOFF->InitrdStart);
  if (CalculateCrc32 (Initrd, Bytes) != TB_HANDOFF->InitrdCrc) {
    *Failure = "initrd_crc";
    return TbBootInvalid;
  }
  Args = FdtGetProp (Dtb, Chosen, "bootargs", &Length);
  if (((Args == NULL) && (Length != -1)) || ((Args != NULL) && (Length <= 0))) {
    *Failure = "property";
    return TbBootInvalid;
  }
  Config = TbInitrdIntent (Initrd, Bytes);
  if (Config == TbBootInvalid) {
    *Failure = "bootconfig";
    return TbBootInvalid;
  }
  Result = TbAblIntent (Args, (Args == NULL) ? 0 : (UINTN)Length, Config);
  *Failure = (Result == TbBootInvalid) ? "bootargs" : "none";
  return Result;
}

// The installed battery DXE deliberately caches USB input power for the
// top bar. Only a fresh USB_SNS_V_16 measurement can arm off-mode charging.
// Request fresh results on the same physical channel as the DXE.
STATIC
UINT32
MenuUsbMv (VOID)
{
  EFI_STATUS Status;
  UINT16     Raw;
  CHAR8      Line[80];
  STATIC BOOLEAN CheckedReference;

  Status = Tb710fuPmicInitialize ();
  if (!EFI_ERROR (Status) && !CheckedReference) {
    UINT16 Ref = 0;
    EFI_STATUS RefStatus = Adc5ReadChannel (0x01U, TRUE, &Ref);
    CheckedReference = TRUE;
    AsciiSPrint (Line, sizeof (Line), "ENTRY: ADC ref_raw=%u ref_mv=%u error=%u\r\n",
                 Ref, AdcCodeToMicrovolts (Ref) / 1000U, (UINT32)RefStatus);
    SerialPrint (Line);
  }
  if (!EFI_ERROR (Status)) {
    Status = Adc5ReadChannel (ADC5_USB_SNS_V_16, TRUE, &Raw);
  }
  if (EFI_ERROR (Status) || (Raw > 0x70E4U)) {
    AsciiSPrint (Line, sizeof (Line), "ENTRY: VBUS ADC error=%u\r\n",
                 (UINT32)(EFI_ERROR (Status) ? Status : EFI_COMPROMISED_DATA));
    SerialPrint (Line);
    return MAX_UINT32;
  }
  AsciiSPrint (Line, sizeof (Line), "ENTRY: VBUS raw=%u\r\n", Raw);
  SerialPrint (Line);
  return AdcCodeToMicrovolts (Raw) * 16U / 1000U;
}

STATIC
VOID
PrintEntry (
  IN BOOLEAN        Pon,
  IN BOOLEAN        Once,
  IN TB_BOOT_INTENT Intent,
  IN UINT32         UsbMv,
  IN UINT32         TimeoutMs,
  IN CONST CHAR8    *Failure
  )
{
  CHAR8 Line[160];
  AsciiSPrint (Line, sizeof (Line),
               "ENTRY: pon=%u once=%u charger_cfg=%u abl=%u usb_mv=%u valid=%u path=%u timeout_ms=%u fail=%a\r\n",
               Pon, Once, mChargerEnabled ? 1U : 0U, (UINT32)Intent, UsbMv == MAX_UINT32 ? 0U : UsbMv,
               UsbMv != MAX_UINT32, (UINT32)mBootPath, TimeoutMs, Failure);
  SerialPrint (Line);
}

STATIC
VOID
ChargerScreen (
  IN BOOLEAN               On,
  IN CONST TB_CHARGE_VIEW  *View,
  IN UINT32                NowMs
  )
{
  TB_BL_RESULT Result;
  CHAR8        Line[64];

  // Keep the DSI pipeline running. Commit black before extinguishing both
  // strings and paint the current battery frame before restoring light.
  if (On) {
    ChargerFlushFrame (View, NowMs);
  } else {
    ChargerFlushBlack ();
  }
  gBS->Stall (60000);
  Result = TbChargeBacklight (mPanelPower, On);
  AsciiSPrint (Line, sizeof (Line), "CHARGER: backlight on=%u verified=%u rc=%u\r\n",
               (UINT32)On, (UINT32)(Result == TbBlVerified), (UINT32)Result);
  SerialPrint (Line);
  if (On) {
    gBS->Stall (30000);
    ChargerFlushFrame (View, NowMs);
  }
}

/** Reuse the picker's live session. The display timer is page-local, while
    gauge timestamps remain relative to the original startup. */
STATIC
EFI_STATUS
RunUefiChargerUi (VOID)
{
  TB_CHARGE_VIEW View = { .Percent = TB_CHARGE_UNKNOWN };
  BOOLEAN ScreenOn = TRUE;
  BOOLEAN LastPower = FALSE;
  BOOLEAN StartedOn = FALSE;
  TB710FU_KEY_STATE Keys;
  UINT32 Pressed = 0;
  UINT32 Now = GaugeMs ();
  UINT32 Lit;

  ZeroMem (&Keys, sizeof (Keys));
  if ((mKeys == NULL) || EFI_ERROR (mKeys->Poll (mKeys, &Keys)) ||
      Keys.Power || Keys.VolumeUp || Keys.VolumeDown) {
    SerialPrint ("ENTRY: charger canceled at key check\r\n");
    return EFI_SUCCESS;
  }
  if (!TbChargeProgress ().Capacity) {
    SerialPrint ("ENTRY: charger session unavailable, returning to picker\r\n");
    return EFI_SUCCESS;
  }
  TbChargePoll (Now, &View);
  SerialPrint ("CHARGER: off-mode, volume for menu\r\n");
  ChargerScreen (TRUE, &View, Now);
  Lit = GaugeMs ();

  while (TRUE) {
    BOOLEAN Power;
    BOOLEAN Volume;
    gBS->Stall (TbChargeStage () == TbDspReading ? 10000 : 50000);
    Now = GaugeMs ();
    ZeroMem (&Keys, sizeof (Keys));
    if ((mKeys == NULL) || EFI_ERROR (mKeys->Poll (mKeys, &Keys))) {
      // A failed poll is neither a release nor evidence of a long hold.
      ZeroMem (&Keys, sizeof (Keys));
      LastPower = FALSE;
    }
    Power = Keys.Power;
    Volume = Keys.VolumeUp || Keys.VolumeDown;
    if (Power && !LastPower) {
      Pressed = Now;
      StartedOn = ScreenOn;
      if (!ScreenOn) {
        ScreenOn = TRUE;
        Lit = Now;
        ChargerScreen (TRUE, &View, Now);
      }
    }
    if (Volume || (Power && (Now - Pressed >= 2000))) {
      if (!ScreenOn) {
        ChargerScreen (TRUE, &View, Now);
      }
      SerialPrint ("CHARGER: live return to picker\r\n");
      return EFI_SUCCESS;
    }
    if (!Power && LastPower && StartedOn && (Now - Pressed >= 150)) {
      ScreenOn = FALSE;
      ChargerScreen (FALSE, &View, Now);
    }
    LastPower = Power;
    {
      TB_CHARGE_VIEW Next;
      TbChargePoll (Now, &Next);
      if ((TbChargeStage () == TbDspUnavailable) || (TbChargeStage () == TbDspUnsafe)) {
        if (!ScreenOn) {
          ChargerScreen (TRUE, &Next, Now);
        }
        SerialPrint ("CHARGER: ADSP unavailable, manual picker\r\n");
        return EFI_SUCCESS;
      }
      if ((Next.Percent != View.Percent) || (Next.Charging != View.Charging) || (Next.Pd != View.Pd)) {
        CHAR8 Line[80];
        AsciiSPrint (Line, sizeof (Line), "CHARGER: gauge=%u charging=%u pd=%u\r\n",
                     Next.Percent, Next.Charging, Next.Pd);
        SerialPrint (Line);
      }
      if ((Next.PowerSource != View.PowerSource) || (Next.PowerTenths != View.PowerTenths)) {
        CHAR8 Line[80];
        AsciiSPrint (Line, sizeof (Line), "CHARGER: power=%u tenths=%u\r\n",
                     (UINT32)Next.PowerSource, Next.PowerTenths);
        SerialPrint (Line);
      }
      if (Next.Unplugged) {
        ChargerScreen (FALSE, &Next, Now);
        gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
        (VOID)MenuSmc4 (0x84000008ULL, 0, 0, 0, NULL);
        ScreenOn = FALSE;
      }
      if (ScreenOn) {
        BOOLEAN Dirty = (View.Percent != Next.Percent) || (View.Charging != Next.Charging) ||
                        (View.Pd != Next.Pd) || (View.PowerSource != Next.PowerSource) ||
                        (View.PowerTenths != Next.PowerTenths);
        if (Dirty || Next.Charging) {
          UiRenderCharger (&mSurface, &Next, TRUE, !Dirty, Now);
        }
      }
      View = Next;
    }
    if (ScreenOn && !Power && (Now - Lit >= (View.Full ? 5000U : 15000U))) {
      ScreenOn = FALSE;
      ChargerScreen (FALSE, &View, Now);
    }
  }
}

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS           Status;
  UINT32               ElapsedMs;
  UINT64               ChargeStart = 0;
  UINT32               TimeoutMs;
  UINT32               LastSeconds;
  UINT32               BatteryTickMs;
  BOOLEAN              TouchTap;
  INT32                TapX;
  INT32                TapY;
  EDGES                Now;
  BOOLEAN              PendingConfirm;
  BOOLEAN              ChargerPon;
  BOOLEAN              MenuRequested;
  TB_RETURN_STATE      Retry;
  BOOLEAN              RetryAllowed = FALSE;
  BOOLEAN              RepeatedEntry = FALSE;
  BOOLEAN              ProbingUsb = FALSE;
  BOOLEAN              Dimmed = FALSE;
  BOOLEAN              SwallowTouch = FALSE;
  TB_BOOT_INTENT       Intent = TbBootUnspecified;
  CONST CHAR8          *AblFailure = "none";
  UINT32               UsbMv = MAX_UINT32;
  TB710FU_MENU_ACTION  PendingAction;
  BOOLEAN              YesSelected;
  BOOLEAN              DangerConfirm;
  CHAR16               ConfirmTitle[48];
  CHAR16               ConfirmQuestion[128];
  CHAR16               ConfirmDetail[128];

  // A copied MENU.EFI for another RAM size or OS must not start a payload.
  if (TB_HANDOFF->Profile != TB_MENU_PROFILE) {
    return EFI_INCOMPATIBLE_VERSION;
  }
  gBS->LocateProtocol (&gEfiSerialIoProtocolGuid, NULL, (VOID **)&mSerial);
  if (mSerial != NULL) {
    SerialPrint ("\r\n== TB710FU ESP " TB_TARGET_NAME " " TB_RAM_LABEL " GiB (type help) ==\r\n");
  }

  ChargerPon = ((volatile UINT64 *)(UINTN)TB_CHARGER_MODE_ADDR)[0] == TB_CHARGER_MODE_MAGIC;
  mBootVolume = Tb710fuBootVolume ();
  MenuRequested = ConsumeMenuRequest ();
  Retry = TbTakeReturn (mBootVolume);
  if (MenuRequested) {
    Retry = TbReturnPending;  // legacy DDR hold wins over a conflicting request
  }
  if ((Retry != TbReturnIdle) && (Retry != TbReturnAbsent)) {
    MenuRequested = TRUE;
    SerialPrint ("ENTRY: return hold=1\r\n");
  }
  mChargerConfig  = TbReadChargerConfig (mBootVolume);
  mChargerEnabled = (mChargerConfig != TbCfgChargerOff);
  if (mChargerConfig == TbCfgError) {
    MenuRequested = TRUE;
    SerialPrint ("ENTRY: cfg error hold=1\r\n");
  }
  Status = InitGraphics ();
  if (ChargerPon) {
    ((volatile UINT64 *)(UINTN)TB_CHARGER_MODE_ADDR)[0] = 0;
    Intent = MenuAblBootIntent (&AblFailure);
  }
  // Only sample VBUS for off-mode charging when enabled and PON indicates a
  // charger start without an explicit normal-boot intent from ABL. Warm
  // resets (EDL/9008, macOS, Android) and power-key boots leave ChargerPon
  // FALSE and proceed directly to the normal boot path.
  if (!MenuRequested && mChargerEnabled && ChargerPon && (Intent != TbBootNormal)) {
    UsbMv = MenuUsbMv ();
    if ((UsbMv == MAX_UINT32) || (UsbMv < 4000U)) {
      // Reject a transient low while the PC port is being re-enumerated.
      // A positive result here still needs a fresh confirmation at expiry.
      gBS->Stall (60000);
      UsbMv = MenuUsbMv ();
    }
  }
  mBootPath = TbMenuPathWithCharger (mChargerEnabled, ChargerPon, MenuRequested, Intent, UsbMv);
  // Do not race ADSP for ADC5 later. Unknown power cannot authorize an
  // automatic decision. A held, ambiguous or retry boot stays interactive.
  if ((mBootPath == TbMenuChargeWindow) && !TbVbusPresent (UsbMv)) {
    mBootPath = TbMenuHold;
  }
  if (EFI_ERROR (Status)) {
    if ((mChargerEnabled && ChargerPon) || (mBootPath != TbMenuNormal)) {
      return EFI_ABORTED;
    }
    MenuPrepareTargetResetState ();
    return Tb710fuStartTarget (mBootVolume);
  }

  gBS->LocateProtocol (&gTb710fuKeyProtocolGuid, NULL, (VOID **)&mKeys);
  gBS->LocateProtocol (&gTb710fuTouchProtocolGuid, NULL, (VOID **)&mTouch);
  gBS->LocateProtocol (&gTb710fuBatteryProtocolGuid, NULL, (VOID **)&mBattery);
  gBS->LocateProtocol (&gTb710fuPanelPowerProtocolGuid, NULL, (VOID **)&mPanelPower);

  ZeroMem (&mUiState, sizeof (mUiState));
  mGaugeTrace[0] = 0;
  // A consumed retry must never revisit the startup that led to the reset.
  // When off-mode charging is disabled for unattended debugging, skip ADSP
  // startup too so missing or slow ADSP firmware cannot stall auto-boot.
  if (!MenuRequested && mChargerEnabled &&
      ((mBootPath == TbMenuNormal) || (mBootPath == TbMenuChargeWindow)) &&
      !PreparePickerGauge ()) {
    mBootPath = TbMenuHold;
  }
  mTargetTimeout = (INTN)PcdGet16 (PcdMenuTimeoutSeconds);
  RefreshHardwareStatus ();

  {
    TB710FU_KEY_STATE  BootKeys;
    BOOLEAN            ForceMenu = !mTargetReady ||
                                   Tb710fuHoldForAndroid (&mSlotInfo.Boot[TB710FU_SLOT_A]);

    // A charging timeout can only enter the charger. A missing image or an
    // unconfirmed slot must never turn a charging timeout into an OS boot.
    mUiState.ActivePage    = 0;
    mUiState.SelectedIndex = 0;
    ZeroMem (&BootKeys, sizeof (BootKeys));
    if ((mKeys != NULL) && !EFI_ERROR (mKeys->Poll (mKeys, &BootKeys))) {
      ForceMenu = ForceMenu || BootKeys.VolumeUp || BootKeys.VolumeDown;
      RetryAllowed = !BootKeys.Power && !BootKeys.VolumeUp && !BootKeys.VolumeDown &&
                     mAndroidSlotOk && (mSlotInfo.Boot[TB710FU_SLOT_A].Matches == 1) &&
                     mSlotInfo.Boot[TB710FU_SLOT_A].Active &&
                     !Tb710fuHoldForAndroid (&mSlotInfo.Boot[TB710FU_SLOT_A]);
    } else {
      ZeroMem (&BootKeys, sizeof (BootKeys));
    }
    if ((mBootPath == TbMenuChargeWindow) &&
        (BootKeys.Power || BootKeys.VolumeUp || BootKeys.VolumeDown)) {
      mBootPath = TbMenuHold;
      mWaitKeyRelease = TRUE;
    }
    TimeoutMs = (ForceMenu || (mTargetTimeout <= 0)) ? 0 :
                (UINT32)MIN (MAX (mTargetTimeout, 3), 3600) * 1000U;
  }
  if (mBootPath != TbMenuNormal) {
    TimeoutMs = (mBootPath == TbMenuChargeWindow) ? TB_CHARGE_WINDOW_MS : 0;
  }
  PrintEntry (ChargerPon, MenuRequested, Intent, UsbMv, TimeoutMs, AblFailure);

  ElapsedMs            = 0U;
  BatteryTickMs        = 0U;
  LastSeconds          = TimeoutLeft (ElapsedMs, TimeoutMs);
  PendingConfirm       = FALSE;
  PendingAction        = ACTION_BOOT;
  YesSelected          = FALSE;
  DangerConfirm        = FALSE;
  mSerialRequestedBoot = FALSE;
  mSerialRequestedAndroid = FALSE;
  mAndroidHandoffRequested = FALSE;

  if ((Retry == TbReturnAndroid) || (Retry == TbReturnTarget)) {
    // Already consumed and verified idle. No ADSP start, timer or second
    // reset on this boot, even if the cable remains attached or EFI returns.
    if (RetryAllowed) {
      if (Retry == TbReturnAndroid) {
        SerialPrint ("ENTRY: retry android\r\n");
        (VOID)BootAndroidHandoff ();
        if (mAndroidHandoffRequested) {
          return EFI_SUCCESS;
        }
      } else {
        SerialPrint ("ENTRY: retry " TB_TARGET_NAME "\r\n");
        (VOID)BootDefaultSystem ();
      }
    } else {
      SerialPrint ("ENTRY: retry canceled by key or slot guard\r\n");
    }
    mWaitKeyRelease = TRUE;
    mWaitTouchRelease = TRUE;
  }
  FullRedraw (LastSeconds);
  ResetInputLatch ();
  if (mGaugeTrace[0] != 0) {
    CHAR8 Trace[96];
    AsciiSPrint (Trace, sizeof (Trace), "ADSP: picker visible_ms=%u timeout_ms=%u\r\n",
                 GaugeMs (), TimeoutMs);
    SerialPrint (Trace);
  }
  if (mBootPath == TbMenuChargeWindow) {
    ChargeStart = GetPerformanceCounter ();
  }

  while (TRUE) {
    BOOLEAN  TriggerAction = FALSE;

    PollEdges (&Now, &TouchTap, &TapX, &TapY);

    if ((mBootPath != TbMenuNormal) &&
        (Now.Power || Now.VolumeUp || Now.VolumeDown || mTouchDownLatch || TouchTap)) {
      // Consume the gesture that cancels charging, including a held contact.
      // Its release must not launch the selected OS or a maintenance action.
      if (mBootPath == TbMenuChargeWindow) {
        mBootPath = TbMenuHold;
        TimeoutMs = 0;
        LastSeconds = MAX_UINT32;
        mUiState.SecondsLeft = LastSeconds;
        UiRedrawTopBar (&mSurface, &mUiState);
        SerialPrint ("ENTRY: input canceled charge\r\n");
        mWaitKeyRelease = Now.Power || Now.VolumeUp || Now.VolumeDown;
        mWaitTouchRelease = mTouchDownLatch;
        mTouchDownLatch = FALSE;
        mLastEdges = Now;
        ElapsedMs = 0;
        continue;
      }
      ElapsedMs = 0;
      if (Dimmed) {
        mPanelPower->SetBrightness (mPanelPower, 1400U);
        Dimmed = FALSE;
        // The wake key must not confirm an OS, shutdown or maintenance.
        mLastEdges = Now;
        SwallowTouch = mTouchDownLatch;
        continue;
      }
    }
    if (SwallowTouch && TouchTap) {
      SwallowTouch = FALSE;
      continue;
    }

    if (!PendingConfirm) {
      UINTN  NavCount = (mUiState.ActivePage == 0) ? 6U : 7U;

      // 音量下：顺移焦点
      if (RisingEdge (Now.VolumeDown, mLastEdges.VolumeDown)) {
        UINTN  Prev = mUiState.SelectedIndex;
        UINTN  Next = (Prev + 1U) % NavCount;
        if (TimeoutMs != 0U) {
          TimeoutMs            = 0U;
          ElapsedMs            = 0U;
          LastSeconds          = 0xFFFFFFFFU;
          mUiState.SecondsLeft = 0xFFFFFFFFU;
          UiRedrawTopBar (&mSurface, &mUiState);
        }
        UpdateSelectionVisual (Prev, Next);
      }

      // 音量上：逆移焦点
      if (RisingEdge (Now.VolumeUp, mLastEdges.VolumeUp)) {
        UINTN  Prev = mUiState.SelectedIndex;
        UINTN  Next = (Prev == 0U) ? (NavCount - 1U) : (Prev - 1U);
        if (TimeoutMs != 0U) {
          TimeoutMs            = 0U;
          ElapsedMs            = 0U;
          LastSeconds          = 0xFFFFFFFFU;
          mUiState.SecondsLeft = 0xFFFFFFFFU;
          UiRedrawTopBar (&mSurface, &mUiState);
        }
        UpdateSelectionVisual (Prev, Next);
      }

      // 触控点击：先测顶部页签，再测 6 张卡片
      if (TouchTap) {
        TB710FU_UI_RECT  Tab0;
        TB710FU_UI_RECT  Tab1;
        UINTN            HitIdx = 6U;
        UINTN            Idx;

        if (TimeoutMs != 0U) {
          TimeoutMs            = 0U;
          ElapsedMs            = 0U;
          LastSeconds          = 0xFFFFFFFFU;
          mUiState.SecondsLeft = 0xFFFFFFFFU;
          UiRedrawTopBar (&mSurface, &mUiState);
        }

        UiGetTabRect (&mSurface, 0, &Tab0);
        UiGetTabRect (&mSurface, 1, &Tab1);
        if (UiRectContains (&Tab0, TapX, TapY)) {
          if (mUiState.ActivePage != 0) {
            mUiState.ActivePage    = 0;
            mUiState.SelectedIndex = 0;
            FullRedraw (0xFFFFFFFFU);
          }
        } else if (UiRectContains (&Tab1, TapX, TapY)) {
          if (mUiState.ActivePage != 1) {
            mUiState.ActivePage    = 1;
            mUiState.SelectedIndex = 0;
            FullRedraw (0xFFFFFFFFU);
          }
        } else {
          for (Idx = 0; Idx < 6U; Idx++) {
            TB710FU_UI_RECT  CardR;
            UiGetCardRect (&mSurface, Idx, &CardR);
            if (UiRectContains (&CardR, TapX, TapY)) {
              HitIdx = Idx;
              break;
            }
          }
          if (HitIdx < 6U) {
            if (HitIdx != mUiState.SelectedIndex) {
              UpdateSelectionVisual (mUiState.SelectedIndex, HitIdx);
            } else {
              TriggerAction = TRUE;  // 再次点击当前选中卡片确认执行
            }
          }
        }
      }

      if (RisingEdge (Now.Power, mLastEdges.Power)) {
        if (TimeoutMs != 0U) {
          TimeoutMs   = 0U;
          ElapsedMs   = 0U;
          LastSeconds = 0xFFFFFFFFU;
        }
        TriggerAction = TRUE;
      }

      if (TriggerAction) {
        // 第 1 页聚焦顶部“返回启动菜单”标签时切回主菜单
        if ((mUiState.ActivePage == 1) && (mUiState.SelectedIndex == 6U)) {
          mUiState.ActivePage    = 0;
          mUiState.SelectedIndex = 0;
          FullRedraw (0xFFFFFFFFU);
          mLastEdges = Now;
          continue;
        }

        PendingAction = GetCardAction (mUiState.ActivePage, mUiState.SelectedIndex);
        if (!mUiState.Cards[mUiState.SelectedIndex].Available) {
          ShowToastAndWait (L"不可用，请检查启动项", UI_COLOR_WARN, 1800);
          RefreshHardwareStatus ();
          FullRedraw (0xFFFFFFFFU);
          continue;
        }

        if (PendingAction == ACTION_OPEN_TOOLS) {
          mUiState.ActivePage    = 1;
          mUiState.SelectedIndex = 0;
          FullRedraw (0xFFFFFFFFU);
          mLastEdges = Now;
          continue;
        }

        if ((PendingAction == ACTION_EDL) ||
            (PendingAction == ACTION_SHUTDOWN))
        {
          if (PendingAction == ACTION_EDL) {
            UnicodeSPrint (ConfirmTitle, sizeof (ConfirmTitle), L"进入 EDL 9008");
            UnicodeSPrint (ConfirmQuestion, sizeof (ConfirmQuestion),
                           L"确定置位高通紧急下载模式并重启？");
            UnicodeSPrint (ConfirmDetail, sizeof (ConfirmDetail),
                           L"进入 9008 后屏幕将黑屏，可通过电脑刷机或长按电源键退出。");
            DangerConfirm = TRUE;
          } else {
            UnicodeSPrint (ConfirmTitle, sizeof (ConfirmTitle), L"关闭设备");
            UnicodeSPrint (ConfirmQuestion, sizeof (ConfirmQuestion), L"确定立即断电关机？");
            UnicodeSPrint (ConfirmDetail, sizeof (ConfirmDetail), L"关机后需长按电源键重新开机。");
            DangerConfirm = TRUE;
          }

          PendingConfirm = TRUE;
          YesSelected    = FALSE;
          FullRedraw (0xFFFFFFFFU);
          UiRenderConfirm (&mSurface, ConfirmTitle, ConfirmQuestion, ConfirmDetail, DangerConfirm, YesSelected);
          ResetInputLatch ();
        } else {
          Status = ExecuteAction (PendingAction);
          if (mAndroidHandoffRequested) {
            return EFI_SUCCESS;
          }
          if (EFI_ERROR (Status)) {
            TimeoutMs   = 0U;
            LastSeconds = 0xFFFFFFFFU;
          }
          RefreshHardwareStatus ();
          FullRedraw (0xFFFFFFFFU);
        }
      }
    } else {
      // 确认弹窗交互（精确命中按钮，点击弹窗外部直接取消）
      BOOLEAN  ConfirmCommit = FALSE;
      BOOLEAN  CancelDismiss = FALSE;

      if (RisingEdge (Now.VolumeUp, mLastEdges.VolumeUp) ||
          RisingEdge (Now.VolumeDown, mLastEdges.VolumeDown))
      {
        YesSelected = !YesSelected;
        FullRedraw (0xFFFFFFFFU);
        UiRenderConfirm (&mSurface, ConfirmTitle, ConfirmQuestion, ConfirmDetail, DangerConfirm, YesSelected);
      }

      if (TouchTap) {
        TB710FU_UI_RECT  BoxR;
        TB710FU_UI_RECT  BtnNo;
        TB710FU_UI_RECT  BtnYes;

        UiGetConfirmBoxRect (&mSurface, &BoxR);
        UiGetConfirmButtonRect (&mSurface, FALSE, &BtnNo);
        UiGetConfirmButtonRect (&mSurface, TRUE, &BtnYes);

        if (UiRectContains (&BtnYes, TapX, TapY)) {
          YesSelected   = TRUE;
          ConfirmCommit = TRUE;
        } else if (UiRectContains (&BtnNo, TapX, TapY)) {
          YesSelected   = FALSE;
          ConfirmCommit = TRUE;
        } else if (!UiRectContains (&BoxR, TapX, TapY)) {
          CancelDismiss = TRUE;
        }
      }

      if (RisingEdge (Now.Power, mLastEdges.Power)) {
        ConfirmCommit = TRUE;
      }

      if (CancelDismiss) {
        PendingConfirm = FALSE;
        FullRedraw (0xFFFFFFFFU);
        ResetInputLatch ();
      } else if (ConfirmCommit) {
        PendingConfirm = FALSE;
        if (YesSelected) {
          FullRedraw (0xFFFFFFFFU);
          Status = ExecuteAction (PendingAction);
          if (mAndroidHandoffRequested) {
            return EFI_SUCCESS;
          }
          if (EFI_ERROR (Status)) {
            TimeoutMs   = 0U;
            LastSeconds = 0xFFFFFFFFU;
          }
        }
        RefreshHardwareStatus ();
        FullRedraw (0xFFFFFFFFU);
        ResetInputLatch ();
      }
    }

    mLastEdges = Now;

    // 串口非阻塞命令轮询
    {
      BOOLEAN  SerialActive = FALSE;
      BOOLEAN  NeedRedraw   = FALSE;
      if (!PendingConfirm) {
        SerialPoll (&SerialActive, &NeedRedraw);
      }
      if ((mBootPath != TbMenuNormal) &&
          (SerialActive || ((mBootPath == TbMenuChargeWindow) && (mSerialLineLen != 0)))) {
        mBootPath = TbMenuHold;
        ElapsedMs = 0;
        SerialActive = TRUE;
        if (Dimmed) {
          mPanelPower->SetBrightness (mPanelPower, 1400U);
          Dimmed = FALSE;
        }
      }
      if (mSerialRequestedBoot) {
        mSerialRequestedBoot = FALSE;
        (VOID)BootDefaultSystem ();
        NeedRedraw = TRUE;
      }
      if (mSerialRequestedAndroid) {
        mSerialRequestedAndroid = FALSE;
        (VOID)BootAndroidHandoff ();
        NeedRedraw = TRUE;
      }
      if (mAndroidHandoffRequested) {
        return EFI_SUCCESS;
      }
      if (SerialActive && (TimeoutMs != 0U)) {
        TimeoutMs            = 0U;
        ElapsedMs            = 0U;
        LastSeconds          = 0xFFFFFFFFU;
        mUiState.SecondsLeft = 0xFFFFFFFFU;
        if (!PendingConfirm && !NeedRedraw) {
          UiRedrawTopBar (&mSurface, &mUiState);
        }
      }
      if (NeedRedraw && !PendingConfirm) {
        RefreshHardwareStatus ();
        FullRedraw (LastSeconds);
      }
    }

    gBS->Stall (10000);   // 10 ms
    // Count only the three seconds AFTER the picker first became usable.
    // The board uses the upward-counting ArmArchTimerLib counter.
    if ((mBootPath == TbMenuChargeWindow) && (TimeoutMs != 0U)) {
      ElapsedMs = (UINT32)(GetTimeInNanoSecond (GetPerformanceCounter () - ChargeStart) / 1000000U);
    } else {
      ElapsedMs += 10U;
    }
    BatteryTickMs += 10U;

    if (!RepeatedEntry &&
               (((mBootPath == TbMenuChargeWindow) ? ElapsedMs : BatteryTickMs) >= 1500U)) {
      PrintEntry (ChargerPon, MenuRequested, Intent, UsbMv, TimeoutMs, AblFailure);
      RepeatedEntry = TRUE;
    }
    if (!PendingConfirm && (TimeoutMs != 0U) && (ElapsedMs >= TimeoutMs)) {
      BOOLEAN Online = FALSE;
      if (mBootPath == TbMenuChargeWindow) {
        TB_USB_PROBE Probe = TbChargeProbeUsb (!ProbingUsb);
        ProbingUsb = TRUE;
        // Keep polling buttons, touch, serial and GLINK during a bounded
        // fresh query. No ADC access or second ADSP boot on this path.
        if (((Probe == TbUsbRequested) || (Probe == TbUsbWaiting)) &&
            (ElapsedMs - TimeoutMs < TB_CHARGE_PROBE_MS)) {
          (VOID)PollPickerGauge ();
          continue;
        }
        Online = (Probe == TbUsbPresent) && (ElapsedMs - TimeoutMs < TB_CHARGE_PROBE_MS);
        SerialPrint (Online ? "ENTRY: fresh USB online\r\n" : "ENTRY: USB unconfirmed\r\n");
      }
      TimeoutMs = 0U;
      LastSeconds = MAX_UINT32;
      if (mBootPath == TbMenuChargeWindow) {
        UINT32  Control;
        BOOLEAN Busy;

        // Recheck inputs after the reply, including unconsumed serial bytes.
        Busy = !PollEdges (&Now, &TouchTap, &TapX, &TapY) ||
               Now.Power || Now.VolumeUp || Now.VolumeDown || mTouchDownLatch || TouchTap ||
               ((mSerial != NULL) && (mSerial->GetControl != NULL) &&
                !EFI_ERROR (mSerial->GetControl (mSerial, &Control)) &&
                ((Control & EFI_SERIAL_INPUT_BUFFER_EMPTY) == 0));
        if (Busy || !Online || !TbVbusPresent (UsbMv)) {
          mBootPath = TbMenuHold;
        }
        PrintEntry (ChargerPon, MenuRequested, Intent, UsbMv, 0, AblFailure);
        if (mBootPath == TbMenuChargeWindow) {
          mBootPath = TbMenuHold;
          Status = RunUefiChargerUi ();
          UiReleaseCharger ();
          mWaitKeyRelease = TRUE;
          mWaitTouchRelease = TRUE;
          if (EFI_ERROR (Status)) {
            return Status;
          }
        } else {
          mWaitKeyRelease = Now.Power || Now.VolumeUp || Now.VolumeDown;
          mWaitTouchRelease = mTouchDownLatch;
          SerialPrint ("ENTRY: charge canceled at recheck\r\n");
        }
        ElapsedMs = 0;
      } else if (mBootPath == TbMenuNormal) {
        DEBUG ((DEBUG_INFO, "Tb710fuMenu: timeout -> %a\n", TB_TARGET_NAME));
        (VOID)BootDefaultSystem ();
      }
      RefreshHardwareStatus ();
      FullRedraw (LastSeconds);
      ResetInputLatch ();
    }

    if ((mBootPath == TbMenuHold) && !Dimmed && (mPanelPower != NULL) &&
        (ElapsedMs >= TB_CHARGE_DIM_MS) && !PendingConfirm) {
      // Missing telemetry must not cause a boot, a shutdown or a bright
      // unattended display on a low battery. The next key only wakes it.
      Dimmed = !EFI_ERROR (mPanelPower->SetBrightness (mPanelPower, 96U));
      ElapsedMs = 0;
    }

    // Keep the link serviced even behind a confirmation dialog.
    BOOLEAN GaugeChanged = PollPickerGauge ();
    if (!PendingConfirm) {
      UINT32   CurSec   = TimeoutLeft (ElapsedMs, TimeoutMs);
      BOOLEAN  TopDirty = GaugeChanged;

      if (CurSec != LastSeconds) {
        LastSeconds          = CurSec;
        mUiState.SecondsLeft = CurSec;
        TopDirty             = TRUE;
      }
      if (BatteryTickMs >= 5000U) {
        BatteryTickMs = 0U;
        if (!GaugeSession ()) {
          RefreshPickerBattery ();
          TopDirty = TRUE;
        }
      }
      if (TopDirty) {
        UiRedrawTopBar (&mSurface, &mUiState);
      }
    }
  }
}
