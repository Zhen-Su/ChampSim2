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


def stores(path, offset, opcode=0xF9000020):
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
            struct.pack_into('<I', record, 144, opcode)
            record[149] = 1  # store PA valid in slot 0
            stream.write(record)


def updates(path, offset):
    # A dependency chain through the store queue. X0 and X1 have A64
    # trace register IDs 64 and 65. Both threads increment private words.
    with path.open('xb') as stream:
        for i in range(3072):
            slot = i % 3
            record = bytearray(512)
            struct.pack_into('<Q', record, 0, 0x400000 + 4 * i)
            record[121] = 0x14
            struct.pack_into('<I', record, 144, (0xF9400020, 0x91000400, 0xF9000020)[slot])
            if slot != 2:
                record[10] = 64
            record[12] = 65 if slot == 0 else 64
            if slot == 2:
                record[13] = 65
            if slot != 1:
                struct.pack_into('<Q', record, 32 if slot == 0 else 16, 0x800000 + offset)
                struct.pack_into('<Q', record, 80 if slot == 0 else 64, 0x100000 + offset)
                record[112 if slot == 0 else 116] = 8
                record[148 if slot == 0 else 149] = 1
            stream.write(record)


@unittest.skipUnless(BINARY, 'set CHAMPSIM_DUAL_BINARY for the two-core tests')
class CoherenceCliTests(unittest.TestCase):
    def simulate(self, offset, *settings, opcode=0xF9000020, increment=False):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / 'stats.toml'
            traces = [Path(tmp) / f'cpu{cpu}.champsim2' for cpu in (0, 1)]
            for trace, delta in zip(traces, [0, offset]):
                if increment:
                    updates(trace, delta)
                else:
                    stores(trace, delta, opcode)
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
            self.assertEqual([core['instructions'] for core in roi['core'].values()], [3072 if increment else 512] * 2)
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

    def test_only_pending_ordinary_stores_combine(self):
        off = self.simulate(8, 'coherence.store_merge_limit=1')['coherence']
        on = self.simulate(8, 'coherence.store_merge_limit=64')['coherence']
        release = self.simulate(8, opcode=0xC89FFC20)['coherence']  # STLR X0,[X1]
        self.assertEqual(off['combined_stores'], 0)
        self.assertEqual(release['combined_stores'], 0)
        self.assertGreater(on['combined_stores'], 0)
        self.assertLess(on['transfers'], off['transfers'])
        self.assertEqual(on['invalidations'], on['acknowledgements'])
        self.assertEqual(on['false_sharing_candidates'], on['ownership_changes'])

    def test_invalidation_interlocks_the_forwarding_chain(self):
        settings = ('ooo_cpu.cpu0.aarch64.store_forward_latency=4', 'ooo_cpu.cpu1.aarch64.store_forward_latency=4')
        packed = self.simulate(8, *settings, increment=True)
        split = self.simulate(128, *settings, increment=True)
        disabled = self.simulate(8, *settings, 'coherence.snoop_interlock=false', increment=True)
        self.assertGreater(packed['coherence']['interlocked_forwards'], 0)
        self.assertGreater(packed['coherence']['forward_wait_ps'], 0)
        self.assertEqual(split['coherence']['interlocked_forwards'], 0)
        self.assertEqual(disabled['coherence']['interlocked_forwards'], 0)
        self.assertGreater(max(c['cycles'] for c in packed['core'].values()),
                           max(c['cycles'] for c in split['core'].values()))

    def test_disabled(self):
        self.assertNotIn('coherence', self.simulate(8, 'coherence.enabled=false'))


if __name__ == '__main__':
    unittest.main()
