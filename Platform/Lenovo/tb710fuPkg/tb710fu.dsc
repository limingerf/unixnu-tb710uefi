##
# TB710FU（联想小新 Pad Pro GT / SM8650Q-AB / pineapple）平台描述文件
#
# 与 Project-Silicium Mu-Silicium 的 Platforms/<vendor>/<device>Pkg/<device>.dsc
# 约定一致：可直接被 Mu-Silicium 的 build_uefi.py 以
#   Platforms/Lenovo/tb710fuPkg/tb710fu.dsc
# 引用。
#
#
# 构建档位（-D TB710FU_BINARIES=TRUE/FALSE）：
#   TRUE （默认）二进制档：链接 Binaries/tb710fu 下的厂商 DXE 集，
#         产出可直接刷入 0xA7100000 的 SILICIUM_UEFI.fd；
#   FALSE 源码档：只编译本仓库与 Mu/Silicium 开源部分，用于无厂商二进制的
#         CI 编译验证。该档产出的 FD 缺少 PEI/部分 DXE，不可用于真机启动。
#
# SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  PLATFORM_NAME                  = tb710fu
  PLATFORM_GUID                  = 0B7F6D2C-0A3E-4C58-9C61-6B4E0B9A7D31
  PLATFORM_VERSION               = 1.0
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/tb710fuPkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = tb710fuPkg/tb710fu.fdf
  USE_CUSTOM_DISPLAY_DRIVER      = 0

  #
  # 0 = SM8650-AA
  # 1 = SM8650-Q-AA
  # 2 = SM8650-AB
  # 3 = SM8650-Q-AB   <- TB710FU（小新 Pad Pro GT）
  # 4 = SM8650-AC
  #
  SOC_TYPE                       = 3

!include LanaiPkg/LanaiPkg.dsc.inc


[PcdsFixedAtBuild]
  #
  # DDR
  #
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000

  #
  # UEFI 栈
  #
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0xA760D000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  #
  # SMBIOS：机型信息按本机 DTS / 设备树 ro.product 命名
  #
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"Lenovo"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"tb710fu"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"Xiaoxin Pad Pro GT"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"TB710FU"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"TB710FU"

  #
  # 帧缓冲（3200x2000 32bpp，由 ABL 点亮后交给 SimpleFb/本包显示驱动）
  #
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|3200
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|2000
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32

  #
  # 平台 PEI
  #
  gQcomPkgTokenSpaceGuid.PcdPlatformType|"LA"

[LibraryClasses]
  MemoryMapLib|tb710fuPkg/Library/MemoryMapLib/MemoryMapLib.inf
  ConfigurationMapLib|tb710fuPkg/Library/ConfigurationMapLib/ConfigurationMapLib.inf
  Tb710fuPmicLib|tb710fuPkg/Library/Tb710fuPmicLib/Tb710fuPmicLib.inf
  Tb710fuBootSlotLib|tb710fuPkg/Library/Tb710fuBootSlotLib/Tb710fuBootSlotLib.inf
  Tb710fuSpiLib|tb710fuPkg/Library/Tb710fuSpiLib/Tb710fuSpiLib.inf
  Tb710fuI2cLib|tb710fuPkg/Library/Tb710fuI2cLib/Tb710fuI2cLib.inf

[Components]
  #
  # 本仓库自有组件（全部开源、可审阅）
  #
  tb710fuPkg/Drivers/Tb710fuDisplayDxe/Tb710fuDisplayDxe.inf
  tb710fuPkg/Drivers/Tb710fuKeyInputDxe/Tb710fuKeyInputDxe.inf
  tb710fuPkg/Drivers/Tb710fuTouchDxe/Tb710fuTouchDxe.inf
  tb710fuPkg/Drivers/Tb710fuBatteryDxe/Tb710fuBatteryDxe.inf
  tb710fuPkg/Drivers/Tb710fuUfsDxe/Tb710fuUfsDxe.inf
  tb710fuPkg/Drivers/Tb710fuCdcDxe/Tb710fuCdcDxe.inf
  tb710fuPkg/Drivers/Tb710fuSlotDxe/Tb710fuSlotDxe.inf
  tb710fuPkg/Drivers/Tb710fuPanelPowerDxe/Tb710fuPanelPowerDxe.inf
  tb710fuPkg/Applications/Tb710fuMenu/Tb710fuMenu.inf

#
# 厂商二进制 INF（Binaries/tb710fu）不需要出现在 [Components] ——
# EDK2 会把带 [Binaries] 段的 INF 直接作为预编译模块放行，
# 它们由 FDF 的 DXE.inc 负责装入 FV。
#

#
# 本包自身源码统一放宽两类告警：EDK2 的 CHAR16/CHAR8 混用告警与
# “赋值但未使用”告警，都不影响生成物。
#
[BuildOptions]
  tb710fuPkg/*_*_*_CC_FLAGS = -Wno-pointer-sign
  *_CLANGPDB_*_CC_FLAGS     = -Wno-unused-but-set-variable
