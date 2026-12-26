#!/usr/bin/env python3
"""FDT parsing and collision-free UEFI arena / XNU pool placement for OPPO Pad 6.

Pure host-side logic: reads an FDT blob (and optional stock boot.img header ranges)
and computes where UEFI's fixed arena (FD + stack + FDT copy + DXE heap) and XNU's
conventional memory pool can live below 4 GiB without overlapping DRAM carveouts.
Never talks to fastboot/adb and never writes to a device.
"""
import struct
from pathlib import Path

FD_SIZE = 0x04000000        # 64 MiB
STACK_OFF = 0x04000000      # immediately after FD
STACK_SIZE = 0x00040000     # 256 KiB
FDT_OFF = 0x04100000        # 2 MiB-aligned after stack
FDT_SIZE = 0x00400000       # 4 MiB (LK FDT is typically 100-500 KiB)
HEAP_OFF = 0x04800000       # 2 MiB-aligned after FDT (plus alignment padding)
HEAP_SIZE = 0x10000000      # 256 MiB DXE heap (fits decompressed FVMAIN + 64 MiB FAT copy)
FOOTPRINT = 0x14800000      # end of heap relative to FD_BASE (328 MiB), 2 MiB multiple

XNU_WINDOW_ALIGN = 0x200000


class Fdt:
    def __init__(self, data: bytes):
        if len(data) < 40:
            raise ValueError('FDT truncated')
        magic, total, off, strings_off, reserve, version, _, _, strings_size, size = struct.unpack_from('>10I', data)
        if magic != 0xD00DFEED or total > len(data) or version < 17:
            raise ValueError('bad FDT magic/version/size')
        if off + size > total or strings_off + strings_size > total:
            raise ValueError('FDT block outside total')
        strings = data[strings_off:strings_off + strings_size]
        self.data = data[:total]
        self.nodes = {'/': {}}
        path_stack = []
        while off < total:
            token = struct.unpack_from('>I', data, off)[0]
            off += 4
            if token == 1:
                end = data.index(0, off, total)
                name = data[off:end].decode()
                off = (end + 4) & ~3
                if not path_stack:
                    full = '/'
                else:
                    parent = path_stack[-1]
                    full = ('/' + name) if parent == '/' else (parent + '/' + name)
                path_stack.append(full)
                self.nodes.setdefault(full, {})
            elif token == 2:
                path_stack.pop()
            elif token == 3:
                if not path_stack:
                    raise ValueError('property outside any node')
                count, nameoff = struct.unpack_from('>II', data, off)
                off += 8
                if count > total - off or nameoff >= len(strings):
                    raise ValueError('FDT property out of bounds')
                name = strings[nameoff:strings.index(0, nameoff)].decode()
                self.nodes[path_stack[-1]][name] = data[off:off + count]
                off = (off + count + 3) & ~3
            elif token == 4:
                continue
            elif token == 9:
                break
            else:
                raise ValueError(f'invalid FDT token {token}')
        self.reserved = []
        while reserve + 16 <= total:
            base, length = struct.unpack_from('>QQ', data, reserve)
            reserve += 16
            if base == 0 and length == 0:
                break
            self.reserved.append((base, length))

    def _cells(self, parent_path, key, default):
        raw = self.nodes.get(parent_path, {}).get(key)
        if raw is None or len(raw) < 4:
            return default
        return int.from_bytes(raw[:4], 'big')

    def reg(self, path):
        path = path.rstrip('/') or '/'
        parent_key = path.rsplit('/', 1)[0] or '/'
        ac = self._cells(parent_key, '#address-cells', 2)
        sc = self._cells(parent_key, '#size-cells', 2)
        raw = self.nodes.get(path, {}).get('reg', b'')
        step = (ac + sc) * 4
        if ac not in (1, 2) or sc not in (1, 2) or not raw or len(raw) % step:
            return []
        out = []
        for i in range(0, len(raw), step):
            addr = int.from_bytes(raw[i:i + ac * 4], 'big')
            size = int.from_bytes(raw[i + ac * 4:i + step], 'big')
            # Translate through a 1-tuple identity/simple ranges parent if present.
            ranges = self.nodes.get(parent_key, {}).get('ranges')
            if ranges and len(ranges) >= 16 and ac == 2:
                child_a, par_a, rsz = struct.unpack_from('>QQQ', ranges, 0)
                if rsz and child_a <= addr and addr + size <= child_a + rsz:
                    addr = par_a + (addr - child_a)
            out.append((addr, size))
        return out

    def strprop(self, path, name):
        raw = self.nodes.get(path, {}).get(name)
        if raw is None:
            return None
        return raw.split(b'\0', 1)[0].decode('utf-8', 'replace')


