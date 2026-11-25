/** @file
  TB710FU 电池 / 充电 DXE（SPMI PMIC 充电器块，只读）。

  为什么走 SPMI：
    同机设备树没有独立的电量计或充电 IC 节点，电源信息由 PM8550 家族的
    PMIC 充电器块提供；因此 UEFI 侧唯一可用的通道是 SPMI 观测者读。

  取值与校验：
    - 电压：读 CHGR 的 VBAT ADC（12 位），按 6V 满量程换算；
      结果必须落在 2.5V..5.2V，否则按“不可读”处理；
    - 充电状态：读实时状态寄存器的 VBUS / CHG 位段；
    - 电量百分比：由电压按锂电放电曲线粗映射，标为估算。

  未标定部分（docs/硬件事实.md 的 [TBD]）：
    - 充电器块所属 SID 与外设基址默认 SID 7（PM8550B）/ 0x1000，可用 PCD 覆盖；
    - 若实机读回不合理，界面显示“电池不可用”，不会显示假电量。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>

#include "Library/Tb710fuPmicLib.h"
#include "Protocol/Tb710fuBattery.h"
#include "Tb710fuBoard.h"

//
// 电压到电量的粗映射（锂离子放电曲线近似，仅用于指示）
//
typedef struct {
  UINT16  VoltageMv;
  UINT8   Percent;
} VOLTAGE_PERCENT_POINT;

STATIC CONST VOLTAGE_PERCENT_POINT  mCurve[] = {
  { 4350, 100 },
  { 4200, 95  },
  { 4100, 88  },
  { 4000, 78  },
  { 3900, 65  },
  { 3800, 50  },
  { 3750, 40  },
  { 3700, 30  },
  { 3650, 20  },
  { 3600, 12  },
  { 3500, 5   },
  { 3400, 0   }
};

STATIC TB710FU_BATTERY_PROTOCOL  mBattery;
STATIC TB710FU_CHARGER_PROTOCOL  mCharger;
STATIC BOOLEAN                   mPmicOk;

/**
  电压 → 电量百分比。
**/
STATIC
UINT8
VoltageToPercent (
  IN UINT32 VoltageMv
  )
{
  UINTN Index;
  UINTN Count;

  Count = ARRAY_SIZE (mCurve);

  if (VoltageMv >= mCurve[0].VoltageMv) {
    return 100;
  }
  if (VoltageMv <= mCurve[Count - 1].VoltageMv) {
    return 0;
  }

  for (Index = 0; Index + 1 < Count; Index++) {
    if (VoltageMv <= mCurve[Index].VoltageMv && VoltageMv >= mCurve[Index + 1].VoltageMv) {
      UINT32 High = mCurve[Index].VoltageMv;
      UINT32 Low  = mCurve[Index + 1].VoltageMv;
      UINT32 Span = High - Low;
      UINT32 Pos  = VoltageMv - Low;

      if (Span == 0) {
        return mCurve[Index].Percent;
      }
      return (UINT8)(mCurve[Index + 1].Percent +
                     (Pos * (mCurve[Index].Percent - mCurve[Index + 1].Percent)) / Span);
    }
  }

  return 0;
}

