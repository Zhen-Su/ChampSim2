import csv
from pathlib import Path
import tempfile
import tomllib
import unittest

from evaluate import ROOT, memory_state, parse_args
from memory_profile import LEGACY_FIELDS, build, repeat_settings, summarize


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
        self.assertEqual(overrides['sim.warmup_retention_pct'], 91)
        self.assertEqual(overrides['sim.cpu0.warmup_retention_pct'], 89)
        self.assertEqual(overrides['sim.cpu1.warmup_retention_pct'], 99)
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
        self.assertEqual(steady['sim.warmup_retention_pct'], 20)
        self.assertNotIn('cache.llc.hit_return_latency', steady)
        hot = repeat_settings('chase', [0, 1], 0, 2048, 32768)
        self.assertEqual(hot['cache.llc.hit_return_latency'], 14)

    def test_central_miss_rounds_preserve_thread_pairing(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'pair.csv'
            output = Path(tmp) / 'out.csv'
            def write(p, length, rounds):
                with p.open('w', newline='') as f:
                    w = csv.writer(f)
                    w.writerow('sample workload worker cpu cpu_node memory_cpu memory_node kib steps checksum cycles ll_read_misses'.split())
                    for i, pair in reversed(list(enumerate(rounds))):
                        for cpu in (1, 0):
                            w.writerow([i, 'lookup', cpu, 4 + cpu, cpu, 4, 0, 65536, length, cpu, 1000, pair[cpu]])
            # Total misses 30, 40, 50. The middle sample is (0, 40).
            write(path, 95, [(100, 100), (30, 0), (0, 40), (49, 1)])
            self.assertEqual(summarize(path)['worker_reductions_pct'], '100.0 60.0')
            far = Path(tmp) / 'far.csv'
            write(far, 180, [(100, 100), (99, 99), (99, 99)])
            other = Path(tmp) / 'other.csv'
            write(other, 105, [(100, 100), (40, 0), (0, 40)])
            build([path, other], output)
            settings = repeat_settings('lookup', [0, 1], 0, 65536, 100, output)
            self.assertEqual(settings['sim.cpu0.warmup_retention_pct'], 90)
            self.assertEqual(settings['sim.cpu1.warmup_retention_pct'], 70)
            self.assertEqual(settings['sim.warmup_retention_pct'], 80)
            paired = Path(tmp) / 'paired.csv'
            build([path, far, other], paired)
            pooled = repeat_settings('lookup', [0, 1], 0, 65536, 100, paired)
            self.assertEqual(pooled['sim.cpu0.warmup_retention_pct'], 80)
            self.assertEqual(pooled['sim.cpu1.warmup_retention_pct'], 60)
            single = repeat_settings('lookup', [0], 1, 65536, 8192)
            self.assertEqual(single['sim.warmup_retention_pct'], 87)
            with output.open() as f:
                records = list(csv.DictReader(f))
            with output.open('w', newline='') as f:
                writer = csv.DictWriter(f, fieldnames=LEGACY_FIELDS, extrasaction='ignore')
                writer.writeheader()
                writer.writerows(records)
            legacy = repeat_settings('lookup', [0, 1], 0, 65536, 100, output)
            self.assertNotIn('sim.cpu0.warmup_retention_pct', legacy)
            write(path, 95, [(100, 0), (50, 2), (20, 4)])
            with self.assertRaisesRegex(ValueError, 'worker'):
                summarize(path)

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
            latency = Path(tmp) / 'latency.csv'
            latency.write_text('cpu_node,memory_node,latency_ns\n0,0,100\n')
            calibrated = Path(tmp) / 'calibrated.csv'
            build([path], calibrated, latency)
            self.assertEqual(repeat_settings('chase', [0], 0, 65536, 100, calibrated)['sim.warmup_retention_pct'], 53)
            latency.write_text('cpu_node,memory_node,latency_ns\n0,0,nan\n')
            with self.assertRaises(ValueError):
                build([path], Path(tmp) / 'bad.csv', latency)
            with self.assertRaises(FileExistsError):
                build([path], output)
            with self.assertRaises(ValueError):
                build([path, path], output)
            output.write_text(output.read_text().replace('19600.0', 'nan'))
            with self.assertRaises(ValueError):
                repeat_settings('chase', [0], 0, 65536, 100, output)
