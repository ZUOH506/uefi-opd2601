#!/usr/bin/env bash
# End-to-end host build driver for OPPO Pad 6 (OPD2601) stage-1 bring-up.
# Order enforced here:
#   1. Verify + apply live-FDT memory layout to board repo and UEFI workspace.
#   2. UniXNU framework build: kernel -> package -> payload -> firmware (cmd_build order).
#      (Framework cmd_build runs steps in fixed order: kernel, package, payload, firmware,
#       so payload.img is built BEFORE firmware preflight copies it into the FD.)
#   3. Pack boot v4 + legacy LZ4 + 4096B ARM64 shim (never flashes).
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
DEVICE=$(cd "$ROOT/../UniXNU-opd2601" 2>/dev/null && pwd || true)
UNIXNU=${UNIXNU_CORE:-}
UEFI="$ROOT/work/uefi"
FDT=""
STOCK_BOOT=""
UNIQUE_CHIP_ID=${UNIXNU_UNIQUE_CHIP_ID:-}
TARGET="DEBUG"
KERNELCACHE=""
IPSW=""
DATA_RAMDISK=""
PREBUILT_KERNEL=""
TARGET_PART="boot_b"
OUT="$ROOT/out/opd2601-boot"
EXTRA=()

usage() {
  cat <<'EOF'
usage: scripts/build-all.sh --fdt LIVE.dtb --stock-boot boot.img [options]

Required:
  --fdt FILE              live device FDT dump (e.g. /sys/firmware/fdt from Android)
  --stock-boot FILE       stock OPPO Pad 6 boot.img (boot header v4 template + load ranges)

Options:
  --device DIR            UniXNU-opd2601 device repository (default: sibling ../UniXNU-opd2601)
  --unixnu DIR            UniXNU framework checkout (default: [package].unixnu in board.toml or ../UniXNU)
  --uefi DIR              workspace produced by prepare-workspace.sh (default: <repo>/work/uefi)
  --unique-chip-id HEX    platform seed for ADT (or env UNIXNU_UNIQUE_CHIP_ID)
  --target DEBUG|RELEASE  EDK2 target (default: DEBUG)
  --kernelcache FILE      original decompressed iPadOS 27.0.1 kernelcache for prelink
  --ipsw PATH_OR_URL      target iPadOS 27.0.1 IPSW (alternative to --kernelcache)
  --data-ramdisk FILE     preserved Data seed if required by kernel configuration
  --kernel FILE           prebuilt kernel.macho: skips XNU compilation, runs package/payload/firmware
  --target-partition NAME intended slot name for metadata only: boot, boot_a or boot_b (default: boot_b)
  --out DIR               output directory for boot image and reports (default: <repo>/out/opd2601-boot)
  -- ARGS...              extra arguments passed to `unixnu build`

This script NEVER invokes fastboot/adb and NEVER writes to a device.
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --fdt) FDT=${2:?}; shift 2 ;;
    --stock-boot) STOCK_BOOT=${2:?}; shift 2 ;;
    --device) DEVICE=${2:?}; shift 2 ;;
    --unixnu) UNIXNU=${2:?}; shift 2 ;;
    --uefi) UEFI=${2:?}; shift 2 ;;
    --unique-chip-id) UNIQUE_CHIP_ID=${2:?}; shift 2 ;;
    --target) TARGET=${2:?}; shift 2 ;;
    --kernelcache) KERNELCACHE=${2:?}; shift 2 ;;
    --ipsw) IPSW=${2:?}; shift 2 ;;
    --data-ramdisk) DATA_RAMDISK=${2:?}; shift 2 ;;
    --kernel) PREBUILT_KERNEL=${2:?}; shift 2 ;;
    --target-partition) TARGET_PART=${2:?}; shift 2 ;;
    --out) OUT=${2:?}; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    --) shift; EXTRA+=("$@"); break ;;
    *) echo "unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

[[ -n "$FDT" && -f "$FDT" ]] || { echo "ERROR: --fdt must point to a live FDT file" >&2; exit 2; }
[[ -n "$STOCK_BOOT" && -f "$STOCK_BOOT" ]] || { echo "ERROR: --stock-boot must point to stock boot.img" >&2; exit 2; }
[[ -n "$DEVICE" && -f "$DEVICE/board.toml" ]] || { echo "ERROR: device repo not found (pass --device DIR)" >&2; exit 2; }

UEFI=$(python3 -c 'import pathlib,sys; print(pathlib.Path(sys.argv[1]).expanduser().resolve())' "$UEFI")
DEVICE=$(cd "$DEVICE" && pwd)
OUT=$(python3 -c 'import pathlib,sys; print(pathlib.Path(sys.argv[1]).expanduser().resolve())' "$OUT")
mkdir -p "$OUT"

[[ -f "$UEFI/Resources/Scripts/mkbootimg.py" ]] || {
  echo "ERROR: $UEFI is not a prepared UEFI workspace; run scripts/prepare-workspace.sh first" >&2; exit 1; }
