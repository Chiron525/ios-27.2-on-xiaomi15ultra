  INF MdeModulePkg/Core/Dxe/DxeMain.inf
  INF MdeModulePkg/Universal/PCD/Dxe/Pcd.inf

  INF Binaries/dada/QcomPkg/Drivers/EnvDxe/EnvDxeEnhanced.inf

  INF MdeModulePkg/Universal/ReportStatusCodeRouter/RuntimeDxe/ReportStatusCodeRouterRuntimeDxe.inf
  INF MdeModulePkg/Universal/StatusCodeHandler/RuntimeDxe/StatusCodeHandlerRuntimeDxe.inf
  INF ArmPkg/Drivers/CpuDxe/CpuDxe.inf
  INF MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf
  INF MdeModulePkg/Universal/SecurityStubDxe/SecurityStubDxe.inf

  INF Binaries/dada/QcomPkg/Drivers/ShmBridgeDxe/ShmBridgeDxeLA.inf
  INF Binaries/dada/QcomPkg/Drivers/TzDxe/ScmDxeCompat.inf
  INF Binaries/dada/QcomPkg/Drivers/TzDxe/TzDxeLA.inf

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

  INF Binaries/dada/QcomPkg/Drivers/ChipInfoDxe/ChipInfoDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/PlatformInfoDxe/PlatformInfoDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/DALSYSDxe/DALSYSDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/HALIOMMUDxe/HALIOMMUDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/HWIODxe/HWIODxe.inf
  INF Binaries/dada/QcomPkg/Drivers/I2CDxe/I2CDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/TLMMDxe/TLMMDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/QupDxe/QupDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/PmicDxe/PmicDxeLa.inf

  INF Binaries/dada/MdeModulePkg/Universal/DevicePathDxe/DevicePathDxe.inf
  INF Binaries/dada/MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf
  INF Binaries/dada/MdeModulePkg/Universal/Disk/PartitionDxe/PartitionDxe.inf
  INF FatPkg/EnhancedFatDxe/Fat.inf
  INF MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf

  INF Binaries/dada/QcomPkg/Drivers/UFSDxe/UFSDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/CmdDbDxe/CmdDbDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/PwrUtilsDxe/PwrUtilsDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/RpmhDxe/RpmhDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/NpaDxe/NpaDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/ULogDxe/ULogDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/MailboxDxe/MailboxDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/QcomScmiDxe/QcomScmiDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/VcsDxe/VcsDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/ClockDxe/ClockDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/SPMIDxe/SPMIDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/ICBDxe/ICBDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/SmemDxe/SmemDxe.inf
  INF MdeModulePkg/Universal/BdsDxe/BdsDxe.inf

  INF Binaries/dada/QcomPkg/Drivers/RscDxe/RscDxe.inf

  INF EmbeddedPkg/SimpleTextInOutSerial/SimpleTextInOutSerial.inf
  INF MdeModulePkg/Universal/PrintDxe/PrintDxe.inf
  INF MdeModulePkg/Universal/Console/ConPlatformDxe/ConPlatformDxe.inf
  INF MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitterDxe.inf
  INF MdeModulePkg/Universal/Console/GraphicsConsoleDxe/GraphicsConsoleDxe.inf

!if $(USE_CUSTOM_DISPLAY_DRIVER) == 1
  INF Binaries/dada/QcomPkg/Drivers/CPRDxe/CPRDxe.inf
!endif
  INF Binaries/dada/QcomPkg/Drivers/SPIDxe/SPIDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/SdccDxe/SdccDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/FeatureEnablerDxe/FeatureEnablerDxe.inf

!if $(USE_CUSTOM_DISPLAY_DRIVER) == 1
  INF Binaries/dada/QcomPkg/Drivers/DisplayDxe/DisplayDxe.inf
!else
  INF SiliciumPkg/Drivers/SimpleFbDxe/SimpleFbDxe.inf
!endif

  INF xuanyuanPkg/Drivers/PmicKeysDxe/PmicKeysDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/ChargerExDxe/ChargerExDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/IPCCDxe/IPCCDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/PmicGlinkDxe/PmicGlinkDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/QcomChargerDxe/QcomChargerDxeLA.inf
  INF Binaries/dada/QcomPkg/Drivers/UsbPwrCtrlDxe/UsbPwrCtrlDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/TsensDxe/TsensDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/DDRInfoDxe/DDRInfoDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/UsbfnDwc3Dxe/UsbfnDwc3Dxe.inf
  INF Binaries/dada/QcomPkg/Drivers/XhciPciEmulationDxe/XhciPciEmulationDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/XhciDxe/XhciDxe.inf

  INF MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf
  INF MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf
  INF MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf

  INF Binaries/dada/QcomPkg/Drivers/UsbMsdDxe/UsbMsdDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/UsbDeviceDxe/UsbDeviceDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/UsbConfigDxe/UsbConfigDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/UsbInitDxe/UsbInitDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/UCDxe/UCDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/RNGDxe/RngDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/PILDxe/PILDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/PILProxyDxe/PILProxyDxe.inf
  INF Binaries/dada/QcomPkg/Drivers/SPSSDxe/SPSSDxe.inf

  #
  # Diagnostics: UEFI-side black box, writes \EFI\BOOT\dada-uefi-*.txt on the
  # ESP.  Remove when not needed (see docs/uefi-fix.md §6.5).
  #
  INF xuanyuanPkg/Drivers/UefiTraceDxe/UefiTraceDxe.inf
