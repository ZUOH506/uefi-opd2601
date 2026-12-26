#!/usr/bin/env python3
"""Cross-compile syntax check (-fsyntax-only -Werror) of all opd2601 C sources against real Mu/EDK2 headers.

No EDK2 AutoGen is run here; instead we emulate the include order an INF gets from EDK2:
  - per-module [Packages] order -> <pkg>/Include, <pkg>/Include/AArch64
  - module directory for local quoted headers (Sec.h, PmicKeys.h, etc.)
  - forced preinclude of the module's base header (Base.h / PiPei.h / Uefi.h / PiDxe.h) and
    generated PCD token defines for FixedPcdGet*/PcdGet* tokens normally supplied by AutoGen.

Usage:
  # With a full workspace prepared by scripts/prepare-workspace.sh:
  python3 tests/check_c_syntax.py --workspace /path/to/work/uefi

  # With separate checkouts / sparse header trees:
  python3 tests/check_c_syntax.py --header-root DIR1 --header-root DIR2 ...
"""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile

REPO_ROOT = Path(__file__).resolve().parents[1]

MODULES = [
    # (sources relative to overlay/, inf relative to overlay/ or None, module type)
    ('Platforms/OPPO/opd2601Pkg/Drivers/DiagnosticBdsDxe/DiagnosticBdsDxe.c',
     'Platforms/OPPO/opd2601Pkg/Drivers/DiagnosticBdsDxe/DiagnosticBdsDxe.inf', 'DXE'),
    ('Platforms/OPPO/opd2601Pkg/Drivers/DisplayDxe/DisplayDxe.c',
     'Platforms/OPPO/opd2601Pkg/Drivers/DisplayDxe/DisplayDxe.inf', 'DXE'),
    ('Platforms/OPPO/opd2601Pkg/Drivers/PayloadDxe/PayloadDxe.c',
     'Platforms/OPPO/opd2601Pkg/Drivers/PayloadDxe/PayloadDxe.inf', 'PI_DXE'),
    ('Platforms/OPPO/opd2601Pkg/Library/KeypadDeviceLib/KeypadDeviceLib.c',
     'Platforms/OPPO/opd2601Pkg/Library/KeypadDeviceLib/KeypadDeviceLib.inf', 'BASE'),
    ('Platforms/OPPO/opd2601Pkg/Library/KeypadDeviceLib/PmicKeys.c',
     'Platforms/OPPO/opd2601Pkg/Library/KeypadDeviceLib/KeypadDeviceLib.inf', 'BASE'),
    ('Silicon/MediaTek/MT6991Pkg/Library/PlatformLib/PlatformLib.c', None, 'BASE'),
    ('Silicon/MediaTek/MT6991Pkg/Library/RamoopsSerialPortLib/RamoopsSerialPortLib.c',
     'Silicon/MediaTek/MT6991Pkg/Library/RamoopsSerialPortLib/RamoopsSerialPortLib.inf', 'BASE'),
    ('Silicon/MediaTek/MT6991Pkg/Sec/Sec.c',
     'Silicon/MediaTek/MT6991Pkg/Sec/Sec.inf', 'SEC'),
    ('Silicon/MediaTek/MT6991Pkg/Sec/AArch64/ArchSec.c',
     'Silicon/MediaTek/MT6991Pkg/Sec/Sec.inf', 'SEC'),
]

DEFAULT_PACKAGES = ['MdePkg', 'ArmPkg', 'ArmPlatformPkg', 'MdeModulePkg', 'EmbeddedPkg', 'SiliciumPkg', 'MT6991Pkg']


def parse_inf_packages(inf: Path):
    if inf is None or not inf.is_file():
        return list(DEFAULT_PACKAGES)
    txt = inf.read_text()
    m = re.search(r'(?ms)^\[Packages\]\s*(.*?)(?=^\[|\Z)', txt)
    if not m:
        return list(DEFAULT_PACKAGES)
    pkgs = []
    for line in m.group(1).splitlines():
        line = line.split('#', 1)[0].strip()
        if line.endswith('.dec'):
            pkgs.append(line.split('/', 1)[0])
    for extra in DEFAULT_PACKAGES:
        if extra not in pkgs:
            pkgs.append(extra)
    return pkgs


