// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <Uefi.h>
#include <Library/MemoryMapLib.h>

/*
 * OPPO Pad 6 (OPD2601) UEFI arena layout.
 *
 * Synchronized with Resources/Configs/opd2601.toml and
 * Platforms/OPPO/opd2601Pkg/opd2601.dsc (PcdCPUCoresStackBase).
 * scripts/apply-board-fdt.py --uefi-dir in UniXNU-opd2601 rewrites these macros
 * after selecting a conflict-free arena from the device's live FDT.
 * Never flash or boot an unverified arena on real hardware.
 */
#define OPD2601_FD_BASE     0xC0000000ULL
#define OPD2601_FD_SIZE     0x04000000ULL
#define OPD2601_STACK_BASE  0xC4000000ULL
#define OPD2601_STACK_SIZE  0x00040000ULL
#define OPD2601_FDT_BASE    0xC4100000ULL
#define OPD2601_FDT_SIZE    0x00400000ULL
#define OPD2601_HEAP_BASE   0xC4800000ULL
/* 256 MiB DXE heap: holds the decompressed FVMAIN plus the 64 MiB RAM FAT copy. */
#define OPD2601_HEAP_SIZE   0x10000000ULL
/* Total span from FD_BASE to the end of the heap (328 MiB, 2 MiB multiple). */
#define OPD2601_FOOTPRINT   0x14800000ULL

/* MT6991 SoC MMIO bases confirmed in OPPO official mt6991.dts. */
#define OPD2601_WDT_BASE    0x1C010000ULL
#define OPD2601_PMIF_BASE   0x1C01A000ULL
#define OPD2601_PIO_BASE    0x1002D000ULL
#define OPD2601_GICD_BASE   0x0C400000ULL
#define OPD2601_GICR_BASE   0x0C440000ULL

EFI_STATUS Mt6991PlatformInitialize (IN UINTN BootFdt);
VOID Mt6991GetMemoryMap (OUT EFI_MEMORY_REGION_DESCRIPTOR **Map, OUT UINT8 *Count);
VOID Mt6991LogRegisters (VOID);
VOID Mt6991Reset (VOID);
VOID Mt6991WarmReset (VOID);
EFI_STATUS Mt6991PrepareFastbootRecovery (
  IN CONST VOID *Fdt,
  IN UINT32 TimeoutSeconds,
  IN CONST CHAR8 *RunToken
  );

/* Board-specific helpers used by DisplayDxe / KeypadDeviceLib / BDS. */
UINT64 Mt6991GetFdtBase (VOID);
EFI_STATUS Mt6991GetFramebuffer (OUT UINT64 *Base, OUT UINT64 *Size);
BOOLEAN Mt6991IsDramAddress (IN UINT64 Address, IN UINT64 Size);
UINT64 Mt6991GetGpioBase (VOID);
UINTN Mt6991GetExdmaCount (VOID);
EFI_STATUS Mt6991GetExdmaRegion (IN UINTN Index, OUT UINT64 *Base, OUT UINT64 *Size);
