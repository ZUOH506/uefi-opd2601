// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * OPPO Pad 6 (MT6991Z) SEC platform initialization and UEFI memory map.
 *
 * Derived from the MT6991 platform support in localhosts-A/UEFI-Dali and rewritten
 * so board-specific decisions come from the incoming FDT rather than Dali constants:
 *   - Never write a hard-coded pstore/ramoops physical address. Debug logs go to the
 *     SerialPortLib library's private RAM ring buffer only.
 *   - No Dali DSI/OVL/mutex address contract is required. Only MMIO ranges read from
 *     this device's FDT (and outside DRAM banks, non-overlapping) are mapped AddDev.
 *   - Framebuffer extent comes from /chosen atag,videolfb-* or a simple-framebuffer /
 *     reserved-memory node; it is mapped as MEM_RES and excluded from XNU RAM.
 *   - The UEFI arena (FD/Stack/FDT/Heap) is checked against DRAM banks, the FDT
 *     reserve map, /reserved-memory fixed ranges, pkvm regions and initrd.
 */
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/FdtLib.h>
#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>
#include <Library/ArmSmcLib.h>
#include <Library/IoLib.h>
#include <Library/Mt6991PlatformLib.h>
#include "MemoryWindowFdt.h"

#define MAP_CAPACITY        96
#define FIXED_ARENA_COUNT   4
#define MAX_EXDMA_REGIONS   32

STATIC EFI_MEMORY_REGION_DESCRIPTOR mMap[MAP_CAPACITY];
STATIC UINTN mMapUsed;
STATIC MT6991_RAM_RANGE mBanks[MT6991_MAX_BANKS];
STATIC UINTN mBankCount;
STATIC UINT64 mFbBase, mFbSize;
STATIC UINT64 mGpioBase = OPD2601_PIO_BASE;
STATIC UINT64 mExdmaBase[MAX_EXDMA_REGIONS];
STATIC UINT64 mExdmaSize[MAX_EXDMA_REGIONS];
STATIC UINTN mExdmaCount;

STATIC VOID Log (CONST CHAR8 *Text) {
  SerialPortWrite ((UINT8 *)Text, AsciiStrLen (Text));
}

STATIC VOID LogTimed (CONST CHAR8 *Text) {
  UINT64 Ticks;
  CHAR8 Message[192];
  __asm__ volatile ("mrs %0, cntpct_el0" : "=r" (Ticks));
  AsciiSPrint (Message, sizeof Message, "%a ticks=%lx\n", Text, Ticks);
  Log (Message);
}

STATIC VOID CopyName (CHAR8 *Dst, CONST CHAR8 *Src) {
  UINTN Index = 0;
  while (Src[Index] != 0 && Index + 1 < MAX_MEMORY_REGION_NAME_LENGTH) {
    Dst[Index] = Src[Index];
    Index++;
  }
  Dst[Index] = 0;
}

/* Append a memory map entry without relying on string-literal array initializers. */
STATIC EFI_STATUS AddMap (
  CONST CHAR8 *Name, UINT64 Address, UINT64 Length, EFI_MEMORY_HOB_OPTION Option,
  EFI_RESOURCE_TYPE ResourceType, EFI_RESOURCE_ATTRIBUTE_TYPE ResourceAttr,
  EFI_MEMORY_TYPE MemoryType, ARM_MEMORY_REGION_ATTRIBUTES ArmAttr
  ) {
  EFI_MEMORY_REGION_DESCRIPTOR *Entry;
  if (Length == 0 || Address > MAX_UINT64 - Length || mMapUsed >= MAP_CAPACITY) {
    return EFI_OUT_OF_RESOURCES;
  }
  Entry = &mMap[mMapUsed++];
  Entry->Address = Address;
  Entry->Length = Length;
  Entry->HobOption = Option;
  Entry->ResourceType = ResourceType;
  Entry->ResourceAttribute = ResourceAttr;
  Entry->MemoryType = MemoryType;
  Entry->ArmAttributes = ArmAttr;
  CopyName (Entry->Name, Name);
  return EFI_SUCCESS;
}

STATIC BOOLEAN RangesOverlap (UINT64 ABase, UINT64 ASize, UINT64 BBase, UINT64 BSize) {
  if (ASize == 0 || BSize == 0 || ABase > MAX_UINT64 - ASize || BBase > MAX_UINT64 - BSize) {
    return TRUE;
  }
  return ABase < BBase + BSize && BBase < ABase + ASize;
}

/* Check overlap against every existing entry (MemoryInitPei ValidateMemoryMap
 * forbids overlap for all regions above PcdSystemMemoryBase). */
STATIC BOOLEAN OverlapsAnyMap (UINT64 Address, UINT64 Length) {
  for (UINTN Index = 0; Index < mMapUsed; Index++) {
    if (RangesOverlap (Address, Length, mMap[Index].Address, mMap[Index].Length)) { return TRUE; }
  }
  return FALSE;
}

