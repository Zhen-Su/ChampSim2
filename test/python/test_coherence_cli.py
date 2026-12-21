"""Two-core A64 coherence regression. Set CHAMPSIM_DUAL_BINARY to the two-core executable."""
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[2]
BINARY = os.environ.get('CHAMPSIM_DUAL_BINARY')


def stores(path, offset):
    # One A64 STR X0,[X1] per record. The virtual and physical page
    # offsets agree. Both cores address the same guest physical page.
    with path.open('xb') as stream:
        for i in range(512):
            record = bytearray(512)
            struct.pack_into('<Q', record, 0, 0x400000 + 4 * (i % 64))
            struct.pack_into('<Q', record, 16, 0x800000 + offset)
            struct.pack_into('<Q', record, 64, 0x100000 + offset)
            record[116] = 8
            record[121] = 0x14  # AARCH64 | AARCH64_METADATA
            struct.pack_into('<I', record, 144, 0xF9000020)
            record[149] = 1  # store PA valid in slot 0
            stream.write(record)


@unittest.skipUnless(BINARY, 'set CHAMPSIM_DUAL_BINARY for the two-core tests')
class CoherenceCliTests(unittest.TestCase):
    def simulate(self, offset, *settings):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / 'stats.toml'
            traces = [Path(tmp) / f'cpu{cpu}.champsim2' for cpu in (0, 1)]
            stores(traces[0], 0)
            stores(traces[1], offset)
            cmd = [Path(BINARY).resolve(), '--trace-version', '2', '--no-repeat', '-w', '0',
                   '--config', 'configs/arm64.toml', '--set', 'ooo_cpu.cpu1.aarch64.enabled=true',
                   '--config', 'configs/kunpeng-numa.toml', '--config', 'configs/kunpeng-coherence.toml',
                   '--set', 'numa.cpu_to_node=0,2', '--set', 'vmem.synthetic_base=2147483648',
                   '--toml', output]
            for option in settings:
                cmd.extend(['--set', option])
            run = subprocess.run([*cmd, '--', *traces], cwd=ROOT, capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stderr + run.stdout[-1000:])
            with output.open('rb') as stream:
                stats = tomllib.load(stream)
            self.assertFalse(any(stats['meta']['trace_reopens'].values()))
            roi = stats['phase']['simulation']['roi']
            self.assertEqual([core['instructions'] for core in roi['core'].values()], [512, 512])
            return roi

    def test_true_false_and_separate_lines(self):
        for offset in (0, 8, 64):
            with self.subTest(offset=offset):
                c = self.simulate(offset)['coherence']
                self.assertEqual(c['invalidations'], c['acknowledgements'])
                self.assertEqual(c['transfers'], c['remote_transfers'])
                self.assertEqual(c['data_bytes'], c['transfers'] * 64)
                if offset == 64:
                    self.assertEqual(c['remote_bytes'], 0)
                    self.assertEqual(c['ownership_changes'], 0)
                else:
                    self.assertGreater(c['ownership_changes'], 0)
                    self.assertGreater(c['remote_transfers'], 0)
                self.assertEqual(c['false_sharing_candidates'], c['ownership_changes'] if offset == 8 else 0)

    def test_disabled(self):
        self.assertNotIn('coherence', self.simulate(8, 'coherence.enabled=false'))


if __name__ == '__main__':
    unittest.main()
