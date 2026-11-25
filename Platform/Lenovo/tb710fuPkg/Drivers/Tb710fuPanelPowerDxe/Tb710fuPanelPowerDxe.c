/** @file
  TB710FU 面板电源/背光 DXE。

  启动时只做“读取探测”，不改写 AW37504/SY7758 的既有配置——此时面板是 ABL
  点亮的，乱写偏压寄存器有把屏幕写黑的风险。写接口只开放 SY7758 的 12 位亮度。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/PcdLib.h>
#include <Library/Tb710fuI2cLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>

#include "Protocol/Tb710fuPanelPower.h"

#define SY7758_REG_DEV_ID        0x03U
#define SY7758_REG_BRT_12BIT_L   0x10U
#define SY7758_REG_BRT_12BIT_H   0x11U
#define SY7758_EXPECTED_ID       0x63U

#define AW37504_REG_VOUTP        0x00U
#define AW37504_REG_VOUTN        0x01U

STATIC TB710FU_PANEL_POWER_INFO  mInfo;

STATIC
EFI_STATUS
EFIAPI
PanelGetInfo (
  IN  TB710FU_PANEL_POWER_PROTOCOL  *This,
  OUT TB710FU_PANEL_POWER_INFO      *Info
  )
{
  if (Info == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *Info = mInfo;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
PanelSetBrightness (
  IN TB710FU_PANEL_POWER_PROTOCOL  *This,
  IN UINT16                        Brightness
  )
{
  UINT8       Value;
  EFI_STATUS  Status;

  if (Brightness > 4080U) {
    Brightness = 4080U;
  }

  Value  = (UINT8)(Brightness & 0xFFU);
  Status = Tb710fuI2cWriteRegister (
             PcdGet32 (PcdI2c6Base),
             PcdGet8 (PcdPanelBacklightI2cAddr),
             SY7758_REG_BRT_12BIT_L,
             Value
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Value  = (UINT8)((Brightness >> 8) & 0x0FU);
  return Tb710fuI2cWriteRegister (
           PcdGet32 (PcdI2c6Base),
           PcdGet8 (PcdPanelBacklightI2cAddr),
           SY7758_REG_BRT_12BIT_H,
           Value
           );
}

STATIC TB710FU_PANEL_POWER_PROTOCOL  mPanelPower = {
  PanelGetInfo,
  PanelSetBrightness,
};

EFI_STATUS
EFIAPI
InitializeTb710fuPanelPower (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINTN       Base;
  UINT8       Addr;
  UINT8       Value;
  UINT8       Other;

  Base = PcdGet32 (PcdI2c6Base);
  ZeroMem (&mInfo, sizeof (mInfo));

  Status = Tb710fuI2cInitialize (Base, 400000U);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuPanelPower: I2C6 初始化失败 (%r)，偏压/背光不可用\n", Status));
    return EFI_SUCCESS;   // 不阻断启动
  }

  // 背光：SY7758 设备 ID
  Addr   = PcdGet8 (PcdPanelBacklightI2cAddr);
  Status = Tb710fuI2cReadRegister (Base, Addr, SY7758_REG_DEV_ID, &Value);
  if (!EFI_ERROR (Status)) {
    mInfo.BacklightId      = Value;
    mInfo.BacklightPresent = (Value == SY7758_EXPECTED_ID);
  }

  // 偏压：AW37504 两个输出寄存器
  Addr   = PcdGet8 (PcdPanelBiasI2cAddr);
  Status = Tb710fuI2cReadRegister (Base, Addr, AW37504_REG_VOUTP, &Value);
  if (!EFI_ERROR (Status)) {
    mInfo.BiasVoutP = Value;
    Status = Tb710fuI2cReadRegister (Base, Addr, AW37504_REG_VOUTN, &Other);
    if (!EFI_ERROR (Status)) {
      mInfo.BiasVoutN = Other;
      mInfo.BiasPresent = TRUE;
    }
  }

  DEBUG ((
    DEBUG_INFO,
    "Tb710fuPanelPower: 背光 %a（ID 0x%x），偏压 %a（VOUTP 0x%x VOUTN 0x%x）\n",
    mInfo.BacklightPresent ? "在线" : "未识别",
    mInfo.BacklightId,
    mInfo.BiasPresent ? "在线" : "未识别",
    mInfo.BiasVoutP,
    mInfo.BiasVoutN
    ));

  Status = gBS->InstallProtocolInterface (
                  &ImageHandle,
                  &gTb710fuPanelPowerProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mPanelPower
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "Tb710fuPanelPower: 安装协议失败 (%r)\n", Status));
  }

  return EFI_SUCCESS;
}
