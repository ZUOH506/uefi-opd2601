#!/usr/bin/env python3
"""Static cross-check of the OPPO Pad 6 UEFI overlay (no EDK2 build tree required).

Verifies:
  - Local INF files referenced by DSC [Components], FDF and Include/*.inc exist in overlay.
  - Every local opd2601Pkg INF in Include/DXE.inc is declared in DSC [Components] and vice versa.
  - [Sources] files exist and ENTRY_POINT / CONSTRUCTOR symbols appear in the C sources.
  - FILE_GUID values are unique across all overlay INF files.
  - FDF RAW payload GUID matches gOpd2601PayloadFileGuid in DEC and PayloadDxe.inf.
  - No leftover Dali MMIO/pstore constants or hard-coded 0xAEC0 pstore addresses.
"""
from pathlib import Path
import re
import sys
import uuid

REPO = Path(__file__).resolve().parents[1]
OVERLAY = REPO / 'overlay'
PKG = OVERLAY / 'Platforms/OPPO/opd2601Pkg'


def section(text, name):
    m = re.search(rf'^\[{re.escape(name)}\]\s*$(.*?)(?=^\[|\Z)', text, re.S | re.M)
    return m.group(1) if m else ''


def guid_to_hex_str(g):
    u = uuid.UUID(g)
    return u.bytes.hex().upper()


def guid_c_bytes_to_uedk(g_str):
    return g_str.replace('-', '').upper()


