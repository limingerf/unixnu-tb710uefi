/** @file
  TB710FU 面板电源/背光协议。

  只覆盖 i2c6 上的两颗芯片：
    - AW37504 偏压（地址 0x3E，reg0=VOUTP，reg1=VOUTN，5.8V 对应 0x12）
    - SY7758 背光（地址 0x2E，12 位亮度 0..4080，reg 0x10/0x11）

  设计原则：读不到就返回 EFI_NOT_READY，由界面显示“不可用”，不伪装成功。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_PANEL_POWER_PROTOCOL_H_
#define TB710FU_PANEL_POWER_PROTOCOL_H_

#include <Uefi.h>

#define TB710FU_PANEL_POWER_PROTOCOL_GUID \
  { 0x2F5C8A13, 0x7B4D, 0x4E62, { 0x9A, 0xC1, 0x3D, 0x58, 0x6E, 0x0B, 0x74, 0x22 } }

typedef struct {
  BOOLEAN  BacklightPresent;   // SY7758 读到 ID 0x63
  UINT8    BacklightId;        // reg 0x03
  BOOLEAN  BiasPresent;        // AW37504 两个寄存器都能读到
  UINT8    BiasVoutP;          // reg 0x00
  UINT8    BiasVoutN;          // reg 0x01
} TB710FU_PANEL_POWER_INFO;

typedef struct _TB710FU_PANEL_POWER_PROTOCOL TB710FU_PANEL_POWER_PROTOCOL;

typedef EFI_STATUS (EFIAPI *TB710FU_PANEL_GET_INFO)(
  IN  TB710FU_PANEL_POWER_PROTOCOL  *This,
  OUT TB710FU_PANEL_POWER_INFO      *Info
  );

typedef EFI_STATUS (EFIAPI *TB710FU_PANEL_SET_BRIGHTNESS)(
  IN TB710FU_PANEL_POWER_PROTOCOL  *This,
  IN UINT16                        Brightness   // 0..4080
  );

struct _TB710FU_PANEL_POWER_PROTOCOL {
  TB710FU_PANEL_GET_INFO       GetInfo;
  TB710FU_PANEL_SET_BRIGHTNESS SetBrightness;
};


#endif
