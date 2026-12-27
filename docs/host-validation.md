# Host-side validation record (OPPO Pad 6 / OPD2601 UEFI overlay)

Scope of this document: checks **actually executed on Linux x86_64 host** against this repository.
Nothing in this file claims on-device execution on OPPO Pad 6.

## 1. Base revisions and real headers used

- UEFI-Dali base: `localhosts-A/UEFI-Dali` commit `58729eb922b608b3691fbc59c04b2f35e0de75d2` (`ci/base-revision`).
- Mu_Basecore gitlink pin read from that commit: `3c9c7b2e211e62d2a954ad760a36fe05adc43aa3`
  (official `microsoft/mu_basecore`). Real headers obtained via blobless sparse checkout of `*/Include/**`.
- mu_plus (`Common/Mu`) gitlink pin: `b8d46c71610318e36a661819e1e3c0b8bdda413a`.
- Silicium headers: extracted via `git archive` from the pinned UEFI-Dali checkout
  (`Silicon/Silicium/SiliciumPkg/Include/...`).
- `MT6991Pkg` headers: from the pinned UEFI-Dali tree and this repository's overlay.

## 2. Checks that PASS

### 2.1 Overlay static cross-check (`python3 tools/check_overlay.py`)

Result:
`OVERLAY STATIC CHECK PASS: 7 INF files, unique GUIDs, symbols, FDF/DEC/DSC/DXE.inc consistent`

Covers:
- Unique `FILE_GUID` across all overlay `.inf` files; `ENTRY_POINT` / `CONSTRUCTOR` symbols present in module C sources;
  `[Sources]` files exist on disk.
- FDF RAW `FILE` GUID equals `gOpd2601PayloadFileGuid` from `opd2601.dec` (both formatted as standard dashed GUID).
- FDF references `$(WORKSPACE)/out/opd2601-payload.img` and embeds `MT6991Pkg/Sec/Sec.inf` (present in overlay).
- Local `opd2601Pkg` INF set in DSC `[Components]` equals local INF set in `Include/DXE.inc` (8 components total,
  including `DarwinBoot.inf` and UniXNU INF entries resolved via `PACKAGES_PATH`).
- Forbidden Dali address macros and pstore offsets (`0xAEC0*`, `DALI_FD_`, etc.) absent from sources.
- **Library-class dependency audit** (added after real audit findings): checks that C sources calling
  `Mt6991*` platform APIs, `BaseMemoryLib` memory primitives, `TimerLib` delays or `IoLib` `Mmio*` helpers
  have the corresponding library class in their consuming `.inf` `[LibraryClasses]`.

### 2.2 Findings fixed by the audits above (real link-time issues caught pre-build)

1. `DisplayDxe.inf` and `KeypadDeviceLib.inf` called `Mt6991GetExdmaCount` / `Mt6991GetExdmaRegion` /
   `Mt6991GetFdtBase` / `Mt6991GetFramebuffer` / `Mt6991GetGpioBase` without declaring `Mt6991PlatformLib`
   in `[LibraryClasses]`. Without a full EDK2 build this would only have surfaced at link time. Fixed and
   locked in by the `check_overlay.py` rule above.
2. `PollingCpuLib.inf` `BASE_NAME` renamed from `DaliPollingCpuLib` to `Opd2601PollingCpuLib`.
3. `DisplayDxe.c` earlier used non-existent `mMode.ModeNumber`; real `EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE` field
   is `Mode`, fixed (`mMode.Mode = 0`) and verified with real headers.
4. Cross-checked all `[PcdsFixedAtBuild]` entries in `opd2601.dsc` against Dali's proven `dali.dsc` and
   `.dec` files (`gSiliciumPkgTokenSpaceGuid.PcdTimerFreqOverwrite` and all SMBIOS PCDs verified present).
5. `PlatformLib.inf` is intentionally inherited from upstream UEFI-Dali (its `[LibraryClasses]` —
   `BaseLib`, `BaseMemoryLib`, `FdtLib`, `SerialPortLib`, `PrintLib`, `ArmSmcLib`, `IoLib` — was checked to
   cover every library function called by our `PlatformLib.c` and inline helpers in `MemoryWindow*.h`).

