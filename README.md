# uefi-opd2601 — OPPO Pad 6 (MT6991Z) UEFI / Mu-Silicium overlay

UEFI firmware overlay for **OPPO Pad 6 (`OPD2601`, MediaTek Dimensity 9500s / MT6991Z)**, derived from
[`localhosts-A/UEFI-Dali`](https://github.com/localhosts-A/UEFI-Dali) pinned at commit
`58729eb922b608b3691fbc59c04b2f35e0de75d2` (`ci/base-revision`), for loading UniXNU / DarwinBoot via the
UniXNU Format-2 framework (`board.toml [firmware]`).

> **Status: source port, host-validated only. NOT tested on an OPPO Pad 6 device.**
> It is **not** a drop-in replacement for a Xiaomi Pad 6S / REDMI K80 Ultra (`dali`) firmware.

---

## 1. Non-negotiable safety red lines

- **Never write** `lk`, `preloader`, `tee`, `vbmeta`, `dtbo`, `scp`, `sspm`, `mcupm`, `logo`, or `gz` partitions.
  Keep `vbmeta` and AVB stock. Do not disable verified boot system-wide.
- Tools in this repository (`prepare-workspace.sh`, `build-all.sh`, `tools/pack_boot.py`) **never call
  `fastboot` or `adb`**. They only produce host-side files.
- `tools/pack_boot.py` rejects any `--target-partition` outside `boot`, `boot_a`, `boot_b` (and additionally
  rejects any name containing sensitive partition substrings).
- Bring-up experiments must start with **one-shot boot only if your specific OPPO firmware supports it**
  (many MediaTek devices reject or ignore `fastboot boot`; OPPO Pad 6 support is **unverified**).
- `DiagnosticBdsDxe` has `mAutoFastboot = FALSE` by default (even when no FAT config file exists). Automatic
  RGU reboot-to-bootloader is opt-in via `\EFI\UniXNU\opd2601-boot.conf` on the FAT volume and validated
  step-by-step with read-back and rollback against the live FDT `reboot-mode` node.
- Always run `scripts/apply-board-fdt.py` (from `UniXNU-opd2601`) on a **live FDT dump** (`/sys/firmware/fdt`)
  before building or testing. The placeholder `memory@0` node is `status = "disabled"` and firmware
  preflight refuses to build until real board DRAM windows are filled in.

---

## 2. Stage-1 scope and design

| Area | Implementation on OPPO Pad 6 |
| --- | --- |
| SoC / CPU | MT6991Z (Dimensity 9500s), 8-core ARMv8-A (A720/X4/X925 mix), PSCI `smc`, `PollingCpuLib` (no WFI assumptions) |
| Timer | ARM generic timer (`USE_PHYSICAL_TIMER = 0`, VirtCounterLib), `PcdTimerFreqOverwrite = 0xC35000` (13 MHz fallback) |
| Memory handoff | `PlatformLib.c` discovers DRAM banks (`device_type = "memory"`), reserved-memory, memreserve, pkvm, initrd and dynamic pools from FDT; arena (`FD` + `Stack` + `FDT` + 256 MiB `DXE Heap` = 328 MiB footprint) defaults to `0xC0000000` and is re-placed by live-FDT scripts when needed |
| `XNU RAM` pool | Published as `EfiConventionalMemory` (`AddMem`/`SYS_MEM`/`Conv`); DarwinBoot allocates `darwinboot-memory-size` from UEFI memory services |
| Display | `Opd2601DisplayDxe` GOP over LK handoff framebuffer: probes `simple-framebuffer` FDT node, then read-only MT6991 EXDMA registers. Never writes DSI/OVL/mutex/clock registers. Exposes GOP for UEFI console and DarwinBoot `-uketextconsole` text output |
| Serial / logs | `RamoopsSerialPortLib` is a **pure in-RAM 64 KiB ring buffer** — it does **not** write to any hardcoded physical pstore address |
| Keys | PMIC MT6363 `TOPSTATUS` via SPMI read-only SWINF2 protocol (`SID4` enabled via `spmi-dev-mask` bit4, `power` keycode `116` verified from FDT, `home` keycode not hardcoded). GPIO keys (`gpio-keys` `linux,code` 114/115) read-only on `pio` `reg-names = "gpio"` bank using MT6991 new PIO offset formula (`DIR` `base+(pin/32)*0x10`, `DIN` `base+0x200+...`); never writes MODE/DIR/pull-up registers |
| Payload FAT | Embedded in FV as read-only RAW section (`3926DB51-...`), surfaced as read-only `BlockIo` by `Opd2601PayloadDxe` so `DarwinBoot` / UniXNU EFI apps find `EFI/UniXNU/Payloads/kernel.macho` |
| Watchdog | Inherited watchdog stopped at `0x1C010000` with read-back verification; fail-closed loop on failure. Fastboot recovery path validates FDT `reboot-mode` offset/mask/`mode-bootloader` (not hardcoded to `3`) and bounds timeout to 2–31 s |
| Secure boot | `ENABLE_SECUREBOOT = "0"` (`BaseCryptLibNull`, `AuthVariableLibNull`); OpenSSL submodule not needed |

### Default memory layout (host placeholders until live FDT is applied)

| Region | Address | Size |
| --- | --- | --- |
| UEFI FD | `0xC0000000` | `0x04000000` (64 MiB) |
| UEFI Stack | `0xC4000000` | `0x00040000` (256 KiB) |
| Boot FDT copy | `0xC4100000` | `0x00400000` (4 MiB reserved; FDT copied here by PlatformLib) |
| DXE Heap | `0xC4800000` | `0x10000000` (256 MiB) |
| Total arena footprint | `0xC0000000` – `0xD4800000` | `0x14800000` (328 MiB) |

---

## 3. Prepare the pinned UEFI workspace

Dependencies on host: `git`, `python3` (3.11+ for `tomllib`), `clang`, `ld.lld` / `llvm-objcopy`, `lz4`,
`make`, `dtc` (for tests). Submodules and base repos are fetched over HTTPS from GitHub.

```sh
./scripts/prepare-workspace.sh --dir "$PWD/work/uefi"
```

What it does (idempotently, fail-closed):

1. Clones UEFI-Dali (`--filter=blob:none`, non-sparse checkout) and detaches at `ci/base-revision` (`58729eb...`).
2. Verifies and initializes the exact gitlinks of `Mu_Basecore` (`3c9c7b2e...`), `Common/Mu` (`b8d46c71...`),
   `Common/Mu_OEM_Sample` and `Silicium-ACPI`, plus nested `libfdt` / `mipisyst` / `libspdm` / `oniguruma` / `brotli`
   inside `Mu_Basecore` (`mipisyst` and `libspdm` are mandatory even with `ENABLE_SECUREBOOT=0` because `MdePkg.dec`
   and `SecurityPkg.dec` unconditionally list their include paths, causing AutoGen `error 000E` otherwise).
   It deliberately skips OpenSSL.
3. Applies the exact 6 patches from `Resources/MuPatches` to `Mu_Basecore` and verifies them byte-for-byte with
   `tools/verify_mu_patches.py`.
4. Copies `overlay/.` into the workspace and checks TOML/DSC/header layout consistency.

---

## 4. Build and pack (never flashes)

### Full pipeline (XNU + package + payload + firmware + boot.img)

Prerequisites: a UniXNU framework checkout, target iPadOS `27.0.1` IPSW or original decompressed
`kernelcache` (`--kernelcache` or `--ipsw`), and Apple/XNU-compatible toolchain environment required by
UniXNU for `arm64e` kernel builds.

```sh
./scripts/build-all.sh \
  --fdt /path/to/live-fdt.dtb \
  --stock-boot /path/to/stock-boot.img \
  --unixnu /path/to/UniXNU \
  --unique-chip-id <HEX> \
  --kernelcache /path/to/kernelcache.release.ipad27 \
  --target-partition boot_b
```

`build-all.sh` runs in this order:

1. `apply-board-fdt.py --write --uefi-dir ...` updates `dts/opd2601.dts` `memory`, `board.toml` `dram_size` and
   `owned_memory_size` (capped at 1 GiB for contiguous allocation headroom), and the UEFI TOML / DSC stack PCD /
   `Mt6991PlatformLib.h` macros. Then `apply-board-fdt.py --check` and `sync_layout.py --fdt ... --check`
   verify no overlap with any FDT reservation or dynamic pool.
2. `unixnu defconfig` + `unixnu build ... kernel package payload firmware`. Framework `cmd_build` executes in
   fixed order `kernel` → `package` → `payload` → `firmware`, so `payload.img` is produced **before** firmware
   preflight copies it to `$UNIXNU_UEFI/out/opd2601-payload.img` and embeds it into the FD.
3. `tools/pack_boot.py` builds `BootShim/Opd2601Shim.S` (4096 bytes, ARM64 image header with
   `image_size = 4096 + FD_SIZE`), concatenates FD (exactly 64 MiB), compresses with `lz4 -l -c`
   (legacy format) and verifies round-trip via `lz4 -d -c`, and writes a boot v4 image (4096-byte header from
   `--stock-boot`, offset 8 = compressed size, offset 12 = 0, offset 1580 = 0, 4 KiB aligned).

Outputs land in `out/opd2601-boot/` (`UniXNU-opd2601-uefi-boot.img`, `SHA256SUMS`, `pack-report.json`,
`layout.json`).

### Using a prebuilt kernel Mach-O

If you already cross-built `kernel.macho` (skips XNU compilation, still builds package/payload/firmware):

```sh
./scripts/build-all.sh --fdt live.dtb --stock-boot boot.img \
  --unixnu /path/to/UniXNU --kernel /path/to/kernel.macho --unique-chip-id <HEX>
```

### Pack-only (FD already built)

```sh
python3 tools/pack_boot.py --uefi work/uefi --target DEBUG \
  --stock-boot boot.img --fdt live.dtb --target-partition boot_b --out out/pack
```

---

## 5. Host-side checks

```sh
python3 tools/check_overlay.py
python3 tools/sync_layout.py --check-internal
python3 -m unittest discover -s tests -v

# C cross-syntax check (-Werror) against real Mu / Silicium / MT6991 headers:
# Option A: after running prepare-workspace.sh (uses full merged workspace)
python3 tests/check_c_syntax.py --workspace "$PWD/work/uefi"

# Option B: using separate header trees
python3 tests/check_c_syntax.py \
  --header-root /path/to/Mu_Basecore \
  --header-root /path/to/mu_plus \
  --header-root /path/to/uefi-dali/Silicon/Silicium \
  --header-root /path/to/uefi-dali/Silicon/MediaTek
```

See [`docs/host-validation.md`](docs/host-validation.md) for exact results recorded in this repository and
what has **not** been verified.

---

## 6. Repository layout

- `overlay/` — files overlaid verbatim into the pinned UEFI-Dali workspace root
  (`Silicon/MediaTek/MT6991Pkg/...`, `Platforms/OPPO/opd2601Pkg/...`, `BootShim/Opd2601Shim.S`,
  `Resources/Configs/opd2601.toml`).
- `scripts/prepare-workspace.sh` — pinned UEFI-Dali + submodule + MuPatches + overlay workspace builder.
- `scripts/build-all.sh` — live-FDT layout sync + UniXNU pipeline + boot v4 packing driver (host-only).
- `tools/` — `layout.py` (pure-Python FDT/memory window planner), `sync_layout.py`, `pack_boot.py`,
  `check_overlay.py`, vendored `verify_mu_patches.py`.
- `tests/` — `test_uefi_tools.py` unit tests and `check_c_syntax.py` real-header `-Werror` syntax checker.

## License

BSD-2-Clause-Patent (see `LICENSE` and `LICENSE.upstream`). Upstream UEFI-Dali, Mu, EDK II and Silicium
components retain their original copyright notices and licenses.
