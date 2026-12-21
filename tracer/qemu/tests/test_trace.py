"""Exercise the raw v3 -> ChampSim2 ABI without a VM or a cross compiler."""
from pathlib import Path
from struct import pack
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
CONVERT = HERE.parent / "converter" / "raw2champsim"
HEADER = pack("<4sII4B", b"CSTF", 3, 0, 1, 3, 16, 0)  # AArch64, PA and values


def insn(pc, opcode, mem=b"", kernel=False):
    ops = mem if isinstance(mem, list) else [mem] if mem else []
    bits = (4 << 5) | (len(ops) << 9) | (kernel << 4)
    return pack("<IQI", bits, pc, opcode) + b"".join(ops)


VALUE = 0x8877665544332211
LOAD = pack("<QQBBQ", 0x2000, 0x3000, 8, 6, VALUE)
STORE = pack("<QQBBQ", 0x4000, 0x5000, 8, 15, VALUE)  # MMIO: don't propagate PA
RAW = (HEADER
       + insn(0x1000, 0xB4000102)  # cbz x2, ... (fallthrough)
       + insn(0x1004, 0xF8626820, LOAD)
       + insn(0x1008, 0xF8226820, STORE, kernel=True)
       + insn(0x100C, 0xB50000A2)  # cbnz x2, 0x1020 (taken)
       + insn(0x1020, 0x14000000))  # unconditional b, no successor needed