def overlaps(a_base, a_size, b_base, b_size):
    return a_size > 0 and b_size > 0 and a_base < b_base + b_size and b_base < a_base + a_size


def parse_boot_header_load_ranges(boot_img_path):
    """Parse Android boot v0/v1/v2/v3/v4 header kernel/ramdisk load addresses."""
    raw = Path(boot_img_path).read_bytes()[:4096]
    if len(raw) < 64 or raw[:8] != b'ANDROID!':
        raise ValueError(f'{boot_img_path} is not an Android boot.img (missing ANDROID! magic)')
    kernel_size, kernel_addr = struct.unpack_from('<II', raw, 8)
    header_version = struct.unpack_from('<I', raw, 40)[0]
    excluded = []
    if kernel_addr and kernel_size:
        excluded.append(('bootimg-kernel', kernel_addr, kernel_size))
    if header_version < 3:
        ramdisk_size, ramdisk_addr = struct.unpack_from('<II', raw, 16)
        if ramdisk_addr and ramdisk_size:
            excluded.append(('bootimg-ramdisk', ramdisk_addr, ramdisk_size))
        tags_addr = struct.unpack_from('<I', raw, 24)[0]
        if tags_addr:
            # LK places FDT near tags or kernel; caller also checks live FDT itself.
            excluded.append(('bootimg-tags', tags_addr, 0x200000))
    else:
        ramdisk_size, ramdisk_addr = struct.unpack_from('<II', raw, 16)
        if ramdisk_addr and ramdisk_size:
            excluded.append(('bootimg-vendor-ramdisk-or-lk', ramdisk_addr, ramdisk_size))
    return header_version, kernel_addr, excluded


def collect_blocked(fdt: Fdt, extra_excludes=()):
    blocked = []

    def add(label, base, size):
        if size and base + size >= base:
            blocked.append((label, base, size))

    for base, size in fdt.reserved:
        add('memreserve', base, size)

    # Walk every node for reserved-memory reg, pkvm protected regions, initrd.
    for path, props in fdt.nodes.items():
        if path == '/':
            continue
        compat = props.get('compatible', b'')
        is_reserved = path.startswith('/reserved-memory/')
        is_pkvm = b'pkvm,protected-region' in compat
        if is_reserved or is_pkvm:
            regs = fdt.reg(path)
            if regs:
                for base, size in regs:
                    add(path or 'reserved', base, size)
            elif is_reserved:
                # Size-only dynamic pool reservation (Linux memblock dynamic pool).
                parent = path.rsplit('/', 1)[0] or '/'
                sc_raw = fdt.nodes.get(parent, {}).get('#size-cells')
                ac_raw = fdt.nodes.get(parent, {}).get('#address-cells')
                sc = int.from_bytes(sc_raw[:4], 'big') if sc_raw else 2
                ac = int.from_bytes(ac_raw[:4], 'big') if ac_raw else 2
                size_raw = props.get('size')
                if size_raw and len(size_raw) == 4 * sc and sc in (1, 2):
                    size = int.from_bytes(size_raw, 'big')
                    alignment = 0x1000
                    al_raw = props.get('alignment')
                    if al_raw and len(al_raw) == 4 * sc:
                        val = int.from_bytes(al_raw, 'big')
                        if val >= 0x1000 and (val & (val - 1)) == 0:
                            alignment = val
                    alloc_ranges = props.get('alloc-ranges')
                    domains = []
                    if alloc_ranges and len(alloc_ranges) % (4 * (ac + sc)) == 0:
                        step = 4 * (ac + sc)
                        for i in range(0, len(alloc_ranges), step):
                            a = int.from_bytes(alloc_ranges[i:i + ac * 4], 'big')
                            z = int.from_bytes(alloc_ranges[i + ac * 4:i + step], 'big')
                            domains.append((a, z))
                    if domains:
                        for lo, hi in domains:
                            # Reserve worst-case slot in each domain (conservative; avoids all pools).
                            b = (lo + alignment - 1) & ~(alignment - 1)
                            if b + size <= lo + hi:
                                add(path + ' (alloc-ranges)', b, size)
                    else:
                        # No alloc-ranges: reserve a deterministic conservative slot high in
                        # the largest bank (caller checks chosen windows against it).
                        props['_dynamic_size'] = str(size).encode()

    chosen = fdt.nodes.get('/chosen', {})
    if 'linux,initrd-start' in chosen and 'linux,initrd-end' in chosen:
        start = int.from_bytes(chosen['linux,initrd-start'], 'big')
        end = int.from_bytes(chosen['linux,initrd-end'], 'big')
        if end > start:
            add('linux-initrd', start, end - start)

    for item in extra_excludes:
        label, base, size = item
        add(label, base, size)
    return blocked


