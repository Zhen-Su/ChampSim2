"""Validate homogeneous profiles, grouped invocations and multi-core ROI accounting."""

import csv
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import tomllib
import unittest

from multicore import expand


HERE = Path(__file__).resolve().parent
PROFILE = HERE.parents[1] / "configs" / "kunpeng.toml"


class ProfileTests(unittest.TestCase):
    def test_private_tables_expand_shared_values_once(self):
        with PROFILE.open("rb") as stream:
            profile = tomllib.load(stream)
        profile["ptw"] = {"cpu0_ptw": {"fixed_latency": 3}}
        profile["cache"]["llc"] = {"prefetcher": "no"}
        for count in (2, 4, 8, 16):
            with self.subTest(cores=count):
                result = tomllib.loads(expand(profile, count, nodes=4))
                self.assertEqual(result["numa"]["cpu_to_node"], ",".join(str(i % 4) for i in range(count)))
                self.assertEqual(result["cache"]["llc"], profile["cache"]["llc"])
                self.assertEqual(result["vmem"], profile["vmem"])
                self.assertEqual(len(result["ooo_cpu"]), count)
                for i in range(count):
                    self.assertEqual(result["ooo_cpu"][f"cpu{i}"], profile["ooo_cpu"]["cpu0"])
                    self.assertEqual(result["ptw"][f"cpu{i}_ptw"], profile["ptw"]["cpu0_ptw"])
                    for key in ("l1i", "l1d", "dtlb", "l2c"):
                        self.assertEqual(result["cache"][f"cpu{i}_{key}"], profile["cache"][f"cpu0_{key}"])

    def test_invalid_sizes_and_conflicting_cores(self):
        profile = {"ooo_cpu": {"cpu0": {"frequency": 2000}}}
        self.assertNotIn("numa", tomllib.loads(expand(profile, 2)))
        for count, mapping, nodes in ((0, None, None), (256, None, None), (2, "0", 4), (2, "0,2", 2),
                                      (2, "0,-1", 4), (2, "0,", 4), (2, "0,2", 65), (2, "", None)):
            with self.subTest(cores=count, mapping=mapping, nodes=nodes), self.assertRaises(ValueError):
                expand(profile, count, mapping, nodes)
        for extra in ({"ooo_cpu": {"cpu1": {"frequency": 2000}}}, {"cache": {"cpu12_l1d": {"sets": 1}}},
                      {"config": profile}, {"foo": []}):
            with self.assertRaises(ValueError):
                expand({**profile, **extra}, 2)


PLAN = """
cores = 2
binary = "sim"
instructions = 100
baseline = "base"
metrics = ["numa.node0.to_node2.reads", "numa.remote_requests"]
[[group]]
name = "pair"
traces = ["first trace", "second"]
[[group]]
name = "swapped"
traces = ["second", "first trace"]
[[config]]
name = "base"
[[config]]
name = "trial"
set = ["ooo_cpu.cpu0.rob_size=128"]
"""

# Keep the input order visible. The two groups have different speedups.
FAKE = r'''#!/usr/bin/env python3
import json
from pathlib import Path
import sys
argv = sys.argv
a, b = argv[argv.index("--") + 1:]
assert "--no-repeat" in argv
cycles = (75 if a.endswith("second") else 100) if "--set" in argv else 150
out = Path(argv[argv.index("--toml") + 1])
out.write_text(f"""[meta]
command_line = {json.dumps(" ".join(argv))}
schema_version = 2
num_cpus = 2
trace_version = 2
warmup_instructions = 0
simulation_instructions = 100
no_repeat = true
trace_reopens.cpu0 = 0
trace_reopens.cpu1 = 0
[config.ooo_cpu.cpu0]
frequency = 4000
[config.ooo_cpu.cpu1]
frequency = 4000
[phase.simulation.trace]
cpu0 = {json.dumps(a)}
cpu1 = {json.dumps(b)}
[phase.simulation.roi.core.cpu0]
instructions = 100
cycles = 50
total_branches = 10
total_mispredicts = 1
[phase.simulation.roi.core.cpu1]
instructions = 100
cycles = {cycles}
total_branches = 30
total_mispredicts = 5
[phase.simulation.roi.cache.cpu0_l1d.cpu0]
load_hit = 9
load_miss = 1
[phase.simulation.roi.cache.cpu1_l1d.cpu1]
load_hit = 6
load_miss = 4
[phase.simulation.roi.cache.llc.cpu0]
load_hit = 2
load_miss = 3
[phase.simulation.roi.cache.llc.cpu1]
load_hit = 1
load_miss = 1
[phase.simulation.roi.numa]
remote_requests = 34
node0.to_node2.reads = 31
[phase.simulation.roi.coherence]
transfers = 42
""")
'''


