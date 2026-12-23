import csv
from pathlib import Path
import tempfile
import unittest

from residency import settings


class TestResidency(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)

    def sample(self, name='a', workload='lookup', node=1, change=None):
        path = self.folder / name
        rows = [dict(sample=i, worker=w, cpu=4 + w, cpu_node=node * w, memory_cpu=4, memory_node=0,
                     checksum=w, workload=workload, kib=2048, steps=100, cycles=100 * (50 + 2 * w),
                     ll_read_misses=m) for i, m in enumerate([100, 20, 30]) for w in (0, 1)]
        if change:
            rows[-1].update(change)
        with path.open('w', newline='') as f:
            writer = csv.DictWriter(f, fieldnames=rows[0])
            writer.writeheader()
            writer.writerows(reversed(rows))
        return path

    def test_order_and_median(self):
        a = self.sample()
        b = self.sample('b', change=dict(ll_read_misses=70))
        self.assertEqual(settings([a, b]), ['sim.warmup_retention_pct=70'])
        self.assertEqual(settings([self.sample(workload='chase')], 26),
                         ['sim.warmup_retention_pct=75', 'cache.llc.hit_return_latency=26'])

    def test_rejects_inconsistent_references(self):
        for change in [dict(sample=0), dict(cpu=2), dict(checksum=7), dict(steps=0), dict(ll_read_misses=-1)]:
            with self.subTest(change=change), self.assertRaises(ValueError):
                settings([self.sample(change=change)])
        with self.assertRaises(ValueError):
            settings([self.sample(), self.sample('b', node=2)])
        with self.assertRaises(ValueError):
            settings([self.sample()], 26)
        with self.assertRaises(ValueError):
            settings([self.sample(workload='chase')], 53)
        with self.assertRaises(ValueError):
            settings([self.sample(), self.sample()])
