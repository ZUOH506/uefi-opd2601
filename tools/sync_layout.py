#!/usr/bin/env python3
"""Synchronize or verify OPPO Pad 6 UEFI arena layout across TOML, DSC and C header.

Targets inside --root (default: this repo's overlay/ directory, or a prepared
UEFI workspace root):
  - Resources/Configs/opd2601.toml                       ([uefi_fd] base/size)
  - Platforms/OPPO/opd2601Pkg/opd2601.dsc                (PcdCPUCoresStackBase)
  - Silicon/MediaTek/MT6991Pkg/Include/Library/Mt6991PlatformLib.h (OPD2601_*)

Modes:
  python3 tools/sync_layout.py --check-internal
  python3 tools/sync_layout.py --fdt live.dtb --check
  python3 tools/sync_layout.py --fdt live.dtb --write --root /path/to/uefi-workspace

Host-only tool. Never touches a device.
"""
import argparse
import json
from pathlib import Path
import re
import sys
import tomllib

sys.path.insert(0, str(Path(__file__).resolve().parent))
import layout  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[1]


def paths_for(root: Path):
    return {
        'toml': root / 'Resources/Configs/opd2601.toml',
        'dsc': root / 'Platforms/OPPO/opd2601Pkg/opd2601.dsc',
        'hdr': root / 'Silicon/MediaTek/MT6991Pkg/Include/Library/Mt6991PlatformLib.h',
    }


def read_state(paths):
    for p in paths.values():
        if not p.is_file():
            raise SystemExit(f'missing required file: {p}')
    t = tomllib.loads(paths['toml'].read_text())
    dsc = paths['dsc'].read_text()
    hdr = paths['hdr'].read_text()
    base = t['uefi_fd']['base']
    size = t['uefi_fd']['size']

    def macro(name):
        m = re.search(rf'^#define\s+{name}\s+(0x[0-9A-Fa-f]+)ULL', hdr, re.M)
        if not m:
            raise SystemExit(f'missing header macro {name}')
        return int(m.group(1), 16)

    m_stack = re.search(r'gArmPlatformTokenSpaceGuid\.PcdCPUCoresStackBase\|(0x[0-9A-Fa-f]+)', dsc)
    if not m_stack:
        raise SystemExit('missing PcdCPUCoresStackBase in DSC')
    return base, size, macro, int(m_stack.group(1), 16)


def check_internal(paths):
    base, size, macro, stack_pcd = read_state(paths)
    expected = {
        'OPD2601_FD_BASE': base, 'OPD2601_FD_SIZE': size,
        'OPD2601_STACK_BASE': base + layout.STACK_OFF, 'OPD2601_STACK_SIZE': layout.STACK_SIZE,
        'OPD2601_FDT_BASE': base + layout.FDT_OFF, 'OPD2601_FDT_SIZE': layout.FDT_SIZE,
        'OPD2601_HEAP_BASE': base + layout.HEAP_OFF, 'OPD2601_HEAP_SIZE': layout.HEAP_SIZE,
        'OPD2601_FOOTPRINT': layout.FOOTPRINT,
    }
    problems = []
    if size != layout.FD_SIZE:
        problems.append(f'opd2601.toml size {size:#x} != {layout.FD_SIZE:#x}')
    if base % layout.XNU_WINDOW_ALIGN:
        problems.append(f'FD base {base:#x} is not 2 MiB aligned')
    for name, val in expected.items():
        if macro(name) != val:
            problems.append(f'{name}={macro(name):#x} expected {val:#x}')
    if stack_pcd != expected['OPD2601_STACK_BASE']:
        problems.append(f'PcdCPUCoresStackBase={stack_pcd:#x} != {expected["OPD2601_STACK_BASE"]:#x}')
    return base, size, problems