def memory_banks(fdt: Fdt):
    banks = []
    for path, props in fdt.nodes.items():
        if path != '/' and path.count('/') == 1 and props.get('device_type', b'').split(b'\0')[0] == b'memory':
            for base, size in fdt.reg(path):
                if size:
                    banks.append((base, size))
    return sorted(banks)


def find_gap(banks, blocked, min_size, alignment, min_addr=0x80000000, max_addr=0x100000000):
    best = None
    for bank_base, bank_size in banks:
        start = max(bank_base, min_addr)
        limit = min(bank_base + bank_size, max_addr)
        start = (start + alignment - 1) & ~(alignment - 1)
        while start < limit:
            end = limit
            next_jump = start
            for _, b_base, b_size in blocked:
                b_end = b_base + b_size
                if b_base <= start < b_end:
                    next_jump = max(next_jump, b_end)
                elif start < b_base < end:
                    end = min(end, b_base)
            if next_jump != start:
                start = (next_jump + alignment - 1) & ~(alignment - 1)
                continue
            end_aligned = end & ~(alignment - 1)
            if end_aligned > start and end_aligned - start >= min_size:
                cand = (end_aligned - start, start)
                if best is None or cand > (best[1] - best[0], best[0]):
                    best = (start, end_aligned)
            start = end_aligned if end_aligned > start else start + alignment
    return best


def place_dynamic_pools(banks, blocked, fdt):
    """Place size-only dynamic pools into fixed positions before choosing windows."""
    extra = []
    for path, props in list(fdt.nodes.items()):
        if '_dynamic_size' not in props:
            continue
        size = int(props['_dynamic_size'].decode())
        alignment = 0x1000
        al_raw = props.get('alignment')
        if al_raw and len(al_raw) in (4, 8):
            val = int.from_bytes(al_raw, 'big')
            if val >= 0x1000 and (val & (val - 1)) == 0:
                alignment = val
        merged_blocked = blocked + extra
        gap = find_gap(banks, merged_blocked, size, alignment)
        if gap is None:
            raise RuntimeError(f'cannot place dynamic pool {path} size={size:#x}')
        extra.append((path + ' (placed dynamic pool)', gap[0], size))
    return extra


def find_uefi_arena(banks, blocked, footprint=FOOTPRINT, alignment=XNU_WINDOW_ALIGN, prefer_base=0xC0000000):
    """Pick a 2 MiB-aligned UEFI arena, preferring an address near prefer_base (e.g. 0xC0000000)."""
    candidates = []
    for bank_base, bank_size in banks:
        lo = max(bank_base, 0x80000000)
        hi = min(bank_base + bank_size, 0x100000000)
        if hi - lo < footprint:
            continue
        pos = (lo + alignment - 1) & ~(alignment - 1)
        while pos + footprint <= hi:
            clash = [b for b in blocked if overlaps(pos, footprint, b[1], b[2])]
            if not clash:
                candidates.append(pos)
            pos += alignment
    if not candidates:
        raise RuntimeError(f'no collision-free 0x{footprint:x}-byte UEFI arena below 4 GiB')
    # Prefer a base >= prefer_base if available (keeps well clear of low LK code/load areas).
    above = [c for c in candidates if c >= prefer_base]
    chosen = above[0] if above else candidates[-1]
    return chosen