STATIC BOOLEAN OverlapsArena (UINT64 Base, UINT64 Size) {
  static const UINT64 ArenaBase[FIXED_ARENA_COUNT] = {
    OPD2601_FD_BASE, OPD2601_STACK_BASE, OPD2601_FDT_BASE, OPD2601_HEAP_BASE
  };
  static const UINT64 ArenaSize[FIXED_ARENA_COUNT] = {
    OPD2601_FD_SIZE, OPD2601_STACK_SIZE, OPD2601_FDT_SIZE, OPD2601_HEAP_SIZE
  };
  if (Size == 0 || Base > MAX_UINT64 - Size) { return FALSE; }
  for (UINTN Index = 0; Index < FIXED_ARENA_COUNT; Index++) {
    if (RangesOverlap (Base, Size, ArenaBase[Index], ArenaSize[Index])) { return TRUE; }
  }
  return FALSE;
}

UINT64 Mt6991GetFdtBase (VOID) {
  return OPD2601_FDT_BASE;
}

EFI_STATUS Mt6991GetFramebuffer (OUT UINT64 *Base, OUT UINT64 *Size) {
  if (Base == NULL || Size == NULL) { return EFI_INVALID_PARAMETER; }
  if (mFbBase == 0 || mFbSize == 0) { return EFI_NOT_FOUND; }
  *Base = mFbBase;
  *Size = mFbSize;
  return EFI_SUCCESS;
}

UINT64 Mt6991GetGpioBase (VOID) {
  return mGpioBase;
}

UINTN Mt6991GetExdmaCount (VOID) {
  return mExdmaCount;
}

EFI_STATUS Mt6991GetExdmaRegion (IN UINTN Index, OUT UINT64 *Base, OUT UINT64 *Size) {
  if (Base == NULL || Size == NULL) { return EFI_INVALID_PARAMETER; }
  if (Index >= mExdmaCount) { return EFI_NOT_FOUND; }
  *Base = mExdmaBase[Index];
  *Size = mExdmaSize[Index];
  return EFI_SUCCESS;
}

BOOLEAN Mt6991IsDramAddress (IN UINT64 Address, IN UINT64 Size) {
  if (Size == 0 || Address > MAX_UINT64 - Size) { return FALSE; }
  for (UINTN Index = 0; Index < mBankCount; Index++) {
    if (Address >= mBanks[Index].Base && Address + Size <= mBanks[Index].End) { return TRUE; }
  }
  return FALSE;
}

VOID Mt6991GetMemoryMap (OUT EFI_MEMORY_REGION_DESCRIPTOR **Map, OUT UINT8 *Count) {
  if (Map != NULL) { *Map = mMap; }
  if (Count != NULL) { *Count = (UINT8)mMapUsed; }
}

VOID Mt6991LogRegisters (VOID) {
  UINT64 El, Mpidr, Freq, Esr, Far, Elr;
  CHAR8 Buffer[256];
  __asm__ volatile ("mrs %0, CurrentEL" : "=r" (El));
  __asm__ volatile ("mrs %0, MPIDR_EL1" : "=r" (Mpidr));
  __asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r" (Freq));
  if (El == 8) {
    __asm__ volatile ("mrs %0, ESR_EL2" : "=r" (Esr));
    __asm__ volatile ("mrs %0, FAR_EL2" : "=r" (Far));
    __asm__ volatile ("mrs %0, ELR_EL2" : "=r" (Elr));
  } else {
    __asm__ volatile ("mrs %0, ESR_EL1" : "=r" (Esr));
    __asm__ volatile ("mrs %0, FAR_EL1" : "=r" (Far));
    __asm__ volatile ("mrs %0, ELR_EL1" : "=r" (Elr));
  }
  AsciiSPrint (Buffer, sizeof Buffer, "OPD2601: EL%lu MPIDR=%lx CNTFRQ=%lu ESR=%lx FAR=%lx ELR=%lx\n",
    El >> 2, Mpidr, Freq, Esr, Far, Elr);
  Log (Buffer);
}

VOID Mt6991Reset (VOID) {
  ARM_SMC_ARGS Args = {0};
  Log ("OPD2601: PSCI SYSTEM_RESET\n");
  MemoryFence ();
  Args.Arg0 = 0x84000009;
  ArmCallSmc (&Args);
  CpuDeadLoop ();
}

VOID Mt6991WarmReset (VOID) {
  UINT32 Mode = MmioRead32 ((UINTN)OPD2601_WDT_BASE);
  Log ("OPD2601: RGU software reset\n");
  if (Mode != MAX_UINT32) {
    MmioWrite32 ((UINTN)OPD2601_WDT_BASE, (Mode & ~BIT3) | 0x22000000);
    MemoryFence ();
    MmioWrite32 ((UINTN)OPD2601_WDT_BASE + 0x14, 0x1209);
    MemoryFence ();
  }
  CpuDeadLoop ();
}

