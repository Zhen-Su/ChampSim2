"""Exercise NUMA routing through a single-core ChampSim2 executable."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[2]
BINARY = Path(os.environ.get('CHAMPSIM_BINARY', ROOT / 'bin' / 'champsim')).resolve()

sys.path.insert(0, str(ROOT / 'test' / 'ramulator2'))
from generate_trace import generate  # noqa: E402


@unittest.skipUnless(BINARY.is_file(), 'build the ChampSim executable first')
class NumaCliTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.directory = Path(tmp.name)
        self.trace = self.directory / 'memory.champsim2'
        generate(self.trace, 256)

    def simulate(self, name, *settings, replay=None, error=None):
        output = self.directory / f'{name}.toml'
        argv = [BINARY, '--trace-version', '2', '--no-repeat', '-w', '0', '--toml', output]
        if replay is None:
            argv += ['--set', 'dram-model=legacy', '--set', 'pmem.bank_rows=64', '--set', 'vmem.randomization=false']
        else:
            argv += ['--config', self.directory / f'{replay}.toml']
        for setting in settings:
            argv += ['--set', f'numa.{setting}']
        result = subprocess.run([*argv, '--', self.trace], cwd=ROOT, capture_output=True, text=True, timeout=60)
        if error:
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn(error, result.stderr)
            self.assertFalse(output.exists())
            return
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout[-2000:])
        with output.open('rb') as stream:
            stats = tomllib.load(stream)
        self.assertEqual(stats['meta']['trace_reopens']['cpu0'], 0)
        roi = stats['phase']['simulation']['roi']
        self.assertEqual(roi['core']['cpu0']['instructions'], 256)
        return roi

    def test_off_is_the_default(self):
        baseline = self.simulate('default')
        self.assertNotIn('numa', baseline)
        # TOML emits NaN for ratios without samples. Compare their serialized forms.
        self.assertEqual(json.dumps(baseline, sort_keys=True),
                         json.dumps(self.simulate('disabled', 'enabled=false'), sort_keys=True))
        off = self.simulate('override', 'enabled=true', 'nodes=4', 'remote_latency_ns=100', 'enabled=false')
        self.assertEqual(json.dumps(baseline, sort_keys=True), json.dumps(off, sort_keys=True))

    def test_fixed_latency_bandwidth_and_replay(self):
        settings = ('enabled=true', 'memory_policy=fixed', 'remote_latency_ns=200')
        local = self.simulate('local', *settings, 'fixed_node=0')
        self.assertGreater(local['numa']['local_requests'], 0)
        self.assertEqual(local['numa']['remote_requests'], 0)
        self.assertEqual(local['numa']['node0']['to_node0']['extra_latency_ps'], 0)
        remote = self.simulate('remote', *settings, 'fixed_node=1')
        self.assertGreater(remote['core']['cpu0']['cycles'], local['core']['cpu0']['cycles'])
        self.assertEqual(remote['numa']['local_requests'], 0)
        path = remote['numa']['node0']['to_node1']
        self.assertGreater(path['reads'], 0)
        self.assertEqual(path['read_bytes'], 64 * path['reads'])
        self.assertEqual(remote['numa']['remote_requests'], path['reads'] + path['writes'])
        self.assertEqual(path['extra_latency_ps'], 200_000 * remote['numa']['remote_requests'])
        self.assertEqual(path['serialization_ps'], 0)

        limited = self.simulate('limited', *settings, 'fixed_node=1', 'bandwidth_mbps=1000')
        self.assertGreater(limited['core']['cpu0']['cycles'], remote['core']['cpu0']['cycles'])
        path = limited['numa']['node0']['to_node1']
        self.assertEqual(path['serialization_ps'], 64_000 * limited['numa']['remote_requests'])
        repeated = self.simulate('repeated', replay='limited')
        self.assertEqual(repeated['numa'], limited['numa'])
        self.assertEqual(repeated['core']['cpu0']['cycles'], limited['core']['cpu0']['cycles'])

    def test_interleaved_pages_reach_both_controllers(self):
        roi = self.simulate('striped', 'enabled=true', 'memory_policy=interleave')
        for target in (0, 1):
            self.assertGreater(roi['numa']['node0'][f'to_node{target}']['reads'], 0)
            reads = sum(c['rq_row_buffer_hit'] + c['rq_row_buffer_miss'] for c in roi['dram'].values()
                        if c['name'].startswith(f'Node {target} '))
            self.assertGreater(reads, 0)

    def test_invalid_topology_is_rejected(self):
        for setting in ('fixed_node=2', 'nodes=65', 'memory_policy=unknown', 'extra_latency_ns=1,5;5,0'):
            with self.subTest(setting=setting):
                key = setting.split('=')[0]
                self.simulate(key, 'enabled=true', setting, error=f'numa.{key}')


if __name__ == '__main__':
    unittest.main()
