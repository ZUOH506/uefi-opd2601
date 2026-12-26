// SPDX-License-Identifier: BSD-2-Clause-Patent
// MT6991 PMIF SWINF2 read-only PMIC transaction for OPPO Pad 6 (MT6363).
// Register contract from official MediaTek spmi-mtk-pmif-core.c and mt6363.dtsi.
// BIT29 (write) is never set in PMIF_ACC; only read transactions are issued.
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/IoLib.h>
#include <Library/Mt6991PlatformLib.h>
#include <Library/TimerLib.h>
#include "PmicKeys.h"

#define PMIF_ACC      0x880
#define PMIF_RDATA    0x894
#define PMIF_VLD_CLR  0x8A4
#define PMIF_STA      0x8A8

STATIC BOOLEAN mReady, mHaveRaw;
STATIC UINT8 mLastRaw;
STATIC UINT64 mNextPoll;
STATIC UINTN mChanges;

STATIC EFI_STATUS ReadTopStatus (UINT8 *Value) {
  UINT32 State = MmioRead32 ((UINTN)OPD2601_PMIF_BASE + PMIF_STA);
  if (((State >> 1) & 7) != 0) { return EFI_NOT_READY; }
  MmioWrite32 ((UINTN)OPD2601_PMIF_BASE + PMIF_ACC, (3U << 30) | (4U << 24) | 0x1E);
  for (UINTN I = 0; I < 1000; I++) {
    State = MmioRead32 ((UINTN)OPD2601_PMIF_BASE + PMIF_STA);
    if (((State >> 1) & 7) == 6) {
      *Value = (UINT8)MmioRead32 ((UINTN)OPD2601_PMIF_BASE + PMIF_RDATA);
      MmioWrite32 ((UINTN)OPD2601_PMIF_BASE + PMIF_VLD_CLR, 1);
      return (State & BIT18) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
    }
    MicroSecondDelay (10);
  }
  return EFI_TIMEOUT;
}

/* Find the SID=4 child of the spmi bus regardless of node unit-name formatting. */
STATIC INT32 FindPmicChild (CONST VOID *Fdt, INT32 SpmiNode) {
  INT32 Ac = FdtAddressCells (Fdt, SpmiNode), Sc = FdtSizeCells (Fdt, SpmiNode);
  if (Sc != 0 || (Ac != 1 && Ac != 2)) { return -1; }
  INT32 Depth = 0;
  for (INT32 Node = FdtNextNode (Fdt, SpmiNode, &Depth); Node >= 0 && Depth > 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
    if (Depth != 1) { continue; }
    INT32 Length = 0;
    CONST UINT32 *Reg = (CONST UINT32 *)FdtGetProp (Fdt, Node, "reg", &Length);
    if (Reg == NULL || Length != 4 * Ac) { continue; }
    UINT64 Usid = 0;
    for (INT32 I = 0; I < Ac; I++) { Usid = (Usid << 32) | Fdt32ToCpu (Reg[I]); }
    if (Usid != 4) { continue; }
    INT32 CompLen = 0;
    CONST CHAR8 *Comp = (CONST CHAR8 *)FdtGetProp (Fdt, Node, "compatible", &CompLen);
    if (Comp != NULL && FdtStringListSearch (Fdt, Node, "compatible", "mediatek,mt6363") < 0) { continue; }
    return Node;
  }
  return -1;
}

STATIC BOOLEAN HasPowerKey116 (CONST VOID *Fdt, INT32 KeysNode) {
  INT32 Depth = 0, Length = 0;
  for (INT32 Node = FdtNextNode (Fdt, KeysNode, &Depth); Node >= 0 && Depth > 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
    if (Depth != 1) { continue; }
    CONST UINT32 *Codes = (CONST UINT32 *)FdtGetProp (Fdt, Node, "linux,keycodes", &Length);
    if (Codes != NULL && Length >= 4 && Fdt32ToCpu (Codes[0]) == 116) { return TRUE; }
  }
  return FALSE;
}

