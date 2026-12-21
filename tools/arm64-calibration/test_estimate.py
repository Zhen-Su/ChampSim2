"""Exercise both native calibration formats without requiring an A64 host."""
import contextlib
import io
import unittest

import estimate


def records(groups):
    rows = ["cpu,group,chains,operations,samples,median_cycles"]
    for group in groups:
        dependent = 14 if group == "fp_sqrt" else 4
        independent = {"load": 48, "fp_sqrt": 672, "simd_fma": 48}.get(group, 96)
        rows.append(f"3,{group},1,96,9,{dependent * 96}")
        rows.append(f"3,{group},12,96,9,{independent}")
    return rows


class EstimateTests(unittest.TestCase):
    def overlay(self, groups, limit=None, fit=False, early=False):
        costs = estimate.read_measurements(records(groups))
        result = io.StringIO()
        with contextlib.redirect_stdout(result):
            estimate.estimate(costs, limit, fit, early)
        return result.getvalue()

    def test_extended(self):
        text = self.overlay(estimate.GROUPS, 3)
        self.assertIn("fp_simd_ports = 3\n", text)
        self.assertIn("pair_agu_cost = 2\n", text)
        self.assertIn("[ooo_cpu.cpu0.aarch64.fp_sqrt]\nlatency = 14\ninitiation_interval = 7\nports = 1", text)
        self.assertIn("[ooo_cpu.cpu0.aarch64.simd_fma]\nlatency = 4\ninitiation_interval = 1\nports = 2", text)
        for group in estimate.EXTRA_GROUPS:
            self.assertEqual(text.count(f"[ooo_cpu.cpu0.aarch64.{group}]"), 1)

    def test_legacy(self):
        text = self.overlay(estimate.BASE_GROUPS)
        self.assertEqual(text.count("[ooo_cpu.cpu0.aarch64."), 6)
        self.assertNotIn("fp_simd_ports", text)
        self.assertNotIn("fp_sqrt", text)
        self.assertIn("[ooo_cpu.cpu0.aarch64.agu]\n# L1 load-use", text)
        self.assertNotIn("latency =", text.split(".agu]")[1])
        self.assertNotIn("max_tag_check", text)
        self.assertNotIn("early_load", text)

    def test_effective_bandwidth(self):
        self.assertEqual(estimate.resources(0.72, False), (1, 1))
        self.assertEqual(estimate.resources(0.72, True), (4, 3))
        self.assertEqual(estimate.resources(1.6, True), (3, 5))
        self.assertEqual(estimate.resources(2.5, True), (2, 5))
        self.assertEqual(estimate.resources(1, True), (1, 1))
        text = self.overlay(estimate.GROUPS, fit=True, early=True)
        self.assertIn("early_load = true", text)
        self.assertIn("lq_width = 2", text)
        self.assertIn("[cache.cpu0_l1d]\nmax_tag_check = 4", text)
        self.assertIn("[cache.cpu0_dtlb]\nmax_tag_check = 4", text)

    def test_reject_mixed_or_incomplete_runs(self):
        rows = records(estimate.GROUPS)
        for invalid in (rows[:-1], rows + [rows[1]], rows[:-1] + ["4,simd_fma,12,96,9,48"],
                        rows[:-1] + ["3,simd_fma,12,96,0,48"], rows[:-1] + ["3,simd_fma,12,96,9,0"]):
            with self.assertRaises(ValueError):
                estimate.read_measurements(invalid)


if __name__ == "__main__":
    unittest.main()
