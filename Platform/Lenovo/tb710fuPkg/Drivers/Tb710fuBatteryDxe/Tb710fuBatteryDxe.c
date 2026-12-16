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
#include <Library/TimerLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>

#include "Library/Tb710fuPmicLib.h"
#include "Protocol/Tb710fuBattery.h"
#include "Tb710fuBoard.h"

//
// PM8550B ADC5 Gen3（SID 7，SDAM0 @ 0x9000）
// 通道号见 dt-bindings/iio/qcom,spmi-adc5-gen3-pm8550b.h
//
#define ADC5_HS                  0x45U
#define ADC5_HS_READY            0x01U
#define ADC5_STATUS1             0x46U
#define ADC5_STATUS1_EOC         BIT0
#define ADC5_SID_REG             0x4FU
#define ADC5_CONFIG_LEN          7U
#define ADC5_CONV_REQ            0xE5U
#define ADC5_CONV_REQ_BIT        BIT0
#define ADC5_DATA0               0x5CU
#define ADC5_EOC_CLR             0x4BU
#define ADC5_VBAT_CHGR           0x94U
#define ADC5_VBAT_QBG            0x8FU
#define ADC5_VPH_PWR             0x8EU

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
  触发一次 ADC5 Gen3 转换并读原始码。

  时序参考 Linux qcom-spmi-adc5-gen3.c：等 HS ready -> 写 7 字节配置
  -> 写 CONV_REQ -> 轮询 STATUS1.EOC -> 读 DATA0/1 -> 清 EOC。