def choose_joint_layout(banks, blocked, xnu_min_size, footprint=FOOTPRINT, alignment=XNU_WINDOW_ALIGN, prefer_base=0xC0000000):
    """Evaluate all 2 MiB-aligned UEFI positions below 4 GiB and pick the one that yields
    the largest contiguous XNU RAM window (ties broken by closeness to prefer_base)."""
    candidates = []
    for bank_base, bank_size in banks:
        lo = max(bank_base, 0x80000000)
        hi = min(bank_base + bank_size, 0x100000000)
        pos = (lo + alignment - 1) & ~(alignment - 1)
        while pos + footprint <= hi:
            if not any(overlaps(pos, footprint, b, s) for _, b, s in blocked):
                candidates.append(pos)
            pos += alignment
    best_choice = None
    best_key = None
    for pos in candidates:
        xgap = find_gap(banks, blocked + [('UEFI arena', pos, footprint)], xnu_min_size, alignment)
        if xgap is None:
            continue
        size = xgap[1] - xgap[0]
        key = (size, -abs(pos - prefer_base))
        if best_key is None or key > best_key:
            best_key = key
            best_choice = (pos, xgap)
    if best_choice is None:
        raise RuntimeError(f'no free UEFI+XNU pair (XNU >= {xnu_min_size:#x}) below 4 GiB')
    return best_choice


def compute_layout(fdt: Fdt, extra_excludes=(), xnu_min_size=0x30000000):
    banks = memory_banks(fdt)
    if not banks:
        raise ValueError('no memory banks with device_type="memory" found in FDT')
    blocked = collect_blocked(fdt, extra_excludes)
    blocked = blocked + place_dynamic_pools(banks, blocked, fdt)

    uefi_base, xnu_gap = choose_joint_layout(banks, blocked, xnu_min_size)
    blocked_with_uefi = blocked + [('UEFI arena', uefi_base, FOOTPRINT)]
    xnu_base, xnu_end = xnu_gap
    xnu_size = xnu_end - xnu_base

    # Cross-checks (must never trip).
    assert not overlaps(uefi_base, FOOTPRINT, xnu_base, xnu_size), 'UEFI/XNU overlap'
    for label, b, s in blocked:
        assert not overlaps(uefi_base, FOOTPRINT, b, s), f'UEFI overlaps {label}'
        assert not overlaps(xnu_base, xnu_size, b, s), f'XNU overlaps {label}'

    return {
        'memory_banks': [(hex(b), hex(s)) for b, s in banks],
        'uefi': {
            'fd_base': uefi_base, 'fd_size': FD_SIZE, 'footprint': FOOTPRINT,
            'stack_base': uefi_base + STACK_OFF, 'stack_size': STACK_SIZE,
            'fdt_base': uefi_base + FDT_OFF, 'fdt_size': FDT_SIZE,
            'heap_base': uefi_base + HEAP_OFF, 'heap_size': HEAP_SIZE,
        },
        'xnu': {
            'dram_base': xnu_base, 'dram_size': xnu_size,
            # owned_memory_size must be 256 MiB..8 GiB in 2 MiB steps.
            'owned_memory_size': min(xnu_size & ~(XNU_WINDOW_ALIGN - 1), 0x40000000),
        },
        'blocked_count': len(blocked),
        'blocked': blocked,
    }




def verify_arena(fdt: Fdt, base: int, footprint: int = FOOTPRINT, extra_excludes=()):
    """Return (ok, reasons) for placing the UEFI arena at fixed address `base`."""
    reasons = []
    banks = memory_banks(fdt)
    blocked = collect_blocked(fdt, extra_excludes)
    try:
        blocked = blocked + place_dynamic_pools(banks, blocked, fdt)
    except RuntimeError as exc:
        reasons.append(str(exc))
    if not any(bb <= base and base + footprint <= bb + bs for bb, bs in banks):
        reasons.append(f'arena {base:#x}+{footprint:#x} is not contained in any FDT memory bank')
    for label, b, s in blocked:
        if overlaps(base, footprint, b, s):
            reasons.append(f'arena overlaps {label} at {b:#x}+{s:#x}')
    return (not reasons), reasons
