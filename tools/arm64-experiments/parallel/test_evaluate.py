"""Safety checks for a synthetic two-worker measurement, without requiring PMU access."""
import csv
import json
from pathlib import Path
import tempfile
import unittest

from evaluate import check_run, validate
from native import sha256


class MeasurementTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.results = self.root / 'results'
        self.results.mkdir()
        info = dict(cpus=2, kernel_page_bytes=4096, elf_sha256='elf', workload='mix', kib=4, steps=80)
        (self.root / 'capture.json').write_text(json.dumps(info))
        segments, guest = [], []
        for i in range(2):
            path = self.results / f'trace_vcpu{i}.champsim2.zst'
            path.write_text(f'fake trace {i}')
            segments.append(dict(vcpu=i, written_records=650, raw_records=650, user=650,
                                 kernel=0, decode_failures=0, unresolved_branches=0, output=path.name,
                                 output_sha256=sha256(path)))
            guest.append(dict(cpu=i, worker=i, workload='mix', kib=4, steps=80, checksum=i + 1))
        (self.root / 'console.log').write_text('guest checksum=1000005\n')
        self.write_rows('guest.csv', guest)
        self.manifest = self.results / 'manifest.json'
        self.manifest.write_text(json.dumps(dict(trace_version=2, segments=segments, capture_log='guest.log')))
        self.rows = [dict(r, cpu=8 + i, cpu_node=i, memory_node=0, memory_cpu=8, sample=k,
                          cycles=500 + i, instructions=660, start_ns=i + 10 * k, end_ns=8 + i + 10 * k)
                     for k in range(3) for i, r in enumerate(guest)]
        self.meta = dict(info, page_bytes=4096, cpus_native=[8, 9], memory_cpu=8, samples=3)
        self.save()

    def write_rows(self, name, rows):
        with (self.root / name).open('w', newline='') as out:
            writer = csv.DictWriter(out, fieldnames=rows[0].keys())
            writer.writeheader()
            writer.writerows(rows)

    def save(self):
        self.write_rows('native.csv', self.rows)
        self.meta.update(csv_sha256=sha256(self.root / 'native.csv'), manifest_sha256=sha256(self.manifest))
        (self.root / 'native.json').write_text(json.dumps(self.meta))

    def test_overlap_and_throughput(self):
        _, nodes, home, counts, _, _, rounds = validate(self.root, self.root)
        self.assertEqual((nodes, home, counts), ([0, 1], 0, [650, 650]))
        self.assertEqual(len(rounds), 3)
        self.assertAlmostEqual(rounds[0]['ipc'], 1320 / 501)
        self.assertAlmostEqual(rounds[0]['mips'], 1000 * 1320 / 9)
        self.assertAlmostEqual(rounds[0]['overlap_pct'], 700 / 9)

    def test_corrupt_native_data_and_trace(self):
        (self.root / 'native.csv').write_text('truncated')
        with self.assertRaisesRegex(ValueError, 'native data'):
            validate(self.root, self.root)
        self.save()
        (self.results / 'trace_vcpu0.champsim2.zst').write_text('swapped')
        with self.assertRaisesRegex(ValueError, 'trace digest'):
            validate(self.root, self.root)

    def test_bad_samples(self):
        for key, value in [('start_ns', 9), ('cpu', 9), ('checksum', 999), ('instructions', 900),
                           ('memory_node', 2), ('worker', 1), ('cycles', 0), ('sample', 2)]:
            with self.subTest(key=key):
                old = self.rows[0][key]
                self.rows[0][key] = value
                self.save()
                with self.assertRaises(ValueError):
                    validate(self.root, self.root)
                self.rows[0][key] = old

    def test_reject_kernel_and_page_mismatch(self):
        doc = json.loads(self.manifest.read_text())
        doc['segments'][0]['kernel'] = 1
        self.manifest.write_text(json.dumps(doc))
        self.save()
        with self.assertRaisesRegex(ValueError, 'user-only'):
            validate(self.root, self.root)
        self.meta['page_bytes'] = 65536
        self.save()
        with self.assertRaisesRegex(ValueError, 'pages'):
            validate(self.root, self.root)

    def test_stats_identity(self):
        doc = dict(meta=dict(num_cpus=2, no_repeat=True, warmup_instructions=0,
                             trace_version=2, command_line='sim -- a b'),
                   phase={'simulation': {'trace': {'cpu0': 'a', 'cpu1': 'b'}}},
                   config=dict(vmem=dict(pte_page_size=4096), coherence=dict(enabled=True),
                               numa=dict(enabled=True, cpu_to_node='0,1', memory_policy='fixed', fixed_node=0)))
        cmd = ['sim', '--', 'a', 'b']
        check_run(doc, cmd, ['a', 'b'], '0,1', 0)
        for argv, traces, nodes, home in [(cmd, ['b', 'a'], '0,1', 0), (['sim'], ['a', 'b'], '0,1', 0),
                                          (cmd, ['a', 'b'], '1,0', 0), (cmd, ['a', 'b'], '0,1', 1)]:
            with self.assertRaises(ValueError):
                check_run(doc, argv, traces, nodes, home)


if __name__ == '__main__':
    unittest.main()
