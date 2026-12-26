// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "MemoryWindow.h"

/*
 * FDT-derived DRAM bank discovery and XNU window selection for OPPO Pad 6.
 * Unlike the reference Dali version, this does NOT assume the DRAM node path is
 * literally "/memory": it scans all root-level device_type="memory" nodes and
 * supports multiple banks (or multiple reg tuples inside one memory node).
 */

#define MT6991_FDT_MAX_DEPTH 64
#define MT6991_MAX_BANKS 32
#define MT6991_MAX_BLOCKED 768

STATIC UINT64 Mt6991FdtCells (CONST UINT32 *P, INT32 Count) {
  UINT64 Value = 0;
  for (INT32 I = 0; I < Count; I++) { Value = (Value << 32) | Fdt32ToCpu (P[I]); }
  return Value;
}

STATIC BOOLEAN Mt6991IdentityBus (CONST VOID *Fdt, INT32 Node) {
  INT32 Length;
  return FdtGetProp (Fdt, Node, "ranges", &Length) == NULL || Length == 0;
}

STATIC BOOLEAN Mt6991IdentityAncestors (CONST VOID *Fdt, INT32 Node) {
  for (; Node >= 0; Node = FdtParentOffset (Fdt, Node)) {
    if (!Mt6991IdentityBus (Fdt, Node)) { return FALSE; }
  }
  return TRUE;
}

STATIC BOOLEAN Mt6991CollectBanks (
  CONST VOID *Fdt, MT6991_RAM_RANGE *Banks, UINTN *BankCount, UINTN Capacity
  ) {
  INT32 Depth = 0;
  INT32 Node;
  *BankCount = 0;
  for (Node = FdtNextNode (Fdt, 0, &Depth); Node >= 0 && Depth > 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
    if (Depth != 1) { continue; }
    INT32 DTypeLen = 0;
    CONST CHAR8 *DType = (CONST CHAR8 *)FdtGetProp (Fdt, Node, "device_type", &DTypeLen);
    if (DType == NULL || DTypeLen < 7 || AsciiStrnCmp (DType, "memory", 6) != 0 || DType[6] != 0) { continue; }
    INT32 Ac = FdtAddressCells (Fdt, 0), Sc = FdtSizeCells (Fdt, 0);
    INT32 Length = 0;
    CONST UINT32 *Reg = (CONST UINT32 *)FdtGetProp (Fdt, Node, "reg", &Length);
    if (Reg == NULL || Ac < 1 || Ac > 2 || Sc < 1 || Sc > 2 || Length <= 0 || Length % (4 * (Ac + Sc))) { return FALSE; }
    for (INT32 I = 0; I < Length / 4; I += Ac + Sc) {
      if (*BankCount >= Capacity ||
          !Mt6991AddRange (Banks, BankCount, Capacity,
            Mt6991FdtCells (Reg + I, Ac), Mt6991FdtCells (Reg + I + Ac, Sc))) { return FALSE; }
    }
  }
  return *BankCount > 0;
}

STATIC BOOLEAN Mt6991AddNodeRanges (
  CONST VOID *Fdt, INT32 Node, INT32 Parent,
  MT6991_RAM_RANGE *Ranges, UINTN *Count, UINTN Capacity
  ) {
  INT32 Length = 0;
  INT32 Ac = FdtAddressCells (Fdt, Parent), Sc = FdtSizeCells (Fdt, Parent);
  CONST UINT32 *Reg = (CONST UINT32 *)FdtGetProp (Fdt, Node, "reg", &Length);
  if (Reg == NULL) { return TRUE; }
  if (Ac < 1 || Ac > 2 || Sc < 1 || Sc > 2 || Length <= 0 || Length % (4 * (Ac + Sc))) { return FALSE; }
  for (INT32 I = 0; I < Length / 4; I += Ac + Sc) {
    if (!Mt6991AddRange (Ranges, Count, Capacity, Mt6991FdtCells (Reg + I, Ac), Mt6991FdtCells (Reg + I + Ac, Sc))) { return FALSE; }
  }
  return TRUE;
}