/* Map one non-RAM MMIO range as AddDev if page-aligned, sane and non-overlapping. */
STATIC EFI_STATUS MapMmioRange (CONST CHAR8 *Label, UINT64 Address, UINT64 Size) {
  if (Size < 0x1000 || Size > 0x1000000ULL || (Address & 0xFFF) != 0) { return EFI_UNSUPPORTED; }
  Size = (Size + 0xFFFULL) & ~0xFFFULL;
  if (Mt6991IsDramAddress (Address, Size)) { return EFI_ACCESS_DENIED; }
  if (OverlapsAnyMap (Address, Size)) { return EFI_ALREADY_STARTED; }
  if (mMapUsed >= MAP_CAPACITY - 2) { return EFI_OUT_OF_RESOURCES; }
  return AddMap (Label, Address, Size, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE);
}

/* Full containment in a single mapped AddDev range (for MMU-safe reads). */
STATIC BOOLEAN IsMmioRangeCovered (UINT64 Address, UINT64 Size) {
  if (Size == 0 || Address > MAX_UINT64 - Size) { return FALSE; }
  for (UINTN Index = 0; Index < mMapUsed; Index++) {
    if (mMap[Index].HobOption != AddDev) { continue; }
    if (Address >= mMap[Index].Address &&
        Address + Size <= mMap[Index].Address + mMap[Index].Length) { return TRUE; }
  }
  return FALSE;
}

STATIC VOID CollectPioAndExdma (CONST VOID *Fdt) {
  INT32 Depth = 0;
  mGpioBase = OPD2601_PIO_BASE;
  mExdmaCount = 0;
  for (INT32 Node = FdtNextNode (Fdt, -1, &Depth); Node >= 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
    INT32 NameLen = 0, RegLen = 0;
    CONST CHAR8 *Name = FdtGetName (Fdt, Node, &NameLen);
    if (Name == NULL) { continue; }
    INT32 Parent = FdtParentOffset (Fdt, Node);
    INT32 Ac = FdtAddressCells (Fdt, Parent), Sc = FdtSizeCells (Fdt, Parent);
    if (Ac < 1 || Ac > 2 || Sc < 1 || Sc > 2) { continue; }
    INT32 Step = 4 * (Ac + Sc);
    CONST UINT32 *Reg = (CONST UINT32 *)FdtGetProp (Fdt, Node, "reg", &RegLen);
    if (Reg == NULL || RegLen < Step || RegLen % Step != 0) { continue; }

    if (FdtStringListSearch (Fdt, Node, "compatible", "mediatek,mt6991-pinctrl") >= 0) {
      /* Find the tuple whose reg-names entry is "gpio", else tuple 0. */
      UINTN TupleIndex = 0;
      INT32 NamesLen = 0;
      CONST CHAR8 *Names = (CONST CHAR8 *)FdtGetProp (Fdt, Node, "reg-names", &NamesLen);
      if (Names != NULL && NamesLen > 0) {
        UINTN Offset = 0, Tuple = 0;
        while (Offset < (UINTN)NamesLen) {
          CONST CHAR8 *Item = Names + Offset;
          INT32 Remaining = NamesLen - (INT32)Offset;
          UINTN StrLen = 0;
          while (StrLen < (UINTN)Remaining && Item[StrLen] != 0) { StrLen++; }
          if (StrLen + 1 > (UINTN)Remaining) { break; }
          if (AsciiStrCmp (Item, "gpio") == 0) { TupleIndex = Tuple; break; }
          Offset += StrLen + 1;
          Tuple++;
        }
      }
      if ((INT32)(TupleIndex * Step + Step) <= RegLen) {
        UINT64 GpioBase = Mt6991FdtCells (Reg + TupleIndex * (Ac + Sc), Ac);
        UINT64 GpioSize = Mt6991FdtCells (Reg + TupleIndex * (Ac + Sc) + Ac, Sc);
        (void)MapMmioRange ("GPIO PIO", GpioBase, GpioSize);
        /* Only use a GPIO base that is fully mapped for >= 0x214 bytes of registers. */
        if (IsMmioRangeCovered (GpioBase, 0x220)) { mGpioBase = GpioBase; }
      }
    }

    if ((AsciiStrStr (Name, "exdma") != NULL) && mExdmaCount < MAX_EXDMA_REGIONS) {
      for (INT32 Offset = 0; Offset + Step <= RegLen && mExdmaCount < MAX_EXDMA_REGIONS; Offset += Step) {
        UINT64 Base = Mt6991FdtCells (Reg + Offset / 4, Ac);
        UINT64 Size = Mt6991FdtCells (Reg + Offset / 4 + Ac, Sc);
        if (Size < 0x1000 || Size > 0x1000000ULL || (Base & 0xFFF) != 0) { continue; }
        Size = (Size + 0xFFFULL) & ~0xFFFULL;
        (void)MapMmioRange ("OVL EXDMA MMIO", Base, Size);
        /* Record only tuples fully covered by an MMU AddDev mapping and at least 0x1000 bytes. */
        if (IsMmioRangeCovered (Base, Size) && Size >= 0x1000) {
          mExdmaBase[mExdmaCount] = Base;
          mExdmaSize[mExdmaCount] = Size;
          mExdmaCount++;
        }
      }
    }
  }
  CHAR8 Message[128];
  AsciiSPrint (Message, sizeof Message, "OPD2601: GPIO base=%lx exdma regions=%lu\n", mGpioBase, (UINT64)mExdmaCount);
  Log (Message);
}