[[ -f "$UEFI/Platforms/OPPO/opd2601Pkg/opd2601.dsc" ]] || {
  echo "ERROR: opd2601 overlay missing in $UEFI" >&2; exit 1; }
EDK2="$UEFI/Mu_Basecore"
[[ -f "$EDK2/MdePkg/MdePkg.dec" ]] || { echo "ERROR: Mu_Basecore missing in $UEFI" >&2; exit 1; }

if [[ -z "$UNIXNU" ]]; then
  UNIXNU=$(python3 - "$DEVICE/board.toml" "$DEVICE" <<'PY'
import sys, tomllib, pathlib
b = tomllib.load(open(sys.argv[1], 'rb'))
rel = b.get('package', {}).get('unixnu')
dev = pathlib.Path(sys.argv[2])
for cand in ([(dev / rel).resolve()] if rel else []) + [(dev.parent / 'UniXNU').resolve()]:
    if (cand / 'unixnu').is_file():
        print(cand)
        break
PY
  )
fi
[[ -n "$UNIXNU" && -f "$UNIXNU/unixnu" ]] || {
  echo "ERROR: UniXNU framework checkout not found (pass --unixnu DIR)" >&2; exit 1; }

echo "=== [1/4] Applying live-FDT memory layout to board repo and UEFI workspace ==="
python3 "$DEVICE/scripts/apply-board-fdt.py" \
  --fdt "$FDT" --stock-boot "$STOCK_BOOT" \
  --write --uefi-dir "$UEFI" --json "$OUT/layout.json"
python3 "$DEVICE/scripts/apply-board-fdt.py" \
  --fdt "$FDT" --stock-boot "$STOCK_BOOT" \
  --check --uefi-dir "$UEFI"
python3 "$ROOT/tools/sync_layout.py" --root "$UEFI" --fdt "$FDT" --check
python3 "$ROOT/tools/check_overlay.py"

echo "=== [2/4] Preparing UniXNU configuration ==="
cd "$UNIXNU"
./unixnu defconfig -D "$DEVICE" opd2601_bootstrap_defconfig

COMMON_ARGS=(-D "$DEVICE" --uefi "$UEFI" --edk2 "$EDK2" --target "$TARGET")
[[ -n "$UNIQUE_CHIP_ID" ]] && COMMON_ARGS+=(--unique-chip-id "$UNIQUE_CHIP_ID")
[[ -n "$KERNELCACHE" ]] && COMMON_ARGS+=(--kernelcache "$KERNELCACHE")
[[ -n "$IPSW" ]] && COMMON_ARGS+=(--ipsw "$IPSW")
[[ -n "$DATA_RAMDISK" ]] && COMMON_ARGS+=(--data-ramdisk "$DATA_RAMDISK")

echo "=== [3/4] Building with UniXNU framework (payload before firmware) ==="
if [[ -n "$PREBUILT_KERNEL" ]]; then
  [[ -f "$PREBUILT_KERNEL" ]] || { echo "ERROR: --kernel file missing: $PREBUILT_KERNEL" >&2; exit 1; }
  # Firmware layout sync must not overwrite board payload settings after kernel prelink.
  ./unixnu build "${COMMON_ARGS[@]}" --kernel "$PREBUILT_KERNEL" package payload firmware ${EXTRA[@]+"${EXTRA[@]}"}
else
  ./unixnu build "${COMMON_ARGS[@]}" kernel package payload firmware ${EXTRA[@]+"${EXTRA[@]}"}
fi

FD_FILE="$UEFI/Build/opd2601Pkg/${TARGET}_CLANGPDB/FV/SILICIUM_UEFI.fd"
[[ -f "$FD_FILE" ]] || { echo "ERROR: expected FD missing: $FD_FILE" >&2; exit 1; }

echo "=== [4/4] Packing boot v4 image (LZ4 legacy + 4096B shim; NO FLASHING) ==="
python3 "$ROOT/tools/pack_boot.py" \
  --uefi "$UEFI" --fd "$FD_FILE" --target "$TARGET" \
  --stock-boot "$STOCK_BOOT" --fdt "$FDT" \
  --target-partition "$TARGET_PART" --out "$OUT"

cat <<EOF

Build completed on host (NOT flashed, NOT device-verified).
Artifacts in $OUT:
  UniXNU-opd2601-uefi-boot.img   (boot v4 + legacy LZ4 + Opd2601Shim + SILICIUM_UEFI.fd)
  SHA256SUMS, pack-report.json, layout.json

Before any on-device test:
  - Re-read docs/ and README red lines: never write lk, preloader, tee, vbmeta, dtbo, scp.
  - Confirm OPPO Pad 6 actually supports one-shot boot (fastboot boot / vendor flow) on your build.
  - Keep the stock boot.img and recovery method ready.
EOF