STATIC BOOLEAN Mt6991ReserveDynamicPool (
  CONST VOID *Fdt, INT32 Node, INT32 Parent, CONST MT6991_RAM_RANGE *Banks, UINTN BankCount,
  MT6991_RAM_RANGE *Blocked, UINTN *BlockedCount, UINTN Capacity
  ) {
  INT32 Length = 0;
  INT32 Ac = FdtAddressCells (Fdt, Parent), Sc = FdtSizeCells (Fdt, Parent);
  CONST UINT32 *Property = (CONST UINT32 *)FdtGetProp (Fdt, Node, "reg", &Length);
  MT6991_RAM_RANGE Allowed[16], PoolBanks[64];
  UINTN AllowedCount = 0, PoolBankCount = 0;
  UINT64 Bytes, Alignment = 0x1000, Base, Available;
  if (Property != NULL) { return TRUE; }
  Property = (CONST UINT32 *)FdtGetProp (Fdt, Node, "size", &Length);
  if (Property == NULL) {
    return FdtGetProp (Fdt, Node, "alloc-ranges", &Length) == NULL;
  }
  if (Sc < 1 || Sc > 2 || Ac < 1 || Ac > 2 || Length != 4 * Sc) { return FALSE; }
  Bytes = Mt6991FdtCells (Property, Sc);
  if (Bytes == 0 || Bytes > 0x100000000ULL - 0xFFF) { return FALSE; }
  Bytes = (Bytes + 0xFFF) & ~0xFFFULL;
  Property = (CONST UINT32 *)FdtGetProp (Fdt, Node, "alignment", &Length);
  if (Property != NULL) {
    if (Length != 4 * Sc) { return FALSE; }
    Alignment = Mt6991FdtCells (Property, Sc);
    if (Alignment == 0 || (Alignment & (Alignment - 1))) { return FALSE; }
    if (Alignment < 0x1000) { Alignment = 0x1000; }
  }
  Property = (CONST UINT32 *)FdtGetProp (Fdt, Node, "alloc-ranges", &Length);
  if (Property == NULL) {
    for (UINTN I = 0; I < BankCount; I++) {
      if (!Mt6991AddRange (Allowed, &AllowedCount, ARRAY_SIZE (Allowed), Banks[I].Base, Banks[I].End - Banks[I].Base)) { return FALSE; }
    }
  } else {
    if (Length <= 0 || Length % (4 * (Ac + Sc))) { return FALSE; }
    for (INT32 I = 0; I < Length / 4; I += Ac + Sc) {
      if (!Mt6991AddRange (Allowed, &AllowedCount, ARRAY_SIZE (Allowed),
          Mt6991FdtCells (Property + I, Ac), Mt6991FdtCells (Property + I + Ac, Sc))) { return FALSE; }
    }
  }
  for (UINTN I = 0; I < BankCount; I++) {
    for (UINTN J = 0; J < AllowedCount; J++) {
      UINT64 Lo = Banks[I].Base > Allowed[J].Base ? Banks[I].Base : Allowed[J].Base;
      UINT64 End = Banks[I].End < Allowed[J].End ? Banks[I].End : Allowed[J].End;
      if (End > Lo && !Mt6991AddRange (PoolBanks, &PoolBankCount, ARRAY_SIZE (PoolBanks), Lo, End - Lo)) { return FALSE; }
    }
  }
  if (!Mt6991FindGap (PoolBanks, PoolBankCount, Blocked, *BlockedCount, Alignment, Bytes, &Base, &Available)) { return FALSE; }
  return Mt6991AddRange (Blocked, BlockedCount, Capacity, Base, Bytes);
}