def write_layout(paths, u):
    p_toml = paths['toml']
    t = p_toml.read_text()
    t, n1 = re.subn(r'^base = .*$', f'base = {u["fd_base"]:#x}', t, flags=re.M)
    t, n2 = re.subn(r'^size = .*$', f'size = {u["fd_size"]:#x}', t, flags=re.M)
    t, n3 = re.subn(r'^blocks = .*$', f'blocks = {u["fd_size"] // 0x1000:#x}', t, flags=re.M)
    if (n1, n2) != (1, 1):
        raise SystemExit('could not uniquely rewrite base/size in opd2601.toml')
    p_toml.write_text(t)

    d_path = paths['dsc']
    d, nd = re.subn(r'(gArmPlatformTokenSpaceGuid\.PcdCPUCoresStackBase\|)0x[0-9A-Fa-f]+',
                    lambda m: m.group(1) + f'0x{u["stack_base"]:X}', d_path.read_text())
    if nd != 1:
        raise SystemExit('could not uniquely rewrite PcdCPUCoresStackBase in opd2601.dsc')
    d_path.write_text(d)

    h_path = paths['hdr']
    h = h_path.read_text()
    subs = {
        'OPD2601_FD_BASE': u['fd_base'], 'OPD2601_FD_SIZE': u['fd_size'],
        'OPD2601_STACK_BASE': u['stack_base'], 'OPD2601_STACK_SIZE': u['stack_size'],
        'OPD2601_FDT_BASE': u['fdt_base'], 'OPD2601_FDT_SIZE': u['fdt_size'],
        'OPD2601_HEAP_BASE': u['heap_base'], 'OPD2601_HEAP_SIZE': u['heap_size'],
    }
    for name, val in subs.items():
        h, n = re.subn(rf'(#define\s+{name}\s+)0x[0-9A-Fa-f]+ULL', lambda m: m.group(1) + f'0x{val:X}ULL', h)
        if n != 1:
            raise SystemExit(f'could not uniquely update {name} in header')
    h_path.write_text(h)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--root', type=Path, default=REPO_ROOT / 'overlay',
                    help='overlay directory or prepared UEFI workspace root')
    ap.add_argument('--fdt', type=Path, help='live device FDT blob (/sys/firmware/fdt dump)')
    ap.add_argument('--check-internal', action='store_true', help='verify TOML/DSC/header agree')
    ap.add_argument('--check', action='store_true', help='check mode (no writes)')
    ap.add_argument('--write', action='store_true', help='write computed layout into target files')
    ap.add_argument('--xnu-min-size', type=lambda s: int(s, 0), default=0x30000000)
    ap.add_argument('--exclude', action='append', default=[], help='extra BASE:SIZE range to avoid')
    args = ap.parse_args()

    root = args.root.resolve()
    paths = paths_for(root)
    if args.check_internal or not (args.write or args.fdt):
        base, size, problems = check_internal(paths)
        if problems:
            for p in problems:
                print(f'FAIL: {p}', file=sys.stderr)
            raise SystemExit(1)
        print(f'INTERNAL CONSISTENCY PASS: base={base:#x} size={size:#x}')

    if args.fdt:
        fdt = layout.Fdt(args.fdt.read_bytes())
        extra = [('user-exclude', int(e.split(':')[0], 0), int(e.split(':')[1], 0)) for e in args.exclude]
        if args.write and not args.check:
            computed = layout.compute_layout(fdt, extra, args.xnu_min_size)
            write_layout(paths, computed['uefi'])
            base, size, problems = check_internal(paths)
            if problems:
                for p in problems:
                    print(f'POST-WRITE FAIL: {p}', file=sys.stderr)
                raise SystemExit(1)
            x = computed['xnu']
            print(f'WROTE layout: UEFI FD={base:#x} heap={computed["uefi"]["heap_base"]:#x} '
                  f'XNU pool={x["dram_base"]:#x}+0x{x["dram_size"]:x} '
                  f'suggested owned_memory_size=0x{min(x["dram_size"] & ~0x1fffff, 0x40000000):x}')
            return

        # Check current fixed arena against live FDT.
        base, size, problems = check_internal(paths)
        ok, reasons = layout.verify_arena(fdt, base, layout.FOOTPRINT, extra)
        if problems or not ok:
            for r in problems + reasons:
                print(f'FDT ARENA FAIL: {r}', file=sys.stderr)
            raise SystemExit(1)
        print(f'FDT ARENA CHECK PASS: configured arena base={base:#x} footprint=0x{layout.FOOTPRINT:x} '
              f'fits DRAM banks and avoids all FDT reservations')
        return

    if args.check:
        base, size, problems = check_internal(paths)
        if problems:
            raise SystemExit(1)


if __name__ == '__main__':
    main()
