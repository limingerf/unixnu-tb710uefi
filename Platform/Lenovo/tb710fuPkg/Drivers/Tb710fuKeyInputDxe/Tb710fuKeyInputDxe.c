/** @file
  TB710FU 物理按键 DXE（SPMI 只读采样 → 按键协议 + SimpleTextIn）。

  硬件事实（均有来源，见 docs/硬件事实.md）：
    - PMK8550 SID 0，PON 状态外设基址 0x1300：
        bit7 = 电源键，bit6 = resin（本板接音量下）。
    - PM8550 SID 1，GPIO6 外设 0x008D（0x88 + 6 - 1）：
        bit0 = 音量上，低有效（DTS 标注 GPIO_ACTIVE_LOW）。
    - 只做观测者读，任何写 PMIC 配置的行为都不在本驱动中。

  行为：
    - 16ms 采样、20ms 去抖；
    - 长按 700ms 后每 120ms 续发一次（音量连续滚动）；
    - UEFI 侧映射：电源 → 回车，音量上 → SCAN_UP，音量下 → SCAN_DOWN；
    - SPMI 不可用或连续 50 次采样失败时停止采样，但驱动仍返回成功，
      保证固件能继续启动到菜单（菜单会提示“按键不可用”）。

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
#include <Protocol/DevicePath.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextInEx.h>

#include "Library/Tb710fuPmicLib.h"
#include "Protocol/Tb710fuKey.h"
#include "Tb710fuBoard.h"

#define SAMPLE_INTERVAL_US      16000U
#define DEBOUNCE_SAMPLES        2U
#define REPEAT_DELAY_US         700000U
#define REPEAT_INTERVAL_US      120000U
#define MAX_FAILED_SAMPLES      50U

//
// 厂商设备路径节点：Type 0x03 (Hardware), SubType 0x05 (Vendor)
//
#pragma pack(1)
typedef struct {
  UINT8   Type;
  UINT8   SubType;
  UINT8   Length[2];
  EFI_GUID Guid;
} TB710FU_VENDOR_PATH_NODE;
#pragma pack()

STATIC
VOID
EFIAPI
NoopNotify (
  IN EFI_EVENT Event,
  IN VOID      *Context
  )
{
  // 事件只用于唤醒 WaitForEvent，不需要动作
}

STATIC EFI_GUID  mVendorGuid = { 0xEFCE7BDE, 0xD696, 0x493A, { 0x95, 0x12, 0x0F, 0xC1, 0xA0, 0xC7, 0x91, 0x11 } };

STATIC TB710FU_KEY_PROTOCOL     mKeyProtocol;
STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL     mSimpleTextIn;
STATIC EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  mSimpleTextInEx;
STATIC EFI_EVENT                mPollTimer;
STATIC EFI_EVENT                mWaitEvent;
STATIC TB710FU_KEY_STATE        mState;
STATIC TB710FU_KEY_STATE        mRawStable;
STATIC UINTN                    mStableCount;
STATIC UINT32                   mSequence;
STATIC BOOLEAN                  mSamplingActive;

//
// 按键队列：把边沿放进小环形缓冲，供 SimpleTextIn 的 WaitForKey 消费。
//
#define KEY_QUEUE_DEPTH  8
STATIC EFI_KEY_DATA  mKeyQueue[KEY_QUEUE_DEPTH];
STATIC UINTN         mKeyQueueHead;
STATIC UINTN         mKeyQueueTail;

/**
  把一次按键事件压入队列并触发 WaitForKey 事件。
**/
STATIC
VOID
QueueKey (
  IN UINT16 ScanCode,
  IN CHAR16 UnicodeChar
  )
{
  UINTN Slot;

  Slot = (mKeyQueueHead + 1) % KEY_QUEUE_DEPTH;
  if (Slot == mKeyQueueTail) {
    return;  // 队列满，丢弃最旧事件由消费者负责
  }

  mKeyQueue[mKeyQueueHead].Key.ScanCode    = ScanCode;
  mKeyQueue[mKeyQueueHead].Key.UnicodeChar = UnicodeChar;
  mKeyQueueHead = Slot;

  if (mWaitEvent != NULL) {
    gBS->SignalEvent (mWaitEvent);
  }
}

