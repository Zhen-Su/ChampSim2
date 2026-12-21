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
    bits = (4 << 5) | (bool(mem) << 9) | (kernel << 4)
    return pack("<IQI", bits, pc, opcode) + mem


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
                    features = 0x0F if extra_dst or extra_src else 0x07
                    self.assertEqual(rec[10:16], pack("2s4s", bytes(dest), bytes(source)))
                    self.assertEqual(rec[120:128], pack("BBB3s2s", 7, features, 4, bytes(extra_dst), bytes(extra_src)))
                    offset = 128 if mem == LOAD else 384
                    self.assertEqual(rec[offset:offset + 8], pack("<Q", VALUE))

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
            self.assertEqual(subprocess.check_output(["zstd", "-dc", dst]), data[:3 * 512])

    def test_invalid_input_preserves_output(self):
        compressed = subprocess.check_output(["zstd", "-qc"], input=RAW)
        cases = {"wrong arch": RAW[:12] + b"\x00" + RAW[13:],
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
