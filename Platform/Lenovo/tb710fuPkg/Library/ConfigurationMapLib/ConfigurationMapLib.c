/** @file
  TB710FU 配置映射（Configuration Map）。

  说明：
    - NumCpus / NumActiveCores 取 6：同机 Linux 记录与 pinned DTSI 都表明
      SM8650Q-AB 在本板屏蔽了 0x100/0x200 两个物理簇，实际 6 核；
    - UsbFnIoRevNum、UfsSmmuConfigForOtherBootDev 与 SM8650 参考保持一致；
    - PwrBtnShutdownFlag / EnableShell 等保持开发固件默认（不静默改用户状态）。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/ConfigurationMapLib.h>

STATIC
EFI_CONFIGURATION_ENTRY_DESCRIPTOR
gConfigurationDescriptor[] = {
  {"EnableShell",                        0x1},
  {"SecPagePoolCount",                   0x1800},
  {"SharedIMEMBaseAddr",                 0x14680000},
  {"DloadCookieAddr",                    0x01FD9000},
  {"DloadCookieValue",                   0x10},
  {"PilSubsysDbgCookieAddr",             0x146806DC},
  {"PilSubsysDbgCookieVal",              0x53444247},
  {"NumCpus",                            6},
  {"NumActiveCores",                     6},
  {"MaxLogFileSize",                     0x400000},
  {"UefiMemUseThreshold",                0xE1},
  {"USBHS1_Config",                      0x0},
  {"UsbFnIoRevNum",                      0x00010001},
  {"PwrBtnShutdownFlag",                 0x0},
  {"Sdc1GpioConfigOn",                   0x1E92},
  {"Sdc2GpioConfigOn",                   0x1E92},
  {"Sdc1GpioConfigOff",                  0xA00},
  {"Sdc2GpioConfigOff",                  0xA00},
  {"EnableSDHCSwitch",                   0x1},
  {"EnableUfsIOC",                       1},
  {"UfsSmmuConfigForOtherBootDev",       1},
  {"SecurityFlag",                       0xC4},
  {"DetectRetailUserAttentionHotkey",    0x00},
  {"DetectRetailUserAttentionHotkeyCode", 0x17},
  {"EnableOEMSetupAppInRetail",          0x0},
  {"EnableLogFsSyncInRetail",            0x0},
  {"EnableSecurityHoleForSplashPartition", 0x1},
  {"ShmBridgememSize",                   0xA00000},
  {"EnableMultiThreading",               1},
  {"EarlyInitCoreCnt",                   2},
  {"EnableUefiSecAppDebugLogDump",       0x0},
  {"AllowNonPersistentVarsInRetail",     0x1},
  {"EnableDisplayThread",                0x0},
  {"EnableDisplayImageFv",               0x0},
  {"DDRInfoNotifyFlag",                  0x0},
  {"EnableMultiCoreFvDecompression",     1},
  {"EnableVariablePolicyEngine",         0},
  {"EnableACPIFallback",                 0x0},
  {"DRAM_CLK_PERIOD_ADDR",               0x240BA050}
};

VOID
GetConfigurationMap (
  OUT EFI_CONFIGURATION_ENTRY_DESCRIPTOR **ConfigurationDescriptor,
  OUT UINT8                              *ConfigurationDescriptorCount
  )
{
  *ConfigurationDescriptor      = gConfigurationDescriptor;
  *ConfigurationDescriptorCount = ARRAY_SIZE (gConfigurationDescriptor);
}
