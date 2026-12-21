import hashlib
import json
from pathlib import Path
import tempfile
import unittest

from compare import compare


class ComparisonTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.pmu = self.root / 'native.csv'
        self.pmu.write_text('sample,checksum,cycles,instructions,branch_misses,l1d_read_misses\n' +
                            ''.join(f'{i},42,{100 + i},210,1,\n' for i in range(7)))
        self.out = self.root / 'results'
        self.out.mkdir()
        (self.root / 'console.log').write_text('guest checksum=42\n')
        self.trace = self.out / 'trace_vcpu0.champsim2.zst'
        self.trace.write_bytes(b'trace')
        self.record = dict(user=200, kernel=0, written_records=200, raw_records=200, decode_failures=0,
                           unresolved_branches=0, output=self.trace.name,
                           output_sha256=hashlib.sha256(b'trace').hexdigest())
        self.stats = self.root / 'profile.toml'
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
load_miss=5
""")

    def check_files(self, warm=False):
        manifest = dict(trace_version=2, capture_log='qemu.log', segments=[self.record])
        (self.out / 'manifest.json').write_text(json.dumps(manifest))
        return compare(self.root, self.pmu, [self.stats], warm)

    def test_signed_error_and_missing_optional_event(self):
        _, measured, model = self.check_files()
        self.assertEqual(measured[1:3], (210, 103))
        self.assertEqual(measured[-2], '')
        self.assertAlmostEqual(float(model[4]), (2 * 103 / 210 - 1) * 100, places=5)
        self.assertEqual(model[5:7], ('10.000000', '25.000000'))

    def test_wrong_checksum_or_partial_pmu_group(self):
        original = self.pmu.read_text()
        for data in [original.replace('42,', '43,', 1), original.rsplit('\n', 2)[0],
                     original.replace(',210,', ',440,', 1)]:
            self.pmu.write_text(data)
            with self.assertRaises(ValueError):
                self.check_files()

    def test_damaged_trace(self):
        self.trace.write_bytes(b'bad')
        with self.assertRaisesRegex(ValueError, 'digest'):
            self.check_files()

    def test_mixed_stream_or_decode_error(self):
        for field in ['kernel', 'decode_failures', 'unresolved_branches']:
            self.record[field] = 1
            with self.assertRaises(ValueError):
                self.check_files()
            self.record[field] = 0

    def test_replay_counts_and_wraps(self):
        text = self.stats.read_text()
        for old, new in [('cpu0=0', 'cpu0=1'), ('instructions=200', 'instructions=199'),
                         ('no_repeat=true', 'no_repeat=false')]:
            self.stats.write_text(text.replace(old, new))
            with self.assertRaises(ValueError):
                self.check_files()

    def test_warm_results_require_an_explicit_full_copy(self):
        with self.assertRaises(ValueError):
            self.check_files(True)
        self.stats.write_text(self.stats.read_text().replace('warmup_instructions=0', 'warmup_instructions=200'))
        self.assertEqual(len(self.check_files(True)), 3)