class Conversion(unittest.TestCase):
    def test_compression_levels_preserve_trace_records(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / "in.raw", Path(tmp) / "out.zst"
            src.write_bytes(RAW)
            images = []
            for level in (None, 1, 3, 19):
                args = [] if level is None else ["--compression-level", str(level)]
                result = subprocess.run([CONVERT, *args, src, dst], check=True, capture_output=True, text=True)
                self.assertIn(f"Compression level: {level or 19}\n", result.stdout)
                images.append(subprocess.check_output(["zstd", "-dc", dst]))
            self.assertEqual(len(set(images)), 1)
            for bad in ("0", "-1", "20", "3x", "1.5", "9999999999999999999999"):
                dst.write_bytes(b"keep")
                result = subprocess.run([CONVERT, "--compression-level", bad, src, dst], capture_output=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(b"--compression-level", result.stderr)
                self.assertEqual(dst.read_bytes(), b"keep")

    def test_champsim_layout(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "v0.raw.zst"
            src.write_bytes(subprocess.check_output(["zstd", "-qc"], input=RAW))
            subprocess.run([CONVERT, src], check=True, stdout=subprocess.DEVNULL)
            blob = subprocess.check_output(["zstd", "-dc", Path(tmp) / "v0.champsim2.zst"])
            subprocess.run([HERE / "check_v2"], input=blob, check=True)

    def test_extended_registers(self):
        # Base destinations, base sources, extra destinations, extra sources.
        cases = [
            (0xA8C17BFD, LOAD, [93, 94], [6], [6], []),            # LDP X29,X30,[SP],#16
            (0xA8C10440, LOAD, [64, 65], [66], [66], []),          # LDP X0,X1,[X2],#16
            (0x4CDF2080, LOAD, [96, 97], [68], [98, 99, 68], []),  # LD1 four vectors
            (0x4C852080, STORE, [68], [96, 97, 98, 99], [], [68, 69]),  # ST1 with post-index
            (0x0DE52080, LOAD, [96, 97], [96, 97, 98, 99], [98, 99, 68], [68, 69]),  # LD4 lane
            (0xA9400440, LOAD, [64, 65], [66], [], []),            # LDP without writeback
        ]
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / "in.raw", Path(tmp) / "out.zst"
            src.write_bytes(HEADER + b"".join(insn(0x1000 + i * 4, op, mem)
                                              for i, (op, mem, *_) in enumerate(cases)))
            result = subprocess.run([CONVERT, src, dst], check=True, capture_output=True)
            self.assertRegex(result.stdout, rb"Extended registers:\s+5\b")
            data = subprocess.check_output(["zstd", "-dc", dst])
            self.assertEqual(len(data), len(cases) * 512)
            for i, (op, mem, dest, source, extra_dst, extra_src) in enumerate(cases):
                with self.subTest(opcode=hex(op)):
                    rec = data[i * 512:(i + 1) * 512]
                    features = 0x1F if extra_dst or extra_src else 0x17
                    self.assertEqual(rec[10:16], pack("2s4s", bytes(dest), bytes(source)))
                    self.assertEqual(rec[120:128], pack("BBB3s2s", 7, features, 4, bytes(extra_dst), bytes(extra_src)))
                    self.assertEqual(rec[144:148], pack("<I", op))
                    offset = 128 if mem == LOAD else 384
                    self.assertEqual(rec[offset:offset + 8], pack("<Q", VALUE))

    def test_memory_metadata(self):
        value = bytes(range(16))
        zero = pack("<QQBB", 0, 0, 16, 6) + value  # VA and PA zero are both valid
        invalid = pack("<QQBB", 0x2000, 0xDEAD, 8, 0)
        mmio = pack("<QQBB", 0x3000, 0xBEEF, 4, 12)
        op = 0x4CDF2080
        raw = (HEADER + insn(0x1000, op, [zero, invalid, mmio, LOAD, zero, mmio])
               + insn(0x1004, 0x4C852080, [STORE] * 7)
               + insn(0x1008, 0xD503201F))  # NOP
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / "in.raw", Path(tmp) / "out.zst"
            src.write_bytes(raw)
            result = subprocess.run([CONVERT, src, dst], check=True, capture_output=True)
            self.assertRegex(result.stdout, rb"Extra memory ops:\s+7\b")
            self.assertRegex(result.stdout, rb"Mem op overflows:\s+0\b")
            self.assertNotIn(b"WARNING", result.stderr)
            blob = subprocess.check_output(["zstd", "-dc", dst])
            read, write, nop = blob[:512], blob[512:1024], blob[1024:]
            self.assertEqual(read[121], 0x5F)
            self.assertEqual(read[80:112], pack("<4Q", 0, 0, 0, 0x3000))
            self.assertEqual(read[112:116], bytes([16, 8, 4, 8]))
            self.assertEqual(read[128:144], value)
            self.assertEqual(read[144:156], pack("<I6BH", op, 9, 0, 4, 0, 9, 0, 0))
            self.assertEqual(read[156:192], pack("<QQBBQQBB", 0, 0, 16, 2, 0x3000, 0, 4, 4))
            self.assertEqual(write[121], 0x5F)
            self.assertEqual(write[148:154], bytes([0, 0, 0, 3, 0, 3]))
            self.assertEqual(write[156:192], pack("<QQBB", 0x4000, 0, 8, 5) * 2)
            self.assertEqual(write[220:256], write[156:192])
            self.assertEqual(write[284:302], write[156:174])
            self.assertEqual(nop[121], 0x17)
            self.assertEqual(nop[144:192], pack("<I44x", 0xD503201F))

    def test_asid_map(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / "in.raw", Path(tmp) / "out.zst"
            mapping = Path(tmp) / "input ASIDs.txt"
            src.write_bytes(RAW)
            command = [CONVERT, "--asid-map", mapping, src, dst]
            mapping.write_bytes(b"# raw index and ASID\n\n0 0\n  1\t4660 # next\r\n3 65535")
            subprocess.run(command, check=True, capture_output=True)
            data = subprocess.check_output(["zstd", "-dc", dst])
            for i, asid in enumerate([0, 4660, 4660, 65535, 65535]):
                rec = data[i * 512:(i + 1) * 512]
                self.assertEqual(rec[121], 0xb7 if i in (0, 4) else 0x37)
                self.assertEqual(rec[336], {0: 1, 4: 2}.get(i, 0))
                self.assertEqual(rec[154:156], pack("<H", asid))
            original = mapping.read_bytes()
            same = subprocess.run([*command[:-1], mapping], capture_output=True)
            self.assertNotEqual(same.returncode, 0)
            self.assertEqual(mapping.read_bytes(), original)
            for content in (b"#empty", b"1 1", b"0 -1", b"0 65536", b"0 4 5",
                            b"0 1\n0 2", b"0 1\n4 2\n3 3", b"0 1\x00bad"):
                with self.subTest(content=content):
                    dst.write_bytes(b"keep")
                    mapping.write_bytes(content)
                    result = subprocess.run([CONVERT, "-n", "1", *command[1:]], capture_output=True)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertEqual(dst.read_bytes(), b"keep")

    def test_branch_at_cutoff(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / "in.raw", Path(tmp) / "out.zst"
            src.write_bytes(RAW)
            # A conversion limit still allows lookahead to resolve CBNZ.
            subprocess.run([CONVERT, "-n", "4", src, dst], check=True, capture_output=True)
            data = subprocess.check_output(["zstd", "-dc", dst])
            self.assertEqual(len(data), 4 * 512)
            self.assertEqual(data[3 * 512 + 9], 1)
            # At a real file boundary the same branch has no known direction.
            src.write_bytes(RAW[:-16])
            subprocess.run([CONVERT, src, dst], check=True, capture_output=True)
            cut = subprocess.check_output(["zstd", "-dc", dst])
            self.assertEqual(len(cut), len(data))
            self.assertEqual(cut[:3 * 512], data[:3 * 512])
            self.assertEqual(cut[3 * 512 + 336], 1)
            self.assertEqual(data[3 * 512 + 336], 2)
            self.assertEqual(data[3 * 512 + 352:3 * 512 + 360], pack("<Q", 0x1020))

    def test_interrupt_at_branch(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / "in.raw", Path(tmp) / "out.zst"
            for opcode, target, flags in [(0xB4000102, 0, 1), (0x17ffffff, 0xffc, 2),
                                           (0xD65F03C0, 0, 1), (0xD4000001, 0, 0)]:
                src.write_bytes(HEADER + insn(0x1000, opcode) + insn(0xffff80000000, 0xd503201f, kernel=True))
                subprocess.run([CONVERT, src, dst], check=True, capture_output=True)
                data = subprocess.check_output(["zstd", "-dc", dst])
                self.assertEqual(data[336], flags)
                self.assertEqual(data[352:360], pack("<Q", target))

    def test_static_page_map(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, dst, mapping = [Path(tmp) / s for s in ("in.raw", "out.zst", "pages")]
            access = pack("<QQBB", 0x2ff8, 0x7ff8, 16, 4)
            src.write_bytes(HEADER + insn(0x1020, 0xA9400440, access))
            command = [CONVERT, "--page-map", mapping, src, dst]
            mapping.write_text("65535 0x3000 0 4096\n65535 0x1000 0x6000 8192\n")
            subprocess.run(command, check=True, capture_output=True)
            data = subprocess.check_output(["zstd", "-dc", dst])
            self.assertEqual(data[336:340], bytes([4, 1, 0, 12]))
            self.assertEqual(data[344:352], pack("<Q", 0x6020))
            self.assertEqual(data[400:408], pack("<Q", 0))
            for m in ["", "abc", "0 1 0 4096", "1 0 0 0", "2 0 0 8192\n2 4096 0 4096",
                      "65535 8192 0 4096", "1 0 0xfffffffffffff000 8192"]:
                mapping.write_text(m)
                dst.write_bytes(b"keep")
                self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)
                self.assertEqual(dst.read_bytes(), b"keep")

    def test_invalid_input_preserves_output(self):
        compressed = subprocess.check_output(["zstd", "-qc"], input=RAW)
        cases = {"wrong arch": RAW[:12] + b"\x00" + RAW[13:],
                 "value cap above QEMU limit": RAW[:14] + b"\x20" + RAW[15:],
                 "legacy": RAW[:4] + pack("<I", 2) + RAW[8:],
                 "inconsistent vcpu": RAW[:16] + b"\x81" + RAW[17:],
                 "wrong instruction size": HEADER + pack("<IQH", 2 << 5, 0x1000, 0),
                 "truncated instruction": RAW[:-1], "truncated header": RAW + b"\x80",
                 "truncated value": HEADER + insn(0x1004, 0xF8626820, LOAD)[:-1],
                 "truncated zstd": compressed[:-1], "no records": HEADER}
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / "in.raw", Path(tmp) / "out.zst"
            for name, data in cases.items():
                with self.subTest(name=name):
                    src.write_bytes(data)
                    dst.write_bytes(b"keep")
                    result = subprocess.run([CONVERT, src, dst], capture_output=True)
                    self.assertGreater(result.returncode, 0, result.stderr)
                    self.assertEqual(dst.read_bytes(), b"keep")


if __name__ == "__main__":
    unittest.main()
