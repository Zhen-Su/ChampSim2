import csv
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from jitter import load_limits, overlay


class NumaJitter(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.numa = self.root / 'limits.toml'
        self.numa.write_text('[numa]\nnodes = 2\nextra_latency_ns = "0,10;4,0"\n')
        self.rows = [(cpu, source, target, i, delay)
                     for cpu, source, target, delays in [
                         (4, 0, 0, [91, 93, 95]), (4, 0, 1, [101, 102, 103, 102, 999]),
                         (5, 0, 0, [90, 91, 92]), (5, 0, 1, [208.5, 210, 211.5]),
                         (7, 1, 0, [200, 220, 240]), (7, 1, 1, [99, 100, 101])]
                     for i, delay in enumerate(delays, 1)]

    def samples(self, rows, name='samples.csv'):
        path = self.root / name
        with path.open('w', newline='') as stream:
            writer = csv.writer(stream)
            writer.writerow(['cpu', 'cpu_node', 'memory_node', 'sample', 'latency_ns'])
            writer.writerows(rows)
        return path

    def test_median_of_cpu_amplitudes_and_directed_caps(self):
        # 0 -> 1 has CPU amplitudes 2 and 3 ns. Round 2.5 up to 3 ns.
        # 1 -> 0 has 40 ns, limited by the baseline to 4 ns.
        a = self.samples(self.rows[:8])
        b = self.samples(self.rows[8:], 'samples2.csv')
        self.assertEqual(overlay([a, b], self.numa), '[numa]\nlatency_jitter_ns = "0,3;4,0"\n')
        self.assertEqual(overlay([a, b], self.numa), overlay([b, a], self.numa))

    def test_pool_same_cpu_across_files(self):
        a = self.samples(self.rows)
        b = self.samples([(7, 1, 0, i, 220) for i in range(1, 4)], 'second.csv')
        self.assertEqual(overlay([a, b], self.numa), '[numa]\nlatency_jitter_ns = "0,3;0,0"\n')
        with self.assertRaises(ValueError):
            overlay([a, a], self.numa)

    def test_reject_invalid_samples_and_incomplete_groups(self):
        for rows in ([], self.rows[:-3], self.rows[1:], self.rows * 2,
                     self.rows + [(4, 1, 1, 6, 120)], self.rows + [(4, 0, 2, 1, 120)]):
            with self.subTest(rows=rows), self.assertRaises(ValueError):
                overlay([self.samples(rows)], self.numa)
        for delay in ('nan', 'inf', 0, -1, '', 'abc'):
            with self.subTest(delay=delay), self.assertRaises(ValueError):
                overlay([self.samples([(4, 0, 0, 1, delay)] + self.rows[1:])], self.numa)

    def test_validate_config_and_dimensions(self):
        for matrix in ('0', '0,1;0', '1,2;3,0', '0,-1;3,0', '0,1.5;3,0', '0,1000001;3,0'):
            self.numa.write_text(f'[numa]\nnodes = 2\nextra_latency_ns = "{matrix}"\n')
            with self.subTest(matrix=matrix), self.assertRaises(ValueError):
                load_limits(self.numa)

    def test_cli_never_overwrites(self):
        output = self.root / 'jitter.toml'
        command = [sys.executable, Path(__file__).with_name('jitter.py'), self.samples(self.rows),
                   '--numa', self.numa, '-o', output]
        subprocess.run(command, check=True)
        self.assertEqual(output.read_bytes(), b'[numa]\nlatency_jitter_ns = "0,3;4,0"\n')
        output.write_bytes(b'unchanged')
        self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)
        self.assertEqual(output.read_bytes(), b'unchanged')


if __name__ == '__main__':
    unittest.main()
