// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * OPPO Pad 6 (OPD2601) GOP driver on top of LK's already-running display pipeline.
 *
 * Safety model:
 *  - Framebuffer base/size comes only from SEC's FDT discovery (Mt6991GetFramebuffer).
 *  - Resolution/pitch/scanout address are probed READ-ONLY from FDT-discovered and
 *    MMU-mapped OVL EXDMA regions (offsets from MT6991 display IP), or FDT properties.
 *  - ZERO writes to DSI, OVL control, mutex, clock or PHY registers. The driver's
 *    only side effect is storing pixels into the validated DRAM scanout buffers
 *    and write-back of those caches. Command-mode panels that only refresh on a
 *    DSI trigger may require LK's own refresh cadence; GOP/FrameBufferBase is still
 *    valid for DarwinBoot and XNU's uke-video-console text output.
 */
#include <Uefi.h>
#include <Protocol/GraphicsOutput.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/FrameBufferBltLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/Mt6991PlatformLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Configuration/BootDevices.h>

STATIC EFI_GRAPHICS_OUTPUT_MODE_INFORMATION mInfo;
STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE mMode;
STATIC FRAME_BUFFER_CONFIGURE *mBlt;
STATIC UINTN mPitch, mWidth, mHeight;
STATIC UINT64 mScanouts[8];
STATIC UINTN mScanoutCount;

STATIC EFI_STATUS EFIAPI QueryMode (
  EFI_GRAPHICS_OUTPUT_PROTOCOL *This, UINT32 Number, UINTN *Size,
  EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **Info) {
  if (This == NULL || Size == NULL || Info == NULL) { return EFI_INVALID_PARAMETER; }
  if (Number != 0) { return EFI_UNSUPPORTED; }
  *Info = AllocateCopyPool (sizeof mInfo, &mInfo);
  if (*Info == NULL) { return EFI_OUT_OF_RESOURCES; }
  *Size = sizeof mInfo;
  return EFI_SUCCESS;
}

STATIC VOID SyncScanout (VOID) {
  for (UINTN I = 0; I < mScanoutCount; I++) {
    if (mScanouts[I] != mMode.FrameBufferBase) {
      CopyMem ((VOID *)(UINTN)mScanouts[I], (VOID *)(UINTN)mMode.FrameBufferBase, mMode.FrameBufferSize);
      WriteBackDataCacheRange ((VOID *)(UINTN)mScanouts[I], mMode.FrameBufferSize);
    }
  }
  MemoryFence ();
}

STATIC EFI_STATUS EFIAPI Blt (
  EFI_GRAPHICS_OUTPUT_PROTOCOL *This, EFI_GRAPHICS_OUTPUT_BLT_PIXEL *Buffer,
  EFI_GRAPHICS_OUTPUT_BLT_OPERATION Operation, UINTN Sx, UINTN Sy,
  UINTN Dx, UINTN Dy, UINTN Width, UINTN Height, UINTN Delta) {
  EFI_STATUS Status;
  EFI_TPL Tpl;
  if (This == NULL || mBlt == NULL) { return EFI_NOT_READY; }
  Tpl = gBS->RaiseTPL (TPL_NOTIFY);
  Status = FrameBufferBlt (mBlt, Buffer, Operation, Sx, Sy, Dx, Dy, Width, Height, Delta);
  if (!EFI_ERROR (Status) && Operation != EfiBltVideoToBltBuffer && Width != 0 && Height != 0) {
    WriteBackDataCacheRange ((VOID *)(UINTN)(mMode.FrameBufferBase + Dy * mPitch + Dx * 4),
      (Height - 1) * mPitch + Width * 4);
    MemoryFence ();
    SyncScanout ();
  }
  gBS->RestoreTPL (Tpl);
  return Status;
}

STATIC EFI_STATUS EFIAPI SetMode (EFI_GRAPHICS_OUTPUT_PROTOCOL *This, UINT32 Number) {
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL Black = {0, 0, 0, 255};
  if (This == NULL) { return EFI_INVALID_PARAMETER; }
  if (Number != 0) { return EFI_UNSUPPORTED; }
  return Blt (This, &Black, EfiBltVideoFill, 0, 0, 0, 0, mWidth, mHeight, 0);
}

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL mGop = {QueryMode, SetMode, Blt, &mMode};