STATIC VOID DiscoverFramebuffer (CONST VOID *Fdt) {
  mFbBase = 0;
  mFbSize = 0;
  INT32 Chosen = FdtPathOffset (Fdt, "/chosen");
  INT32 Length = 0;
  UINT64 Base = 0, Size = 0;
  if (Chosen >= 0) {
    CONST UINT32 *Low = (CONST UINT32 *)FdtGetProp (Fdt, Chosen, "atag,videolfb-fb_base_l", &Length);
    if (Low != NULL && Length == 4) { Base = Fdt32ToCpu (*Low); }
    CONST UINT32 *High = (CONST UINT32 *)FdtGetProp (Fdt, Chosen, "atag,videolfb-fb_base_h", &Length);
    if (High != NULL && Length == 4) { Base |= ((UINT64)Fdt32ToCpu (*High)) << 32; }
    CONST UINT32 *Vram = (CONST UINT32 *)FdtGetProp (Fdt, Chosen, "atag,videolfb-vramSize", &Length);
    if (Vram != NULL && Length == 4) { Size = Fdt32ToCpu (*Vram); }
  }

  /* simple-framebuffer reg tuple is authoritative if present. */
  INT32 Sf = FdtPathOffset (Fdt, "/chosen/simple-framebuffer");
  if (Sf < 0) {
    /* Also accept a root/child simple-framebuffer found by device_type or compatible. */
    INT32 Depth = 0;
    for (INT32 Node = FdtNextNode (Fdt, -1, &Depth); Node >= 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
      if (FdtStringListSearch (Fdt, Node, "compatible", "simple-framebuffer") >= 0) { Sf = Node; break; }
    }
  }
  if (Sf >= 0) {
    INT32 Parent = FdtParentOffset (Fdt, Sf);
    INT32 Ac = FdtAddressCells (Fdt, Parent), Sc = FdtSizeCells (Fdt, Parent);
    CONST UINT32 *Reg = (CONST UINT32 *)FdtGetProp (Fdt, Sf, "reg", &Length);
    if (Reg != NULL && Ac >= 1 && Ac <= 2 && Sc >= 1 && Sc <= 2 && Length >= 4 * (Ac + Sc)) {
      UINT64 Rb = Mt6991FdtCells (Reg, Ac), Rs = Mt6991FdtCells (Reg + Ac, Sc);
      if (Base == 0 || Base == Rb) { Base = Rb; Size = Rs; }
    }
  }

  /* Otherwise match reserved-memory splash/framebuffer nodes. */
  INT32 Res = FdtPathOffset (Fdt, "/reserved-memory");
  if (Res >= 0) {
    INT32 Depth = 0;
    for (INT32 Node = FdtNextNode (Fdt, Res, &Depth); Node >= 0 && Depth > 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
      if (Depth != 1) { continue; }
      INT32 NameLen = 0;
      CONST CHAR8 *Name = FdtGetName (Fdt, Node, &NameLen);
      if (Name == NULL || (AsciiStrStr (Name, "splash") == NULL && AsciiStrStr (Name, "framebuffer") == NULL)) { continue; }
      INT32 Ac = FdtAddressCells (Fdt, Res), Sc = FdtSizeCells (Fdt, Res);
      CONST UINT32 *Reg = (CONST UINT32 *)FdtGetProp (Fdt, Node, "reg", &Length);
      if (Reg != NULL && Ac >= 1 && Ac <= 2 && Sc >= 1 && Sc <= 2 && Length >= 4 * (Ac + Sc)) {
        UINT64 Rb = Mt6991FdtCells (Reg, Ac), Rs = Mt6991FdtCells (Reg + Ac, Sc);
        if (Base == 0 || (Rb <= Base && Base < Rb + Rs)) {
          if (Base == 0) { Base = Rb; }
          if (Size == 0 || (Rb <= Base && Base + Size <= Rb + Rs)) { Size = Rs; }
          break;
        }
      }
    }
  }

  if (Base != 0 && Size != 0 && Size <= 0x10000000ULL &&
      Mt6991IsDramAddress (Base, Size) && !OverlapsAnyMap (Base, Size)) {
    mFbBase = Base;
    mFbSize = Size;
    EFI_STATUS Status = AddMap ("Display Reserved", mFbBase, mFbSize, AddMem, MEM_RES,
      PRESENT | INITIALIZED, Reserv, WRITE_THROUGH);
    if (EFI_ERROR (Status)) { mFbBase = 0; mFbSize = 0; }
  }
  CHAR8 Message[128];
  AsciiSPrint (Message, sizeof Message, "OPD2601: FDT framebuffer base=%lx size=%lx\n", mFbBase, mFbSize);
  Log (Message);
}