VOID OpdPmicKeysInitialize (CONST VOID *Fdt) {
  if (Fdt == NULL || FdtCheckHeader (Fdt)) { return; }
  INT32 Spmi = FdtPathOffset (Fdt, "/spmi@1c01a000");
  if (Spmi < 0 || FdtStringListSearch (Fdt, Spmi, "compatible", "mediatek,mt6991-spmi") < 0) { return; }
  INT32 Parent = FdtParentOffset (Fdt, Spmi);
  INT32 Ac = FdtAddressCells (Fdt, Parent), Sc = FdtSizeCells (Fdt, Parent);
  INT32 Length = 0;
  CONST UINT32 *Reg = (CONST UINT32 *)FdtGetProp (Fdt, Spmi, "reg", &Length);
  if (Reg == NULL || (Ac != 2 && Ac != 1) || (Sc != 2 && Sc != 1) || Length < 4 * (Ac + Sc)) { return; }
  UINT64 Base = 0, Size = 0;
  for (INT32 I = 0; I < Ac; I++) { Base = (Base << 32) | Fdt32ToCpu (Reg[I]); }
  for (INT32 I = 0; I < Sc; I++) { Size = (Size << 32) | Fdt32ToCpu (Reg[Ac + I]); }
  if (Base != OPD2601_PMIF_BASE || Size < 0x8B0) { return; }

  CONST UINT32 *Mask = (CONST UINT32 *)FdtGetProp (Fdt, Spmi, "spmi-dev-mask", &Length);
  if (Mask == NULL || Length != 4 || (Fdt32ToCpu (*Mask) & BIT4)) { return; }

  INT32 Pmic = FindPmicChild (Fdt, Spmi);
  if (Pmic < 0) { return; }
  /* Locate mt6363keys among children of the PMIC node by compatible. */
  INT32 Depth = 0, Keys = -1;
  for (INT32 Node = FdtNextNode (Fdt, Pmic, &Depth); Node >= 0 && Depth > 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
    if (Depth == 1 && FdtStringListSearch (Fdt, Node, "compatible", "mediatek,mt6363-keys") >= 0) { Keys = Node; break; }
  }
  if (Keys < 0 || !HasPowerKey116 (Fdt, Keys)) { return; }

  DEBUG ((DEBUG_WARN, "OPD2601: PMIF probe ctrl=%x SWINF2-STA=%x SID4 path=M\n",
    MmioRead32 ((UINTN)OPD2601_PMIF_BASE), MmioRead32 ((UINTN)OPD2601_PMIF_BASE + PMIF_STA)));
  if (!(MmioRead32 ((UINTN)OPD2601_PMIF_BASE) & BIT0)) { return; }
  mReady = TRUE;
}

EFI_STATUS OpdPmicKeysPoll (UINT64 Now, UINT8 *Raw) {
  EFI_STATUS Status;
  if (!mReady || Now < mNextPoll) { return EFI_NOT_READY; }
  mNextPoll = Now + 20000000ULL;
  Status = ReadTopStatus (Raw);
  if (EFI_ERROR (Status)) {
    mReady = FALSE;
    DEBUG ((DEBUG_WARN, "OPD2601: PMIC key sampling disabled status=%r SWINF2=%x\n", Status,
      MmioRead32 ((UINTN)OPD2601_PMIF_BASE + PMIF_STA)));
    return Status;
  }
  if (!mHaveRaw || *Raw != mLastRaw) {
    if (mChanges++ < 64) {
      DEBUG ((DEBUG_WARN, "OPD2601: MT6363 TOPSTATUS=%x time-ms=%lu\n", *Raw, Now / 1000000ULL));
    }
    mLastRaw = *Raw;
    mHaveRaw = TRUE;
  }
  return EFI_SUCCESS;
}