**/
STATIC
EFI_STATUS
Adc5ReadChannelAt (
  IN  UINT8   SdamSid,
  IN  UINT16  Base,
  IN  UINT8   TargetSid,
  IN  UINT8   Channel,
  OUT UINT16  *Code
  )
{
  EFI_STATUS  Status;
  UINT8       Config[ADC5_CONFIG_LEN];
  UINT8       Value;
  UINTN       Index;
  UINTN       Poll;

  // 1. 等 handshake ready（PMK8550 SDAM @ 0x9000/0x9100）
  for (Poll = 0; Poll < 150; Poll++) {
    if (!EFI_ERROR (Tb710fuPmicRead8 (SdamSid, (UINT16)(Base + ADC5_HS), &Value)) && (Value == ADC5_HS_READY)) {
      break;
    }
    MicroSecondDelay (100);
  }
  if (Poll == 150) {
    return EFI_TIMEOUT;
  }

  // 2. 读回现有配置，保留校准/抽取/平均参数，只改目标 PMIC SID、请求位、定时器、通道
  for (Index = 0; Index < ADC5_CONFIG_LEN; Index++) {
    Status = Tb710fuPmicRead8 (SdamSid, (UINT16)(Base + ADC5_SID_REG + Index), &Config[Index]);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }
  Config[0] = TargetSid & 0x0F;          // 被采样通道所属 PMIC SID（PM8550B = 7）
  Config[1] = 0x80;                      // CHAN_CONV_REQ
  Config[2] = 0x01;                      // TIME_IMMEDIATE
  Config[5] = Channel;                   // ADC_CH_SEL_CTL
  if ((Config[3] & 0x30) == 0) {
    Config[3] |= 0x08;                   // 默认 840us 抽取（若原值为 0）
  }
  Config[4] |= 0x80;                     // FAST_AVG enable
  Config[6] &= 0x0F;

  // 3. 写配置（SPMI 单次最多 4 字节，分两段）
  Status = Tb710fuPmicWrite16 (SdamSid, (UINT16)(Base + ADC5_SID_REG), (UINT16)(Config[0] | (Config[1] << 8)));
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = Tb710fuPmicWrite16 (SdamSid, (UINT16)(Base + ADC5_SID_REG + 2), (UINT16)(Config[2] | (Config[3] << 8)));
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = Tb710fuPmicWrite16 (SdamSid, (UINT16)(Base + ADC5_SID_REG + 4), (UINT16)(Config[4] | (Config[5] << 8)));
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = Tb710fuPmicWrite8 (SdamSid, (UINT16)(Base + ADC5_SID_REG + 6), Config[6]);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // 4. 触发转换
  Value  = ADC5_CONV_REQ_BIT;
  Status = Tb710fuPmicWrite8 (SdamSid, (UINT16)(Base + ADC5_CONV_REQ), Value);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // 5. 轮询 EOC（最长 500 ms）
  for (Poll = 0; Poll < 500; Poll++) {
    if (!EFI_ERROR (Tb710fuPmicRead8 (SdamSid, (UINT16)(Base + ADC5_STATUS1), &Value)) && ((Value & ADC5_STATUS1_EOC) != 0)) {
      break;
    }
    MicroSecondDelay (1000);
  }
  if (Poll == 500) {
    return EFI_TIMEOUT;
  }

  // 6. 读结果并清状态
  Status = Tb710fuPmicRead16 (SdamSid, (UINT16)(Base + ADC5_DATA0), Code);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Value = 0x01;
  (VOID)Tb710fuPmicWrite8 (SdamSid, (UINT16)(Base + ADC5_EOC_CLR), Value);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
Adc5ReadChannel (
  IN  UINT8   Channel,
  OUT UINT16  *Code
  )
{
  EFI_STATUS  Status;
  UINT8       SdamSid;
  UINT8       TargetSid;
  UINT16      Base;

  SdamSid   = (UINT8)PcdGet8 (PcdAdc5Sid);
  TargetSid = (UINT8)PcdGet8 (PcdPmicChargerSid);
  Base      = (UINT16)PcdGet16 (PcdAdc5Base);

  Status = Adc5ReadChannelAt (SdamSid, Base, TargetSid, Channel, Code);
  if (EFI_ERROR (Status) && (Base == 0x9000U)) {
    Status = Adc5ReadChannelAt (SdamSid, 0x9100U, TargetSid, Channel, Code);
  }
  return Status;
}

/**
  ADC 原始码 -> 毫伏。PM8550B VBAT_SNS 预分压 1/6，15 位满量程 0x8000 (1.875 V)。
**/
STATIC
UINT32
AdcCodeToMillivolts (
  IN UINT16 Code
  )
{
  return (UINT32)(((UINT64)Code * 1875U * 6U) / 32768U);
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

  // 先试充电器侧 VBAT_SNS（0x94），失败再试电量计侧（0x8F）
  Status = Adc5ReadChannel (ADC5_VBAT_CHGR, &Raw);
  if (EFI_ERROR (Status) || (Raw == 0) || (Raw == 0xFFFF)) {
    Status = Adc5ReadChannel (ADC5_VBAT_QBG, &Raw);
  }
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Code       = Raw;
  Millivolts = AdcCodeToMillivolts (Raw);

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

  if ((RtStatus == 0xFFU) && (ChargerStatus == 0xFFU)) {
    *AdapterPresent = FALSE;
    *State          = Tb710fuChargeUnknown;
    return EFI_DEVICE_ERROR;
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

  {
    UINT8        Hs = 0;
    UINT8        St = 0;
    UINT16       Code;
    UINT32       Mv;
    UINTN        ChIndex;
    CONST UINT8  Chans[] = { ADC5_VBAT_CHGR, ADC5_VBAT_QBG, ADC5_VPH_PWR };

    Tb710fuPmicRead8 ((UINT8)PcdGet8 (PcdAdc5Sid), (UINT16)(PcdGet16 (PcdAdc5Base) + ADC5_HS), &Hs);
    Tb710fuPmicRead8 ((UINT8)PcdGet8 (PcdAdc5Sid), (UINT16)(PcdGet16 (PcdAdc5Base) + ADC5_STATUS1), &St);
    Len += AsciiSPrint (Text + Len, Capacity - Len, "ADC5 HS=0x%02x STATUS1=0x%02x\r\n", Hs, St);
    for (ChIndex = 0; (ChIndex < ARRAY_SIZE (Chans)) && (Len < Capacity); ChIndex++) {
      Status = Adc5ReadChannel (Chans[ChIndex], &Code);
      if (EFI_ERROR (Status)) {
        Len += AsciiSPrint (Text + Len, Capacity - Len, "ch 0x%02x: %r\r\n", Chans[ChIndex], Status);
      } else {
        Mv = AdcCodeToMillivolts (Code);
        Len += AsciiSPrint (
                 Text + Len, Capacity - Len,
                 "ch 0x%02x: code=0x%04x -> %umV\r\n",
                 Chans[ChIndex], Code, Mv
                 );
      }
    }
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