### 2.3 Python unit tests (`python3 -m unittest discover -s tests -v`)

8 tests pass in ~1.5 s on Linux with `dtc`, cross `clang`/`ld.lld`/`llvm-objcopy`, and `lz4` installed:

- `LayoutTests`: multi-bank DRAM + fixed `reserved-memory` + `alloc-ranges` dynamic pools + `pkvm` +
  `linux,initrd` + `/memreserve/` synthetic FDT via real `dtc`; joint UEFI/XNU layout avoids all blocked ranges;
  `verify_arena` rejects arena overlapping a synthetic carveout (`collision@be000000`); tiny banks raise clean
  `RuntimeError`; boot v4 header `kernel`/`ramdisk` load ranges parsed from stock header.
- `PackBootTests`: partition name guard rejects `lk_b`, `preloader`, `vbmeta_system`, `tee1`, `dtbo_a`, `scp_b`,
  `super`, `boot_custom_x`, allows `boot`/`boot_a`/`boot_b`; real cross-assembly of `Opd2601Shim.S` verifies
  exactly 4096 bytes and `ARM\x64` / `image_size` header fields; full `pack()` with synthetic 64 MiB FD produces
  4 KiB-aligned boot v4 image whose `lz4 -d -c` decompressed kernel equals input FD byte-for-byte; FDT collision
  makes `pack()` refuse; `header_version = 3` template rejected.
- `SyncLayoutTests`: default `overlay/` internal consistency; temp-copy write-then-check roundtrip; deliberately
  corrupted DSC stack PCD detected.

### 2.4 C cross-syntax checks with real headers (`tests/check_c_syntax.py`)

Command pattern:

```sh
clang --target=aarch64-none-elf -march=armv8-a -ffreestanding -fshort-wchar \
  -fsyntax-only -Wall -Wextra -Wno-unused-parameter -Werror
```

All **9/9** C translation units pass with **0 warnings** under `-Werror` against the real Mu_Basecore,
mu_plus, Silicium and MT6991 headers:
`DiagnosticBdsDxe.c`, `DisplayDxe.c`, `PayloadDxe.c`, `KeypadDeviceLib.c`, `PmicKeys.c`, `PlatformLib.c`,
`RamoopsSerialPortLib.c`, `Sec.c`, `ArchSec.c`.

Notes: `check_c_syntax.py` uses a temporary syntax-only `PcdLib.h` macro shim and `gOpd2601PayloadFileGuid`
extern because EDK2 `AutoGen` is not run by this check. The shim only lives in a `TemporaryDirectory`.

### 2.5 ARM64 assembly and Shim / packing checks

- All 4 `.S` files (`Opd2601Shim.S`, `PollingCpuLib/Cpu.S`, `Sec/AArch64/Exception.S`, `Helper.S`,
  `ModuleEntryPoint.S`) are **byte-identical to pinned upstream UEFI-Dali** (verified via `git show` + `diff`).
  Their sources are handled by EDK2's `Trim --asm-file` + `AutoGen.h` + `clang` pipeline during real builds.
- `Opd2601Shim.S` was cross-assembled and linked standalone (unit test) to exactly 4096 bytes with
  `text_offset = 0x80000`, `image_size = 4096 + FD_SIZE` and magic `"ARM\x64"` at offset 56.
- `PollingCpuLib/Cpu.S` instruction stream cross-assembles cleanly (`CpuFlushTlb`, `CpuSleep` exported) when
  standard EDK2 assembly macros (`GCC_ASM_EXPORT`, `ASM_PFX`, `AARCH64_BTI`) are defined.
- `bash -n scripts/prepare-workspace.sh scripts/build-all.sh` passes.

## 2b. Full EDK II CLANGPDB host link (VERIFIED on Linux, NOT a bootable image)