STATIC BOOLEAN RecordScanout (UINT64 Address, UINT64 FrameBytes, UINT64 FbBase, UINT64 FbSize) {
  if (Address < FbBase || Address - FbBase > FbSize || FrameBytes > FbSize - (Address - FbBase)) { return FALSE; }
  for (UINTN J = 0; J < mScanoutCount; J++) { if (mScanouts[J] == Address) { return TRUE; } }
  if (mScanoutCount < ARRAY_SIZE (mScanouts)) {
    mScanouts[mScanoutCount++] = Address;
    return TRUE;
  }
  return FALSE;
}

STATIC BOOLEAN TryProbeFromSimpleFramebuffer (UINT64 FbBase, UINT64 FbSize) {
  CONST VOID *Fdt = (CONST VOID *)(UINTN)Mt6991GetFdtBase ();
  INT32 Node, Length = 0;
  CONST UINT32 *Width, *Height, *Stride;
  if (FdtCheckHeader (Fdt)) { return FALSE; }
  Node = FdtPathOffset (Fdt, "/chosen/simple-framebuffer");
  if (Node < 0) { return FALSE; }
  Width = (CONST UINT32 *)FdtGetProp (Fdt, Node, "width", &Length);
  if (Width == NULL || Length != 4) { return FALSE; }
  Height = (CONST UINT32 *)FdtGetProp (Fdt, Node, "height", &Length);
  if (Height == NULL || Length != 4) { return FALSE; }
  Stride = (CONST UINT32 *)FdtGetProp (Fdt, Node, "stride", &Length);
  if (Stride == NULL || Length != 4) { return FALSE; }
  UINTN W = Fdt32ToCpu (*Width), H = Fdt32ToCpu (*Height), S = Fdt32ToCpu (*Stride);
  if (W < 320 || W > 4096 || H < 320 || H > 4096 || S < W * 4 || (S & 3) != 0 ||
      (UINT64)S * H > FbSize) { return FALSE; }
  mWidth = W;
  mHeight = H;
  mPitch = S;
  mInfo.PixelFormat = PixelBlueGreenRedReserved8BitPerColor;
  return RecordScanout (FbBase, S * H, FbBase, FbSize);
}

STATIC BOOLEAN TryProbeFromExdma (UINT64 FbBase, UINT64 FbSize) {
  UINTN Count = Mt6991GetExdmaCount ();
  BOOLEAN Found = FALSE;
  for (UINTN R = 0; R < Count; R++) {
    UINT64 Base = 0, RegionSize = 0;
    if (EFI_ERROR (Mt6991GetExdmaRegion (R, &Base, &RegionSize)) || RegionSize < 0x1000) { continue; }
    /* Read-only MT6991 EXDMA register offsets (identical across FDT-discovered regions). */
    UINT32 Enabled = MmioRead32 ((UINTN)Base + 0x20);
    UINT32 Layer = MmioRead32 ((UINTN)Base + 0x40);
    DEBUG ((DEBUG_INFO, "OPD2601: EXDMA %lx en=%x layer=%x\n", Base, Enabled, Layer));
    if (!(Enabled & BIT0) || !(Layer & BIT0)) { continue; }
    UINT32 SizeReg = MmioRead32 ((UINTN)Base + 0x48);
    UINT32 Format = MmioRead32 ((UINTN)Base + 0x50);
    UINTN Pitch = MmioRead32 ((UINTN)Base + 0x2F4) & 0xFFFF;
    UINT32 Con = MmioRead32 ((UINTN)Base + 0x300);
    UINT64 Address = MmioRead32 ((UINTN)Base + 0xF40) | ((UINT64)(MmioRead32 ((UINTN)Base + 0xF4C) & 15) << 32);
    UINTN Width = SizeReg & 0xFFF, Height = (SizeReg >> 16) & 0xFFF;
    DEBUG ((DEBUG_WARN, "OPD2601: EXDMA %lx candidate %ux%u pitch=%lu fmt=%x con=%x addr=%lx\n",
      Base, Width, Height, (UINT64)Pitch, Format, Con, Address));
    if ((Layer & (BIT4 | BIT8)) || (Con & BIT9) || Width < 320 || Width > 4096 ||
        Height < 320 || Height > 4096 || Pitch < Width * 4 || (Pitch & 15) != 0 ||
        (UINT64)Pitch * Height > FbSize) { continue; }
    if (!Found) {
      if (!RecordScanout (Address, (UINT64)Pitch * Height, FbBase, FbSize)) { continue; }
      mWidth = Width;
      mHeight = Height;
      mPitch = Pitch;
      mInfo.PixelFormat = (Format & BIT16) ?
        PixelRedGreenBlueReserved8BitPerColor : PixelBlueGreenRedReserved8BitPerColor;
      Found = TRUE;
    } else if (mWidth == Width && mHeight == Height && mPitch == Pitch) {
      RecordScanout (Address, (UINT64)Pitch * Height, FbBase, FbSize);
    }
  }
  return Found;
}