STATIC
BOOLEAN
PopKey (
  OUT EFI_KEY_DATA *KeyData
  )
{
  if (mKeyQueueTail == mKeyQueueHead) {
    return FALSE;
  }

  CopyMem (KeyData, &mKeyQueue[mKeyQueueTail], sizeof (*KeyData));
  mKeyQueueTail = (mKeyQueueTail + 1) % KEY_QUEUE_DEPTH;
  return TRUE;
}

/**
  读一次 PMIC，得到原始按键电平。
**/
STATIC
EFI_STATUS
SampleHardware (
  OUT BOOLEAN *Power,
  OUT BOOLEAN *VolumeUp,
  OUT BOOLEAN *VolumeDown
  )
{
  EFI_STATUS Status;
  UINT8      PonStatus;
  UINT8      Gpio6;

  Status = Tb710fuPmicRead8 ((UINT8)PcdGet8 (PcdPmk8550PonSid), (UINT16)PcdGet16 (PcdPmk8550PonPeripheral), &PonStatus);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Tb710fuPmicRead8 ((UINT8)PcdGet8 (PcdPm8550GpioSid), (UINT16)PcdGet16 (PcdPm8550VolumeUpPeripheral), &Gpio6);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  *Power      = ((PonStatus & (1U << TB710FU_PON_STATUS_POWER_BIT)) != 0);
  *VolumeDown = ((PonStatus & (1U << TB710FU_PON_STATUS_RESIN_BIT)) != 0);
  // 音量上低有效：bit0 == 0 表示按下
  *VolumeUp   = ((Gpio6 & (1U << TB710FU_GPIO6_VOLUP_BIT)) == 0);

  return EFI_SUCCESS;
}

/**
  把稳定电平转换成按键事件（边沿触发 + 长按续发）。

  计时单位是“轮询次数”：定时器固定 16ms，因此
    去抖 2 次 ≈ 32ms、长按判定 44 次 ≈ 700ms、续发 8 次 ≈ 128ms。
  这比依赖性能计数器频率更稳，也便于在宿主测试里复现。
**/
#define REPEAT_DELAY_POLLS     44U
#define REPEAT_INTERVAL_POLLS  8U

STATIC
VOID
HandleEdges (
  IN CONST TB710FU_KEY_STATE *Now
  )
{
  STATIC UINTN PowerHeld   = 0;
  STATIC UINTN PowerNext   = 0;
  STATIC UINTN VolUpHeld   = 0;
  STATIC UINTN VolUpNext   = 0;
  STATIC UINTN VolDownHeld = 0;
  STATIC UINTN VolDownNext = 0;

  if (Now->Power) {
    if (PowerHeld == 0) {
      PowerNext = REPEAT_DELAY_POLLS;
      QueueKey (0, CHAR_CARRIAGE_RETURN);
    } else if (--PowerNext == 0) {
      PowerNext = REPEAT_INTERVAL_POLLS;
      QueueKey (0, CHAR_CARRIAGE_RETURN);
    }
    PowerHeld++;
  } else {
    PowerHeld = 0;
  }

  if (Now->VolumeUp) {
    if (VolUpHeld == 0) {
      VolUpNext = REPEAT_DELAY_POLLS;
      QueueKey (SCAN_UP, 0);
    } else if (--VolUpNext == 0) {
      VolUpNext = REPEAT_INTERVAL_POLLS;
      QueueKey (SCAN_UP, 0);
    }
    VolUpHeld++;
  } else {
    VolUpHeld = 0;
  }

  if (Now->VolumeDown) {
    if (VolDownHeld == 0) {
      VolDownNext = REPEAT_DELAY_POLLS;
      QueueKey (SCAN_DOWN, 0);
    } else if (--VolDownNext == 0) {
      VolDownNext = REPEAT_INTERVAL_POLLS;
      QueueKey (SCAN_DOWN, 0);
    }
    VolDownHeld++;
  } else {
    VolDownHeld = 0;
  }
}