/* Find the watchdog node by compatible and reg base, returning node offset. */
STATIC INT32 FindWatchdogNode (CONST VOID *Fdt, UINT64 *OutBase) {
  INT32 Depth = 0;
  for (INT32 Node = FdtNextNode (Fdt, -1, &Depth); Node >= 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
    if (FdtStringListSearch (Fdt, Node, "compatible", "mediatek,mt6991-wdt") < 0 &&
        FdtStringListSearch (Fdt, Node, "compatible", "mediatek,mt6589-wdt") < 0) { continue; }
    INT32 Parent = FdtParentOffset (Fdt, Node);
    INT32 Ac = FdtAddressCells (Fdt, Parent), Sc = FdtSizeCells (Fdt, Parent);
    INT32 Length = 0;
    CONST UINT32 *Reg = (CONST UINT32 *)FdtGetProp (Fdt, Node, "reg", &Length);
    if (Reg == NULL || Ac < 1 || Ac > 2 || Sc < 1 || Sc > 2 || Length < 4 * (Ac + Sc)) { continue; }
    UINT64 Base = Mt6991FdtCells (Reg, Ac), Size = Mt6991FdtCells (Reg + Ac, Sc);
    if (Base == OPD2601_WDT_BASE && Size >= 0x1000 && Size <= 0x10000) {
      if (OutBase != NULL) { *OutBase = Base; }
      return Node;
    }
  }
  return -1;
}

STATIC INT32 FindRebootModeNode (CONST VOID *Fdt, INT32 Watchdog) {
  INT32 Depth = 0;
  for (INT32 Node = FdtNextNode (Fdt, Watchdog, &Depth); Node >= 0 && Depth > 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
    if (Depth == 1 && FdtStringListSearch (Fdt, Node, "compatible", "syscon-reboot-mode") >= 0) { return Node; }
  }
  return -1;
}

