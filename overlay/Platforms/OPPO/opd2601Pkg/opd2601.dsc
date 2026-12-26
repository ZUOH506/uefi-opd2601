# SPDX-License-Identifier: BSD-2-Clause-Patent
[Defines]
  PLATFORM_NAME = opd2601
  PLATFORM_GUID = F487E5FD-BDB2-4D2C-8070-C431EBAA2366
  PLATFORM_VERSION = 0.1
  DSC_SPECIFICATION = 0x00010005
  OUTPUT_DIRECTORY = Build/opd2601Pkg
  SUPPORTED_ARCHITECTURES = AARCH64
  BUILD_TARGETS = RELEASE|DEBUG
  SKUID_IDENTIFIER = DEFAULT
  FLASH_DEFINITION = opd2601Pkg/opd2601.fdf
  USE_CUSTOM_DISPLAY_DRIVER = 1

!include MT6991Pkg/MT6991Pkg.dsc.inc

[LibraryClasses]
  # Keep event waits polling until MT6991 WFI wakeup is validated separately.
  CpuLib|opd2601Pkg/Library/PollingCpuLib/PollingCpuLib.inf
  KeypadDeviceLib|opd2601Pkg/Library/KeypadDeviceLib/KeypadDeviceLib.inf
  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf

[PcdsFixedAtBuild]
  gUniXNUPkgTokenSpaceGuid.PcdUniXNUDebugLevel|0x2
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000
  # Synchronized with Mt6991PlatformLib.h OPD2601_STACK_BASE and Resources/Configs/opd2601.toml.
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0xC4000000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000
  # MT6991 timer clock-frequency = 13 MHz (fallback when CNTFRQ_EL0 is unset by LK).
  gSiliciumPkgTokenSpaceGuid.PcdTimerFreqOverwrite|0xC35000
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"OPPO"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"OPPO Pad 6"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"OPD2601"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"OPD2601"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"OPD2601"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosProcessorModel|"MediaTek Dimensity 9500s"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosProcessorPartNumber|"MT6991Z"

[Components]
  opd2601Pkg/Drivers/PayloadDxe/PayloadDxe.inf
  DarwinBootPkg/Driver/DarwinBoot.inf
  UniXNUPkg/Application/UniXNU/UniXNU.inf
  UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf
  opd2601Pkg/Drivers/DisplayDxe/DisplayDxe.inf
  SiliciumPkg/Drivers/KeypadDeviceDxe/KeypadDeviceDxe.inf
  SiliciumPkg/Drivers/KeypadDxe/KeypadDxe.inf
  opd2601Pkg/Drivers/DiagnosticBdsDxe/DiagnosticBdsDxe.inf
