"""Safety checks for a synthetic two-worker measurement, without requiring PMU access."""
import csv
import json
from pathlib import Path
import tempfile
import tomllib
import unittest
from unittest.mock import patch

from evaluate import check_run, check_windows, evaluate, parse_args, read_csv, validate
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
        # Standalone zstd frames of 650 * 512 bytes each. Copying them does
        # not require a Python zstd binding or a compression subprocess.
        for i, frame in enumerate(('28b52ffda0001405005400001000000100fbff39c0020200100003a00800',
                                   '28b52ffda0001405005400001001010100fbff39c0020200100103a00801')):
            path = self.results / f'trace_vcpu{i}.champsim2.zst'
            path.write_bytes(bytes.fromhex(frame))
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

    def options(self, *extra):
        return parse_args([str(self.root), str(self.root), '-o', str(self.root / 'output'), *extra])

    def simulate(self, cmd, *, stdout, **kwargs):
        """Emit the simulator's metadata and retirement counters for the test capture."""
        args = list(map(str, cmd))
        traces = args[args.index('--') + 1:]
        warmup = int(args[args.index('-w') + 1])
        stats = [
            'meta.num_cpus = 2', 'meta.no_repeat = true', 'meta.trace_version = 2',
            f'meta.warmup_instructions = {warmup}', 'meta.command_line = ' + json.dumps(' '.join(args)),
            'config.numa = {enabled=true, cpu_to_node="0,1", memory_policy="fixed", fixed_node=0}',
            'config.coherence.enabled = true', 'config.vmem.pte_page_size = 4096',
            'phase.simulation.roi.numa = {local_requests=10, remote_requests=20, memory_cycles=100, '
            'node0={to_node0={outstanding_read_cycles=125}}, node1={to_node0={outstanding_read_cycles=75}}}',
            'phase.simulation.roi.coherence = {transfers=0, remote_transfers=0, ownership_changes=0, '
            'false_sharing_candidates=0, remote_bytes=0, combined_stores=0, interlocked_forwards=0, forward_wait_ps=0}',
        ]
        segments = json.loads(self.manifest.read_text())['segments']
        for i, trace in enumerate(traces):
            n = segments[i]['written_records']
            stats.extend([f'meta.trace_reopens.cpu{i} = 0', f'config.ooo_cpu.cpu{i}.frequency = 2900',
                          f'phase.simulation.trace.cpu{i} = ' + json.dumps(trace),
                          f'phase.simulation.roi.core.cpu{i}.instructions = {n}',
                          f'phase.simulation.roi.core.cpu{i}.cycles = {600 - 10 * i}',
                          f'phase.simulation.roi.core.cpu{i}.aarch64 = {{user={n}, opcode_records={n}, '
                          'fallback_fragments=0, unresolved_branches=0}'])
            for phase, count in [('Warmup', warmup), ('Simulation', n)]:
                stdout.write(f'{phase} complete CPU {i} instructions: {count} cycles: 600\n'.encode())
        Path(args[args.index('--toml') + 1]).write_text('\n'.join(stats))

    def test_complete_passes_and_native_rounds(self):
        # The slower core changes between rounds. Take maxima before medians.
        for row, cycles in zip(self.rows, [900, 700, 400, 500, 700, 300]):
            row['cycles'] = cycles
        self.save()
        args = self.options('--warmup-passes', '2', '--set', 'vmem.minor_fault_penalty=0',
                            '--set', 'cache.llc.ways=16')
        with patch('evaluate.subprocess.run', side_effect=self.simulate) as run:
            evaluate(args)
        cmd = run.call_args.args[0]
        self.assertIn('--no-repeat', cmd)
        self.assertEqual(cmd[cmd.index('-w') + 1], '1300')
        self.assertEqual(cmd[cmd.index('--set'):][:4],
                         ['--set', 'vmem.minor_fault_penalty=0', '--set', 'cache.llc.ways=16'])
        for i, path in enumerate(cmd[cmd.index('--') + 1:]):
            original = self.results / f'trace_vcpu{i}.champsim2.zst'
            self.assertEqual(path.parent, args.output.resolve())
            self.assertEqual(path.read_bytes(), original.read_bytes() * 3)
        validate(self.root, self.root)  # source digests still match
        summary = args.output / 'summary.csv'
        row, = read_csv(summary)
        self.assertEqual([int(row[k]) for k in ('warmup_passes', 'sim_warmup', 'sim_cycles')], [2, 1300, 600])
        self.assertEqual([float(row[k]) for k in ('native_cycles', 'native_first_cycles', 'native_later_cycles')],
                         [700, 900, 600])
        self.assertEqual([float(row[k]) for k in ('cycle_error_pct', 'first_cycle_error_pct', 'later_cycle_error_pct')],
                         [-14.2857, -33.3333, 0])
        with self.assertRaises(FileExistsError):
            evaluate(args)
        self.assertEqual(read_csv(summary), [row])
        self.assertEqual(float(row['read_mlp']), 2)
        self.assertEqual(row['core_retention_pct'], '100,100')

    def test_selected_round_and_override_of_automatic_policy(self):
        args = self.options('--memory-round', '2', '--set', 'sim.warmup_keep_recent=true')
        self.rows[3]['cycles'] = 750
        self.save()
        estimates = {'sim.warmup_policy': 'set_lru', 'sim.warmup_retention_pct': 70}
        with patch('evaluate.memory_state', return_value=('repeated', 1, estimates)), \
                patch('evaluate.subprocess.run', side_effect=self.simulate) as run:
            evaluate(args)
        self.assertNotIn('sim.warmup_policy=set_lru', run.call_args.args[0])
        row, = read_csv(args.output / 'summary.csv')
        self.assertEqual(row['native_round_cycles'], '750')
        self.assertEqual(float(row['round_cycle_error_pct']), -20.0)

    def test_manual_quota_replaces_automatic_per_worker_estimates(self):
        args = self.options('--set', 'sim.warmup_retention_pct=25')
        estimates = {'sim.warmup_retention_pct': 65, 'sim.cpu0.warmup_retention_pct': 80,
                     'sim.cpu1.warmup_retention_pct': 50}
        with patch('evaluate.memory_state', return_value=('repeated', 1, estimates)), \
                patch('evaluate.subprocess.run', side_effect=self.simulate) as run:
            evaluate(args)
        cmd = run.call_args.args[0]
        self.assertFalse(any(str(arg).startswith('sim.cpu') for arg in cmd))
        self.assertIn('sim.warmup_retention_pct=25', cmd)

    def test_unequal_lengths_are_valid_only_without_warmup(self):
        doc = json.loads(self.manifest.read_text())
        doc['segments'][1].update(written_records=660, raw_records=660, user=660)
        self.manifest.write_text(json.dumps(doc))
        self.save()
        with self.assertRaisesRegex(ValueError, 'equal trace lengths'):
            evaluate(self.options('--warmup-passes', '1'))
        args = self.options()
        with patch('evaluate.subprocess.run', side_effect=self.simulate) as run:
            evaluate(args)
        cmd = run.call_args.args[0]
        self.assertEqual(cmd[cmd.index('-w') + 1], '0')
        self.assertEqual(cmd[cmd.index('--') + 1:], validate(self.root, self.root)[4])
        self.assertEqual(read_csv(args.output / 'summary.csv')[0]['sim_warmup'], '0')

    def test_reject_wrong_warmup_roi_or_reopens(self):
        args = self.options('--warmup-passes', '1')
        with patch('evaluate.subprocess.run', side_effect=self.simulate):
            evaluate(args)
        doc = tomllib.loads((args.output / 'stats.toml').read_text())
        log = args.output / 'simulation.log'
        text = log.read_text()
        for phase in ['Warmup', 'Simulation']:
            line = f'{phase} complete CPU 1 instructions: 650 cycles: 600\n'
            for replacement in ['', line * 2, line.replace('650', '649')]:
                log.write_text(text.replace(line, replacement))
                with self.assertRaisesRegex(ValueError, phase):
                    check_windows(doc, log, [650, 650], 650)
        log.write_text(text)
        doc['meta']['trace_reopens']['cpu1'] = 1
        with self.assertRaisesRegex(ValueError, 'reopen'):
            check_windows(doc, log, [650, 650], 650)
        doc['meta']['trace_reopens']['cpu1'] = 0
        doc['phase']['simulation']['roi']['core']['cpu1']['aarch64']['user'] = 649
        with self.assertRaisesRegex(ValueError, 'physical user window'):
            check_windows(doc, log, [650, 650], 650)

    def test_invalid_warmup_and_overrides(self):
        for extra in [('--warmup-passes', '-1'), ('--warmup-passes', str(1 << 63)),
                      ('--set', 'broken'), ('--set', 'numa.fixed_node=1')]:
            with self.subTest(extra=extra), self.assertRaises(ValueError):
                evaluate(self.options(*extra))
            self.assertFalse((self.root / 'output').exists())


if __name__ == '__main__':
    unittest.main()
