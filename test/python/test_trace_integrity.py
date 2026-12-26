"""Single-pass, wrap and malformed trace contracts through the simulator CLI."""

import base64
import bz2
import gzip
import lzma
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
BINARY = Path(os.environ.get("CHAMPSIM_BINARY", ROOT / "bin/champsim")).resolve()


def v2(count):
    data = bytearray(512 * count)
    for i in range(count):
        struct.pack_into("<Q", data, 512 * i, 0x1000 + 4 * i)
        data[512 * i + 120] = 7  # NOT_BRANCH
        data[512 * i + 121] = 1  # explicit branch type
    return bytes(data)


@unittest.skipUnless(BINARY.is_file(), "set CHAMPSIM_BINARY to run trace integrity checks")
class TraceIntegrityTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        result = subprocess.run([BINARY, "--knobs"], check=True, text=True, capture_output=True, timeout=30)
        cls.cores = len(re.findall(r"^ooo_cpu\.cpu[0-9]+\.frequency\s*=", result.stdout, re.MULTILINE))
        if not cls.cores:
            raise AssertionError("--knobs did not report CPU count")

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)

    def simulate(self, name, *options, stdin=b""):
        return subprocess.run([BINARY, "--trace-version", "2", "--hide-heartbeat", *options,
                               "--", *([name] * self.cores)], cwd=self.folder, input=stdin, capture_output=True, timeout=20)

    def test_broken_input_reports_trace_and_leaves_no_statistics(self):
        cases = {"empty": b"", "short": bytes(511), "partial": v2(130) + bytes(2),
                 "empty.gz": gzip.compress(b""), "empty.xz": lzma.compress(b""),
                 "empty.bz2": bz2.compress(b""), "empty.zst": base64.b64decode("KLUv/SAAAQAA"),
                 "partial.gz": gzip.compress(v2(4) + bytes(1))}
        for name, data in cases.items():
            (self.folder / name).write_bytes(data)
            for options in ([], ["-i", "128"]):
                with self.subTest(name=name, options=options):
                    result = self.simulate(name, "-w", "0", *options, "--toml", "bad.toml")
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn(b"ERROR:", result.stderr)
                    self.assertIn(name.encode(), result.stderr)
                    self.assertFalse((self.folder / "bad.toml").exists())

    def test_no_instruction_limit_drains_lookahead_and_pipeline(self):
        for count in (1, 2, 127, 128, 200, 254):
            with self.subTest(count=count):
                (self.folder / "a").write_bytes(v2(count))
                result = self.simulate("a")
                self.assertEqual(result.returncode, 0, result.stderr)
                for cpu in range(self.cores):
                    self.assertIn(f"Simulation finished CPU {cpu} instructions: {count} ".encode(), result.stdout)

    def test_retention_needs_a_valid_warmup_boundary(self):
        (self.folder / "t").write_bytes(v2(180))
        for key in ("sim.warmup_retention_pct", "sim.cpu0.warmup_retention_pct"):
            for value, warmup in [("-1", "30"), ("101", "30"), ("50", "0")]:
                with self.subTest(key=key, value=value, warmup=warmup):
                    result = self.simulate("t", "-w", warmup, "--no-repeat", "--set", key + "=" + value)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(b"warmup_retention_pct", result.stderr + result.stdout)
        result = self.simulate("t", "-w", "30", "--no-repeat", "--set", "sim.warmup_retention_pct=50",
                               "--set", "sim.cpu0.warmup_retention_pct=75", "--set", "sim.warmup_keep_recent=true",
                               "--toml", "partial.toml")
        self.assertEqual(result.returncode, 0, result.stderr)
        stats = (self.folder / "partial.toml").read_text()
        self.assertIn("warmup_retention_pct = 50", stats)
        self.assertIn("warmup_retention_pct = 75", stats)
        self.assertIn("warmup_keep_recent = true", stats)

    def test_set_competition_policy_and_legacy_recent(self):
        (self.folder / "t").write_bytes(v2(180))
        common = ("-w", "30", "--no-repeat", "--set", "sim.warmup_retention_pct=50")
        for args in [("--set", "sim.warmup_policy=unknown"), ("--set", "sim.warmup_seed=-1"),
                     ("--set", "sim.warmup_policy=set_lru", "--set", "sim.warmup_keep_recent=true")]:
            with self.subTest(args=args):
                result = self.simulate("t", *common, *args)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(b"sim.warmup_", result.stderr + result.stdout)
        for policy in ("hash", "recent", "set_lru"):
            with self.subTest(policy=policy):
                result = self.simulate("t", *common, "--set", "sim.warmup_policy=" + policy,
                                       "--set", "sim.warmup_seed=17", "--toml", policy + ".toml")
                self.assertEqual(result.returncode, 0, result.stderr)
                stats = (self.folder / (policy + ".toml")).read_text()
                self.assertIn(f'warmup_policy = "{policy}"', stats)
                self.assertIn("warmup_seed = 17", stats)
                self.assertIn("warmup_keep_recent = " + str(policy == "recent").lower(), stats)

    def test_single_pass_keeps_warmup_and_measurement_disjoint(self):
        (self.folder / "t").write_bytes(v2(30))
        result = self.simulate("t", "-w", "7", "-i", "23", "--no-repeat", "--toml", "stats.toml")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b"Warmup finished CPU 0 instructions: 7 ", result.stdout)
        self.assertIn(b"Simulation finished CPU 0 instructions: 23 ", result.stdout)
        stats = (self.folder / "stats.toml").read_text()
        self.assertIn("no_repeat = true", stats)
        self.assertIn("trace_reopens.cpu0 = 0", stats)
        replay = self.simulate("t", "--config", "stats.toml", "-w", "0", "-i", "30", "--no-repeat")
        self.assertEqual(replay.returncode, 0, replay.stderr)
        for options in (["-w", "30"], ["-w", "31"], ["-w", "7", "-i", "24", "--no-repeat"]):
            with self.subTest(options=options):
                result = self.simulate("t", *options)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(b"trace 't' exhausted", result.stderr)

    def test_regular_files_repeat_by_default_and_report_read_ahead(self):
        (self.folder / "t").write_bytes(v2(3))
        result = self.simulate("t", "-w", "0", "-i", "200", "--toml", "stats.toml")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.count(b"Reached end of trace"), self.cores)
        stats = (self.folder / "stats.toml").read_text()
        self.assertIn("no_repeat = false", stats)
        self.assertRegex(stats, r"trace_reopens\.cpu0 = [1-9]\d*")

    @unittest.skipUnless(hasattr(os, "mkfifo"), "needs named pipes")
    def test_named_fifo_does_not_block_reopening_after_its_only_writer_finishes(self):
        if self.cores != 1:
            self.skipTest("one FIFO stream")
        fifo = self.folder / "stream.champsim2"
        os.mkfifo(fifo)
        payload = self.folder / "input"
        payload.write_bytes(v2(5))
        writer = "from pathlib import Path; Path('stream.champsim2').write_bytes(Path('input').read_bytes())"
        with subprocess.Popen([sys.executable, "-c", writer], cwd=self.folder) as feeder:
            try:
                result = self.simulate(fifo, "-w", "0", "-i", "10")
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(b"after 5 retired instructions", result.stderr)
                self.assertEqual(feeder.wait(timeout=10), 0)
            finally:
                if feeder.poll() is None:
                    feeder.kill()

    @unittest.skipUnless(Path("/dev/stdin").exists(), "needs /dev/stdin")
    def test_v2_pipe_has_no_probe_and_never_reopens(self):
        if self.cores != 1:
            self.skipTest("one stdin stream")
        data = v2(201)
        (self.folder / "trace").write_bytes(data)
        file_result = self.simulate("trace", "--no-repeat")
        self.assertEqual(file_result.returncode, 0, file_result.stderr)
        for source in ("-", "/dev/stdin"):
            with self.subTest(source=source):
                pipe = self.simulate(source, stdin=data)
                self.assertEqual(pipe.returncode, 0, pipe.stderr)
                summary = rb"Simulation finished CPU 0 instructions: 201 cycles: \d+"
                self.assertRegex(pipe.stdout, summary)
                self.assertIn(re.search(summary, pipe.stdout).group(), file_result.stdout)
                too_short = self.simulate(source, "-w", "0", "-i", "202", stdin=data)
                self.assertEqual(too_short.returncode, 1, too_short.stderr)
                self.assertIn(b"exhausted", too_short.stderr)


if __name__ == "__main__":
    unittest.main()
