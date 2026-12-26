import csv
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from batch_state import adapt, calibrate, chain_state, joint_counts, load_observation, lookup_confidence
from memory_profile import repeat_settings
from native import paired_counts, sha256
from llc_monitor import observe


class BatchStateTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.path = Path(folder.name)

    def estimate(self, runs, kind='lookup', nodes=(0,), home=2, number=None):
        n = 65536 if kind == 'chase' else 8192 // len(nodes)
        settings = repeat_settings(kind, nodes, home, 65536, n)
        baseline = repeat_settings(kind, nodes, home, 65536, n, baseline=True)
        settings['sim.warmup_policy'] = 'set_lru'
        return adapt(settings, baseline, kind, nodes, home, 65536, n, {'runs': runs}, number)

    def test_no_observations_or_empty_monitors(self):
        settings, batch = self.estimate([])
        self.assertEqual(batch['source'], 'consensus')
        self.assertEqual(batch['prior'], [56.5])
        self.assertEqual(settings['sim.warmup_policy'], 'hash')
        self.assertEqual(settings['sim.warmup_pte_retention_pct'], 100)

    def test_observed_lookup_respects_round_and_pairing(self):
        run = [8050, 6900, 4200, 3300, 1200]
        cold = self.estimate([run], number=2)[1]
        hot = self.estimate([run], number=5)[1]
        self.assertGreater(hot['selected'][0], cold['selected'][0])
        self.assertEqual(hot['source'], 'same_run')
        with self.assertRaisesRegex(ValueError, 'round'):
            self.estimate([run], number=6)
        pairs = [4000, 4000, 30, 0, 0, 40, 49, 1, 55, 0]
        self.assertEqual(joint_counts(pairs, 2, None), [49, 1])
        self.assertEqual(joint_counts(pairs, 2, 3), [0, 40])
        self.assertEqual(joint_counts([1, 2, 3, 0, 0, 3], 2, None), [4/3, 5/3])
        self.assertEqual(self.estimate([pairs], nodes=(0, 1), home=0)[1]['misses_per_step'],
                         [[49/4096], [1/4096]])

    def test_brackets_disagree_or_go_missing(self):
        a, b = [8100, 4100, 4200], [8100, 0, 0]
        one = self.estimate([a])[1]
        same = self.estimate([a, a])[1]
        differ = self.estimate([a, b])[1]
        self.assertEqual(same['weights'][0], one['weights'][0] / 2)
        self.assertEqual(differ['weights'][0], 0)
        self.assertEqual(differ['selected'], differ['prior'])
        with self.assertRaises(ValueError):
            joint_counts([1, 2, 3, 4, 5], 2, None)

    def test_chain_saturation_and_weak_signal(self):
        cold = self.estimate([[65536, 60000, 60000]], kind='chase')[1]
        hot = self.estimate([[65536, 20000, 20000]], kind='chase')[1]
        self.assertGreater(hot['selected'][0], cold['selected'][0])
        self.assertLess(chain_state(0, 1, 65536, 1)[1], chain_state(0, 2, 65536, 1)[1])
        self.assertEqual(chain_state(0, 2, 65536, 1.5), chain_state(0, 2, 65536, 2.0))
        with self.assertRaises(ValueError):
            chain_state(1, 0, 65536, .8)

    def write_observation(self, **updates):
        state = dict(cpus=[4, 5], status='unavailable', domains=[dict(capacity_bytes=512, occupancy_bytes=None)])
        doc = dict(version=1, before=state, after=state, csv_sha256='same')
        doc.update(updates)
        path = self.path/'llc.json'
        path.write_text(json.dumps(doc))
        (self.path/'native.json').write_text(json.dumps(dict(elf_sha256='elf', llc_sha256=sha256(path),
             cpus_native=[4], memory_cpu=5, csv_sha256='same')))
        return path

    def test_scoring_cycles_do_not_enter_the_estimate(self):
        path = self.write_observation()
        rows = [dict(cycles='1', ll_read_misses=str(x)) for x in [5000, 3000, 2000]]
        a = load_observation(self.path, rows)
        self.assertEqual(a['runs'], [[5000, 3000, 2000]])
        for i, row in enumerate(rows):
            row.update(cycles=str(1000*(i+1)), start_ns='0', end_ns='900')
        self.assertEqual(load_observation(self.path, rows), a)
        path.write_text('{}')
        with self.assertRaisesRegex(ValueError, 'changed'):
            load_observation(self.path, rows)
        self.write_observation(csv_sha256='other')
        with self.assertRaisesRegex(ValueError, 'batch mismatch'):
            load_observation(self.path, rows)

    def test_bad_or_ambiguous_observations(self):
        for runs in [[[1], [1]], [[1, 0, 1], [1, 0, -1]], [[1, 2, 3]]]:
            self.write_observation(probe_misses=runs, probe_sha256='probe')
            with self.assertRaises(ValueError):
                load_observation(self.path, [{}, {}, {}])
        self.write_observation(probe_misses=[[1, 2, 3], [1, 2, 3]], probe_sha256='probe')
        with self.assertRaisesRegex(ValueError, 'ambiguous'):
            load_observation(self.path, [dict(ll_read_misses='2')] * 3)

    def test_probe_alignment(self):
        text = ('sample,worker,workload,cpu,cpu_node,memory_cpu,memory_node,kib,steps,checksum,ll_read_misses\n'
                '0,0,chase,0,0,2,1,65536,65536,77,123\n')
        rows = list(csv.DictReader(text.splitlines()))
        self.assertEqual(paired_counts(text, rows), [123])
        for change in [text.replace(',77,', ',78,'), text.replace('123', ''), text.replace('ll_read', 'l1d_read')]:
            with self.assertRaises(ValueError):
                paired_counts(change, rows)

    def test_optional_in_run_sampling(self):
        # No polling thread on a host with no monitor counters.
        with patch('llc_monitor.snapshot', return_value={'status': 'unavailable'}) as read:
            text, samples = observe([4], lambda: 'native')
            self.assertEqual(text, 'native')
            self.assertNotIn('during', samples)
            self.assertEqual(read.call_count, 2)
        with patch('llc_monitor.snapshot', return_value={'status': 'available'}), \
                patch('llc_monitor.ThreadPoolExecutor') as pool, patch('llc_monitor.wait') as wait, \
                patch('llc_monitor.time') as clock:
            future = pool.return_value.__enter__.return_value.submit.return_value
            future.done.return_value = False
            wait.return_value.done = set()
            clock.clock_gettime_ns.return_value = 1234
            _, samples = observe([4], lambda: 'native')
            self.assertEqual(len(samples['during']), 64)
            self.assertEqual(samples['during'][0]['start_ns'], 1234)

    def test_independent_probe_generation(self):
        paths = []
        for i in range(2):
            path = self.path/f'{i}.csv'
            paths.append(path)
            path.write_text('sample,worker,workload,cpu,cpu_node,memory_cpu,memory_node,kib,steps,checksum,ll_read_misses,cycles\n'
                            '0,0,chase,0,0,2,1,65536,100,77,98,30000\n'
                            '1,0,chase,0,0,2,1,65536,100,77,50,20000\n'
                            '2,0,chase,0,0,2,1,65536,100,77,40,18000\n')
        latency = self.path/'latency.csv'
        latency.write_text('cpu_node,memory_node,latency_ns\n0,1,110\n')
        output = self.path/'profile.csv'
        calibrate(paths, latency, output)
        with patch('batch_state.CALIBRATION', output):
            self.assertAlmostEqual(chain_state(0, 1, 65536, .45)[1], 1)
        with self.assertRaises(ValueError):
            calibrate(paths[:1], latency, output)
        for path in paths:
            path.write_text(path.read_text().replace('chase', 'lookup'))
        lookup_confidence(paths, self.path/'lookup.csv')
        with self.assertRaises(FileExistsError):
            lookup_confidence(paths, self.path/'lookup.csv')
