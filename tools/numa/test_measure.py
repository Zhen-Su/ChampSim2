import csv
from pathlib import Path
import unittest

from measure import choose, ids, summarize
from overlay import overlay


class NumaMeasurements(unittest.TestCase):
    nodes = {
        0: dict(allowed_cpus=[], memory_allowed=True),
        2: dict(allowed_cpus=[10, 14], memory_allowed=True),
        3: dict(allowed_cpus=[11], memory_allowed=False),
    }

    def test_sparse_cpu_list(self):
        self.assertEqual(ids('0-2,6,9-10\n'), [0, 1, 2, 6, 9, 10])
        self.assertEqual(ids('\n'), [])
        for invalid in ('1-3,2', '3-1', '0,', '-4', '5-'):
            with self.assertRaises(ValueError):
                ids(invalid)

    def test_default_pairs_respect_cpu_and_memory_restrictions(self):
        self.assertEqual(choose(self.nodes, None, None), [
            (10, 2, 0, -1), (10, 2, 2, 10), (11, 3, 0, -1), (11, 3, 2, 10)])
        self.assertEqual(choose(self.nodes, [14], [2]), [(14, 2, 2, 10)])

    def test_reject_unavailable_nodes_and_cpus(self):
        for cpus, targets in (([], [0]), ([0], [0]), ([11], [3]), ([10], [])):
            with self.assertRaises(ValueError):
                choose(self.nodes, cpus, targets)

    def test_delta_is_signed_and_uses_same_cpu(self):
        rows = [dict(cpu=cpu, cpu_node=2, memory_node=node, latency_ns=ns, read_gb_s=7)
                for cpu, node, ns in [(10, 0, 90), (10, 2, 100), (10, 2, 80), (10, 2, 250),
                                      (14, 2, 200), (14, 0, 210), (12, 0, 123)]]
        result = list(summarize(rows))
        self.assertEqual([r['delta_ns'] for r in result], [-10, 0, 0, 10, ''])
        self.assertEqual(result[1]['samples'], 3)

    def test_published_profile_matches_the_measured_matrix(self):
        root = Path(__file__).resolve().parents[2]
        with (root / 'docs' / 'kunpeng-numa.csv').open(newline='') as source:
            generated = overlay(csv.DictReader(source), controller_latency_ns=40)
        profile = (root / 'configs' / 'kunpeng-numa.toml').read_text()
        self.assertEqual(generated, '\n'.join(line for line in profile.splitlines() if line and not line.startswith('#')))

    def test_asymmetric_overlay_uses_cpu_node_rows_and_half_up_rounding(self):
        rows = [dict(cpu=cpu, cpu_node=i, memory_node=j, delta_ns=ns)
                for cpu, i, j, ns in [(4, 1, 0, '10.5'), (2, 0, 1, '20.49'), (2, 0, 0, '0'), (4, 1, 1, '0')]]
        self.assertEqual(overlay(rows), '[numa]\nenabled = true\nnodes = 2\nextra_latency_ns = "0,20;11,0"')
        self.assertIn('extra_latency_ns = "0"', overlay([rows[2]]))
        for invalid in (-1, 1_000_001, 1.5, True):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                overlay(rows, invalid)
        for bad in ([], rows[1:], rows * 2, rows[1:] + [dict(rows[0], cpu=1)]):
            with self.assertRaises(ValueError):
                overlay(bad)
        for value in ['-0.01', 'NaN', 'Inf', '1000001', '', None]:
            with self.assertRaises(ValueError):
                overlay([dict(rows[0], delta_ns=value)] + rows[1:])


if __name__ == '__main__':
    unittest.main()