def find_package_include(pkg_name: str, roots):
    """Return all matching <pkg>/Include dirs (overlay first, then workspace/upstream packages)."""
    found = []

    def add(p):
        p = Path(p)
        if p.is_dir() and str(p) not in found:
            found.append(str(p))

    for r in roots:
        if r.name == pkg_name:
            add(r / 'Include')
        add(r / pkg_name / 'Include')
    for r in roots:
        for cand in sorted(r.rglob(pkg_name)):
            if cand.is_dir():
                add(cand / 'Include')
    # Last resort for header-only trees whose directory name differs from package name.
    if not found:
        for r in roots:
            for inc in r.rglob('Include'):
                if inc.parent.name == pkg_name and inc.is_dir() and any(inc.iterdir()):
                    add(inc)
    return found


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--workspace', type=Path, help='prepared UEFI workspace (headers found inside it)')
    ap.add_argument('--header-root', type=Path, action='append', default=[],
                    help='extra root containing package Include trees (repeatable)')
    ap.add_argument('--overlay', type=Path, default=REPO_ROOT / 'overlay')
    args = ap.parse_args()

    overlay = args.overlay.resolve()
    roots = [overlay / 'Silicon/MediaTek']
    if args.workspace:
        roots.append(args.workspace.resolve())
    roots.extend(p.resolve() for p in args.header_root)
    if not roots:
        ap.error('pass --workspace DIR or at least one --header-root DIR')

    # Sec.inf's [Packages] in real builds also gets PPI header path from ArmPkg etc.
    extra_incs = []
    for r in roots:
        for rel in ('SiliciumPkg/Include', 'MT6991Pkg/Include'):
            for hit in r.rglob(rel):
                if hit.is_dir() and str(hit) not in extra_incs:
                    extra_incs.append(str(hit))

    with tempfile.TemporaryDirectory(prefix='opd-csyntax-') as tmp:
        tmp_path = Path(tmp)
        # Pre-declare the one board module GUID normally extern'd by AutoGen.h for PayloadDxe.
        guid_hdr = tmp_path / 'opd_autogen_stubs.h'
        guid_hdr.write_text(
            '#pragma once\n'
                        'extern EFI_GUID gOpd2601PayloadFileGuid;\n'
        )
        # Syntax-only PcdLib shim (EDK2 AutoGen normally supplies PCD token macros). Never used by real builds.
        pcd_dir = tmp_path / 'pcd-shim' / 'Library'
        pcd_dir.mkdir(parents=True)
        (pcd_dir / 'PcdLib.h').write_text(
            '#pragma once\n'
            '#define FixedPcdGet64(TokenName) ((UINT64)0)\n'
            '#define FixedPcdGet32(TokenName) ((UINT32)0)\n'
            '#define FixedPcdGetBool(TokenName) ((BOOLEAN)0)\n'
            '#define PcdGet8(TokenName) ((UINT8)1)\n'
            '#define PcdGet32(TokenName) ((UINT32)0)\n'
            '#define PcdGet64(TokenName) ((UINT64)0)\n'
            '#define PcdGetBool(TokenName) ((BOOLEAN)0)\n'
        )
        checked = 0
        failures = []
        for src_rel, inf_rel, mtype in MODULES:
            src = overlay / src_rel
            inf = (overlay / inf_rel) if inf_rel else None
            if not src.is_file():
                failures.append((src_rel, 'missing source file'))
                continue
            incs = []
            for pkg in parse_inf_packages(inf):
                for pi in find_package_include(pkg, roots):
                    for sub in ('', '/AArch64', '/Arm'):
                        p = Path(str(pi) + sub)
                        if p.is_dir() and str(p) not in incs:
                            incs.append(str(p))
            # Module directory first for quoted local headers, plus shared lib header paths.
            src_dir = str(inf.parent if inf is not None else src.parent)
            for d in [src_dir] + ([str(src.parent)] if str(src.parent) != src_dir else []) + extra_incs + incs:
                if d not in incs:
                    incs.insert(0 if d == src_dir else len(incs), d)
            # Deduplicate preserving order (src_dir first).
            seen, ordered = set(), []
            for d in [src_dir] + incs:
                if d not in seen:
                    seen.add(d)
                    ordered.append(d)

            pre = 'Uefi.h' if mtype == 'DXE' else ('PiDxe.h' if mtype == 'PI_DXE' else ('PiPei.h' if mtype == 'SEC' else 'Base.h'))
            cmd = [
                'clang', '--target=aarch64-none-elf', '-march=armv8-a', '-ffreestanding',
                '-fshort-wchar', '-fsyntax-only', '-Wall', '-Wextra', '-Wno-unused-parameter',
                '-Werror',
            ]
            if mtype == 'SEC':
                cmd.append('-D NO_MSABI_VA_FUNCS=0')
            cmd.append(f'-include{pre}')
            if src.name == 'PayloadDxe.c':
                cmd.append(f'-include{guid_hdr}')
            cmd.append(f'-I{tmp_path / "pcd-shim"}')
            cmd.extend(f'-I{d}' for d in ordered)
            cmd.append(str(src))
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0:
                failures.append((src_rel, r.stderr[-4000:]))
            else:
                checked += 1
                print(f'PASS {src_rel}')

        if failures:
            print('\nC SYNTAX CHECK FAILURES:', file=sys.stderr)
            for name, msg in failures:
                print(f'--- {name}\n{msg}', file=sys.stderr)
            return 1
        print(f'\nC SYNTAX CHECK PASS: {checked}/{len(MODULES)} C translation units, 0 warnings under -Werror')
        return 0


if __name__ == '__main__':
    sys.exit(main())