STATIC BOOLEAN Mt6991WindowFromFdt (
  CONST VOID *Fdt, UINT64 BootFdt, CONST MT6991_RAM_RANGE *Fixed, UINTN FixedCount,
  UINT64 *Base, UINT64 *Size, UINTN *Exclusions
  ) {
  MT6991_RAM_RANGE Banks[MT6991_MAX_BANKS], Blocked[MT6991_MAX_BLOCKED];
  UINTN BankCount = 0, BlockedCount = 0;
  UINT64 Lo, Bytes;
  INT32 Node, Depth, Length = 0, Reserved;
  INT32 Parents[MT6991_FDT_MAX_DEPTH];
  if (FdtCheckHeader (Fdt) || !Mt6991IdentityBus (Fdt, 0) ||
      !Mt6991CollectBanks (Fdt, Banks, &BankCount, ARRAY_SIZE (Banks))) { return FALSE; }
  for (UINTN I = 0; I < FixedCount; I++) {
    if (Fixed[I].End < Fixed[I].Base || !Mt6991AddRange (Blocked, &BlockedCount,
        ARRAY_SIZE (Blocked), Fixed[I].Base, Fixed[I].End - Fixed[I].Base)) { return FALSE; }
  }
  if (!Mt6991AddRange (Blocked, &BlockedCount, ARRAY_SIZE (Blocked), BootFdt, FdtTotalSize (Fdt))) { return FALSE; }
  INTN ReserveCount = FdtGetNumberOfReserveMapEntries (Fdt);
  if (ReserveCount < 0) { return FALSE; }
  for (INTN I = 0; I < ReserveCount; I++) {
    if (FdtGetReserveMapEntry (Fdt, I, &Lo, &Bytes) ||
        !Mt6991AddRange (Blocked, &BlockedCount, ARRAY_SIZE (Blocked), Lo, Bytes)) { return FALSE; }
  }
  Reserved = FdtPathOffset (Fdt, "/reserved-memory");
  if (Reserved >= 0) {
    if (!Mt6991IdentityAncestors (Fdt, Reserved)) { return FALSE; }
    Depth = 0;
    Parents[0] = Reserved;
    for (Node = FdtNextNode (Fdt, Reserved, &Depth); Node >= 0 && Depth > 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
      if (Depth >= MT6991_FDT_MAX_DEPTH || !Mt6991IdentityBus (Fdt, Parents[Depth - 1])) { return FALSE; }
      Parents[Depth] = Node;
      if (!Mt6991AddNodeRanges (Fdt, Node, Parents[Depth - 1], Blocked, &BlockedCount, ARRAY_SIZE (Blocked))) { return FALSE; }
    }
  }
  Depth = 0;
  for (Node = FdtNextNode (Fdt, -1, &Depth); Node >= 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
    if (FdtStringListSearch (Fdt, Node, "compatible", "pkvm,protected-region") >= 0) {
      INT32 Parent = FdtParentOffset (Fdt, Node);
      if (FdtGetProp (Fdt, Node, "reg", &Length) == NULL ||
          !Mt6991IdentityAncestors (Fdt, Parent) ||
          !Mt6991AddNodeRanges (Fdt, Node, Parent, Blocked, &BlockedCount, ARRAY_SIZE (Blocked))) { return FALSE; }
    }
  }
  Node = FdtPathOffset (Fdt, "/chosen");
  if (Node >= 0) {
    CONST UINT32 *InitStart = (CONST UINT32 *)FdtGetProp (Fdt, Node, "linux,initrd-start", &Length);
    if (InitStart != NULL) {
      if (Length != 4 && Length != 8) { return FALSE; }
      Lo = Mt6991FdtCells (InitStart, Length / 4);
      CONST UINT32 *InitEnd = (CONST UINT32 *)FdtGetProp (Fdt, Node, "linux,initrd-end", &Length);
      if (InitEnd == NULL || (Length != 4 && Length != 8)) { return FALSE; }
      Bytes = Mt6991FdtCells (InitEnd, Length / 4);
      if (Bytes < Lo || !Mt6991AddRange (Blocked, &BlockedCount, ARRAY_SIZE (Blocked), Lo, Bytes - Lo)) { return FALSE; }
    } else if (FdtGetProp (Fdt, Node, "linux,initrd-end", &Length) != NULL) {
      return FALSE;
    }
  }
  if (Reserved >= 0) {
    Depth = 0;
    Parents[0] = Reserved;
    for (Node = FdtNextNode (Fdt, Reserved, &Depth); Node >= 0 && Depth > 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
      if (Depth >= MT6991_FDT_MAX_DEPTH) { return FALSE; }
      Parents[Depth] = Node;
      if (!Mt6991ReserveDynamicPool (Fdt, Node, Parents[Depth - 1], Banks, BankCount, Blocked, &BlockedCount, ARRAY_SIZE (Blocked))) { return FALSE; }
    }
  }
  *Exclusions = BlockedCount;
  return Mt6991ChooseWindow (Banks, BankCount, Blocked, BlockedCount, Base, Size);
}
