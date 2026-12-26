#!/usr/bin/env python3
"""Pack Mu-Silicium FD for OPPO Pad 6 MTK LK (boot v4 + legacy LZ4 + ARM64 Shim).

Verified pipeline (same mechanics proven on MT6991 dali hardware):
  Opd2601Shim.S --(clang aarch64-none-elf, -DFD_BASE/-DFD_SIZE)--> shim.o
  --(ld.lld -m aarch64elf -Ttext=0)--> shim.elf --(llvm-objcopy -O binary)--> shim.bin (4096 B)
  raw = shim.bin (4096 B) + SILICIUM_UEFI.fd (64 MiB)
  comp = lz4 -l -c(raw)  (legacy LZ4 format; LK does not read LZ4 frame format)
  Verify lz4 -d -c(comp) == raw byte-for-byte.
  Boot v4 header from stock boot image: ANDROID! magic, header_version==4 at offset 40.
  Patch kernel_size (+8) = len(comp), ramdisk_size (+12) = 0, signature word (+1580) = 0.
  4 KiB-align and verify image fits the size limit.

SAFETY:
  - This tool NEVER calls fastboot/adb and NEVER flashes anything.
  - --target-partition, if given, must be a boot partition name (boot, boot_a, boot_b).
    Partition names like lk, preloader, tee, vbmeta, dtbo, scp are hard-refused.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tomllib

sys.path.insert(0, str(Path(__file__).resolve().parent))
import layout  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[1]
SAFE_PARTITION_RE = re.compile(r'^boot(_[ab])?$')
REDLINE_HINTS = ('lk', 'preloader', 'tee', 'vbmeta', 'scp', 'sspm', 'mcupm', 'dtbo', 'logo', 'gz')


def run(cmd, stdin=None):
    proc = subprocess.run(cmd, input=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if proc.returncode != 0:
        raise RuntimeError(f'command failed ({proc.returncode}): {cmd!r}\n{proc.stderr.decode(errors="replace")}')
    return proc.stdout


def validate_partition_name(name):
    if not name:
        return
    low = name.lower()
    if any(tok in low for tok in REDLINE_HINTS) or not SAFE_PARTITION_RE.fullmatch(low):
        raise SystemExit(
            f'REFUSED target partition {name!r}: only boot / boot_a / boot_b are permitted. '
            'Never write lk, preloader, tee, vbmeta, dtbo, scp or any boot-critical partition.'
        )


def build_shim(shim_src: Path, out_dir: Path, fd_base: int, fd_size: int):
    obj = out_dir / 'Opd2601Shim.o'
    elf = out_dir / 'Opd2601Shim.elf'
    bin_path = out_dir / 'Opd2601Shim.bin'
    run(['clang', '--target=aarch64-none-elf', '-c', str(shim_src), '-o', str(obj),
         f'-DFD_BASE={fd_base:#x}', f'-DFD_SIZE={fd_size:#x}'])
    run(['ld.lld', '-m', 'aarch64elf', '--image-base=0', '-Ttext=0', '-e', '_start',
         str(obj), '-o', str(elf)])
    run(['llvm-objcopy', '-O', 'binary', str(elf), str(bin_path)])
    data = bin_path.read_bytes()
    if len(data) != 4096:
        raise SystemExit(f'shim binary is {len(data)} bytes, expected exactly 4096')
    if data[56:60] != b'ARM\x64':
        raise SystemExit(f'ARM64 Image magic missing at offset 56: {data[56:60]!r}')
    if struct.unpack_from('<Q', data, 16)[0] != 4096 + fd_size:
        raise SystemExit('ARM64 Image size field does not equal 4096 + FD_SIZE')
    return data


def pack(uefi: Path, fd_path: Path, header_bytes: bytes, out_dir: Path, target_partition=None, limit=None, fdt_bytes=None):
    validate_partition_name(target_partition)
    cfg_path = uefi / 'Resources/Configs/opd2601.toml'
    cfg = tomllib.loads(cfg_path.read_text())
    fd_base = cfg['uefi_fd']['base']
    fd_size = cfg['uefi_fd']['size']
    if fd_size != layout.FD_SIZE or fd_base % layout.XNU_WINDOW_ALIGN != 0:
        raise SystemExit(f'invalid uefi_fd base/size in {cfg_path}: base={fd_base:#x} size={fd_size:#x}')

    if fdt_bytes is not None:
        fdt = layout.Fdt(fdt_bytes)
        ok, reasons = layout.verify_arena(fdt, fd_base, layout.FOOTPRINT)
        if not ok:
            for r in reasons:
                print(f'FDT ARENA PRECHECK FAIL: {r}', file=sys.stderr)
            raise SystemExit('refusing to pack an image whose UEFI arena collides with the supplied live FDT; '
                             'run tools/sync_layout.py --fdt ... --write and rebuild firmware first')

    fd_data = fd_path.read_bytes()
    if len(fd_data) != fd_size:
        raise SystemExit(f'FD {fd_path} size is {len(fd_data)}, expected {fd_size} (0x{fd_size:x})')

    out_dir.mkdir(parents=True, exist_ok=True)
    shim_src = uefi / 'BootShim/Opd2601Shim.S'
    if not shim_src.is_file():
        shim_src = REPO_ROOT / 'overlay/BootShim/Opd2601Shim.S'
    shim = build_shim(shim_src, out_dir, fd_base, fd_size)

    raw = shim + fd_data
    (out_dir / 'Image').write_bytes(raw)
    if raw[56:60] != b'ARM\x64' or struct.unpack_from('<Q', raw, 16)[0] != len(raw):
        raise SystemExit('combined ARM64 Image header check failed')

    comp = run(['lz4', '-l', '-c'], stdin=raw)
    back = run(['lz4', '-d', '-c'], stdin=comp)
    if back != raw:
        raise SystemExit('lz4 legacy round-trip verification failed')
    (out_dir / 'Image.lz4-legacy').write_bytes(comp)

    header = bytearray(header_bytes[:4096])
    if len(header) != 4096 or header[:8] != b'ANDROID!' or struct.unpack_from('<I', header, 40)[0] != 4:
        raise SystemExit('header template is not a 4096-byte Android boot v4 header')
    struct.pack_into('<I', header, 8, len(comp))
    struct.pack_into('<I', header, 12, 0)
    struct.pack_into('<I', header, 1580, 0)

    image = bytes(header) + comp
    image += bytes((-len(image)) % 4096)
    if limit is not None and len(image) > limit:
        raise SystemExit(f'boot image is {len(image)} bytes, exceeding limit {limit} bytes')

    image_path = out_dir / 'UniXNU-opd2601-uefi-boot.img'
    image_path.write_bytes(image)
    meta = {
        'image': str(image_path),
        'bytes': len(image),
        'sha256': hashlib.sha256(image).hexdigest(),
        'fd_sha256': hashlib.sha256(fd_data).hexdigest(),
        'fd_base': hex(fd_base),
        'fd_size': hex(fd_size),
        'shim_bytes': len(shim),
        'lz4_format': 'legacy (0x184c2102)',
        'boot_header_version': 4,
        'flashing_performed': False,
        'hardware_tested': False,
    }
    (out_dir / 'pack-report.json').write_text(json.dumps(meta, indent=2) + '\n')
    (out_dir / 'SHA256SUMS').write_text(
        f'{meta["sha256"]}  {image_path.name}\n'
        f'{hashlib.sha256(fd_data).hexdigest()}  {fd_path.name}\n'
        f'{hashlib.sha256(shim).hexdigest()}  Opd2601Shim.bin\n'
    )
    return meta


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--uefi', type=Path, required=True, help='prepared UEFI-Dali + opd2601 workspace root')
    ap.add_argument('--fd', type=Path, help='override path to SILICIUM_UEFI.fd')
    ap.add_argument('--target', default='DEBUG', choices=['DEBUG', 'RELEASE'])
    ap.add_argument('--header', type=Path, help='4096-byte stock boot v4 header template')
    ap.add_argument('--stock-boot', type=Path, help='stock boot.img (first 4096 bytes used as header template)')
    ap.add_argument('--out', type=Path, required=True, help='output directory')
    ap.add_argument('--limit', type=int, default=64 * 1024 * 1024, help='max boot image bytes (default 64 MiB)')
    ap.add_argument('--target-partition', help='optional intended partition name (must be boot/boot_a/boot_b)')
    ap.add_argument('--fdt', type=Path, help='optional live FDT dump to precheck UEFI arena placement')
    ap.add_argument('--shim-only', action='store_true', help='only cross-assemble and verify Opd2601Shim')
    args = ap.parse_args()

    uefi = args.uefi.resolve()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)

    if args.shim_only:
        cfg = tomllib.loads((uefi / 'Resources/Configs/opd2601.toml').read_text())
        shim_src = uefi / 'BootShim/Opd2601Shim.S'
        if not shim_src.is_file():
            shim_src = REPO_ROOT / 'overlay/BootShim/Opd2601Shim.S'
        data = build_shim(shim_src, out, cfg['uefi_fd']['base'], cfg['uefi_fd']['size'])
        print(json.dumps({'shim_bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest(),
                          'fd_base': hex(cfg['uefi_fd']['base'])}, indent=2))
        return

    if args.header and args.stock_boot:
        raise SystemExit('pass either --header or --stock-boot, not both')
    if args.header:
        header_bytes = args.header.read_bytes()
    elif args.stock_boot:
        header_bytes = args.stock_boot.read_bytes()[:4096]
    else:
        raise SystemExit('one of --header or --stock-boot is required')

    fd_path = args.fd or (uefi / f'Build/opd2601Pkg/{args.target}_CLANGPDB/FV/SILICIUM_UEFI.fd')
    fdt_bytes = args.fdt.read_bytes() if args.fdt else None
    meta = pack(uefi.resolve(), fd_path.resolve(), header_bytes, out,
                target_partition=args.target_partition, limit=args.limit, fdt_bytes=fdt_bytes)
    print(json.dumps(meta, indent=2))


if __name__ == '__main__':
    main()