/**
  读电池电压（毫伏）。
**/
STATIC
EFI_STATUS
ReadBatteryVoltage (
  OUT UINT32 *VoltageMv
  )
{
  EFI_STATUS  Status;
  UINT16      Raw;
  UINT32      Code;
  UINT32      Millivolts;

  Status = Tb710fuPmicRead16 (
             (UINT8)PcdGet8 (PcdPmicChargerSid),
             (UINT16)(PcdGet16 (PcdPmicChargerPeripheralBase) + 0x00A0),
             &Raw
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // 12 位 ADC，6V 满量程
  Code       = Raw & 0x0FFF;
  Millivolts = (Code * 6000U) / 4095U;

  if ((Millivolts < 2500U) || (Millivolts > 5200U)) {
    DEBUG ((DEBUG_WARN, "Tb710fuBattery: 电压读数 0x%x -> %umV 不合理，按不可读处理\n", Raw, Millivolts));
    return EFI_DEVICE_ERROR;
  }

  *VoltageMv = Millivolts;
  return EFI_SUCCESS;
}

/**
  读充电状态。
**/
STATIC
EFI_STATUS
ReadChargeState (
  OUT TB710FU_CHARGE_STATE *State,
  OUT BOOLEAN              *AdapterPresent
  )
{
  EFI_STATUS  Status;
  UINT8       RtStatus;
  UINT8       ChargerStatus;
  UINT16      Base;

  Base = (UINT16)PcdGet16 (PcdPmicChargerPeripheralBase);

  Status = Tb710fuPmicRead8 ((UINT8)PcdGet8 (PcdPmicChargerSid), (UINT16)(Base + 0x0030), &RtStatus);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = Tb710fuPmicRead8 ((UINT8)PcdGet8 (PcdPmicChargerSid), (UINT16)(Base + 0x0010), &ChargerStatus);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  *AdapterPresent = ((RtStatus & 0x01) != 0);

  if (!*AdapterPresent) {
    *State = Tb710fuChargeNoAdapter;
    return EFI_SUCCESS;
  }

  // 充电器状态位段：0b10 = 充电中，0b11 = 已充满（按 PMIC CHG_STATUS 通用编码）
  switch (ChargerStatus & 0x06) {
    case 0x02:
      *State = Tb710fuChargeCharging;
      break;
    case 0x06:
      *State = Tb710fuChargeFull;
      break;
    case 0x00:
    case 0x04:
      *State = Tb710fuChargeIdle;
      break;
    default:
      *State = Tb710fuChargeUnknown;
      break;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
BatteryGetInfo (
  IN  TB710FU_BATTERY_PROTOCOL *This,
  OUT TB710FU_BATTERY_INFO     *Info
  )
{
  EFI_STATUS           Status;
  UINT32               VoltageMv;
  TB710FU_CHARGE_STATE ChargeState;
  BOOLEAN              Adapter;

  if (Info == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (Info, sizeof (*Info));
  Info->ChargeState = Tb710fuChargeUnknown;
  Info->Source      = L"SPMI PMIC 充电器块";

  if (!mPmicOk) {
    Info->Source = L"SPMI 不可用";
    return EFI_NOT_READY;
  }

  Status = ReadBatteryVoltage (&VoltageMv);
  if (EFI_ERROR (Status)) {
    Info->Source = L"电压读取失败";
    return EFI_NOT_READY;
  }

  Info->VoltageMv = VoltageMv;
  Info->Percent   = VoltageToPercent (VoltageMv);
  Info->Estimated = TRUE;

  Status = ReadChargeState (&ChargeState, &Adapter);
  if (!EFI_ERROR (Status)) {
    Info->ChargeState   = ChargeState;
    Info->AdapterPresent = Adapter;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ChargerGetState (
  IN  TB710FU_CHARGER_PROTOCOL *This,
  OUT TB710FU_CHARGE_STATE     *State,
  OUT BOOLEAN                  *AdapterPresent
  )
{
  if ((State == NULL) || (AdapterPresent == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  *State          = Tb710fuChargeUnknown;
  *AdapterPresent = FALSE;

  if (!mPmicOk) {
    return EFI_NOT_READY;
  }

  return ReadChargeState (State, AdapterPresent);
}


/**
  充电器块扫描：0x1000..0x10FF，每行 8 个 16 位值。
**/
STATIC
EFI_STATUS
EFIAPI
BatteryGetDiag (
  IN     TB710FU_BATTERY_PROTOCOL  *This,
  OUT    CHAR8                     *Text,
  IN OUT UINTN                     *Size
  )
{
  UINTN       Capacity;
  UINTN       Len;
  UINT16      Base;
  UINT32      Page;
  UINT32      Index;
  UINT32      Offset;
  UINT16      Raw;
  UINT32      Millivolts;
  EFI_STATUS  Status;
  UINT32      Candidates;

  if ((Text == NULL) || (Size == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  Capacity = *Size;
  if (Capacity < 128) {
    return EFI_BUFFER_TOO_SMALL;
  }

  Base = (UINT16)PcdGet16 (PcdPmicChargerPeripheralBase);
  Len  = AsciiSPrint (
           Text, Capacity,
           "PMIC SID=%u charger scan 0x%04x..0x%04x (16-bit raw)\r\n",
           PcdGet8 (PcdPmicChargerSid), Base, (UINT32)Base + 0xFFU
           );
  if (Len >= Capacity) {
    return EFI_BUFFER_TOO_SMALL;
  }

  if (!mPmicOk) {
    Len += AsciiSPrint (Text + Len, Capacity - Len, "SPMI not ready\r\n");
    *Size = Len;
    return EFI_SUCCESS;
  }

  for (Page = 0; Page < 16; Page++) {
    Len += AsciiSPrint (Text + Len, Capacity - Len, "0x%04x:", (UINT32)Base + Page * 16U);
    for (Index = 0; Index < 8; Index++) {
      Offset = (UINT32)Base + Page * 16U + Index * 2U;
      Status = Tb710fuPmicRead16 ((UINT8)PcdGet8 (PcdPmicChargerSid), (UINT16)Offset, &Raw);
      if (EFI_ERROR (Status)) {
        Len += AsciiSPrint (Text + Len, Capacity - Len, " ----");
      } else {
        Len += AsciiSPrint (Text + Len, Capacity - Len, " %04x", Raw);
      }
      if (Len >= Capacity) {
        break;
      }
    }
    if (Len < Capacity) {
      Len += AsciiSPrint (Text + Len, Capacity - Len, "\r\n");
    }
    if (Len >= Capacity) {
      break;
    }
  }

  Candidates = 0;
  if (Len < Capacity) {
    Len += AsciiSPrint (Text + Len, Capacity - Len, "VBAT-like (12-bit, 6V full scale):\r\n");
  }
  for (Page = 0; (Page < 16) && (Len < Capacity) && (Candidates < 24); Page++) {
    for (Index = 0; (Index < 8) && (Len < Capacity); Index++) {
      Offset = (UINT32)Base + Page * 16U + Index * 2U;
      if (EFI_ERROR (Tb710fuPmicRead16 ((UINT8)PcdGet8 (PcdPmicChargerSid), (UINT16)Offset, &Raw))) {
        continue;
      }
      Millivolts = ((Raw & 0x0FFFU) * 6000U) / 4095U;
      if ((Millivolts >= 2500U) && (Millivolts <= 5200U)) {
        Len += AsciiSPrint (
                 Text + Len, Capacity - Len,
                 "0x%04x=0x%04x -> %umV\r\n",
                 Offset, Raw, Millivolts
                 );
        Candidates++;
      }
    }
  }
  if ((Len < Capacity) && (Candidates == 0)) {
    Len += AsciiSPrint (Text + Len, Capacity - Len, "none\r\n");
  }

  *Size = (Len < Capacity) ? Len : Capacity - 1;
  Text[*Size] = '\0';
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
InitializeTb710fuBattery (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINT32      VoltageMv;

  mBattery.GetInfo  = BatteryGetInfo;
  mBattery.GetDiag  = BatteryGetDiag;
  mCharger.GetState = ChargerGetState;

  Status    = Tb710fuPmicInitialize ();
  mPmicOk   = !EFI_ERROR (Status);

  if (mPmicOk) {
    // 首次读一次电压，确认充电器块确实可访问
    if (EFI_ERROR (ReadBatteryVoltage (&VoltageMv))) {
      DEBUG ((DEBUG_WARN, "Tb710fuBattery: 首次电压读取失败，电池信息将显示不可用\n"));
    } else {
      DEBUG ((DEBUG_INFO, "Tb710fuBattery: 初始电压 %umV（%u%%）\n", VoltageMv, VoltageToPercent (VoltageMv)));
    }
  } else {
    DEBUG ((DEBUG_WARN, "Tb710fuBattery: SPMI 不可用 (%r)\n", Status));
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &gTb710fuBatteryProtocolGuid,
                  &mBattery,
                  &gTb710fuChargerProtocolGuid,
                  &mCharger,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuBattery: 安装协议失败 (%r)\n", Status));
  }

  return Status;
}
