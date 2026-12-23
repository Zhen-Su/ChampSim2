import hashlib
import io
from pathlib import Path
import struct
import tempfile
import unittest

from numa_sweep import check_elf, normalize, placement
from query_preparation import PAGE, SIZES, page_map, prepare_lines, query_objects


class BindingTest(unittest.TestCase):
    policy = 'policy: bind\npreferred node: 3\nphyscpubind: 44 \ncpubind: 0 \nnodebind: 0 \nmembind: 3 \n'

    def test_per_process_policy(self):
        self.assertEqual(placement(self.policy, 44, 3), 0)
        self.assertEqual(placement(self.policy.replace('cpubind: 0', 'cpubind: 2'), 44, 3), 2)

    def test_reject_partial_and_ambiguous_policies(self):
        for policy in (self.policy.replace('bind\n', 'default\n'), self.policy.replace('44 ', '45 '),
                       self.policy.replace('membind: 3', 'membind: 2 3'), self.policy + 'membind: 3\n',
                       self.policy.replace('cpubind: 0', 'cpubind: 5')):
            with self.subTest(policy=policy), self.assertRaises(ValueError):
                placement(policy, 44, 3)

    def test_capture_and_measurement_must_match_elf(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            elf = root / 'query'
            elf.write_bytes(b'sample')
            record = root / 'record'
            digest = hashlib.sha256(elf.read_bytes()).hexdigest() + '  query\n'
            (root / 'SHA256SUMS').write_text(digest)
            record.write_text(digest)
            check_elf(root, record)
            record.write_text('bad  query')
            with self.assertRaises(ValueError):
                check_elf(root, record)
            record.write_text(digest)
            elf.write_bytes(b'changed')
            with self.assertRaises(ValueError):
                check_elf(root, record)


class PreparedQueryTest(unittest.TestCase):
    @staticmethod
    def elf():
        # Minimal AArch64 ELF64 fixture with a string table, a symbol table
        # and five writable BSS objects shared across line/page boundaries.
        image = bytearray(64 + 4 * 64)
        struct.pack_into('<7s9xHH20xQ10xHH', image, 0, b'\x7fELF\x02\x01\x01', 2, 183, 64, 64, 4)
        names = b'\0'
        entries = bytearray()
        address = 0x10010
        for key, size in SIZES.items():
            entries.extend(struct.pack('<IBBHQQ', len(names), 1, 0, 3, address, size))
            names += key.encode() + b'\0'
            address += size
        section = struct.Struct('<IIQQQQIIQQ')
        section.pack_into(image, 128, 0, 3, 0, 0, len(image), len(names), 0, 0, 1, 0)
        section.pack_into(image, 192, 0, 2, 0, 0, len(image) + len(names), len(entries), 1, 0, 8, 24)
        section.pack_into(image, 256, 0, 8, 3, 0x10010, 0, address - 0x10010, 0, 0, 4, 0)
        return image + names + entries

    def test_symbol_ranges_and_prepare_order(self):
        objects = query_objects(self.elf())
        self.assertEqual(objects['table'], 0x10010)
        pages = {i: i + 128 for i in range(16, 81)}
        # Adjacent arrays sharing an unaligned end line must not insert it twice.
        lines = prepare_lines(objects, pages)
        self.assertEqual(len(lines), 4097)
        self.assertEqual(lines[:2], [0x90000, 0x90040])
        self.assertEqual(lines[2048:2053], [0xb0000, 0xb8000, 0xc0000, 0xc8000, 0xb0040])
        self.assertEqual(set(lines), set(range(0x90000, 0xd0040, 64)))

    def test_unproven_elf_rejected(self):
        elf = self.elf()
        for broken in (elf[:32], elf[:-1], elf.replace(b'keys\0', b'note\0'),
                       elf.replace(b'amounts\0', b'weights\0')):
            with self.assertRaises(ValueError):
                query_objects(broken)

    @staticmethod
    def access(va=0x100c, pa=0x300c, write=False, mask=1, mmio=0, asid=7):
        buf = bytearray(512)
        slot = 0 if write else 2
        struct.pack_into('<Q', buf, 16 + 8 * slot, va)
        struct.pack_into('<Q', buf, 64 + 8 * slot, pa)
        buf[116 if write else 112] = 4
        buf[121] = 0x37
        buf[148 + write] = mask
        buf[150 + write] = mmio
        struct.pack_into('<H', buf, 154, asid)
        return buf

    def test_reads_and_writes_cover_noncontiguous_pages(self):
        data = self.access() + self.access(0x2000, 0x5000, write=True) + self.access(0x1a20, 0x3a20)
        self.assertEqual(page_map(io.BytesIO(data), 3, {1, 2}), {1: 3, 2: 5})

    def test_incomplete_or_conflicting_pages_rejected(self):
        a = self.access()
        for extra in (self.access(pa=0x500c), self.access(pa=0x300d), self.access(mask=0),
                      self.access(write=True, mmio=1), self.access(asid=8), self.access(2 * PAGE - 1, 4 * PAGE - 1),
                      a[:-1], a + a):
            with self.assertRaises(ValueError):
                page_map(io.BytesIO(a + extra), 2, {1})
        for data in (a + a, a + self.access(0x200c, 0x300c)):
            with self.assertRaises(ValueError):
                page_map(io.BytesIO(data), 2, {1, 2})

    def test_normalize_per_state_against_local_node_only(self):
        rows = [dict(phase=phase, cpu_node=2, memory_node=node, native_cycles='100' if node == 2 else '110',
                     sim_cycles=str(sim)) for phase, node, sim in (
                         ('cold', 0, 220), ('cold', 2, 100), ('prepared', 2, 80), ('prepared', 0, 84), ('warm', 1, 100))]
        normalize(rows)
        self.assertEqual([r['slowdown_error_pp'] for r in rows], [110, 0, 0, -5, ''])
        self.assertEqual(rows[3]['native_slowdown_pct'], 10)
        self.assertEqual(rows[3]['sim_slowdown_pct'], 5)


if __name__ == '__main__':
    unittest.main()
