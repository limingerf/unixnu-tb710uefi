  INF MdeModulePkg/Core/Dxe/DxeMain.inf
  INF MdeModulePkg/Universal/PCD/Dxe/Pcd.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/EnvDxe/EnvDxeEnhanced.inf

  INF MdeModulePkg/Universal/ReportStatusCodeRouter/RuntimeDxe/ReportStatusCodeRouterRuntimeDxe.inf
  INF MdeModulePkg/Universal/StatusCodeHandler/RuntimeDxe/StatusCodeHandlerRuntimeDxe.inf
  INF ArmPkg/Drivers/CpuDxe/CpuDxe.inf
  INF MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf
  INF MdeModulePkg/Universal/SecurityStubDxe/SecurityStubDxe.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/ShmBridgeDxe/ShmBridgeDxeLA.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/TzDxe/ScmDxeCompat.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/TzDxe/TzDxeLA.inf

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

  INF Binaries/tb710fu/QcomPkg/Drivers/ChipInfoDxe/ChipInfoDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/PlatformInfoDxe/PlatformInfoDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/DALSYSDxe/DALSYSDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/HALIOMMUDxe/HALIOMMUDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/HWIODxe/HWIODxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/TLMMDxe/TLMMDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/PmicDxe/PmicDxeLa.inf

  INF MdeModulePkg/Universal/DevicePathDxe/DevicePathDxe.inf

  INF Binaries/tb710fu/MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf
  INF Binaries/tb710fu/MdeModulePkg/Universal/Disk/PartitionDxe/PartitionDxe.inf

  INF FatPkg/EnhancedFatDxe/Fat.inf
  INF MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/UFSDxe/UFSDxe.inf

  #
  # 自包含 UFS 通道（无厂商 blob 时提供 BlockIo；有厂商驱动时自动让位）
  #
  INF tb710fuPkg/Drivers/Tb710fuUfsDxe/Tb710fuUfsDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/CmdDbDxe/CmdDbDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/PwrUtilsDxe/PwrUtilsDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/RpmhDxe/RpmhDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/NpaDxe/NpaDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/ULogDxe/ULogDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/VcsDxe/VcsDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/ClockDxe/ClockDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/SPMIDxe/SPMIDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/ICBDxe/ICBDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/SmemDxe/SmemDxe.inf

  #
  # 一次性切槽必须在 BDS 读启动项之前处理，因此放在 BdsDxe 前面
  #
  INF tb710fuPkg/Drivers/Tb710fuSlotDxe/Tb710fuSlotDxe.inf

  INF MdeModulePkg/Universal/BdsDxe/BdsDxe.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/RscDxe/RscDxe.inf

  INF EmbeddedPkg/SimpleTextInOutSerial/SimpleTextInOutSerial.inf
  INF MdeModulePkg/Universal/PrintDxe/PrintDxe.inf
  INF MdeModulePkg/Universal/Console/ConPlatformDxe/ConPlatformDxe.inf
  INF MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitterDxe.inf
  INF MdeModulePkg/Universal/Console/GraphicsConsoleDxe/GraphicsConsoleDxe.inf

!if $(USE_CUSTOM_DISPLAY_DRIVER) == 1
  INF Binaries/tb710fu/QcomPkg/Drivers/CPRDxe/CPRDxe.inf
!endif
  INF Binaries/tb710fu/QcomPkg/Drivers/GpiDxe/GpiDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/SPIDxe/SPIDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/I2CDxe/I2CDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/SdccDxe/SdccDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/FeatureEnablerDxe/FeatureEnablerDxe.inf

!if $(USE_CUSTOM_DISPLAY_DRIVER) == 1
  INF Binaries/tb710fu/QcomPkg/Drivers/DisplayDxe/DisplayDxe.inf
!else
  #
  # 本包自带 GOP 驱动：直接复用 ABL 已点亮的 Display_Reserved 帧缓冲，
  # 不初始化面板时序（面板参数只在厂商 XML 里）。
  #
  INF tb710fuPkg/Drivers/Tb710fuDisplayDxe/Tb710fuDisplayDxe.inf
!endif

  INF Binaries/tb710fu/QcomPkg/Drivers/ButtonsDxe/ButtonsDxe.inf

  #
  # 本包自有输入：PMIC 采样按键（SPMI 只读）与 NT36532 触控（SPI 轮询）
  #
  INF tb710fuPkg/Drivers/Tb710fuKeyInputDxe/Tb710fuKeyInputDxe.inf
  INF tb710fuPkg/Drivers/Tb710fuTouchDxe/Tb710fuTouchDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/ChargerExDxe/ChargerExDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/IPCCDxe/IPCCDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/Smp2pDxe/Smp2pDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/SSRDxe/SSRDxe.inf
  # Crashes
  # INF Binaries/tb710fu/QcomPkg/Drivers/GLinkDxe/GLinkDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/OcdtDxe/OplusProject.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/PmicGlinkDxe/PmicGlinkDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/QcomChargerDxe/QcomChargerDxeLA.inf

  #
  # 电池与充电状态由本包直接读 SPMI 充电器块（只读，不做充电控制）
  #
  INF tb710fuPkg/Drivers/Tb710fuBatteryDxe/Tb710fuBatteryDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UsbPwrCtrlDxe/UsbPwrCtrlDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/TsensDxe/TsensDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/LimitsDxe/LimitsDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/DDRInfoDxe/DDRInfoDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UsbfnDwc3Dxe/UsbfnDwc3Dxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/XhciPciEmulationDxe/XhciPciEmulationDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/XhciDxe/XhciDxe.inf

  INF MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf
  INF MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf
  INF MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/UsbMsdDxe/UsbMsdDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UsbDeviceDxe/UsbDeviceDxe.inf

  #
  # CDC-ACM 串口（作为 USB 设备协议客户端，接在厂商 USB 设备栈上）
  #
  INF tb710fuPkg/Drivers/Tb710fuCdcDxe/Tb710fuCdcDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UsbConfigDxe/UsbConfigDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UsbInitDxe/UsbInitDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UCDxe/UCDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/RNGDxe/RngDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/PILDxe/PILDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/PILProxyDxe/PILProxyDxe.inf

  #
  # 中文设置界面（FILE_GUID 复用 PcdBootManagerMenuFile 的 UiApp GUID）
  #
  INF tb710fuPkg/Applications/Tb710fuMenu/Tb710fuMenu.inf
