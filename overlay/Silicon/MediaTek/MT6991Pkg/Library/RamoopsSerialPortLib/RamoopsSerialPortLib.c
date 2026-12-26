// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * OPPO Pad 6 bring-up SerialPortLib: volatile in-memory ring buffer ONLY.
 *
 * Unlike Dali's ramoops logger, this deliberately never writes to an external
 * physical pstore/ramoops address: OPPO Pad 6's pstore carveout is not yet
 * verified from a live FDT, and writing an arbitrary address could corrupt LK
 * or kernel memory. Each linked module owns a private static buffer that lives
 * in its own allocated SEC/DXE image memory (already inside the UEFI map).
 * Visible console output is provided by GOP / ConOut once DisplayDxe is up.
 */
#include <Library/BaseLib.h>
#include <Library/ArmLib.h>
#include <Library/SerialPortLib.h>

#define OPD_RING_SIZE  (64U * 1024U)
#define OPD_RING_DATA  (OPD_RING_SIZE - 16U)

typedef struct {
  volatile UINT32 Magic;
  volatile UINT32 Head;
  volatile UINT32 Count;
  volatile UINT32 Wraps;
  volatile UINT8 Data[OPD_RING_DATA];
} OPD_DEBUG_RING;

STATIC OPD_DEBUG_RING mRing;

UINTN EFIAPI SerialPortWrite (IN UINT8 *Buffer, IN UINTN NumberOfBytes) {
  if (Buffer == NULL || NumberOfBytes == 0) { return 0; }
  BOOLEAN Interrupts = ArmGetInterruptState ();
  ArmDisableInterrupts ();
  if (mRing.Magic != 0x4F504432U || mRing.Head >= OPD_RING_DATA || mRing.Count > OPD_RING_DATA) {
    mRing.Head = 0;
    mRing.Count = 0;
    mRing.Wraps = 0;
    MemoryFence ();
    mRing.Magic = 0x4F504432U;
  }
  for (UINTN Index = 0; Index < NumberOfBytes; Index++) {
    UINT32 At = mRing.Head;
    mRing.Data[At] = Buffer[Index];
    At = (At + 1U == OPD_RING_DATA) ? 0U : At + 1U;
    mRing.Head = At;
    if (mRing.Count < OPD_RING_DATA) { mRing.Count++; }
    else { mRing.Wraps++; }
  }
  MemoryFence ();
  if (Interrupts) { ArmEnableInterrupts (); }
  return NumberOfBytes;
}

RETURN_STATUS EFIAPI SerialPortInitialize (VOID) { return RETURN_SUCCESS; }
UINTN EFIAPI SerialPortRead (OUT UINT8 *Buffer, IN UINTN NumberOfBytes) { return 0; }
BOOLEAN EFIAPI SerialPortPoll (VOID) { return FALSE; }
RETURN_STATUS EFIAPI SerialPortSetControl (IN UINT32 Control) { return RETURN_UNSUPPORTED; }
RETURN_STATUS EFIAPI SerialPortGetControl (OUT UINT32 *Control) { return RETURN_UNSUPPORTED; }
RETURN_STATUS EFIAPI SerialPortSetAttributes (IN OUT UINT64 *BaudRate, IN OUT UINT32 *ReceiveFifoDepth,
  IN OUT UINT32 *Timeout, IN OUT EFI_PARITY_TYPE *Parity, IN OUT UINT8 *DataBits,
  IN OUT EFI_STOP_BITS_TYPE *StopBits) { return RETURN_UNSUPPORTED; }