STATIC EFI_STATUS StopInheritedWatchdog (CONST VOID *Fdt) {
  CHAR8 Message[160];
  UINT64 WdtBase = 0;
  if (FindWatchdogNode (Fdt, &WdtBase) < 0) {
    Log ("OPD2601: FDT watchdog contract missing (expected mt6991-wdt/mt6589-wdt at 0x1c010000)\n");
    return EFI_UNSUPPORTED;
  }
  UINT32 Before = MmioRead32 ((UINTN)WdtBase);
  UINT32 Length = MmioRead32 ((UINTN)(WdtBase + 4));
  if (Before == MAX_UINT32 || Length == MAX_UINT32) { return EFI_DEVICE_ERROR; }
  if (Before & BIT0) {
    MmioWrite32 ((UINTN)(WdtBase + 8), 0x1971);
    MmioWrite32 ((UINTN)WdtBase, (Before & ~BIT0) | 0x22000000);
    MemoryFence ();
  }
  UINT32 After = MmioRead32 ((UINTN)WdtBase);
  AsciiSPrint (Message, sizeof Message, "OPD2601: inherited RGU WDT mode=%x->%x length=%x disabled=%u\n",
    Before, After, Length, (After & BIT0) == 0);
  Log (Message);
  return (After & BIT0) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

STATIC BOOLEAN RestoreBootloaderMarker (UINT64 WdtBase, UINT32 Mask, UINT32 Original) {
  UINT32 Current = MmioRead32 ((UINTN)(WdtBase + 0x24));
  if (Current == MAX_UINT32) { return FALSE; }
  MmioWrite32 ((UINTN)(WdtBase + 0x24), (Current & ~Mask) | (Original & Mask));
  MemoryFence ();
  Current = MmioRead32 ((UINTN)(WdtBase + 0x24));
  return Current != MAX_UINT32 && (Current & Mask) == (Original & Mask);
}

EFI_STATUS Mt6991PrepareFastbootRecovery (
  IN CONST VOID *Fdt,
  IN UINT32 TimeoutSeconds,
  IN CONST CHAR8 *RunToken
  ) {
  CHAR8 Message[224];
  CONST UINT32 *Property;
  UINT32 OriginalMarker, Marker, Mode, Readback, WatchdogLength;
  UINT32 Offset = 0, Mask = 0, BootloaderMode = 0;
  INT32 Length = 0;
  UINT64 WdtBase = 0;

  if (Fdt == NULL || RunToken == NULL || TimeoutSeconds < 2 || TimeoutSeconds > 31) {
    return EFI_INVALID_PARAMETER;
  }
  if (AsciiStrCmp (RunToken, "none") != 0) {
    if (AsciiStrLen (RunToken) != 32) { return EFI_INVALID_PARAMETER; }
    for (UINTN Index = 0; Index < 32; Index++) {
      if (!((RunToken[Index] >= '0' && RunToken[Index] <= '9') ||
            (RunToken[Index] >= 'a' && RunToken[Index] <= 'f'))) { return EFI_INVALID_PARAMETER; }
    }
  }

  INT32 Watchdog = FindWatchdogNode (Fdt, &WdtBase);
  INT32 RebootMode = Watchdog >= 0 ? FindRebootModeNode (Fdt, Watchdog) : -1;
  if (Watchdog < 0 || RebootMode < 0) {
    Log ("OPD2601: auto-fastboot FDT watchdog/reboot-mode node missing\n");
    return EFI_UNSUPPORTED;
  }
  Property = (CONST UINT32 *)FdtGetProp (Fdt, RebootMode, "offset", &Length);
  if (Property == NULL || Length != sizeof (UINT32)) { return EFI_UNSUPPORTED; }
  Offset = Fdt32ToCpu (*Property);
  Property = (CONST UINT32 *)FdtGetProp (Fdt, RebootMode, "mask", &Length);
  if (Property == NULL || Length != sizeof (UINT32)) { return EFI_UNSUPPORTED; }
  Mask = Fdt32ToCpu (*Property);
  Property = (CONST UINT32 *)FdtGetProp (Fdt, RebootMode, "mode-bootloader", &Length);
  if (Property == NULL || Length != sizeof (UINT32)) { return EFI_UNSUPPORTED; }
  BootloaderMode = Fdt32ToCpu (*Property);

  /* Official MT6991 reboot-mode: offset 0x24, mask 0xf, mode-bootloader 3.
   * Accept equivalent FDT contracts while keeping the offset inside our mapped page. */
  if (Offset != 0x24 || (Offset & 3) != 0 || Mask == 0 || (Mask & 0xFF) != Mask ||
      BootloaderMode == 0 || (BootloaderMode & ~Mask) != 0) {
    AsciiSPrint (Message, sizeof Message,
      "OPD2601: auto-fastboot reboot-mode values unsupported off=%x mask=%x mode=%x\n",
      Offset, Mask, BootloaderMode);
    Log (Message);
    return EFI_UNSUPPORTED;
  }

  OriginalMarker = MmioRead32 ((UINTN)(WdtBase + Offset));
  Mode = MmioRead32 ((UINTN)WdtBase);
  Readback = MmioRead32 ((UINTN)(WdtBase + 4));
  if (OriginalMarker == MAX_UINT32 || Mode == MAX_UINT32 || Readback == MAX_UINT32 || (Mode & BIT0)) {
    Log ("OPD2601: auto-fastboot RGU state rejected (must be disabled first)\n");
    return EFI_DEVICE_ERROR;
  }

  Marker = (OriginalMarker & ~Mask) | (BootloaderMode & Mask);
  MmioWrite32 ((UINTN)(WdtBase + Offset), Marker);
  MemoryFence ();
  if ((MmioRead32 ((UINTN)(WdtBase + Offset)) & Mask) != (BootloaderMode & Mask)) {
    BOOLEAN Restored = RestoreBootloaderMarker (WdtBase, Mask, OriginalMarker);
    AsciiSPrint (Message, sizeof Message,
      "OPD2601: auto-fastboot marker readback failed; rollback=%a\n", Restored ? "PASS" : "FAIL");
    Log (Message);
    return EFI_DEVICE_ERROR;
  }

  /* Linux mtk_wdt: seconds * 64 ticks (20ms units? official driver uses (s << 11)), key bits. */
  WatchdogLength = (TimeoutSeconds << 11) | 0x08;
  MmioWrite32 ((UINTN)(WdtBase + 4), WatchdogLength);
  MmioWrite32 ((UINTN)(WdtBase + 8), 0x1971);
  MemoryFence ();
  Readback = MmioRead32 ((UINTN)(WdtBase + 4));
  if (Readback == MAX_UINT32 || (Readback & 0xFFE0U) != (WatchdogLength & 0xFFE0U)) {
    BOOLEAN Restored = RestoreBootloaderMarker (WdtBase, Mask, OriginalMarker);
    AsciiSPrint (Message, sizeof Message,
      "OPD2601: auto-fastboot LENGTH rejected got=%x expected=%x marker-rollback=%a\n",
      Readback, WatchdogLength, Restored ? "PASS" : "FAIL");
    Log (Message);
    return EFI_DEVICE_ERROR;
  }
  Mode = MmioRead32 ((UINTN)WdtBase);
  if (Mode == MAX_UINT32) {
    RestoreBootloaderMarker (WdtBase, Mask, OriginalMarker);
    return EFI_DEVICE_ERROR;
  }
  MmioWrite32 ((UINTN)WdtBase, (Mode & ~(BIT3 | BIT6)) | BIT0 | 0x22000000);
  MemoryFence ();
  Readback = MmioRead32 ((UINTN)WdtBase);
  if (Readback == MAX_UINT32 || !(Readback & BIT0) || (Readback & (BIT3 | BIT6))) {
    BOOLEAN WatchdogDisabled = FALSE;
    if (Readback != MAX_UINT32) {
      MmioWrite32 ((UINTN)WdtBase, (Readback & ~BIT0) | 0x22000000);
      MemoryFence ();
      Mode = MmioRead32 ((UINTN)WdtBase);
      WatchdogDisabled = Mode != MAX_UINT32 && (Mode & BIT0) == 0;
    }
    BOOLEAN MarkerRestored = RestoreBootloaderMarker (WdtBase, Mask, OriginalMarker);
    AsciiSPrint (Message, sizeof Message,
      "OPD2601: auto-fastboot watchdog readback failed; disabled=%a marker-rollback=%a\n",
      WatchdogDisabled ? "PASS" : "FAIL", MarkerRestored ? "PASS" : "FAIL");
    Log (Message);
    return EFI_DEVICE_ERROR;
  }
  AsciiSPrint (Message, sizeof Message,
    "OPD2601: auto-fastboot armed run=%a marker=%x timeout=%u seconds\n", RunToken, Marker, TimeoutSeconds);
  Log (Message);
  return EFI_SUCCESS;
}

STATIC BOOLEAN CheckNodeRangesOutsideArena (CONST VOID *Fdt, INT32 Node) {
  INT32 Length = 0, Parent = FdtParentOffset (Fdt, Node);
  INT32 Ac = FdtAddressCells (Fdt, Parent), Sc = FdtSizeCells (Fdt, Parent);
  CONST UINT32 *Reg = (CONST UINT32 *)FdtGetProp (Fdt, Node, "reg", &Length);
  if (Reg == NULL) { return TRUE; }
  if (Ac < 1 || Ac > 2 || Sc < 1 || Sc > 2 || Length <= 0 || Length % (4 * (Ac + Sc))) { return FALSE; }
  for (INT32 Offset = 0; Offset + 4 * (Ac + Sc) <= Length; Offset += 4 * (Ac + Sc)) {
    if (OverlapsArena (Mt6991FdtCells (Reg + Offset / 4, Ac),
                       Mt6991FdtCells (Reg + Offset / 4 + Ac, Sc))) { return FALSE; }
  }
  return TRUE;
}

STATIC EFI_STATUS CheckArenaAgainstFdt (CONST VOID *Fdt, UINT64 BootFdt, UINT64 FdtSize) {
  if (OverlapsArena (BootFdt, FdtSize)) {
    Log ("OPD2601: incoming LK FDT overlaps the UEFI arena; run apply-board-fdt.py\n");
    return EFI_ACCESS_DENIED;
  }
  for (INTN Index = 0; Index < FdtGetNumberOfReserveMapEntries (Fdt); Index++) {
    UINT64 Address = 0, Size = 0;
    if (FdtGetReserveMapEntry (Fdt, Index, &Address, &Size)) { return EFI_COMPROMISED_DATA; }
    if (OverlapsArena (Address, Size)) { return EFI_ACCESS_DENIED; }
  }
  INT32 Res = FdtPathOffset (Fdt, "/reserved-memory");
  if (Res >= 0) {
    INT32 Depth = 0;
    for (INT32 Node = FdtNextNode (Fdt, Res, &Depth); Node >= 0 && Depth > 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
      if (!CheckNodeRangesOutsideArena (Fdt, Node)) { return EFI_ACCESS_DENIED; }
    }
  }
  INT32 Depth = 0;
  for (INT32 Node = FdtNextNode (Fdt, -1, &Depth); Node >= 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
    if (FdtStringListSearch (Fdt, Node, "compatible", "pkvm,protected-region") >= 0 &&
        !CheckNodeRangesOutsideArena (Fdt, Node)) { return EFI_ACCESS_DENIED; }
  }
  INT32 Chosen = FdtPathOffset (Fdt, "/chosen");
  if (Chosen >= 0) {
    INT32 Length = 0;
    CONST UINT32 *Start = (CONST UINT32 *)FdtGetProp (Fdt, Chosen, "linux,initrd-start", &Length);
    if (Start != NULL && (Length == 4 || Length == 8)) {
      UINT64 InitStart = Mt6991FdtCells (Start, Length / 4);
      CONST UINT32 *End = (CONST UINT32 *)FdtGetProp (Fdt, Chosen, "linux,initrd-end", &Length);
      if (End == NULL || (Length != 4 && Length != 8)) { return EFI_UNSUPPORTED; }
      UINT64 InitEnd = Mt6991FdtCells (End, Length / 4);
      if (InitEnd < InitStart || OverlapsArena (InitStart, InitEnd - InitStart)) { return EFI_ACCESS_DENIED; }
    }
  }
  return EFI_SUCCESS;
}

STATIC EFI_STATUS SelectXnuMemory (CONST VOID *Fdt, UINTN BootFdt) {
  MT6991_RAM_RANGE Fixed[MAP_CAPACITY];
  UINTN FixedCount = 0, Exclusions = 0;
  UINT64 Base = 0, Size = 0;
  CHAR8 Message[160];
  for (UINTN Index = 0; Index < mMapUsed; Index++) {
    if (mMap[Index].HobOption == AddMem) {
      if (FixedCount >= ARRAY_SIZE (Fixed) ||
          !Mt6991AddRange (Fixed, &FixedCount, ARRAY_SIZE (Fixed), mMap[Index].Address, mMap[Index].Length)) {
        return EFI_COMPROMISED_DATA;
      }
    }
  }
  if (!Mt6991WindowFromFdt (Fdt, BootFdt, Fixed, FixedCount, &Base, &Size, &Exclusions)) {
    Log ("OPD2601: no FDT-safe XNU memory window below 4 GiB\n");
    return EFI_OUT_OF_RESOURCES;
  }
  EFI_STATUS Status = AddMap ("XNU RAM", Base, Size, AddMem, SYS_MEM, SYS_MEM_CAP, Conv, WRITE_BACK);
  if (EFI_ERROR (Status)) { return Status; }
  AsciiSPrint (Message, sizeof Message, "OPD2601: XNU RAM base=%lx size=%lx exclusions=%lu below-4G=1\n",
    Base, Size, (UINT64)Exclusions);
  Log (Message);
  return EFI_SUCCESS;
}

EFI_STATUS Mt6991PlatformInitialize (IN UINTN BootFdt) {
  CONST VOID *Fdt = (VOID *)(UINTN)BootFdt;
  UINT64 FdtSize;
  CHAR8 Message[192];
  EFI_STATUS Status;

  Log ("\nOPD2601: SEC MT6991 platform init (FDT-driven, no pstore writes)\n");
  Mt6991LogRegisters ();
  if (BootFdt == 0 || (BootFdt & 7) != 0 || BootFdt > MAX_UINT64 - sizeof (FDT_HEADER)) {
    Log ("OPD2601: bad incoming FDT pointer alignment\n");
    return EFI_INVALID_PARAMETER;
  }
  if (FdtCheckHeader (Fdt)) {
    Log ("OPD2601: bad incoming FDT magic\n");
    return EFI_COMPROMISED_DATA;
  }
  FdtSize = FdtTotalSize (Fdt);
  if (FdtSize < sizeof (FDT_HEADER) || FdtSize > OPD2601_FDT_SIZE || BootFdt > MAX_UINT64 - FdtSize) {
    return EFI_COMPROMISED_DATA;
  }
  if (FdtStringListSearch (Fdt, 0, "compatible", "mediatek,MT6991") < 0 &&
      FdtStringListSearch (Fdt, 0, "compatible", "mediatek,mt6991") < 0) {
    Log ("OPD2601: FDT root compatible is not MT6991\n");
    return EFI_UNSUPPORTED;
  }
  if (!Mt6991CollectBanks (Fdt, mBanks, &mBankCount, ARRAY_SIZE (mBanks)) ||
      !Mt6991IsDramAddress (BootFdt, FdtSize)) {
    Log ("OPD2601: FDT extent is outside DRAM memory banks\n");
    return EFI_ACCESS_DENIED;
  }

  /* Build the four fixed arena entries first (indices 0..3). */
  mMapUsed = 0;
  Status = AddMap ("UEFI FD", OPD2601_FD_BASE, OPD2601_FD_SIZE, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK);
  if (!EFI_ERROR (Status)) Status = AddMap ("UEFI Stack", OPD2601_STACK_BASE, OPD2601_STACK_SIZE, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK);
  if (!EFI_ERROR (Status)) Status = AddMap ("Boot FDT", OPD2601_FDT_BASE, OPD2601_FDT_SIZE, AddMem, SYS_MEM, SYS_MEM_CAP, LdData, WRITE_BACK);
  if (!EFI_ERROR (Status)) Status = AddMap ("DXE Heap", OPD2601_HEAP_BASE, OPD2601_HEAP_SIZE, AddMem, SYS_MEM, SYS_MEM_CAP, Conv, WRITE_BACK);
  if (EFI_ERROR (Status)) { return Status; }

  for (UINTN Index = 0; Index < FIXED_ARENA_COUNT; Index++) {
    if (!Mt6991IsDramAddress (mMap[Index].Address, mMap[Index].Length)) {
      Log ("OPD2601: UEFI arena is not contained in FDT DRAM banks\n");
      return EFI_OUT_OF_RESOURCES;
    }
  }
  Status = CheckArenaAgainstFdt (Fdt, BootFdt, FdtSize);
  if (EFI_ERROR (Status)) {
    Log ("OPD2601: UEFI arena collides with FDT reserved regions; rerun apply-board-fdt.py\n");
    return Status;
  }

  /* Fixed SoC MMIO mappings (validated non-overlapping AddDev). */
  MapMmioRange ("GIC Distributor", OPD2601_GICD_BASE, 0x40000);
  MapMmioRange ("GIC Redistributors", OPD2601_GICR_BASE, 0x200000);
  MapMmioRange ("Inherited RGU watchdog", OPD2601_WDT_BASE, 0x1000);
  MapMmioRange ("Inherited PMIF SPMI-M", OPD2601_PMIF_BASE, 0x1000);

  LogTimed ("OPD2601: trace=map-fdt-mmio");
  CollectPioAndExdma (Fdt);
  DiscoverFramebuffer (Fdt);

  LogTimed ("OPD2601: trace=stop-inherited-watchdog");
  Status = StopInheritedWatchdog (Fdt);
  if (EFI_ERROR (Status)) { return Status; }

  LogTimed ("OPD2601: trace=select-xnu-window");
  Status = SelectXnuMemory (Fdt, BootFdt);
  if (EFI_ERROR (Status)) { return Status; }

  CopyMem ((VOID *)(UINTN)OPD2601_FDT_BASE, Fdt, FdtSize);
  MemoryFence ();
  AsciiSPrint (Message, sizeof Message, "OPD2601: SEC ready map-entries=%lu fdt-bytes=%lu\n",
    (UINT64)mMapUsed, FdtSize);
  Log (Message);
  LogTimed ("OPD2601: trace=platform-ready");
  return EFI_SUCCESS;
}
