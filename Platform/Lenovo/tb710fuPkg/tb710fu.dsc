##
# TB710FU（联想小新 Pad Pro GT / SM8650Q-AB / pineapple）平台描述文件
#
# 已整合：
#   - UniXNU 启动管理器 + DarwinBoot（带 LZMA 内核解压）+ UniXNURamDiskDxe
#   - 实机验证 8 GB MemoryMapLib + Tb710fuRamoopsDxe
#   - 剔除 2026-11-11 黑屏/崩溃厂商 DXE 集及无 XBL HOB 会卡死的 SmemDxe 等 8 个闭源 DXE（TB710FU_ENABLE_UFS=0）
#   - 本仓库自建中文菜单、显示、按键、触控、电池、面板电源、槽位切换与 UFS/CDC 驱动
#
# SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  PLATFORM_NAME                  = tb710fu
  PLATFORM_GUID                  = 0B7F6D2C-0A3E-4C58-9C61-6B4E0B9A7D31
  PLATFORM_VERSION               = 1.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/tb710fuPkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = tb710fuPkg/tb710fu.fdf
  USE_CUSTOM_DISPLAY_DRIVER      = 0
  TB710FU_ENABLE_UFS             = 0
!ifndef $(TB710FU_RAM_GIB)
  DEFINE TB710FU_RAM_GIB         = 8
!endif
  TB710FU_ENABLE_PERIPH_PROBE    = 1
  SOC_TYPE                       = 3
  DEVICE_MODEL                   = 0
  ENABLE_SECUREBOOT              = 0

!include LanaiPkg/LanaiPkg.dsc.inc

[PcdsFixedAtBuild]
  # DDR
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000

  # UEFI 栈
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0xA760D000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  # TB710FU SM8650Q-AB 实际为 6 核
  gArmPlatformTokenSpaceGuid.PcdCoreCount|6

  # SMBIOS
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"Lenovo"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"TB710FU"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"Xiaoxin Pad Pro GT"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"TB710FU"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"TB710FU"

  # 帧缓冲（3200x2000 32bpp，复用 ABL 已点亮的 Display_Reserved）
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|3200
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|2000
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32

  # 不加载厂商 DXE 集合，不扫描旧 XBL HOB
  gQcomPkgTokenSpaceGuid.PcdBuildXblHobs|FALSE
  gQcomPkgTokenSpaceGuid.PcdPlatformType|"LA"

  # UniXNU 日志二维码前缀
  gUniXNUPkgTokenSpaceGuid.PcdUniXNUDeviceModel|"TB710FU"

  # 启用自研 UFS 驱动（优先复用 ABL 现成链路，未建链时自建链以支持 A/B 切槽与 BCB）
  gTb710fuPkgTokenSpaceGuid.PcdUfsEnableSelfInit|1

  # 静默启动：关闭 UEFI 启动阶段及 DarwinBoot 交接阶段的屏幕调试日志输出
  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x00000000
  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x00

[LibraryClasses]
  # 禁用帧缓冲串口输出（保留 BaseDebugLibSerialPort 以满足 Sec.c 构造函数显式引用）
  SerialPortLib|MdePkg/Library/BaseSerialPortLibNull/BaseSerialPortLibNull.inf

  DeviceBootManagerLib|tb710fuPkg/Library/DeviceBootManagerLib/DeviceBootManagerLib.inf
  MemoryMapLib|tb710fuPkg/Library/MemoryMapLib/MemoryMapLib.inf
  ConfigurationMapLib|tb710fuPkg/Library/ConfigurationMapLib/ConfigurationMapLib.inf
  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf
  FdtLib|MdePkg/Library/BaseFdtLib/BaseFdtLib.inf
  QrEncoderLib|MsGraphicsPkg/Library/QrEncoderLib/QrEncoderLib.inf
  Tb710fuPmicLib|tb710fuPkg/Library/Tb710fuPmicLib/Tb710fuPmicLib.inf
  Tb710fuBootSlotLib|tb710fuPkg/Library/Tb710fuBootSlotLib/Tb710fuBootSlotLib.inf
  Tb710fuSpiLib|tb710fuPkg/Library/Tb710fuSpiLib/Tb710fuSpiLib.inf
  Tb710fuI2cLib|tb710fuPkg/Library/Tb710fuI2cLib/Tb710fuI2cLib.inf

[Components]
  # UniXNU 启动链 + DarwinBoot（LZMA 内核解压）
  UniXNUPkg/Application/UniXNU/UniXNU.inf
  UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf
  UniXNUPkg/Driver/UniXNURamDiskDxe/UniXNURamDiskDxe.inf
  DarwinBootPkg/Driver/DarwinBoot.inf {
    <LibraryClasses>
      NULL|MdeModulePkg/Library/LzmaCustomDecompressLib/LzmaCustomDecompressLib.inf
      ExtractGuidedSectionLib|MdePkg/Library/DxeExtractGuidedSectionLib/DxeExtractGuidedSectionLib.inf
  }

  # TB710FU 自有组件
  tb710fuPkg/Drivers/Tb710fuDisplayDxe/Tb710fuDisplayDxe.inf
  tb710fuPkg/Drivers/Tb710fuKeyInputDxe/Tb710fuKeyInputDxe.inf
  tb710fuPkg/Drivers/Tb710fuRamoopsDxe/Tb710fuRamoopsDxe.inf
!if $(TB710FU_ENABLE_PERIPH_PROBE) == 1
  tb710fuPkg/Drivers/Tb710fuTouchDxe/Tb710fuTouchDxe.inf
  tb710fuPkg/Drivers/Tb710fuBatteryDxe/Tb710fuBatteryDxe.inf
  tb710fuPkg/Drivers/Tb710fuPanelPowerDxe/Tb710fuPanelPowerDxe.inf
!endif
  tb710fuPkg/Drivers/Tb710fuUfsDxe/Tb710fuUfsDxe.inf
  tb710fuPkg/Drivers/Tb710fuCdcDxe/Tb710fuCdcDxe.inf
  tb710fuPkg/Drivers/Tb710fuSlotDxe/Tb710fuSlotDxe.inf
  tb710fuPkg/Applications/Tb710fuMenu/Tb710fuMenu.inf

!if $(TB710FU_ENABLE_UFS) == 1
  # 仅加载已审计的最小 8 驱动 Qualcomm UFS 链（排除 2026-11-11 黑屏厂商集合）
  Binaries/tb710fu/QcomPkg/Drivers/SmemDxe/SmemDxe.inf
  Binaries/tb710fu/QcomPkg/Drivers/HWIODxe/HWIODxe.inf
  Binaries/tb710fu/QcomPkg/Drivers/CmdDbDxe/CmdDbDxe.inf
  Binaries/tb710fu/QcomPkg/Drivers/PwrUtilsDxe/PwrUtilsDxe.inf
  Binaries/tb710fu/QcomPkg/Drivers/NpaDxe/NpaDxe.inf
  Binaries/tb710fu/QcomPkg/Drivers/RpmhDxe/RpmhDxe.inf
  Binaries/tb710fu/QcomPkg/Drivers/ClockDxe/ClockDxe.inf
  Binaries/tb710fu/QcomPkg/Drivers/UFSDxe/UFSDxe.inf
!endif

[BuildOptions]
  tb710fuPkg/*_*_*_CC_FLAGS = -Wno-pointer-sign
  *_CLANGPDB_*_CC_FLAGS     = -Wno-unused-but-set-variable -DTB710FU_RAM_GIB=$(TB710FU_RAM_GIB)
