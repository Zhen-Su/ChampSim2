import csv
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from cache_audit import FIELDS, audit
from compare import compare


class CacheAuditTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.capture = Path(tmp.name)
        self.pmu = self.capture / 'native.csv'
        self.pmu.write_text('sample,checksum,cycles,instructions,branch_misses,l1d_read_misses\n' +
                            ''.join(f'{i},42,200,200,1,4\n' for i in range(7)))
        result = self.capture / 'results'
        result.mkdir()
        (self.capture / 'console.log').write_text('guest checksum=42\n')
        self.trace = result / 'trace_vcpu0.champsim2.zst'
        self.trace.write_bytes(b'trace')
        segment = dict(output=self.trace.name, output_sha256=hashlib.sha256(b'trace').hexdigest(),
                       user=200, kernel=0, written_records=200, raw_records=200, decode_failures=0,
                       unresolved_branches=0)
        (result / 'manifest.json').write_text(json.dumps(dict(trace_version=2, capture_log='qemu.log',
                                                              segments=[segment])))
        self.stats = self.capture / 'candidate.toml'
        self.stats.write_text("""[meta]
trace_version=2
num_cpus=1
warmup_instructions=0
no_repeat=true
trace_reopens.cpu0=0
[phase.simulation.roi.core.cpu0]
instructions=200
cycles=100
total_mispredicts=2
aarch64.user=200
aarch64.kernel=0
aarch64.opcode_records=200
aarch64.unresolved_branches=0
[phase.simulation.roi.cache.cpu0_l1d.cpu0]
load_hit=20
load_miss=5
load_miss_merge=2
load_fill=4
prefetch_hit=4
prefetch_miss=2
prefetch_miss_merge=1
prefetch_fill=1
[phase.simulation.roi.cache.cpu0_l1d.prefetch]
requested=8
issued=6
useful=2
useless=1
fill=3
""")

    def report(self):
        return audit(self.capture, self.pmu, [self.stats])

    def test_preserves_existing_statistics_and_separates_fills_from_misses(self):
        native, run = self.report()
        header, *rows = compare(self.capture, self.pmu, [self.stats])
        for old, new in zip(rows, (native, run)):
            self.assertEqual(tuple(new[key] for key in header), old)
        self.assertEqual(native['load_miss'], '')
        self.assertEqual(native['l1d_read_mpki'], '20.000000')
        self.assertEqual(run['ipc_abs_diff'], '1.000000')
        self.assertEqual(run['load_hit'], 20)
        self.assertEqual(run['load_miss_unmerged'], 3)
        self.assertEqual(run['load_miss_merge_mpki'], '10.000000')
        self.assertEqual(run['load_fill_mpki'], '20.000000')
        self.assertEqual(run['load_miss_mpki_error_pct'], '25.000000')
        self.assertEqual(run['load_miss_unmerged_mpki_error_pct'], '-25.000000')
        self.assertEqual(run['load_miss_unmerged_mpki_abs_diff'], '5.000000')
        self.assertEqual(run['prefetch_fill'], 3)
        self.assertEqual(run['prefetch_access_fill'], 1)

    def test_zero_and_missing_native_events(self):
        source = self.pmu.read_text()
        self.pmu.write_text(source.replace(',1,4\n', ',,\n'))
        native, run = self.report()
        self.assertEqual(native['branch_mpki'], '')
        self.assertEqual(native['l1d_read_mpki'], '')
        self.assertEqual(run['load_miss_mpki_error_pct'], '')
        self.assertEqual(run['load_miss_unmerged_mpki_abs_diff'], '')
        self.assertEqual(run['load_miss_mpki'], '25.000000')
        self.pmu.write_text(source.replace(',1,4\n', ',1,0\n'))
        native, run = self.report()
        self.assertEqual(native['l1d_read_mpki'], '0.000000')
        self.assertEqual(run['load_miss_unmerged_mpki_error_pct'], '')
        self.assertEqual(run['load_miss_mpki_abs_diff'], '25.000000')

    def test_bad_or_partial_events_and_counts(self):
        original = self.pmu.read_text()
        for value in ('', '-1'):
            self.pmu.write_text(original.replace(',1,4\n', f',1,{value}\n', 1))
            with self.assertRaisesRegex(ValueError, 'PMU event'):
                self.report()
        self.pmu.write_text(original)
        source = self.stats.read_text()
        for value in ('-1', 'true', '6'):
            self.stats.write_text(source.replace('load_miss_merge=2', 'load_miss_merge=' + value))
            with self.assertRaises(ValueError):
                self.report()

    def test_warmup_and_integrity(self):
        self.stats.write_text(self.stats.read_text().replace('warmup_instructions=0', 'warmup_instructions=200'))
        with self.assertRaisesRegex(ValueError, 'warmup'):
            self.report()
        self.assertEqual(audit(self.capture, self.pmu, [self.stats], warm=True)[1]['warm'], 1)
        self.trace.write_bytes(b'bad')
        with self.assertRaisesRegex(ValueError, 'digest'):
            self.report()

    def test_several_candidates_and_no_overwrite(self):
        candidate = self.capture / 'second.toml'
        candidate.write_text(self.stats.read_text().replace('cycles=100', 'cycles=200'))
        out = self.capture / 'audit.csv'
        cmd = [sys.executable, '-B', Path(__file__).with_name('cache_audit.py'),
               self.capture, self.pmu, self.stats, candidate, '-o', out]
        subprocess.run(cmd, check=True, timeout=10)
        with out.open(newline='') as stream:
            reader = csv.DictReader(stream)
            self.assertEqual(tuple(reader.fieldnames), FIELDS)
            self.assertEqual([row['source'] for row in reader], ['native', 'candidate', 'second'])
        existing = out.read_bytes()
        self.assertNotEqual(subprocess.run(cmd, capture_output=True, timeout=10).returncode, 0)
        self.assertEqual(existing, out.read_bytes())
        with self.assertRaisesRegex(ValueError, 'distinct'):
            audit(self.capture, self.pmu, [self.stats, self.stats])


if __name__ == '__main__':
    unittest.main()
