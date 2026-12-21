from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from stats import FIELDS, WEIGHTED_FIELDS, read_stats, weighted_stats


SAMPLE = """
[meta]
schema_version = 1
num_cpus = 1
trace_version = 2
warmup_instructions = 10000
simulation_instructions = 100000

[phase.simulation.trace]
cpu0 = "/traces/demo.champsim2.zst"

[phase.simulation.sim.core.cpu0]
instructions = 110000

[phase.simulation.roi.core.cpu0]
instructions = 100001
cycles = 37917
total_branches = 5858
total_mispredicts = 226
ipc = 2.64
mpki = 2.26
branch_prediction_accuracy = 96.14
"""


class StatsTests(unittest.TestCase):
    def read(self, text, metrics=()):
        with TemporaryDirectory() as tmp:
            path = Path(tmp) / "stats.toml"
            path.write_text(text, encoding="utf-8")
            return read_stats(path, trace_version=2, warmup=10000, instructions=100000,
                              trace="/traces/demo.champsim2.zst", metrics=metrics)

    def test_roi_ratios_use_actual_counters(self):
        for schema in (1, 2):
            with self.subTest(schema=schema):
                row = self.read(SAMPLE.replace("schema_version = 1", f"schema_version = {schema}"))
                self.assertEqual(tuple(row), tuple(FIELDS))
                self.assertEqual(row["instructions"], 100001)
                self.assertEqual(row["cycles"], 37917)
                self.assertEqual(row["ipc"], 100001 / 37917)
                self.assertEqual(row["branch_mpki"], 226000 / 100001)
                self.assertEqual(row["branch_accuracy_pct"], 100 * (5858 - 226) / 5858)
                self.assertIsNone(row["llc_load_hit_pct"])

    def test_load_rates_exclude_other_access_types_and_merged_counts(self):
        row = self.read(SAMPLE + """
            [phase.simulation.roi.cache.cpu0_l1d.cpu0]
            load_hit = 7
            load_miss = 1
            load_miss_merge = 1
            rfo_hit = 20
            [phase.simulation.roi.cache.cpu0_l2c.cpu0]
            load_hit = 0
            load_miss = 0
            [phase.simulation.roi.cache.llc.cpu0]
            load_hit = 0
            load_miss = 4
        """)
        self.assertEqual(row["l1d_load_hit_pct"], 87.5)
        self.assertEqual(row["l1d_load_miss_pct"], 12.5)
        self.assertAlmostEqual(row["l1d_load_mpki"], 1000 / 100001)
        self.assertEqual(row["l2c_load_hit"], 0)
        self.assertIsNone(row["l2c_load_hit_pct"])
        self.assertIsNone(row["l2c_load_miss_pct"])
        self.assertEqual(row["llc_load_miss"], 4)
        self.assertEqual(row["llc_load_miss_pct"], 100)

    def test_no_branches(self):
        row = self.read(SAMPLE.replace("5858", "0").replace("226", "0"))
        self.assertEqual(row["branch_mpki"], 0)
        self.assertIsNone(row["branch_accuracy_pct"])

    def test_weighted_cpi_and_ratios_use_instruction_shares(self):
        rows = []
        for insns, cycles, branches, wrong, hits, misses, weight in (
                (100, 50, 10, 2, 5, 5, 1), (200, 500, 20, 10, 90, 10, 3)):
            row = dict.fromkeys(FIELDS)
            row.update(instructions=insns, cycles=cycles, total_branches=branches, total_mispredicts=wrong,
                       l1d_load_hit=hits, l1d_load_miss=misses, weight=weight)
            rows.append(row)
        result = weighted_stats(rows)
        self.assertEqual(tuple(result), WEIGHTED_FIELDS)
        self.assertAlmostEqual(result["ipc"], 0.5)
        self.assertAlmostEqual(result["branch_mpki"], 42.5)
        self.assertAlmostEqual(result["branch_accuracy_pct"], 57.5)
        self.assertAlmostEqual(result["l1d_load_mpki"], 50)
        self.assertAlmostEqual(result["l1d_load_hit_pct"], 87.5)
        self.assertIsNone(result["llc_load_mpki"])
        for row in rows:
            row["weight"] = None
        result = weighted_stats(rows)
        self.assertAlmostEqual(result["ipc"], 300 / 550)
        self.assertAlmostEqual(result["branch_mpki"], 1000 * 12 / 300)
        self.assertAlmostEqual(result["l1d_load_hit_pct"], 100 * 95 / 110)

    def test_extra_roi_fields(self):
        text = SAMPLE + """
            [phase.simulation.roi.dram.channel0]
            rq_row_buffer_hit = 60
            avg_dbus_congested_cycle = nan
            name = "Channel 0"
            active = true
        """
        metrics = ("dram.channel0.rq_row_buffer_hit", "dram.channel0.avg_dbus_congested_cycle", "core.cpu0.ipc")
        row = self.read(text, metrics)
        self.assertEqual(tuple(row), (*FIELDS, *metrics))
        self.assertEqual(row[metrics[0]], 60)
        self.assertIsNone(row[metrics[1]])
        self.assertEqual(row[metrics[2]], 2.64)
        for key in ("dram.unknown.counter", "dram.channel0.name", "dram.channel0.active", "dram.channel0"):
            with self.subTest(key=key), self.assertRaisesRegex(ValueError, key):
                self.read(text, (key,))

    def test_rejects_mismatched_run_and_bad_counters(self):
        for original, replacement, reason in [
            ("schema_version = 1", "schema_version = 3", "schema_version"),
            ("num_cpus = 1", "num_cpus = 2", "num_cpus"),
            ("num_cpus = 1", "num_cpus = true", "num_cpus"),
            ("trace_version = 2", "trace_version = 1", "trace_version"),
            ("warmup_instructions = 10000", "", "warmup_instructions"),
            ("simulation_instructions = 100000", "simulation_instructions = 20", "simulation_instructions"),
            ("/traces/", "/other/", "trace.cpu0"),
            ("roi.core.cpu0", "roi.core.cpu1", "roi.core.cpu0"),
            ("instructions = 100001", "instructions = 0", "instructions"),
            ("instructions = 100001", "instructions = 99999", "instructions"),
            ("cycles = 37917", "cycles = true", "cycles"),
            ("cycles = 37917", "cycles = 37917.0", "cycles"),
            ("total_branches = 5858", "", "total_branches"),
            ("total_mispredicts = 226", "total_mispredicts = -1", "total_mispredicts"),
            ("total_mispredicts = 226", "total_mispredicts = 6000", "total_mispredicts"),
        ]:
            with self.subTest(change=replacement, field=reason), self.assertRaisesRegex(ValueError, reason):
                self.read(SAMPLE.replace(original, replacement))


if __name__ == "__main__":
    unittest.main()