EFI_STATUS EFIAPI Opd2601DisplayInitialize (EFI_HANDLE Image, EFI_SYSTEM_TABLE *SystemTable) {
  EFI_STATUS Status;
  UINTN ConfigSize = 0;
  UINT64 FbBase = 0, FbSize = 0;

  if (EFI_ERROR (Mt6991GetFramebuffer (&FbBase, &FbSize)) || FbBase == 0 || FbSize == 0) {
    DEBUG ((DEBUG_ERROR, "OPD2601: no FDT-verified framebuffer extent; GOP disabled\n"));
    return EFI_UNSUPPORTED;
  }

  if (!TryProbeFromSimpleFramebuffer (FbBase, FbSize) && !TryProbeFromExdma (FbBase, FbSize)) {
    DEBUG ((DEBUG_WARN, "OPD2601: no validated scanout geometry; GOP disabled (fb=%lx size=%lx)\n", FbBase, FbSize));
    return EFI_NOT_FOUND;
  }

  mInfo.HorizontalResolution = (UINT32)mWidth;
  mInfo.VerticalResolution = (UINT32)mHeight;
  mInfo.PixelsPerScanLine = (UINT32)(mPitch / 4);
  mMode.MaxMode = 1;
  mMode.Mode = 0;
  mMode.Info = &mInfo;
  mMode.SizeOfInfo = sizeof mInfo;
  mMode.FrameBufferBase = mScanouts[0];
  mMode.FrameBufferSize = mPitch * mHeight;

  Status = FrameBufferBltConfigure ((VOID *)(UINTN)mMode.FrameBufferBase, &mInfo, NULL, &ConfigSize);
  if (Status != EFI_BUFFER_TOO_SMALL || ConfigSize == 0) { return EFI_DEVICE_ERROR; }
  mBlt = AllocatePool (ConfigSize);
  if (mBlt == NULL) { return EFI_OUT_OF_RESOURCES; }
  Status = FrameBufferBltConfigure ((VOID *)(UINTN)mMode.FrameBufferBase, &mInfo, mBlt, &ConfigSize);
  if (!EFI_ERROR (Status)) {
    Status = gBS->InstallMultipleProtocolInterfaces (&Image, &gEfiDevicePathProtocolGuid,
      &DisplayDevicePath, &gEfiGraphicsOutputProtocolGuid, &mGop, NULL);
  }
  if (EFI_ERROR (Status)) { FreePool (mBlt); mBlt = NULL; }
  DEBUG ((DEBUG_WARN, "OPD2601: GOP status=%r %ux%u pitch=%lu fb=%lx fmt=%u scanouts=%lu mmio-writes=0\n",
    Status, mWidth, mHeight, (UINT64)mPitch, mMode.FrameBufferBase, mInfo.PixelFormat, (UINT64)mScanoutCount));
  return Status;
}