/**
  定时采样回调。
**/
STATIC
VOID
EFIAPI
PollKeys (
  IN EFI_EVENT Event,
  IN VOID     *Context
  )
{
  EFI_STATUS       Status;
  BOOLEAN          Power;
  BOOLEAN          VolumeUp;
  BOOLEAN          VolumeDown;
  BOOLEAN          Changed;
  TB710FU_KEY_STATE Raw;
  STATIC UINTN     FailedSamples = 0;

  if (!mSamplingActive) {
    return;
  }

  Status = SampleHardware (&Power, &VolumeUp, &VolumeDown);
  if (EFI_ERROR (Status)) {
    FailedSamples++;
    if (FailedSamples >= MAX_FAILED_SAMPLES) {
      mSamplingActive = FALSE;
      DEBUG ((DEBUG_WARN, "Tb710fuKey: 连续 %u 次采样失败，停止按键采样\n", MAX_FAILED_SAMPLES));
    }
    return;
  }
  FailedSamples = 0;

  ZeroMem (&Raw, sizeof (Raw));
  Raw.Power      = Power;
  Raw.VolumeUp   = VolumeUp;
  Raw.VolumeDown = VolumeDown;

  Changed = ((Raw.Power != mRawStable.Power) ||
             (Raw.VolumeUp != mRawStable.VolumeUp) ||
             (Raw.VolumeDown != mRawStable.VolumeDown));

  if (Changed) {
    mStableCount = 0;
    mRawStable   = Raw;
    return;
  }

  if (mStableCount < DEBOUNCE_SAMPLES) {
    mStableCount++;
    return;
  }

  if ((Raw.Power != mState.Power) ||
      (Raw.VolumeUp != mState.VolumeUp) ||
      (Raw.VolumeDown != mState.VolumeDown))
  {
    mState.Power      = Raw.Power;
    mState.VolumeUp   = Raw.VolumeUp;
    mState.VolumeDown = Raw.VolumeDown;
    mSequence++;
    if (mState.Power || mState.VolumeUp || mState.VolumeDown) {
      HandleEdges (&mState);
    }
  } else if (mState.Power || mState.VolumeUp || mState.VolumeDown) {
    HandleEdges (&mState);
  }
}

