"""Exercise the AutoChamp CLI with a stand-in for the Linux ChampSim binary."""

import csv
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

CLI = Path(__file__).resolve().with_name("autochamp.py")
PLAN = """\
warmup = 10
instructions = 100
trace_version = 2
jobs = 2
binary = "fake sim"
baseline = "base"
traces = ["same.champsim2.zst", "other dir/same.champsim2.zst"]

[[config]]
name = "base"
files = ["base file.toml"]
set = ["cache.cpu0_l1d.prefetcher=no"]

[[config]]
name = "tuned"
files = ["base file.toml", "override.toml"]
set = ["cache.cpu0_l1d.prefetcher=next_line", "ooo_cpu.cpu0.rob_size=180"]
"""

# Each trace supplies a pair of cycle counts for base and tuned. Report the
# rounded IPC as well, so that using it instead of the counters fails the test.
FAKE = r'''#!/usr/bin/env python3
import json
from pathlib import Path
import sys

args = sys.argv[1:]
if "--hide-heartbeat" in args:
    args.remove("--hide-heartbeat")
single_pass = "--no-repeat" in args
if single_pass:
    args.remove("--no-repeat")
assert args[-2] == "--"
trace = Path(args[-1])
assert trace.is_absolute()
trace.with_suffix(".launched").touch()
folder = Path(__file__).resolve().parent
common = ["--config", str(folder / "base file.toml")]
options = [
    common + ["--set", "cache.cpu0_l1d.prefetcher=no"],
    common + ["--config", str(folder / "override.toml"), "--set",
              "cache.cpu0_l1d.prefetcher=next_line", "--set", "ooo_cpu.cpu0.rob_size=180"],
]
warmup, requested = (int(args[-7]), int(args[-5])) if single_pass else (10, 100)
retired = requested if single_pass else 103
assert args[-10:-3] == ["--trace-version", "2", "-w", str(warmup), "-i", str(requested), "--toml"]
cycles = int(trace.read_text().split()[options.index(args[:-10])])
if cycles == 0:
    import time
    time.sleep(10)
if cycles < 0:
    sys.exit("simulated job failure")
Path(args[-3]).write_text(f"""[meta]
command_line = {json.dumps(" ".join(sys.argv))}
schema_version = 1
num_cpus = 1
trace_version = 2
warmup_instructions = {warmup}
simulation_instructions = {requested}
no_repeat = {json.dumps(single_pass)}
trace_reopens.cpu0 = 0
[phase.simulation.trace]
cpu0 = {json.dumps(str(trace))}
[phase.simulation.roi.core.cpu0]
instructions = {retired}
cycles = {cycles}
ipc = {103/cycles:.2f}
total_branches = 20
total_mispredicts = 2
""")
'''


