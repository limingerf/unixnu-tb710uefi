/** @file
  TB710FU 电池与充电状态协议。

  设计原则：
    - 只报告“读到的”数值；读不到就返回 EFI_NOT_READY，由界面显示“不可用”，
      绝不按估算值冒充真实电量；
    - 电量百分比由电压映射得到，属于估算，结构里用 Estimated 明确标出；
    - 充电状态区分“未接适配器 / 已接未充 / 充电中 / 已充满 / 未知”。

  版权: SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_BATTERY_PROTOCOL_H_
#define TB710FU_BATTERY_PROTOCOL_H_

#include <Uefi.h>

typedef enum {
  Tb710fuChargeUnknown = 0,
  Tb710fuChargeNoAdapter,
  Tb710fuChargeIdle,
  Tb710fuChargeCharging,
  Tb710fuChargeFull
} TB710FU_CHARGE_STATE;

typedef struct {
  UINT32                VoltageMv;     // 电池电压（毫伏，实测）
  UINT8                 Percent;      // 0..100，估算
  BOOLEAN               Estimated;    // TRUE 表示百分比由电压估算
  TB710FU_CHARGE_STATE  ChargeState;
  BOOLEAN               AdapterPresent;
  CONST CHAR16          *Source;      // 数据来源描述，用于诊断
} TB710FU_BATTERY_INFO;

typedef struct _TB710FU_BATTERY_PROTOCOL TB710FU_BATTERY_PROTOCOL;

typedef EFI_STATUS
(EFIAPI *TB710FU_BATTERY_GET_INFO)(
  IN  TB710FU_BATTERY_PROTOCOL *This,
  OUT TB710FU_BATTERY_INFO     *Info
  );

#define TB710FU_BATTERY_DIAG_MAX  4096

/**
  输出充电器块 0x1000..0x10FF 的 16 位原始读数（ASCII，供 CDC 抓取），
  并按 12 位/6V 量程标出落在 2.5–5.2V 的可疑 VBAT 寄存器。
**/
typedef EFI_STATUS (EFIAPI *TB710FU_BATTERY_GET_DIAG)(
  IN     TB710FU_BATTERY_PROTOCOL *This,
  OUT    CHAR8                    *Text,
  IN OUT UINTN                    *Size
  );

struct _TB710FU_BATTERY_PROTOCOL {
  TB710FU_BATTERY_GET_INFO    GetInfo;
  TB710FU_BATTERY_GET_DIAG    GetDiag;
};

typedef struct _TB710FU_CHARGER_PROTOCOL TB710FU_CHARGER_PROTOCOL;

typedef EFI_STATUS
(EFIAPI *TB710FU_CHARGER_GET_STATE)(
  IN  TB710FU_CHARGER_PROTOCOL *This,
  OUT TB710FU_CHARGE_STATE     *State,
  OUT BOOLEAN                  *AdapterPresent
  );

struct _TB710FU_CHARGER_PROTOCOL {
  TB710FU_CHARGER_GET_STATE    GetState;
};

extern EFI_GUID  gTb710fuBatteryProtocolGuid;
extern EFI_GUID  gTb710fuChargerProtocolGuid;

#endif // TB710FU_BATTERY_PROTOCOL_H_
