// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/IoLib.h>
#include <Library/KeypadDeviceLib.h>
#include <Library/Mt6991PlatformLib.h>
#include <Library/TimerLib.h>
#include "KeypadTiming.h"
#include "PmicKeys.h"

#define MAX_GPIO_KEYS 4

typedef struct {
  UINT16 Pin;
  BOOLEAN ActiveLow;
  UINT16 Scan;
  CHAR16 Unicode;
  DALI_KEY_STATE State;
} OPD_GPIO_KEY;

STATIC UINTN mGpioKeyCount;
STATIC OPD_GPIO_KEY mGpioKeys[MAX_GPIO_KEYS];
STATIC DALI_KEY_STATE mPower, mPmicDown;
STATIC UINT64 mGpioBase;
STATIC UINTN mGpioDownCount;

STATIC UINT16 KeyCodeToScan (UINT32 Code, UINT16 *OutScan, CHAR16 *OutUnicode) {
  *OutScan = SCAN_NULL;
  *OutUnicode = 0;
  switch (Code) {
    case 114: *OutScan = SCAN_DOWN; return 1;  /* KEY_VOLUMEDOWN */
    case 115: *OutScan = SCAN_UP;   return 1;  /* KEY_VOLUMEUP */
    default: return 0;                          /* Power (116) handled via PMIC */
  }
}

STATIC VOID DiscoverGpioKeys (CONST VOID *Fdt) {
  mGpioKeyCount = 0;
  mGpioDownCount = 0;
  INT32 PioNode = -1;
  INT32 Depth = 0;
  for (INT32 Node = FdtNextNode (Fdt, -1, &Depth); Node >= 0; Node = FdtNextNode (Fdt, Node, &Depth)) {
    if (FdtStringListSearch (Fdt, Node, "compatible", "mediatek,mt6991-pinctrl") >= 0) { PioNode = Node; break; }
  }
  UINT32 PioPhandle = PioNode >= 0 ? FdtGetPhandle (Fdt, PioNode) : 0;
  mGpioBase = Mt6991GetGpioBase ();

  Depth = 0;
  for (INT32 Group = FdtNextNode (Fdt, -1, &Depth); Group >= 0; Group = FdtNextNode (Fdt, Group, &Depth)) {
    if (FdtStringListSearch (Fdt, Group, "compatible", "gpio-keys") < 0) { continue; }
    if (FdtStringListSearch (Fdt, Group, "status", "disabled") >= 0 ||
        FdtStringListSearch (Fdt, Group, "status", "fail") >= 0) { continue; }
    INT32 ChildDepth = 0;
    for (INT32 Node = FdtNextNode (Fdt, Group, &ChildDepth); Node >= 0 && ChildDepth > 0;
         Node = FdtNextNode (Fdt, Node, &ChildDepth)) {
      if (ChildDepth != 1 || mGpioKeyCount >= MAX_GPIO_KEYS) { continue; }
      INT32 Length = 0;
      CONST UINT32 *Code = (CONST UINT32 *)FdtGetProp (Fdt, Node, "linux,code", &Length);
      if (Code == NULL || Length != 4) {
        Code = (CONST UINT32 *)FdtGetProp (Fdt, Node, "linux,keycodes", &Length);
      }
      if (Code == NULL || Length < 4) { continue; }
      UINT16 Scan = SCAN_NULL;
      CHAR16 Unicode = 0;
      if (!KeyCodeToScan (Fdt32ToCpu (*Code), &Scan, &Unicode)) { continue; }

      CONST UINT32 *Pins = (CONST UINT32 *)FdtGetProp (Fdt, Node, "gpios", &Length);
      if (Pins == NULL || Length < 12) { continue; }
      if (PioPhandle != 0 && Fdt32ToCpu (Pins[0]) != PioPhandle) { continue; }
      UINT32 Pin = Fdt32ToCpu (Pins[1]), Flags = Fdt32ToCpu (Pins[2]);
      if (Pin > 511) { continue; }

      /* Read-only pad sanity: input direction (DIR==0), allowed mode. Never write pinmux/pulls. */
      UINTN DirReg = (UINTN)(mGpioBase + (Pin / 32) * 0x10);
      UINTN DinReg = (UINTN)(mGpioBase + 0x200 + (Pin / 32) * 0x10);
      UINTN ModeReg = (UINTN)(mGpioBase + 0x300 + (Pin / 8) * 0x10);
      UINT32 Dir = (MmioRead32 (DirReg) >> (Pin % 32)) & 1U;
      UINT32 Mode = (MmioRead32 (ModeReg) >> ((Pin % 8) * 4)) & 0xFU;
      if (Dir != 0 || !(Mode == 0 || (Pin == 60 && Mode == 1))) {
        DEBUG ((DEBUG_WARN, "OPD2601: GPIO%u skipped mode=%u dir=%u (read-only policy)\n", Pin, Mode, Dir));
        continue;
      }
      OPD_GPIO_KEY *Key = &mGpioKeys[mGpioKeyCount++];
      ZeroMem (Key, sizeof *Key);
      Key->Pin = (UINT16)Pin;
      Key->ActiveLow = (Flags & 1U) != 0;
      Key->Scan = Scan;
      Key->Unicode = Unicode;
      if (Scan == SCAN_DOWN) { mGpioDownCount++; }
      DEBUG ((DEBUG_WARN, "OPD2601: GPIO%u key registered scan=%x active-low=%u din-reg=%lx\n",
        Pin, Scan, Key->ActiveLow, (UINT64)(DinReg - mGpioBase)));
    }
  }
}

