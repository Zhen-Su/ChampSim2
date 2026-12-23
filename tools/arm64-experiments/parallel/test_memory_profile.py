import csv
from pathlib import Path
import tempfile
import tomllib
import unittest

from evaluate import ROOT, memory_state, parse_args
from memory_profile import build, repeat_settings


class MemoryProfileTests(unittest.TestCase):
    def state(self, *options, kind='lookup', steps=4096):
        args = parse_args(['capture', 'native', '-o', 'output', *options])
        profile = tomllib.loads((ROOT / 'configs/kunpeng.toml').read_text())
        meta = dict(workload=kind, kib=65536, steps=steps)
        decision = memory_state(args, meta, [0, 1], 0, profile)
        return decision, profile

    def test_auto_uses_placement_and_read_footprint(self):
        (state, passes, overrides), profile = self.state()
        self.assertEqual((state, passes), ('repeated', 1))
        self.assertTrue(profile['vmem']['shared_page_tables'])
        self.assertEqual(profile['ooo_cpu']['cpu0']['register_file_size'], 176)
        self.assertEqual(overrides['sim.warmup_retention_pct'], 95)
        self.assertEqual(overrides['sim.warmup_pte_retention_pct'], 100)
        self.assertNotIn('cache.llc.hit_return_latency', overrides)
        self.assertEqual(self.state('--memory-state', 'first')[0], ('first', 0, {}))
        self.assertEqual(self.state('--warmup-passes', '0')[0], ('manual', 0, {}))
        self.assertEqual(self.state('--warmup-passes', '3')[0], ('manual', 3, {}))
        with self.assertRaises(ValueError):
            self.state('--warmup-passes', '0', '--memory-state', 'repeated')

    def test_no_implicit_profile_for_unrelated_inputs(self):
        for kind in ['mix', 'split', 'packed']:
            self.assertEqual(self.state(kind=kind)[0], ('first', 0, {}))
        self.assertEqual(self.state(steps=4)[0], ('first', 0, {}))
        self.assertEqual(self.state('--profile', 'other.toml')[0], ('first', 0, {}))
        with self.assertRaises(ValueError):
            self.state('--memory-state', 'repeated', steps=4)
        with self.assertRaises(ValueError):
            self.state('--profile', 'other.toml', '--memory-state', 'repeated')
        self.assertIsNone(repeat_settings('chase', [1], 1, 65536, 65536))
        self.assertIsNone(repeat_settings('lookup', [0], 0, 512, 8192))

    def test_resident_and_streaming_chains(self):
        steady = repeat_settings('chase', [0], 3, 65536, 65536)
        self.assertEqual(steady['sim.warmup_retention_pct'], 14)
        self.assertNotIn('cache.llc.hit_return_latency', steady)
        hot = repeat_settings('chase', [0, 1], 0, 2048, 32768)
        self.assertEqual(hot['cache.llc.hit_return_latency'], 14)

    def test_build_from_separate_measurement(self):
        with tempfile.TemporaryDirectory() as tmp:
            path, output = Path(tmp) / 'pmu.csv', Path(tmp) / 'references.csv'
            with path.open('w', newline='') as f:
                w = csv.writer(f)
                w.writerow('sample workload worker cpu cpu_node memory_cpu memory_node kib steps checksum cycles ll_read_misses'.split())
                for i, misses in enumerate([10, 2, 4]):
                    w.writerow([i, 'chase', 0, 4, 0, 4, 0, 98304, 100, 7, 29600 if i == 0 else 19600, misses])
            build([path], output)
            params = repeat_settings('chase', [0], 0, 65536, 100, output)
            self.assertEqual(params['sim.warmup_retention_pct'], 50)
            with self.assertRaises(FileExistsError):
                build([path], output)
            with self.assertRaises(ValueError):
                build([path, path], output)
            output.write_text(output.read_text().replace('19600.0', 'nan'))
            with self.assertRaises(ValueError):
                repeat_settings('chase', [0], 0, 65536, 100, output)
