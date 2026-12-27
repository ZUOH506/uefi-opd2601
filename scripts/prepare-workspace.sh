#!/usr/bin/env bash
# Prepare a pinned UEFI-Dali workspace with Mu submodules, reviewed MuPatches and the
# opd2601 overlay applied. This script only touches the chosen workspace directory.
#
# usage:
#   scripts/prepare-workspace.sh [--dir WORKSPACE] [--base-repo URL]
#
# defaults:
#   --dir       <this-repo>/work/uefi
#   --base-repo https://github.com/localhosts-A/UEFI-Dali.git
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
PIN=$(tr -d ' \t\r\n' < "$ROOT/ci/base-revision")
BASE_REPO="https://github.com/localhosts-A/UEFI-Dali.git"
WS="$ROOT/work/uefi"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --dir) WS=${2:?--dir requires a path}; shift 2 ;;
    --base-repo) BASE_REPO=${2:?--base-repo requires a URL}; shift 2 ;;
    -h|--help) sed -n '2,14p' "${BASH_SOURCE[0]}"; exit 0 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

WS=$(python3 -c 'import pathlib,sys; print(pathlib.Path(sys.argv[1]).expanduser().resolve())' "$WS")
MU_PIN="3c9c7b2e211e62d2a954ad760a36fe05adc43aa3"
MU_PLUS_PIN="b8d46c71610318e36a661819e1e3c0b8bdda413a"

for tool in git python3; do
  command -v "$tool" >/dev/null 2>&1 || { echo "missing required tool: $tool" >&2; exit 1; }
done

if [[ -e "$WS" && ! -d "$WS/.git" ]]; then
  if [[ -n "$(ls -A "$WS" 2>/dev/null)" ]]; then
    echo "refusing to use non-empty non-git directory: $WS" >&2
    exit 1
  fi
fi

if [[ ! -d "$WS/.git" ]]; then
  echo "cloning $BASE_REPO (blobless) into $WS"
  mkdir -p "$WS"
  git clone --filter=blob:none --no-checkout "$BASE_REPO" "$WS"
fi

cd "$WS"
# Full (non-sparse) checkout of the exact pinned revision so Resources/MuPatches and
# Resources/Scripts/mkbootimg.py are materialized.
git sparse-checkout disable 2>/dev/null || git config core.sparseCheckout false
git checkout --detach "$PIN" 2>/dev/null || { git fetch origin "$PIN" && git checkout --detach "$PIN"; }
head_now=$(git rev-parse HEAD)
[[ "$head_now" == "$PIN" ]] || { echo "HEAD $head_now != expected $PIN" >&2; exit 1; }

for required in Resources/Scripts/mkbootimg.py Resources/MuPatches/Timer.patch; do
  [[ -f "$WS/$required" ]] || { echo "missing required base file: $required" >&2; exit 1; }
done

echo "initializing top-level Mu-Silicium submodules (pinned gitlinks, no branch tracking)"
git submodule update --init -- Common/Mu Common/Mu_OEM_Sample Mu_Basecore Silicium-ACPI

check_gitlink() {
  local path=$1 expected=$2 actual
  actual=$(git -C "$WS/$path" rev-parse HEAD)
  [[ "$actual" == "$expected" ]] || { echo "$path HEAD $actual != $expected" >&2; exit 1; }
  echo "  pin OK: $path = $actual"
}
check_gitlink Mu_Basecore "$MU_PIN"
check_gitlink Common/Mu "$MU_PLUS_PIN"

# Nested Mu_Basecore submodules actually referenced by this build configuration:
# - libfdt: required by FdtLib (BaseFdtLib).
# - brotli / oniguruma: referenced by common EDK2 library instances pulled by Silicium/Mu.
# OpenSSL is intentionally NOT initialized (board sets ENABLE_SECUREBOOT = 0).
echo "initializing required nested Mu_Basecore submodules"
git -C "$WS/Mu_Basecore" submodule update --init -- \
  MdePkg/Library/BaseFdtLib/libfdt \
  MdePkg/Library/MipiSysTLib/mipisyst \
  SecurityPkg/DeviceSecurity/SpdmLib/libspdm \
  MdeModulePkg/Universal/RegularExpressionDxe/oniguruma \
  MdeModulePkg/Library/BrotliCustomDecompressLib/brotli \
  BaseTools/Source/C/BrotliCompress/brotli

MU_PATCH_DIR="$WS/Resources/MuPatches"
PATCHES=(
  AsmMacroLib.patch
  Auth-Service.patch
  Boot-Manager.patch
  ExitBootServices-Trace.patch
  Timer.patch
  Usb-Bus.patch
)
for p in "${PATCHES[@]}"; do
  full="$MU_PATCH_DIR/$p"
  [[ -f "$full" ]] || { echo "missing Mu patch $full" >&2; exit 1; }
  if git -C "$WS/Mu_Basecore" apply --check "$full" 2>/dev/null; then
    git -C "$WS/Mu_Basecore" apply "$full"
    echo "  applied $p"
  elif git -C "$WS/Mu_Basecore" apply --reverse --check "$full" 2>/dev/null; then
    echo "  already applied $p"
  else
    echo "ERROR: $p neither applies cleanly nor is already applied on $MU_PIN" >&2
    exit 1
  fi
done

python3 "$ROOT/tools/verify_mu_patches.py" --mu "$WS/Mu_Basecore" --patch-dir "$MU_PATCH_DIR"

echo "applying opd2601 overlay"
cp -a "$ROOT/overlay/." "$WS/"
# Keep overlay files writable for later apply-board-fdt.py / sync_layout.py --write runs.
chmod u+w \
  "$WS/Resources/Configs/opd2601.toml" \
  "$WS/Platforms/OPPO/opd2601Pkg/opd2601.dsc" \
  "$WS/Silicon/MediaTek/MT6991Pkg/Include/Library/Mt6991PlatformLib.h"

python3 "$ROOT/tools/sync_layout.py" --root "$WS" --check-internal

cat <<EOF

UEFI workspace ready: $WS
Next steps:
  1. Collect the live FDT (/sys/firmware/fdt) and stock boot.img from OPPO Pad 6.
  2. Run scripts/build-all.sh (or call UniXNU's ./unixnu with):
       --uefi "$WS" --edk2 "$WS/Mu_Basecore"
  NOTE: This script never runs fastboot, adb, or flashes any partition.
EOF