RETURN_STATUS EFIAPI KeypadDeviceConstructor (VOID) {
  CONST VOID *Fdt = (CONST VOID *)(UINTN)Mt6991GetFdtBase ();
  (void)DaliKeySample; /* header also provides hold-to-enter helper for optional menus */
  if (!FdtCheckHeader (Fdt)) {
    OpdPmicKeysInitialize (Fdt);
    DiscoverGpioKeys (Fdt);
  }
  return RETURN_SUCCESS;
}

EFI_STATUS EFIAPI KeypadDeviceReset (KEYPAD_DEVICE_PROTOCOL *This) {
  for (UINTN Index = 0; Index < MAX_GPIO_KEYS; Index++) {
    ZeroMem (&mGpioKeys[Index].State, sizeof mGpioKeys[Index].State);
  }
  ZeroMem (&mPower, sizeof mPower);
  ZeroMem (&mPmicDown, sizeof mPmicDown);
  return EFI_SUCCESS;
}

STATIC VOID PushKey (KEYPAD_RETURN_API *Api, UINT16 Scan, CHAR16 Unicode, UINT64 Now, CONST CHAR8 *Source) {
  EFI_KEY_DATA Key = {0};
  Key.Key.ScanCode = Scan;
  Key.Key.UnicodeChar = Unicode;
  Api->PushEfikeyBufTail (Api, &Key);
  DEBUG ((DEBUG_WARN, "OPD2601: keypad event scan=%x unicode=%x time-ms=%lu source=%a\n",
    Scan, Unicode, Now / 1000000ULL, Source));
}

EFI_STATUS EFIAPI KeypadDeviceGetKeys (KEYPAD_DEVICE_PROTOCOL *This, KEYPAD_RETURN_API *Api, UINT64 Delta) {
  UINT64 Now;
  UINT8 PmicRaw;
  if (Api == NULL) { return EFI_INVALID_PARAMETER; }
  Now = GetTimeInNanoSecond (GetPerformanceCounter ());
  if (!EFI_ERROR (OpdPmicKeysPoll (Now, &PmicRaw))) {
    /* MT6363 TOPSTATUS: BIT1 power (low active), BIT3 volume-down (low active). */
    if (DaliKeyPressSample (&mPower, (PmicRaw & BIT1) == 0, Now)) {
      PushKey (Api, SCAN_NULL, CHAR_CARRIAGE_RETURN, Now, "pmic-power");
    }
    if (mGpioDownCount == 0 && DaliKeyPressSample (&mPmicDown, (PmicRaw & BIT3) == 0, Now)) {
      PushKey (Api, SCAN_DOWN, 0, Now, "pmic-volume-down");
    }
  }
  for (UINTN Index = 0; Index < mGpioKeyCount; Index++) {
    OPD_GPIO_KEY *Key = &mGpioKeys[Index];
    UINTN DinReg = (UINTN)(mGpioBase + 0x200 + (Key->Pin / 32) * 0x10);
    UINT32 Bit = (MmioRead32 (DinReg) >> (Key->Pin % 32)) & 1U;
    BOOLEAN Pressed = Key->ActiveLow ? (Bit == 0) : (Bit != 0);
    if (DaliKeyPressSample (&Key->State, Pressed, Now)) {
      PushKey (Api, Key->Scan, Key->Unicode, Now, "gpio-key");
    }
  }
  return EFI_SUCCESS;
}
