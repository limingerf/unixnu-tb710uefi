APRIORI DXE {
  INF MdeModulePkg/Core/Dxe/DxeMain.inf
  INF MdeModulePkg/Universal/PCD/Dxe/Pcd.inf
  INF QcomPkg/Drivers/IortDtDxe/IortDtDxe.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/EnvDxe/EnvDxeEnhanced.inf

  INF MdeModulePkg/Universal/ReportStatusCodeRouter/RuntimeDxe/ReportStatusCodeRouterRuntimeDxe.inf
  INF MdeModulePkg/Universal/StatusCodeHandler/RuntimeDxe/StatusCodeHandlerRuntimeDxe.inf
  INF MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf
  INF ArmPkg/Drivers/CpuDxe/CpuDxe.inf
  INF ArmPkg/Drivers/ArmGicDxe/ArmGicDxe.inf
  INF EmbeddedPkg/MetronomeDxe/MetronomeDxe.inf
  INF ArmPkg/Drivers/TimerDxe/TimerDxe.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/SmemDxe/SmemDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/DALSYSDxe/DALSYSDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/HWIODxe/HWIODxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/ChipInfoDxe/ChipInfoDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/PlatformInfoDxe/PlatformInfoDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/HALIOMMUDxe/HALIOMMUDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/ULogDxe/ULogDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/IPCCDxe/IPCCDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/Smp2pDxe/Smp2pDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/SSRDxe/SSRDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/CmdDbDxe/CmdDbDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/PwrUtilsDxe/PwrUtilsDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/NpaDxe/NpaDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/RpmhDxe/RpmhDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/VcsDxe/VcsDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/ClockDxe/ClockDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/ICBDxe/ICBDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/ShmBridgeDxe/ShmBridgeDxeLA.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/TzDxe/ScmDxeCompat.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/TLMMDxe/TLMMDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/I2CDxe/I2CDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/SPMIDxe/SPMIDxe.inf

  INF MdeModulePkg/Universal/ResetSystemRuntimeDxe/ResetSystemRuntimeDxe.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/PmicDxe/PmicDxeLa.inf
  INF Binaries/tb710fu/MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf
  INF Binaries/tb710fu/MdeModulePkg/Universal/Disk/PartitionDxe/PartitionDxe.inf

  INF MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/SdccDxe/SdccDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UFSDxe/UFSDxe.inf

  #
  # 槽位驱动：读 GPT 需要 BlockIo/DiskIo 已就绪，且必须早于 BdsDxe
  #
  INF tb710fuPkg/Drivers/Tb710fuSlotDxe/Tb710fuSlotDxe.inf

  INF FatPkg/EnhancedFatDxe/Fat.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/TzDxe/TzDxeLA.inf

  INF MdeModulePkg/Universal/Variable/RuntimeDxe/VariableRuntimeDxe.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/DDRInfoDxe/DDRInfoDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/OcdtDxe/OplusProject.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/FeatureEnablerDxe/FeatureEnablerDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/PILProxyDxe/PILProxyDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/PILDxe/PILDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/GLinkDxe/GLinkDxe.inf

  INF MdeModulePkg/Universal/WatchdogTimerDxe/WatchdogTimer.inf
  INF MdeModulePkg/Universal/SecurityStubDxe/SecurityStubDxe.inf
  INF EmbeddedPkg/EmbeddedMonotonicCounter/EmbeddedMonotonicCounter.inf
  INF EmbeddedPkg/RealTimeClockRuntimeDxe/RealTimeClockRuntimeDxe.inf
  INF MdeModulePkg/Universal/PrintDxe/PrintDxe.inf
  INF MdeModulePkg/Universal/DevicePathDxe/DevicePathDxe.inf
  INF MdeModulePkg/Universal/CapsuleRuntimeDxe/CapsuleRuntimeDxe.inf
  INF MdeModulePkg/Universal/HiiDatabaseDxe/HiiDatabaseDxe.inf
  INF MdeModulePkg/Universal/BdsDxe/BdsDxe.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/SPIDxe/SPIDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/PmicGlinkDxe/PmicGlinkDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UsbPwrCtrlDxe/UsbPwrCtrlDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/QcomChargerDxe/QcomChargerDxeLA.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/ChargerExDxe/ChargerExDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UsbfnDwc3Dxe/UsbfnDwc3Dxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/XhciPciEmulationDxe/XhciPciEmulationDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/XhciDxe/XhciDxe.inf

  INF MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf
  INF MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf
  INF MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/UsbMsdDxe/UsbMsdDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UsbDeviceDxe/UsbDeviceDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UsbConfigDxe/UsbConfigDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/ButtonsDxe/ButtonsDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/TsensDxe/TsensDxe.inf

!if $(USE_CUSTOM_DISPLAY_DRIVER) == 1
  INF Binaries/tb710fu/QcomPkg/Drivers/DisplayDxe/DisplayDxe.inf
!else
  INF tb710fuPkg/Drivers/Tb710fuDisplayDxe/Tb710fuDisplayDxe.inf
!endif

  INF Binaries/tb710fu/QcomPkg/Drivers/LimitsDxe/LimitsDxe.inf
!if $(USE_CUSTOM_DISPLAY_DRIVER) == 1
  INF Binaries/tb710fu/QcomPkg/Drivers/CPRDxe/CPRDxe.inf
!endif
  INF Binaries/tb710fu/QcomPkg/Drivers/GpiDxe/GpiDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/UCDxe/UCDxe.inf
  INF Binaries/tb710fu/QcomPkg/Drivers/RNGDxe/RngDxe.inf

  INF EmbeddedPkg/SimpleTextInOutSerial/SimpleTextInOutSerial.inf
  INF MdeModulePkg/Universal/Console/ConPlatformDxe/ConPlatformDxe.inf
  INF MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitterDxe.inf
  INF MdeModulePkg/Universal/Console/GraphicsConsoleDxe/GraphicsConsoleDxe.inf

  INF Binaries/tb710fu/QcomPkg/Drivers/RscDxe/RscDxe.inf
}
