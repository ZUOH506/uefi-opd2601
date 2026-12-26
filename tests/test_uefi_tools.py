#!/usr/bin/env python3
"""Host unit tests for OPPO Pad 6 UEFI tools (layout, sync_layout, pack_boot).

Uses real dtc, clang, ld.lld, llvm-objcopy and lz4. Never touches a device.
"""
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / 'tools'))
import layout  # noqa: E402
import pack_boot  # noqa: E402
import sync_layout  # noqa: E402

OVERLAY = REPO / 'overlay'


def make_fdt(dts_body, memreserve=''):
    with tempfile.NamedTemporaryFile('w', suffix='.dts', delete=False) as f:
        f.write(dts_body)
        dts_path = Path(f.name)
    dtb_path = dts_path.with_suffix('.dtb')
    src = f'/dts-v1/;\n/memreserve/ {memreserve};\n' if memreserve else '/dts-v1/;\n'
    src += '/ { #address-cells = <2>; #size-cells = <2>; compatible = "mediatek,MT6991";\n' + dts_body + '\n};\n'
    # Write full dts cleanly.
    dts_path.write_text(src)
    subprocess.run(['dtc', '-I', 'dts', '-O', 'dtb', '-o', str(dtb_path), str(dts_path)], check=True)
    data = dtb_path.read_bytes()
    dts_path.unlink(missing_ok=True)
    dtb_path.unlink(missing_ok=True)
    return data


SYNTHETIC_DTS = """
  memory@80000000 { device_type = "memory"; reg = <0x0 0x80000000 0x0 0x80000000>; };
  memory@180000000 { device_type = "memory"; reg = <0x1 0x0 0x0 0x40000000>; };
  reserved-memory {
    #address-cells = <2>; #size-cells = <2>; ranges;
    carveout@9f000000 { reg = <0x0 0x9f000000 0x0 0x1000000>; };
    fb@fc900000 { reg = <0x0 0xfc900000 0x0 0x3600000>; };
    dynpool { size = <0x0 0x2000000>; alignment = <0x0 0x200000>;
              alloc-ranges = <0x0 0xc8000000 0x0 0x10000000>; };
  };
  pkvm@88000000 { compatible = "pkvm,protected-region"; reg = <0x0 0x88000000 0x0 0x1000000>; };
  chosen { linux,initrd-start = <0x0 0x8a000000>; linux,initrd-end = <0x0 0x8b000000>; };
"""


class LayoutTests(unittest.TestCase):
    def test_joint_layout_avoids_all_reservations(self):
        data = make_fdt(SYNTHETIC_DTS, '0x8c000000 0x200000')
        fdt = layout.Fdt(data)
        banks = layout.memory_banks(fdt)
        self.assertEqual(len(banks), 2)
        res = layout.compute_layout(fdt, [('stock-load', 0x8e000000, 0x2000000)])
        u, x = res['uefi'], res['xnu']
        self.assertEqual(u['fd_base'] % 0x200000, 0)
        self.assertNotEqual(u['fd_base'], 0)
        self.assertFalse(layout.overlaps(u['fd_base'], layout.FOOTPRINT, x['dram_base'], x['dram_size']))
        self.assertTrue(any(bb <= u['fd_base'] and u['fd_base'] + layout.FOOTPRINT <= bb + bs for bb, bs in banks))
        for _, bb, bs in res['blocked']:
            self.assertFalse(layout.overlaps(u['fd_base'], layout.FOOTPRINT, bb, bs), f'UEFI overlap {bb:#x}')
            self.assertFalse(layout.overlaps(x['dram_base'], x['dram_size'], bb, bs), f'XNU overlap {bb:#x}')

        ok, reasons = layout.verify_arena(fdt, u['fd_base'])
        self.assertTrue(ok, reasons)
        # An arena directly on top of carveout@9f000000 must be rejected.
        ok_bad, reasons_bad = layout.verify_arena(fdt, 0x9F000000)
        self.assertFalse(ok_bad)
        self.assertTrue(reasons_bad)

    def test_no_space_raises_cleanly(self):
        dts = 'memory@80000000 { device_type = "memory"; reg = <0x0 0x80000000 0x0 0x2000000>; };'
        fdt = layout.Fdt(make_fdt(dts))
        with self.assertRaises(RuntimeError):
            layout.compute_layout(fdt)

    def test_parse_boot_v4_header_ranges(self):
        hdr = bytearray(4096)
        hdr[:8] = b'ANDROID!'
        # In parse_boot_header_load_ranges: kernel_size/addr at 8/12, ramdisk at 16/20.
        struct.pack_into('<II', hdr, 8, 0x100000, 0x90000000)
        struct.pack_into('<II', hdr, 16, 0x2000000, 0x92000000)
        struct.pack_into('<I', hdr, 40, 4)
        with tempfile.NamedTemporaryFile('wb', delete=False) as f:
            f.write(hdr)
            p = Path(f.name)
        try:
            hv, ka, ex = layout.parse_boot_header_load_ranges(p)
            self.assertEqual(hv, 4)
            self.assertEqual(ka, 0x90000000)
            labels = {l for l, _, _ in ex}
            self.assertIn('bootimg-kernel', labels)
        finally:
            p.unlink(missing_ok=True)