def main():
    errors = []
    inf_files = sorted(OVERLAY.rglob('*.inf'))
    seen_guids = {}
    for inf in inf_files:
        t = inf.read_text()
        rel = inf.relative_to(OVERLAY).as_posix()

        def field(key):
            m = re.search(rf'^\s*{key}\s*=\s*(\S+)', section(t, 'Defines'), re.M)
            return m.group(1) if m else None

        fg = field('FILE_GUID')
        if not fg:
            errors.append(f'{rel}: missing FILE_GUID')
        elif fg in seen_guids:
            errors.append(f'{rel}: duplicate FILE_GUID {fg} also in {seen_guids[fg]}')
        else:
            seen_guids[fg] = rel

        sources = [ln.strip() for ln in section(t, 'Sources').splitlines()
                   if ln.strip() and not ln.strip().startswith('#')]
        extra_sources = []
        for m in re.finditer(r'^\[Sources\.[^\]]+\]\s*\n((?:(?!\[).)*)', t, re.S | re.M):
            extra_sources += [ln.strip() for ln in m.group(1).splitlines()
                              if ln.strip() and not ln.strip().startswith('#')]
        all_sources = sources + extra_sources

        entry = field('ENTRY_POINT')
        ctor = field('CONSTRUCTOR')
        c_text = ''
        for src in all_sources:
            if src.endswith('.c'):
                sp = inf.parent / src
                if not sp.is_file():
                    errors.append(f'{rel}: missing source {src}')
                else:
                    c_text += sp.read_text() + '\n'
        if entry and entry != '_ModuleEntryPoint':
            if not re.search(rf'\b{re.escape(entry)}\s*\(', c_text):
                errors.append(f'{rel}: ENTRY_POINT {entry} not found in C sources')
        if ctor and not re.search(rf'\b{re.escape(ctor)}\s*\(', c_text):
            errors.append(f'{rel}: CONSTRUCTOR {ctor} not found in C sources')

        for pkg_m in re.findall(r'^\s*[\w]+\/[\w.]+\.dec\s*$', section(t, 'Packages'), re.M):
            pkg = pkg_m.strip().split('/')[0]
            if pkg in ('MT6991Pkg', 'opd2601Pkg'):
                dec = (OVERLAY / 'Silicon/MediaTek/MT6991Pkg/MT6991Pkg.dec' if pkg == 'MT6991Pkg'
                       else PKG / 'opd2601.dec')
                if pkg == 'opd2601Pkg' and not dec.is_file():
                    errors.append(f'{rel}: local dec missing {dec}')

    # FDF checks
    fdf = (PKG / 'opd2601.fdf').read_text()
    dec = (PKG / 'opd2601.dec').read_text()
    dec_g = re.search(r'gOpd2601PayloadFileGuid\s*=\s*\{([^}]+)\{([^}]+)\}\}', dec)
    fdf_g = re.search(r'FILE FREEFORM = ([0-9A-Fa-f-]+)\s*\{[^}]*SECTION RAW', fdf, re.S)
    dec_dashed = None
    if dec_g:
        head = [int(x, 16) for x in re.findall(r'0x([0-9A-Fa-f]+)', dec_g.group(1))]
        tail = [int(x, 16) for x in re.findall(r'0x([0-9A-Fa-f]+)', dec_g.group(2))]
        if len(head) == 3 and len(tail) == 8:
            dec_dashed = (f'{head[0]:08X}-{head[1]:04X}-{head[2]:04X}-'
                          f'{tail[0]:02X}{tail[1]:02X}-{tail[2]:02X}{tail[3]:02X}{tail[4]:02X}{tail[5]:02X}{tail[6]:02X}{tail[7]:02X}')
    if not dec_dashed or not fdf_g or uuid.UUID(fdf_g.group(1)).hex.upper() != uuid.UUID(dec_dashed).hex.upper():
        errors.append('FDF RAW FREEFORM GUID does not match gOpd2601PayloadFileGuid in opd2601.dec')
    if '$(WORKSPACE)/out/opd2601-payload.img' not in fdf:
        errors.append('FDF RAW section is not $(WORKSPACE)/out/opd2601-payload.img (preflight target)')

    # Component list consistency between DSC [Components] and Include/DXE.inc + FDF SEC INF
    dsc_text = (PKG / 'opd2601.dsc').read_text()
    dsc_infs = set(re.findall(r'^\s*([\w/.]+\.inf)\s*$', section(dsc_text, 'Components'), re.M))
    inc_text = (PKG / 'Include/DXE.inc').read_text() + (PKG / 'Include/APRIORI.inc').read_text()
    inc_opd_infs = set(re.findall(r'^\s*INF\s+(opd2601Pkg/[\w/.]+\.inf)', inc_text, re.M))
    dsc_opd_infs = {x for x in dsc_infs if x.startswith('opd2601Pkg/')}
    if inc_opd_infs != dsc_opd_infs:
        errors.append(f'DXE.inc opd2601 INFs {sorted(inc_opd_infs)} != DSC [Components] {sorted(dsc_opd_infs)}')
    for local in dsc_opd_infs | inc_opd_infs:
        if not (OVERLAY / 'Platforms/OPPO' / local).is_file():
            errors.append(f'local component INF missing from overlay: {local}')
    for m in re.findall(r'^\s*INF\s+([\w/.]+\.inf)', fdf, re.M):
        if m.startswith('opd2601Pkg/') and not (PKG.parent / m).is_file():
            errors.append(f'FDF INF missing: {m}')
        if m.startswith('MT6991Pkg/') and not (OVERLAY / 'Silicon/MediaTek' / m).is_file():
            # May come from base UEFI-Dali; MT6991Pkg/Sec/Sec.inf must be in overlay.
            if m == 'MT6991Pkg/Sec/Sec.inf':
                errors.append(f'FDF SEC INF missing from overlay: {m}')

    # Forbidden hard-coded Dali addresses / pstore addresses.
    forbidden = ('DALI_FD_', 'DALI_STACK_', 'DALI_HEAP_', 'DALI_FDT_', 'DALI_PSTORE_', 'DALI_CONSOLE_',
                 'DALI_FB_', 'DALI_GPIO_BASE', 'DALI_WDT_BASE', 'DALI_PMIF_BASE', '0xAEC0', '0xAEC00')
    for f in OVERLAY.rglob('*'):
        if f.is_file() and f.suffix in ('.c', '.h', '.S', '.dsc', '.fdf', '.toml'):
            txt = f.read_text()
            for tok in forbidden:
                if tok in txt:
                    errors.append(f'{f.relative_to(REPO)}: forbidden Dali/pstore token {tok}')

    # Library-class dependency audit: catch link-time missing [LibraryClasses] entries.
    # Maps called API prefixes to the EDK2 library class that must be declared in the consuming INF.
    lib_rules = (
        (r'\bMt6991(?:Get|Is|Log|Prepare|Warm|Reset|PlatformInitialize)', 'Mt6991PlatformLib', 'Mt6991PlatformLib'),
        (r'\b(?:CopyMem|ZeroMem|SetMem|CompareMem|CopyGuid|CompareGuid)\s*\(', 'BaseMemoryLib', 'BaseMemoryLib'),
        (r'\b(?:MicroSecondDelay|MilliSecondDelay)\s*\(', 'TimerLib', 'TimerLib'),
        (r'\bMmio(?:Read|Write)(?:8|16|32|64)\s*\(', 'IoLib', 'IoLib'),
    )
    for inf in inf_files:
        txt = inf.read_text()
        m_lib = re.search(r'(?m)^\s*LIBRARY_CLASS\s*=\s*(\S+)', txt)
        own_class = m_lib.group(1) if m_lib else None
        m_sec = re.search(r'(?ms)^\[LibraryClasses\]\s*(.*?)(?=^\[|\Z)', txt)
        declared_libs = set(re.findall(r'([A-Za-z0-9_]+)\s*(?:\||$)', m_sec.group(1), re.M)) if m_sec else set()
        sources = []
        for line in txt.splitlines():
            line = line.split('#', 1)[0].strip()
            if line.endswith('.c'):
                p = (inf.parent / line).resolve()
                if p.is_file():
                    sources.append(p.read_text())
        body = re.sub(r'/\*.*?\*/', ' ', '\n'.join(sources), flags=re.S)
        for pattern, lib_class, _label in lib_rules:
            if lib_class == own_class:
                continue
            if re.search(pattern, body) and lib_class not in declared_libs:
                errors.append(f'{inf.relative_to(REPO)}: calls API needing {lib_class} but [LibraryClasses] lacks it')

    # DSC PCD stack base vs header macro cross-check (via sync_layout logic)
    sys.path.insert(0, str(REPO / 'tools'))
    import sync_layout
    _, _, problems = sync_layout.check_internal(sync_layout.paths_for(OVERLAY))
    errors.extend(problems)

    if errors:
        for e in errors:
            print(f'FAIL: {e}', file=sys.stderr)
        raise SystemExit(1)
    print(f'OVERLAY STATIC CHECK PASS: {len(inf_files)} INF files, unique GUIDs, symbols, FDF/DEC/DSC/DXE.inc consistent')


if __name__ == '__main__':
    main()