class GroupTests(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name).resolve()
        self.plan = self.base / "plan.toml"
        self.plan.write_text(PLAN)
        self.out = self.base / "results"
        self.binary = self.base / "sim"
        self.binary.write_text(FAKE)
        self.binary.chmod(0o755)
        for filename in ("first trace", "second", "third.raw.zst"):
            (self.base / filename).touch()

    def cli(self, *args, success=True):
        proc = subprocess.run([sys.executable, HERE / "autochamp.py", *args], cwd=self.base,
                              capture_output=True, text=True, timeout=20)
        self.assertEqual(proc.returncode == 0, success, proc.stdout + proc.stderr)

    def rows(self):
        with (self.out / "summary.csv").open(encoding="utf-8-sig", newline="") as stream:
            reader = csv.DictReader(stream)
            self.assertEqual(len(reader.fieldnames), len(set(reader.fieldnames)))
            return {(row["group"], row["config"]): row for row in reader}

    def test_generate_and_protect_existing_profile(self):
        path = self.base / "two cores.toml"
        options = ["generate", "--cores", "2", "--cpu-to-node", "0,2", "-o", path]
        self.cli(*options)
        text = path.read_text()
        self.assertEqual(tomllib.loads(text)["numa"], {"enabled": True, "nodes": 4, "cpu_to_node": "0,2"})
        self.cli(*options, success=False)
        self.assertEqual(path.read_text(), text)

    def test_multicore_sweep_and_offline_recovery(self):
        self.cli("run", self.plan, "-o", self.out)
        rows = self.rows()
        self.assertEqual(len(rows), 4)
        first = rows["pair", "base"]
        self.assertEqual(first["cpu0.trace"], str(self.base / "first trace"))
        self.assertEqual(first["cpu1.trace"], str(self.base / "second"))
        self.assertEqual(first["instructions"], "200")
        self.assertEqual(first["cycles"], "150")
        self.assertAlmostEqual(float(first["ipc"]), 200 / 150)
        self.assertAlmostEqual(float(first["elapsed_ns"]), 37.5)
        self.assertAlmostEqual(float(first["throughput_mips"]), 200 / 37.5 * 1000)
        self.assertAlmostEqual(float(first["cpu0.ipc"]), 2)
        self.assertAlmostEqual(float(first["cpu1.ipc"]), 100 / 150)
        self.assertAlmostEqual(float(first["branch_accuracy_pct"]), 85)
        self.assertAlmostEqual(float(first["l1d_load_mpki"]), 25)
        self.assertEqual(first["llc_load_miss"], "4")
        self.assertEqual(first["l2c_load_mpki"], "")
        self.assertEqual(first["numa.remote_requests"], "34")
        self.assertEqual(first["numa.node0.to_node2.reads"], "31")
        self.assertEqual(first["coherence.transfers"], "42")
        self.assertAlmostEqual(float(rows["pair", "trial"]["ipc_speedup"]), 1.5)
        self.assertAlmostEqual(float(rows["swapped", "trial"]["ipc_speedup"]), 2)
        self.binary.unlink()
        self.cli("collect", self.out)
        self.assertEqual(self.rows(), rows)

    def test_validate_each_core_and_exclude_failed_baseline(self):
        self.cli("run", self.plan, "-o", self.out)
        stats = self.out / "00001" / "stats.toml"
        original = stats.read_text()
        for old, new in (("trace_reopens.cpu1 = 0", "trace_reopens.cpu1 = 1"),
                         ("cycles = 150", "cycles = 0"), ("frequency = 4000", "frequency = 2000"),
                         ("core.cpu1]\ninstructions = 100", "core.cpu1]\ninstructions = 101"),
                         ('cpu1 = "' + str(self.base / 'second') + '"', 'cpu1 = "wrong"')):
            with self.subTest(change=old):
                stats.write_text(original.replace(old, new, 1))
                self.cli("collect", self.out, success=False)
                rows = self.rows()
                self.assertEqual(rows["pair", "base"]["status"], "failed")
                self.assertEqual(rows["pair", "trial"]["ipc_speedup"], "")
                self.assertAlmostEqual(float(rows["swapped", "trial"]["ipc_speedup"]), 2)

    def test_positional_inputs_are_one_group(self):
        self.plan.write_text(PLAN.split("[[group]]")[0] + '[[config]]\nname = "base"\n')
        self.cli("run", self.plan, "first trace", "second", "-o", self.out)
        self.assertEqual(list(self.rows()), [("default", "base")])
        manifest = json.loads((self.out / "manifest.json").read_text())
        self.assertEqual(manifest["jobs"][0]["argv"][-3], "--")
        self.cli("run", self.plan, "first trace", "second", "-o", self.out, success=False)

    def test_invalid_group_rejected_before_launch(self):
        for plan in (PLAN.replace("cores = 2", "cores = 1"), PLAN.replace("swapped", "pair"),
                     PLAN.replace("second", "third.raw.zst"), PLAN.replace("second", "first trace"),
                     PLAN.replace("cores = 2", "cores = 3"), PLAN + "\n[[segment]]\n"):
            with self.subTest(plan=plan):
                self.plan.write_text(plan)
                self.cli("run", self.plan, "-o", self.out, success=False)
                self.assertFalse(self.out.exists())


if __name__ == "__main__":
    unittest.main()
