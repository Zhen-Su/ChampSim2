"""Host-side checks on small compressed raw files, without starting a VM."""
import hashlib
import json
from pathlib import Path
from struct import pack
import subprocess
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / "convert_run.py"
NOP = 0xd503201f
CBZ = 0xb4000102


class BatchConversion(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="batch capture ")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.src = self.root / "input"
        self.src.mkdir()
        self.dst = self.root / "new output"
        self.log = self.src / "qemu.log"

    def segment(self, cpu, index=None, ops=(NOP, NOP)):
        stem = f"trace_vcpu{cpu}"
        if index is not None:
            stem += f"_c{index:05d}"
        path = self.src / (stem + ".raw.zst")
        image = pack("<4sII4B", b"CSTF", 3, cpu, 1, 3, 16, 0)
        for i, opcode in enumerate(ops):
            image += pack("<IQI", (4 << 5) | cpu, 0x40000000 + 4 * i, opcode)
        path.write_bytes(subprocess.check_output(["zstd", "-qc"], input=image))
        return path

    def manifest(self, kind="filtered", second_start=5, count=2):
        first = self.segment(0, 0, (NOP, CBZ))
        second = self.segment(0, 1)
        path = self.src / "trace_vcpu0_manifest.txt"
        path.write_text(f"# vcpu 0 {kind} manifest: chunk file start_insn insn_count comp_bytes\n"
                        f"0 {first.name} 0 2 {first.stat().st_size}\n"
                        f"1 {second.name} {second_start} {count} {second.stat().st_size}\n")
        return path

    def summary(self, count=2):
        self.log.write_text(f"[champsim_tracer] vCPU 0: {count} insns, 0 mem ops\n"
                            "[champsim_tracer] Done.\n")

    def convert(self, *args, failure=None):
        result = subprocess.run([sys.executable, SCRIPT, self.src, "-o", self.dst, *args],
                                capture_output=True, text=True)
        if failure:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(failure, result.stderr)
            self.assertFalse(self.dst.exists())
            return
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads((self.dst / "manifest.json").read_text())

    def test_compression_level_is_forwarded_to_every_chunk(self):
        self.manifest()
        self.summary(count=4)
        self.convert("--compression-level", "20", failure="--compression-level")
        records = self.convert("--compression-level", "3")["segments"]
        self.assertEqual([s["compression_level"] for s in records], [3, 3])

    def test_single_and_multi_cpu_capture(self):
        for cpu in (0, 1):
            self.segment(cpu)
        meta = self.src / "trace_metadata.txt"
        meta.write_text("VCPUS=0-2\n")
        self.convert(failure="vCPU set")
        meta.write_text("VCPUS=0-1\n")
        records = self.convert()["segments"]
        self.assertEqual([s["vcpu"] for s in records], [0, 1])
        for entry in records:
            self.assertEqual(entry["compression_level"], 19)
            blob = (self.dst / entry["output"]).read_bytes()
            self.assertEqual(hashlib.sha256(blob).hexdigest(), entry["output_sha256"])
            self.assertEqual(entry["written_records"], 2)
        marker = self.dst / "manifest.json"
        original = marker.read_bytes()
        result = subprocess.run([sys.executable, SCRIPT, self.src, "-o", self.dst], capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(marker.read_bytes(), original)

    def test_asid_and_last_conditional_do_not_cross_a_gap(self):
        self.manifest()
        self.summary(count=4)
        self.convert("--require-asid", failure="ASID map")
        (self.src / "trace_vcpu0_c00000.asid").write_text("0 5\n")
        self.convert(failure="ASID map")
        (self.src / "trace_vcpu0_c00001.asid").write_text("0 6\n")
        records = self.convert()["segments"]
        self.assertEqual([s["start_insn"] for s in records], [0, 5])
        self.assertEqual([s["written_records"] for s in records], [2, 2])
        self.assertEqual([s["unresolved_branches"] for s in records], [1, 0])
        for i, entry in enumerate(records):
            raw = subprocess.check_output(["zstd", "-dc", self.dst / entry["output"]])
            self.assertEqual(int.from_bytes(raw[154:156], "little"), 5 + i)
            self.assertEqual(raw[512 + 336] & 1, int(i == 0))

    def test_static_guest_map_and_granule(self):
        self.segment(0)
        path = self.root / "guest map.txt"
        path.write_text("65535 0x40000000 0x80000000 0x1000\n")
        self.convert("--page-map", path, "--page-size", "16384", failure="invalid page map")
        path.write_text("65535 0x40000000 0x80000000 0x4000\n")
        report = self.convert("--page-map", path, "--page-size", "16384")
        self.assertEqual(report["page_size"], 16384)
        entry = report["segments"][0]
        self.assertEqual(entry["mapped_instructions"], 2)
        data = subprocess.check_output(["zstd", "-dc", self.dst / entry["output"]])
        self.assertEqual(int.from_bytes(data[344:352], "little"), 0x80000000)

    def test_manifest_validation(self):
        self.manifest(kind="rotation", second_start=3)
        self.convert(failure="instruction range")
        self.manifest(second_start=1)
        self.convert(failure="instruction range")
        self.manifest(count=3)
        self.convert(failure="instruction count")
        path = self.manifest()
        old = path.read_text()
        path.write_text(old.replace("trace_vcpu0_c00000.raw.zst", "../outside"))
        self.convert(failure="expected trace_vcpu")
        path.write_text(old)
        self.segment(0, 2)
        self.convert(failure="unlisted raw")
        (self.src / "trace_vcpu0_c00002.raw.zst").unlink()
        (self.src / "trace_vcpu0_c00001.raw.zst").write_bytes(b"broken")
        self.convert(failure="size mismatch")
        (self.src / "trace_vcpu0_c00001.raw.zst").unlink()
        self.convert(failure="missing or invalid")
        path.unlink()
        self.convert(failure="missing manifest")

    def test_capture_errors_precede_conversion(self):
        self.segment(0)
        for message in ("WARNING: 2 mem ops dropped", "ERROR: writing manifest",
                        "vCPU 0: 2 insns [output failed]", "WARNING: vCPU 0 ROI incomplete"):
            self.log.write_text(f"[champsim_tracer] {message}\n")
            self.convert("--converter", self.root / "absent", failure="capture failure")
        self.log.write_text("[champsim_tracer] vCPU 0: 2 insns, 0 mem ops\n")
        self.convert(failure="missing completed")
        self.summary(3)
        self.convert(failure="totals differ")
        self.summary()
        self.convert()

    def test_corrupt_input_or_wrong_cpu_is_not_published(self):
        self.segment(0)
        second = self.segment(1)
        second.write_bytes(second.read_bytes()[:-1])
        self.convert(failure=second.name)
        second.write_bytes(self.segment(0).read_bytes())
        self.convert(failure="unexpected raw format")

    def test_decode_failures_require_opt_in(self):
        self.segment(0, ops=(0xffffffff, NOP))
        self.convert(failure="decode failures")
        records = self.convert("--allow-decode-failures")["segments"]
        self.assertEqual(records[0]["decode_failures"], 1)


if __name__ == "__main__":
    unittest.main()