STATIC
EFI_STATUS
EFIAPI
KeyProtocolPoll (
  IN  TB710FU_KEY_PROTOCOL *This,
  OUT TB710FU_KEY_STATE    *State
  )
{
  if (State == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (!mSamplingActive) {
    return EFI_NOT_READY;
  }

  CopyMem (State, &mState, sizeof (*State));
  return EFI_SUCCESS;
}

//
// ------------------------ SimpleTextIn / Ex ------------------------
//

STATIC
EFI_STATUS
EFIAPI
TextInReset (
  IN EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  IN BOOLEAN                         ExtendedVerification
  )
{
  mKeyQueueHead = 0;
  mKeyQueueTail = 0;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
TextInReadKeyStroke (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This,
  OUT EFI_INPUT_KEY                  *Key
  )
{
  EFI_KEY_DATA KeyData;

  if (!PopKey (&KeyData)) {
    return EFI_NOT_READY;
  }

  CopyMem (Key, &KeyData.Key, sizeof (*Key));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
TextInExReset (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *This,
  IN BOOLEAN                           ExtendedVerification
  )
{
  mKeyQueueHead = 0;
  mKeyQueueTail = 0;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
TextInExReadKeyStrokeEx (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *This,
  OUT EFI_KEY_DATA                      *KeyData
  )
{
  return PopKey (KeyData) ? EFI_SUCCESS : EFI_NOT_READY;
}

STATIC
EFI_STATUS
EFIAPI
TextInExSetState (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *This,
  IN EFI_KEY_TOGGLE_STATE              *KeyToggleState
  )
{
  return (KeyToggleState == NULL) ? EFI_INVALID_PARAMETER : EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
TextInExRegisterNotify (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN  EFI_KEY_DATA                       *KeyData,
  IN  EFI_KEY_NOTIFY_FUNCTION            KeyNotificationFunction,
  OUT VOID                               **NotifyHandle
  )
{
  return EFI_UNSUPPORTED;
}

STATIC
EFI_STATUS
EFIAPI
TextInExUnregisterNotify (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *This,
  IN VOID                              *NotificationHandle
  )
{
  return EFI_UNSUPPORTED;
}

/**
  构造一个含厂商 GUID 的设备路径缓冲区。
**/
STATIC
VOID *
BuildDevicePath (
  )
{
  TB710FU_VENDOR_PATH_NODE  *Node;
  UINT8                     *Path;

  Path = AllocateZeroPool (sizeof (TB710FU_VENDOR_PATH_NODE) + sizeof (EFI_DEVICE_PATH_PROTOCOL));
  if (Path == NULL) {
    return NULL;
  }

  Node        = (TB710FU_VENDOR_PATH_NODE *)Path;
  Node->Type    = 0x03;   // Hardware
  Node->SubType = 0x05;   // Vendor
  WriteUnaligned16 ((UINT16 *)&Node->Length[0], (UINT16)(sizeof (TB710FU_VENDOR_PATH_NODE) + 4));
  CopyGuid (&Node->Guid, &mVendorGuid);

  // 尾部放 End of Device Path (0x7F,0xFF,0x04,0x00)
  Path[sizeof (TB710FU_VENDOR_PATH_NODE)]     = 0x7F;
  Path[sizeof (TB710FU_VENDOR_PATH_NODE) + 1] = 0xFF;
  Path[sizeof (TB710FU_VENDOR_PATH_NODE) + 2] = 0x04;
  Path[sizeof (TB710FU_VENDOR_PATH_NODE) + 3] = 0x00;

  return Path;
}

EFI_STATUS
EFIAPI
InitializeTb710fuKeys (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  VOID        *DevicePath;

  ZeroMem (&mState, sizeof (mState));
  ZeroMem (&mRawStable, sizeof (mRawStable));

  mKeyProtocol.Poll           = KeyProtocolPoll;
  mKeyProtocol.PollIntervalMs = SAMPLE_INTERVAL_US / 1000;

  mSimpleTextIn.Reset        = TextInReset;
  mSimpleTextIn.ReadKeyStroke = TextInReadKeyStroke;
  mSimpleTextInEx.Reset      = TextInExReset;
  mSimpleTextInEx.ReadKeyStrokeEx = TextInExReadKeyStrokeEx;
  mSimpleTextInEx.SetState   = TextInExSetState;
  mSimpleTextInEx.RegisterKeyNotify = TextInExRegisterNotify;
  mSimpleTextInEx.UnregisterKeyNotify = TextInExUnregisterNotify;

  Status = Tb710fuPmicInitialize ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuKey: SPMI 不可用 (%r)，按键功能关闭\n", Status));
    mSamplingActive = FALSE;
  } else {
    mSamplingActive = TRUE;
    // 先做一次采样，确认两个 PMIC 都能读
    BOOLEAN Power;
    BOOLEAN VolUp;
    BOOLEAN VolDown;
    Status = SampleHardware (&Power, &VolUp, &VolDown);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "Tb710fuKey: 首次采样失败 (%r)，按键功能关闭\n", Status));
      mSamplingActive = FALSE;
    }
  }

  // WaitForKey 事件：通知型事件在投递后自动复位，正好符合按键等待语义
  Status = gBS->CreateEvent (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, NoopNotify, NULL, &mWaitEvent);
  if (EFI_ERROR (Status)) {
    mWaitEvent = NULL;
  }

  if (mSamplingActive) {
    Status = gBS->CreateEvent (
                    EVT_TIMER | EVT_NOTIFY_SIGNAL,
                    TPL_CALLBACK,
                    PollKeys,
                    NULL,
                    &mPollTimer
                    );
    if (!EFI_ERROR (Status)) {
      gBS->SetTimer (mPollTimer, TimerPeriodic, SAMPLE_INTERVAL_US * 10);  // 100ns 单位
    }
  }

  DevicePath = BuildDevicePath ();

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &gEfiDevicePathProtocolGuid,
                  DevicePath,
                  &gEfiSimpleTextInProtocolGuid,
                  &mSimpleTextIn,
                  &gEfiSimpleTextInputExProtocolGuid,
                  &mSimpleTextInEx,
                  &gTb710fuKeyProtocolGuid,
                  &mKeyProtocol,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuKey: 安装协议失败 (%r)\n", Status));
    return Status;
  }

  DEBUG ((DEBUG_INFO, "Tb710fuKey: 按键已安装（采样%s）\n", mSamplingActive ? L"开启" : L"关闭"));
  return EFI_SUCCESS;
}
