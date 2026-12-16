# SPDX-License-Identifier: BSD-2-Clause-Patent
# TB710FU 安全 DXE 列表：整合 UniXNU/DarwinBoot + 本包驱动 + 最小 8 驱动 UFS 链
# 已彻底移除 2026-11-11 黑屏/崩溃厂商 DXE（DALSYSDxe/VcsDxe/GLinkDxe/OcdtDxe/DisplayDxe/CPRDxe/PIL/Tz 等）

  INF MdeModulePkg/Core/Dxe/DxeMain.inf
  INF MdeModulePkg/Universal/PCD/Dxe/Pcd.inf

  INF MdeModulePkg/Universal/ReportStatusCodeRouter/RuntimeDxe/ReportStatusCodeRouterRuntimeDxe.inf
  INF MdeModulePkg/Universal/StatusCodeHandler/RuntimeDxe/StatusCodeHandlerRuntimeDxe.inf
  INF ArmPkg/Drivers/CpuDxe/CpuDxe.inf
  INF MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf
  INF MdeModulePkg/Universal/SecurityStubDxe/SecurityStubDxe.inf

  INF MdeModulePkg/Universal/WatchdogTimerDxe/WatchdogTimer.inf
  INF MdeModulePkg/Universal/CapsuleRuntimeDxe/CapsuleRuntimeDxe.inf
  INF MdeModulePkg/Universal/Variable/RuntimeDxe/VariableRuntimeDxe.inf
  INF EmbeddedPkg/EmbeddedMonotonicCounter/EmbeddedMonotonicCounter.inf
  INF MdeModulePkg/Universal/ResetSystemRuntimeDxe/ResetSystemRuntimeDxe.inf
  INF EmbeddedPkg/RealTimeClockRuntimeDxe/RealTimeClockRuntimeDxe.inf
  INF EmbeddedPkg/MetronomeDxe/MetronomeDxe.inf
  INF MdeModulePkg/Universal/HiiDatabaseDxe/HiiDatabaseDxe.inf
  INF ArmPkg/Drivers/ArmGicDxe/ArmGicDxe.inf
  INF ArmPkg/Drivers/TimerDxe/TimerDxe.inf

  INF MdeModulePkg/Universal/DevicePathDxe/DevicePathDxe.inf

  INF MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf
  INF MdeModulePkg/Universal/Disk/PartitionDxe/PartitionDxe.inf
  INF FatPkg/EnhancedFatDxe/Fat.inf
  INF MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf

  # UniXNU 启动链（vendor_boot FAT RAM 盘 + DarwinBoot LZMA + UniXNU 启动器）
  INF UniXNUPkg/Driver/UniXNURamDiskDxe/UniXNURamDiskDxe.inf
  INF UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf
  INF DarwinBootPkg/Driver/DarwinBoot.inf
  INF UniXNUPkg/Application/UniXNU/UniXNU.inf

  # TB710FU 自有驱动（SPMI 按键、Ramoops、GOP 显示、触控、电池、面板电源、槽位、UFS 兜底、CDC）
  INF tb710fuPkg/Drivers/Tb710fuKeyInputDxe/Tb710fuKeyInputDxe.inf
  INF tb710fuPkg/Drivers/Tb710fuRamoopsDxe/Tb710fuRamoopsDxe.inf
  INF tb710fuPkg/Drivers/Tb710fuDisplayDxe/Tb710fuDisplayDxe.inf
!if $(TB710FU_ENABLE_PERIPH_PROBE) == 1
  INF tb710fuPkg/Drivers/Tb710fuTouchDxe/Tb710fuTouchDxe.inf
  INF tb710fuPkg/Drivers/Tb710fuBatteryDxe/Tb710fuBatteryDxe.inf
  INF tb710fuPkg/Drivers/Tb710fuPanelPowerDxe/Tb710fuPanelPowerDxe.inf
!endif
  INF tb710fuPkg/Drivers/Tb710fuUfsDxe/Tb710fuUfsDxe.inf
  INF tb710fuPkg/Drivers/Tb710fuSlotDxe/Tb710fuSlotDxe.inf
  INF tb710fuPkg/Drivers/Tb710fuCdcDxe/Tb710fuCdcDxe.inf

  INF MdeModulePkg/Universal/BdsDxe/BdsDxe.inf

  INF EmbeddedPkg/SimpleTextInOutSerial/SimpleTextInOutSerial.inf
  INF MdeModulePkg/Universal/PrintDxe/PrintDxe.inf
  INF MdeModulePkg/Universal/Console/ConPlatformDxe/ConPlatformDxe.inf
  INF MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitterDxe.inf
  # 静默启动：不加载 GraphicsConsoleDxe，防止 Print()/光标涂写 GOP 帧缓冲
  # INF MdeModulePkg/Universal/Console/GraphicsConsoleDxe/GraphicsConsoleDxe.inf

  INF MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf
  INF MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf
  INF MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf

  # 中文设置界面（FILE_GUID 复用 PcdBootManagerMenuFile）
  INF tb710fuPkg/Applications/Tb710fuMenu/Tb710fuMenu.inf

!if $(TB710FU_ENABLE_UFS) == 1
  # 最小 8 驱动 Qualcomm UFS 发布链（不含任何黑屏/崩溃厂商模块）
  INF Binaries/tb710fu/QcomPkg/Drivers/SmemDxe/SmemDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/HWIODxe/HWIODxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/CmdDbDxe/CmdDbDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/PwrUtilsDxe/PwrUtilsDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/NpaDxe/NpaDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/RpmhDxe/RpmhDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/ClockDxe/ClockDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UFSDxe/UFSDxe.inf
!endif