class AutoChampCLI(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.cwd = Path(tmp.name).resolve()
        folder = self.cwd / "plan dir"
        (folder / "other dir").mkdir(parents=True)
        self.plan = folder / "plan.toml"
        self.plan.write_text(PLAN)
        self.binary = folder / "fake sim"
        self.binary.write_text(FAKE)
        self.binary.chmod(0o755)
        for file in ("base file.toml", "override.toml"):
            (folder / file).touch()
        self.a = folder / "same.champsim2.zst"
        self.b = folder / "other dir" / self.a.name
        self.a.write_text("64 32")
        self.b.write_text("75 150")
        self.out = self.cwd / "output dir"
        self.summary = self.out / "summary.csv"

    def cli(self, *args, success=True):
        result = subprocess.run([sys.executable, CLI, *args], cwd=self.cwd,
                                capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)

    def rows(self):
        with self.summary.open(encoding="utf-8-sig", newline="") as f:
            rows = list(csv.DictReader(f))
        indexed = {(r["trace"], r["config"]): r for r in rows}
        self.assertEqual(len(rows), len(indexed))
        return indexed

    def test_matrix_and_offline_collection(self):
        self.cli("run", self.plan, "-o", self.out.name)
        rows = self.rows()
        self.assertEqual(len(rows), 4)
        for trace, cycles in ((self.a, (64, 32)), (self.b, (75, 150))):
            for config, count in zip(("base", "tuned"), cycles):
                row = rows[str(trace), config]
                self.assertEqual(row["status"], "ok", row["error"])
                self.assertAlmostEqual(float(row["ipc"]), 103 / count, places=5)
                self.assertAlmostEqual(float(row["ipc_speedup"]), cycles[0] / count)
        self.binary.unlink()
        self.summary.unlink()
        self.cli("collect", self.out)
        self.assertEqual(self.rows(), rows)

    def test_cli_trace_override_partial_failure_and_output_guard(self):
        trace = self.cwd / "override trace.champsim2.zst"
        trace.write_text("73 -1")
        args = ("run", self.plan, trace.name, "-o", self.out, "-j", "1")
        self.cli(*args, success=False)
        rows = self.rows()
        self.assertEqual(len(rows), 2)
        self.assertEqual(rows[str(trace), "base"]["status"], "ok")
        self.assertEqual(rows[str(trace), "tuned"]["status"], "failed")
        self.assertTrue(rows[str(trace), "tuned"]["error"])
        trace.write_text("73 50")
        self.cli(*args, success=False)
        self.assertEqual(self.rows(), rows)

    def test_dry_run(self):
        self.cli("run", self.plan, "-o", self.out, "--dry-run")
        self.assertFalse(self.out.exists())
        self.assertFalse(list(self.cwd.rglob("*.launched")))

    def weighted(self):
        with (self.out / "weighted.csv").open(encoding="utf-8-sig", newline="") as f:
            return {(row["workload"], row["config"]): row for row in csv.DictReader(f)}

    def test_simpoint_weights_follow_cluster_ids_and_survive_offline_collection(self):
        weights = self.cwd / "test.weights"
        weights.write_text("0.75 1\n0.25 0 # order does not matter\n")
        self.cli("run", self.plan, "-o", self.out, "--simpoint-weights", weights, "--workload", "app")
        summary = self.rows()
        self.assertEqual(summary[str(self.a), "base"]["cluster"], "0")
        self.assertEqual(summary[str(self.b), "base"]["weight"], "0.75")
        result = self.weighted()
        base_cycles = 0.25 * 64 + 0.75 * 75
        tuned_cycles = 0.25 * 32 + 0.75 * 150
        self.assertAlmostEqual(float(result["app", "base"]["ipc"]), 100 / base_cycles)
        self.assertAlmostEqual(float(result["app", "tuned"]["ipc_speedup"]), base_cycles / tuned_cycles)
        self.assertEqual(result["app", "base"]["llc_load_mpki"], "")
        weights.unlink()
        self.binary.unlink()
        (self.out / "weighted.csv").unlink()
        self.cli("collect", self.out)
        self.assertEqual(self.weighted(), result)

    def test_per_segment_lengths_and_partial_failure_do_not_bias_aggregate(self):
        self.a.write_text("-1 32")
        self.plan.write_text(PLAN.replace(
            'traces = ["same.champsim2.zst", "other dir/same.champsim2.zst"]', """
[[segment]]
workload = "alpha"
trace = "same.champsim2.zst"
weight = 1
[[segment]]
workload = "alpha"
trace = "other dir/same.champsim2.zst"
warmup = 5
instructions = 200
weight = 3
[[segment]]
workload = "beta"
trace = "third.champsim2.zst"
"""))
        (self.plan.parent / "third.champsim2.zst").write_text("72 36")
        self.cli("run", self.plan, "-o", self.out, success=False)
        result = self.weighted()
        self.assertEqual(result["alpha", "base"]["status"], "failed")
        self.assertEqual(result["alpha", "base"]["ipc"], "")
        self.assertEqual(result["alpha", "tuned"]["ipc_speedup"], "")
        self.assertAlmostEqual(float(result["alpha", "tuned"]["ipc"]), 1 / (0.25 * 32 / 100 + 0.75 * 150 / 200))
        self.assertEqual(float(result["beta", "tuned"]["ipc_speedup"]), 2)

    def test_rejects_invalid_weights_before_launch(self):
        weights = self.cwd / "bad.weights"
        for text in ("0.2 0", "1 0\n1 0", "-1 0\n1 1", "nan 0\n1 1", "1 0\n1 2"):
            weights.write_text(text)
            self.cli("run", self.plan, "-o", self.out, "--simpoint-weights", weights, success=False)
            self.assertFalse(self.out.exists())
        self.plan.write_text("no_repeat = 1\n" + PLAN)
        self.cli("run", self.plan, "-o", self.out, success=False)
        self.assertFalse(self.out.exists())

    def test_no_repeat_verifies_no_reopens(self):
        self.cli("run", self.plan, self.a, "-o", self.out, "--no-repeat")
        first = self.out / "00001/stats.toml"
        first.write_text(first.read_text().replace("trace_reopens.cpu0 = 0", "trace_reopens.cpu0 = 1"))
        self.cli("collect", self.out, success=False)
        self.assertEqual(self.rows()[str(self.a), "base"]["status"], "failed")

    def test_timeout_does_not_fabricate_baseline(self):
        self.a.write_text("0 32")
        self.cli("run", self.plan, self.a, "-o", self.out, "--timeout", "1", success=False)
        rows = self.rows()
        self.assertIn("Timeout", rows[str(self.a), "base"]["error"])
        self.assertEqual(rows[str(self.a), "tuned"]["status"], "ok")
        self.assertEqual(rows[str(self.a), "tuned"]["ipc_speedup"], "")

    def test_collect_rejects_wrong_configuration(self):
        self.cli("run", self.plan, self.a, "-o", self.out)
        first, second = sorted(self.out.glob("*/stats.toml"))
        second.write_bytes(first.read_bytes())
        self.cli("collect", self.out, success=False)
        rows = self.rows()
        self.assertEqual(rows[str(self.a), "base"]["status"], "ok")
        self.assertEqual(rows[str(self.a), "tuned"]["status"], "failed")

    def test_rejects_raw_and_mismatched_trace(self):
        for name in ("guest.raw.zst", "old.champsimtrace.xz"):
            trace = self.cwd / name
            trace.touch()
            self.cli("run", self.plan, trace, "-o", self.out, success=False)
            self.assertFalse(self.out.exists())

    def test_symlink_preserves_compression_suffix(self):
        blob = self.cwd / "blob"
        blob.write_text("73 50")
        link = self.cwd / "linked.champsim2.zst"
        link.symlink_to(blob)
        self.cli("run", self.plan, link, "-o", self.out)
        self.assertEqual(self.rows()[str(link), "base"]["status"], "ok")

    def test_invalid_plan(self):
        self.plan.write_text(PLAN.replace('name = "tuned"', 'name = "base"'))
        self.cli("run", self.plan, "-o", self.out, success=False)
        self.assertFalse(list(self.cwd.rglob("*.launched")))


if __name__ == "__main__":
    unittest.main()