class SyncLayoutTests(unittest.TestCase):
    def copy_targets(self, root):
        for rel in ('Resources/Configs/opd2601.toml',
                    'Platforms/OPPO/opd2601Pkg/opd2601.dsc',
                    'Silicon/MediaTek/MT6991Pkg/Include/Library/Mt6991PlatformLib.h'):
            dst = root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(OVERLAY / rel, dst)

    def test_default_overlay_internally_consistent(self):
        _, _, problems = sync_layout.check_internal(sync_layout.paths_for(OVERLAY))
        self.assertEqual(problems, [])

    def test_write_then_check_roundtrip(self):
        fdt = layout.Fdt(make_fdt(SYNTHETIC_DTS))
        computed = layout.compute_layout(fdt)
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            self.copy_targets(root)
            paths = sync_layout.paths_for(root)
            sync_layout.write_layout(paths, computed['uefi'])
            _, _, problems = sync_layout.check_internal(paths)
            self.assertEqual(problems, [])
            # Corrupting the DSC stack PCD must be detected.
            p_dsc = paths['dsc']
            p_dsc.write_text(p_dsc.read_text().replace(
                f'0x{computed["uefi"]["stack_base"]:X}', '0xDEAD0000'))
            _, _, problems2 = sync_layout.check_internal(paths)
            self.assertTrue(any('PcdCPUCoresStackBase' in p for p in problems2))


class PackBootTests(unittest.TestCase):
    def test_partition_name_guard(self):
        for good in ('boot', 'boot_a', 'boot_b', None):
            pack_boot.validate_partition_name(good)
        for bad in ('lk', 'lk_b', 'preloader', 'preloader_raw', 'vbmeta', 'vbmeta_system',
                    'tee1', 'tee2', 'dtbo_a', 'scp_b', 'super', 'boot_custom_x'):
            with self.assertRaises(SystemExit, msg=bad):
                pack_boot.validate_partition_name(bad)

    def test_shim_cross_assembly(self):
        cfg = layout.FD_SIZE
        with tempfile.TemporaryDirectory() as td:
            data = pack_boot.build_shim(OVERLAY / 'BootShim/Opd2601Shim.S', Path(td),
                                        0xC0000000, cfg)
            self.assertEqual(len(data), 4096)
            self.assertEqual(data[56:60], b'ARM\x64')
            self.assertEqual(struct.unpack_from('<Q', data, 16)[0], 4096 + cfg)
            # No pstore marker addresses in shim machine code/literals.
            self.assertNotIn(b'\xa0\xc0\xec', data)

    def test_full_pack_and_fdt_precheck(self):
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            ws = td / 'ws'
            (ws / 'Resources/Configs').mkdir(parents=True)
            (ws / 'BootShim').mkdir(parents=True)
            shutil.copy2(OVERLAY / 'Resources/Configs/opd2601.toml', ws / 'Resources/Configs/opd2601.toml')
            shutil.copy2(OVERLAY / 'BootShim/Opd2601Shim.S', ws / 'BootShim/Opd2601Shim.S')
            # Deterministic 64 MiB FD with non-zero prefix so lz4 does real work.
            pat = b"OPD2601-TEST-FD\x00" * 65536
            fd_data = pat + bytes(layout.FD_SIZE - len(pat))
            fd_path = td / 'SILICIUM_UEFI.fd'
            fd_path.write_bytes(fd_data)

            hdr = bytearray(4096)
            hdr[:8] = b'ANDROID!'
            struct.pack_into('<I', hdr, 40, 4)
            hdr[64:80] = b'cmdline-preserve'
            out = td / 'out'

            # Clean FDT for the default 0xC0000000 arena: keep reservations well below it.
            clean_dts = SYNTHETIC_DTS.replace('alloc-ranges = <0x0 0xc8000000 0x0 0x10000000>', 'alloc-ranges = <0x0 0x88000000 0x0 0x4000000>')
            good_fdt = make_fdt(clean_dts)
            meta = pack_boot.pack(ws, fd_path, bytes(hdr), out, target_partition='boot_b',
                                  limit=64 * 1024 * 1024, fdt_bytes=good_fdt)
            image = Path(meta['image']).read_bytes()
            self.assertEqual(len(image) % 4096, 0)
            self.assertEqual(image[:8], b'ANDROID!')
            comp_len = struct.unpack_from('<I', image, 8)[0]
            self.assertEqual(len(image) - 4096, (comp_len + 4095) & ~4095)
            self.assertEqual(struct.unpack_from('<I', image, 12)[0], 0)
            self.assertEqual(struct.unpack_from('<I', image, 1580)[0], 0)
            self.assertEqual(image[64:80], b'cmdline-preserve')
            # Decompress image payload to verify byte-identical FD after 4K shim.
            comp = image[4096:4096 + comp_len]
            raw_back = subprocess.run(['lz4', '-d', '-c'], input=comp, check=True,
                                      stdout=subprocess.PIPE).stdout
            self.assertEqual(raw_back[4096:], fd_data)
            self.assertTrue((out / 'SHA256SUMS').is_file())

            # Bad FDT where 0xC0000000 arena collides with reserved-memory must refuse to pack.
            # Add a collision reservation inside root reserved-memory by building a dedicated FDT.
            coll_fdt = make_fdt(clean_dts.replace(
                'dynpool {', 'collision@be000000 { reg = <0x0 0xbe000000 0x0 0x10000000>; }; dynpool {'))
            with self.assertRaises(SystemExit):
                pack_boot.pack(ws, fd_path, bytes(hdr), td / 'out2', fdt_bytes=coll_fdt)

            # Wrong header version must be refused.
            bad_hdr = bytearray(hdr)
            struct.pack_into('<I', bad_hdr, 40, 3)
            with self.assertRaises(SystemExit):
                pack_boot.pack(ws, fd_path, bytes(bad_hdr), td / 'out3')


if __name__ == '__main__':
    unittest.main()