- Initialized the required nested `Mu_Basecore` submodules `mipisyst` and `libspdm` (now included in
  `scripts/prepare-workspace.sh`; without them unconditional `.dec` `[Includes]` cause AutoGen `error 000E`)
  and verified the exact MuPatches with `tools/verify_mu_patches.py` (`PASS`).
- Built EDK2 BaseTools and ran UniXNU's `firmware.build` against `opd2601.dsc` (`-a AARCH64 -t CLANGPDB`,
  `ENABLE_SECUREBOOT="0"`), using a synthetic 64 MiB FAT placed at `out/opd2601-payload.img` and `--skip-preflight`.
- Result: **exit 0**. `Build/opd2601Pkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd` is exactly **67,108,864 (`0x4000000`) bytes**
  with the FV header at `0x0` (`_FVH` signature at `0x28`, `FVMAIN_COMPACT`), with AutoGen, `GenFw` and FV compression all executed.
  Only one upstream warning appeared (`ArmPsciResetSystemLib.inf does not support LIBRARY_CLASS HwResetSystemLib`).
- Because it used `--skip-preflight`, a dummy FAT and the default `FD_BASE=0xc0000000`, this FD is **only evidence that
  the source links — never a flashable or bootable firmware image**.
- Negative check: running `UniXNU-opd2601/scripts/prepare-uefi-payload.py` normally against the checked-in
  `memory@0` (`status="disabled"`) correctly **fails closed (exit 1)**.

## 3. NOT verified (explicit honesty boundary)

The following were **not** executed in this sandbox and are required before claiming a working image:

1. **A preflight-passing bootable FD with the real `payload.img` and ABI-correct `kernel.macho`**:
   requires a verified prelinked `kernel.macho` (see `UniXNU-opd2601` `linux-kernel-build.yml` / `kernel-build.yml`),
   `apply-board-fdt.py --write` from a live OPD2601 FDT, and running `firmware` without `--skip-preflight`.
2. **Boot-time `MemoryInitPei` overlap validation and SEC/DXE execution** on real hardware (logic written to
   satisfy Dali's `MemoryMapLib`/`MemoryInitPei` rules: sorted non-overlapping `>= PcdSystemMemoryBase` entries,
   `"DXE Heap"` present, arena aligned and inside a DRAM bank).
3. **XNU `arm64e` kernel compilation, prelink (`XnuPrelink`) and DarwinBoot launch.** Requires UniXNU toolchain
   setup and an iPadOS `27.0.1` IPSW/kernelcache. No kernel image was built here.
4. **MT6991 panel behavior after ExitBootServices / DarwinBoot**: if the panel is command-mode and LK stops
   refreshing after handoff, GOP writes update DRAM but the panel may not scan out new frames. DisplayDxe never
   touches DSI/OVL/mutex registers to avoid crashing an unverified display pipeline.
5. **OPPO Pad 6 fastboot / one-shot boot support, bootloader unlock state, AVB behavior.** No device was connected;
   no image was flashed. Only `boot` / `boot_a` / `boot_b` names are accepted by packer metadata validation.
## 云端 FD 主机链接复核（已通过，不可刷机）

`.github/workflows/fd-host-build.yml` 在 GitHub Actions `ubuntu-24.04` 上运行并通过（run `52053889765`，2026-12-27）：
静态检查、8 项单测、工作区准备（含 `mipisyst`/`libspdm` 与 MuPatches 校验）全部通过；独立步骤断言未开启 `memory@0` 时 `prepare-uefi-payload.py` 返回非零且含 `disabled`；随后补装 `uuid-dev`/`libssl-dev` 编译 BaseTools 与 `CLANGPDB` EDK2，链接出 67,108,864 字节 `SILICIUM_UEFI.fd`（`0x28` 处为 `_FVH`，SHA-256 `3d431794248841c2530c768d5c4fde9e320876f944cfc5686e7c010152ecbda6`）。镜像内嵌的是只写一行说明文字的合成 FAT 且绕过 preflight，**不可刷机**；CI 仅上传文本日志与 SHA-256 清单并删除工作区。
