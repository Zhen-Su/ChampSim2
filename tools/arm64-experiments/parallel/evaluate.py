#!/usr/bin/env python3
"""Replay a captured workload with native page placement and compare user PMU counters."""
import argparse
import csv
import json
from pathlib import Path
import re
import shutil
from statistics import median
import subprocess
import sys
import tomllib

from native import sha256
from batch_state import CALIBRATION, LOOKUP, adapt, load_observation
from memory_profile import DEFAULT as MEMORY_PROBES, repeat_settings

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tools/autochamp'))
from multicore import expand  # noqa: E402


def check(condition, msg):
    if not condition:
        raise ValueError(msg)


def read_csv(path):
    with path.open(newline='') as stream:
        return list(csv.DictReader(stream))


def validate(capture, native):
    info = json.loads((capture / 'capture.json').read_text())
    meta = json.loads((native / 'native.json').read_text())
    check(all(meta.get(k) == v for k, v in info.items()), 'workload or binary mismatch')
    cores = info['cpus']
    check(cores in (1, 2) and len(set(meta['cpus_native'])) == len(meta['cpus_native']) == cores, 'bad CPU list')
    check(meta['page_bytes'] == info['kernel_page_bytes'] == 4096, 'expected matching 4 KiB base pages')
    manifest = capture / 'results/manifest.json'
    check(meta['manifest_sha256'] == sha256(manifest) and meta['csv_sha256'] == sha256(native / 'native.csv'),
          'native data or manifest changed')
    doc = json.loads(manifest.read_text())
    segments = sorted(doc['segments'], key=lambda s: s['vcpu'])
    check(doc['trace_version'] == 2 and doc['capture_log'] and [s['vcpu'] for s in segments] == list(range(cores)),
          'expected exactly one v2 capture per worker')
    guest = read_csv(capture / 'guest.csv')
    check(len(guest) == cores and 3 <= meta['samples'] <= 15, 'unexpected sample count')
    paths, counts = [], []
    combined = 0
    for idx, (seg, row) in enumerate(zip(segments, guest)):
        path = capture / 'results' / f'trace_vcpu{idx}.champsim2.zst'
        check(seg['output'] == path.name and seg['output_sha256'] == sha256(path), 'trace digest mismatch')
        check(seg['written_records'] == seg['raw_records'] == seg['user'] > 0 and not seg['kernel']
              and not seg['decode_failures'] and not seg['unresolved_branches'], 'bad user-only trace')
        check(int(row['worker']) == idx == int(row['cpu']) and row['workload'] == info['workload']
              and int(row['steps']) == info['steps'] and int(row['kib']) == info['kib'], 'guest parameters differ')
        combined = (combined * 1000003 + int(row['checksum'])) % (1 << 64)
        counts.append(seg['written_records'])
        paths.append(path.resolve())
    lines = (capture / 'console.log').read_text(errors='replace')
    check(re.findall(r'^guest checksum=(\d+)\r?$', lines, re.M) == [str(combined)], 'guest checksum mismatch')
    rows = read_csv(native / 'native.csv')
    check(len(rows) == meta['samples'] * cores, 'incomplete PMU samples')
    nodes = [int(r['cpu_node']) for r in rows[:cores]]
    home = int(rows[0]['memory_node'])
    placement = {}
    for cpu, node in zip([*meta['cpus_native'], meta['memory_cpu']], [*nodes, home]):
        check(node >= 0 and placement.setdefault(cpu, node) == node, 'inconsistent CPU and memory nodes')
    rounds = []
    for sample in range(meta['samples']):
        group = rows[sample * cores:(sample + 1) * cores]
        for i, row in enumerate(group):
            check((int(row['sample']), int(row['worker'])) == (sample, i), 'missing or reordered workers')
            check(all(row[k] == guest[i][k] for k in ('workload', 'kib', 'steps', 'checksum')), 'different work or output')
            check(int(row['cpu']) == meta['cpus_native'][i] and int(row['cpu_node']) == nodes[i]
                  and int(row['memory_cpu']) == meta['memory_cpu'] and int(row['memory_node']) == home, 'placement changed')
            # Marker instructions and PMU start/stop take different paths.
            check(int(row['cycles']) > 0 and int(row['instructions']) > 0
                  and abs(int(row['instructions']) - counts[i]) <= 128, 'PMU and guest instruction windows differ')
        start, stop = ([int(r[k]) for r in group] for k in ('start_ns', 'end_ns'))
        check(min(stop) > max(start), 'native workers did not overlap')
        elapsed = max(stop) - min(start)
        cycles = [int(r['cycles']) for r in group]
        ins = [int(r['instructions']) for r in group]
        rounds.append(dict(cycles=max(cycles), instructions=sum(ins), ipc=sum(ins) / max(cycles),
                           elapsed_ns=elapsed, mips=1000 * sum(ins) / elapsed,
                           overlap_pct=100 * (min(stop) - max(start)) / elapsed))
    return meta, nodes, home, counts, paths, rows, rounds


def error(value, base):
    return round(100 * (value / base - 1), 4)


def repeated_trace(source, out, passes):
    # ChampSim reads concatenated zstd frames as a single stream. Keep the
    # replay input beside stats.toml so its command line remains reproducible.
    target = out / source.name
    with source.open('rb') as src, target.open('xb') as dst:
        check(src.read(4) == b'\x28\xb5\x2f\xfd', f'expected a zstd frame in {source}')
        for _ in range(passes + 1):
            src.seek(0)
            shutil.copyfileobj(src, dst)
    return target


def check_run(doc, cmd, traces, mapping, home, warmup=0):
    m, cfg = doc['meta'], doc['config']
    check(m['num_cpus'] == len(traces) and m['no_repeat'] and m['warmup_instructions'] == warmup
          and m['trace_version'] == 2, 'unexpected simulation window')
    check(m['command_line'] == ' '.join(map(str, cmd)), 'different simulation command')
    check(doc['phase']['simulation']['trace'] == {f'cpu{i}': str(t) for i, t in enumerate(traces)},
          'unexpected per-core trace ordering')
    numa = cfg['numa']
    check(numa['enabled'] and str(numa['cpu_to_node']) == mapping and numa['memory_policy'] == 'fixed'
          and numa['fixed_node'] == home, 'unexpected NUMA placement')
    check(cfg['vmem']['pte_page_size'] == 4096, 'unexpected simulated page size')
    check(len(traces) == 1 or cfg['coherence']['enabled'], 'expected coherence timing on multiple cores')


def check_windows(doc, log, counts, warmup):
    # stats.toml records the requested warmup. The completion lines report
    # what each core actually retired before switching to the measured phase.
    expected = {f'cpu{i}' for i in range(len(counts))}
    check(doc['meta']['trace_reopens'] == dict.fromkeys(expected, 0), 'unexpected trace reopen counts')
    cores = doc['phase']['simulation']['roi']['core']
    check(set(cores) == expected, 'unexpected ROI cores')
    lines = log.read_text(errors='replace')
    for phase, lengths in [('Warmup', [warmup] * len(counts)), ('Simulation', counts)]:
        retired = re.findall(rf'^{phase} complete CPU (\d+) instructions: (\d+) cycles:', lines, re.M)
        check(sorted((int(i), int(n)) for i, n in retired) == list(enumerate(lengths)),
              f'unexpected per-core {phase} instruction counts')
    for i, n in enumerate(counts):
        core = cores[f'cpu{i}']
        arm = core['aarch64']
        check(core['cycles'] > 0 and core['instructions'] == arm['user'] == arm['opcode_records'] == n
              and not arm['fallback_fragments'] and not arm['unresolved_branches'],
              f'cpu{i} did not replay the exact physical user window')


def memory_state(args, meta, nodes, home, profile):
    # Both workers here come from the same captured Linux process. Other
    # users of the simulator still get private page tables by default.
    if len(nodes) > 1 and profile.get('vmem', {}).get('synthetic_base', 0):
        profile['vmem'].setdefault('shared_page_tables', True)
    check(args.memory_state == 'auto' or args.warmup_passes is None,
          'choose either --memory-state or --warmup-passes')
    if args.memory_round is not None:
        check(args.memory_state != 'first' and args.warmup_passes is None and args.memory_round >= 2,
              'memory round requires automatic or repeated replay and a round >= 2')
    if args.warmup_passes is not None:
        return 'manual', args.warmup_passes, {}
    standard = all(getattr(args, key).resolve() == ROOT / 'configs' / filename for key, filename in
                   [('profile', 'kunpeng.toml'), ('numa', 'kunpeng-numa.toml'), ('coherence', 'kunpeng-coherence.toml')])
    if not standard and args.memory_probes == MEMORY_PROBES:
        check(args.memory_state != 'repeated' and args.memory_round is None,
              'provide matching --memory-probes for a custom configuration')
        return 'first', 0, {}
    baseline = args.memory_model == 'baseline'
    estimates = repeat_settings(meta['workload'], nodes, home, meta['kib'], meta['steps'], args.memory_probes,
                                memory_round=args.memory_round, baseline=baseline)
    if estimates is None:
        check(args.memory_state != 'repeated' and args.memory_round is None,
              'no matching probes for this footprint, placement and access pattern')
        return 'first', 0, {}
    if standard and meta['workload'] == 'lookup':
        # Effective rename capacity measured on independent streaming index
        # loops. Do not apply it to other programs or custom CPU profiles.
        profile['ooo_cpu']['cpu0']['register_file_size'] = 176
    if args.memory_state == 'first':
        return 'first', 0, {}
    if not baseline and standard and args.memory_probes == MEMORY_PROBES and meta['kib'] == 65536:
        estimates['sim.warmup_policy'] = 'set_lru'
        jitter = tomllib.loads((ROOT / 'configs/kunpeng-jitter.toml').read_text())['numa']
        estimates['numa.latency_jitter_ns'] = jitter['latency_jitter_ns']
    return 'repeated', 1, estimates


def evaluate(args):
    meta, nodes, home, counts, traces, samples, rounds = validate(args.capture, args.native)
    cores = len(nodes)
    out = args.output.resolve()
    profile = tomllib.loads(args.profile.read_text())
    topology = tomllib.loads(args.numa.read_text())['numa']
    check(topology['enabled'] and 0 <= home < topology['nodes'], 'native memory node outside the simulated topology')
    mapping = ','.join(map(str, nodes))
    state, passes, estimates = memory_state(args, meta, nodes, home, profile)
    observation = load_observation(args.native, samples)
    batch = {}
    eligible = state == 'repeated' and estimates.get('sim.warmup_policy') == 'set_lru'
    if args.memory_model == 'adaptive':
        check(eligible, 'adaptive requires a matching 64 MiB repeated read with the standard Kunpeng profiles')
    if eligible and (args.memory_model == 'adaptive' or
                     (args.memory_model == 'auto' and observation and observation['runs'])):
        baseline = repeat_settings(meta['workload'], nodes, home, meta['kib'], meta['steps'],
                                   args.memory_probes, baseline=True)
        if args.memory_round is not None:
            # A requested probe round supersedes the median prior.
            baseline = estimates
        estimates, batch = adapt(estimates, baseline, meta['workload'], nodes, home, meta['kib'],
                                 meta['steps'], observation, args.memory_round)
    config = expand(profile, cores, mapping, topology['nodes'])
    if args.livelock_period is not None:
        check(args.livelock_period > 0, 'livelock period must be positive')
    # -w is shared by all cores. Padding or truncating a shorter trace would
    # move the measured window relative to its original marker boundaries.
    check(passes >= 0, 'warmup passes must be nonnegative')
    check(not passes or len(set(counts)) == 1, 'whole-pass warmup requires equal trace lengths')
    warmup = counts[0] * passes
    check(warmup + max(counts) < 1 << 63, 'replay length exceeds the simulator limit')
    for setting in args.overrides:
        key, _, value = setting.partition('=')
        check(key.strip() and value.strip(), 'expected --set KEY=VALUE')
        if key.strip() == 'sim.warmup_keep_recent':
            estimates.pop('sim.warmup_policy', None)
        if key.strip() == 'sim.warmup_retention_pct':
            # A single explicit quota replaces all automatically inferred ones.
            for i in range(cores):
                estimates.pop(f'sim.cpu{i}.warmup_retention_pct', None)
        check(key.strip() not in ('numa.cpu_to_node', 'numa.memory_policy', 'numa.fixed_node'),
              'cannot override native NUMA placement')
    out.mkdir(parents=True, exist_ok=False)
    if passes:
        traces = [repeated_trace(t, out, passes) for t in traces]
    (out / 'cores.toml').write_text(config)
    cmd = [args.binary.resolve(), '--config', out / 'cores.toml', '--config', args.numa.resolve()]
    if cores > 1:
        cmd.extend(['--config', args.coherence.resolve()])
    if args.livelock_period is not None:
        cmd.extend(['--set', f'sim.livelock_period={args.livelock_period}'])
    for key, value in estimates.items():
        cmd.extend(['--set', f'{key}={value}'])
    for setting in args.overrides:
        cmd.extend(['--set', setting])
    cmd.extend(['--set', f'numa.cpu_to_node={mapping}', '--set', 'numa.memory_policy=fixed',
                '--set', f'numa.fixed_node={home}', '--trace-version', '2', '--no-repeat',
                '-w', str(warmup), '--toml', out / 'stats.toml', '--', *traces])
    with (out / 'simulation.log').open('wb') as stream:
        subprocess.run(cmd, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT, check=True, timeout=args.timeout)
    doc = tomllib.loads((out / 'stats.toml').read_text())
    roi = doc['phase']['simulation']['roi']
    check_run(doc, cmd, traces, mapping, home, warmup)
    check_windows(doc, out / 'simulation.log', counts, warmup)
    cycles, per_core, periods = [], [], []
    for i, n in enumerate(counts):
        key = f'cpu{i}'
        core = roi['core'][key]
        periods.append(int(1_000_000 / doc['config']['ooo_cpu'][key]['frequency']))
        cycles.append(core['cycles'])
        hw = samples[i::cores]
        native_ipc = median(int(r['instructions']) / int(r['cycles']) for r in hw)
        sim_ipc = n / core['cycles']
        per_core.append(dict(cpu=i, native_cpu=meta['cpus_native'][i], node=nodes[i], checksum=hw[0]['checksum'],
                             native_instructions=median(int(r['instructions']) for r in hw),
                             sim_instructions=n, native_cycles=median(int(r['cycles']) for r in hw),
                             sim_cycles=core['cycles'], native_ipc=native_ipc, sim_ipc=sim_ipc,
                             ipc_error_pct=error(sim_ipc, native_ipc)))
    check(min(periods) == max(periods) > 0, 'requires identical simulated clocks')
    ipc = sum(counts) / max(cycles)
    elapsed = max(cycles) * periods[0] / 1000
    native_ipc = median(r['ipc'] for r in rounds)
    native_cycles = median(r['cycles'] for r in rounds)
    native_ns = median(r['elapsed_ns'] for r in rounds)
    variation = 100 * median(abs(r['cycles'] - native_cycles) for r in rounds) / native_cycles
    overlap = min(r['overlap_pct'] for r in rounds)
    warnings = []
    if variation > 10:
        warnings.append('variable_cycles')
    if overlap < 50:
        warnings.append('low_overlap')
    row = dict(workload=meta['workload'], kib=meta['kib'], steps=meta['steps'], cores=cores, cpu_nodes=mapping,
               home=home, samples=len(rounds), native_cycles=native_cycles, cycle_mad_pct=round(variation, 3),
               native_first_cycles=rounds[0]['cycles'], native_later_cycles=median(r['cycles'] for r in rounds[1:]),
               sim_warmup=warmup, warnings='|'.join(warnings),
               sim_cycles=max(cycles), cycle_error_pct=error(max(cycles), native_cycles),
               native_ipc=native_ipc, sim_ipc=ipc, ipc_error_pct=error(ipc, native_ipc),
               native_ns=native_ns, sim_ns=elapsed, ns_error_pct=error(elapsed, native_ns),
               native_mips=median(r['mips'] for r in rounds), sim_mips=1000 * sum(counts) / elapsed,
               min_overlap_pct=overlap, local_requests=roi['numa']['local_requests'],
               remote_requests=roi['numa']['remote_requests'])
    for key in ('transfers', 'remote_transfers', 'ownership_changes', 'false_sharing_candidates', 'remote_bytes',
                'combined_stores', 'interlocked_forwards', 'forward_wait_ps'):
        row[key] = roi['coherence'][key] if cores > 1 else None
    cfg = doc['config']
    sim = cfg.get('sim', {})
    default_pct = sim.get('warmup_retention_pct', 100)
    quotas = [sim.get(f'cpu{i}', {}).get('warmup_retention_pct', default_pct) for i in range(cores)]
    numa = roi['numa']
    # All source paths share the same memory clock. Only sum their time
    # integrals, never their individual peaks or conditional averages.
    ticks = numa.get('memory_cycles', 0)
    paths = [(key[4:], dest[7:], path) for key, node in numa.items() if key.startswith('node')
             for dest, path in node.items() if dest.startswith('to_node')]
    occupied = sum(path['outstanding_read_cycles'] for _, _, path in paths) if ticks else 0
    remote = [p for src, dst, p in paths if src != dst and (p.get('reads') or p.get('writes'))]
    llc = roi.get('cache', {}).get('llc', {})
    llc_cfg = cfg.get('cache', {}).get('llc', {})
    occupancy = llc.get('occupancy', {})
    if occupancy:
        capacity = occupancy['capacity_lines']
        check(capacity > 0, 'invalid LLC capacity')
        row['llc_capacity_lines'] = capacity
        for phase in ('start', 'end'):
            valid, dirty, pte = [occupancy[f'{phase}_{kind}_lines'] for kind in ('valid', 'dirty', 'pte')]
            check(0 <= dirty <= valid <= capacity and 0 <= pte <= valid, 'invalid LLC occupancy')
            row[f'llc_{phase}_valid_lines'] = valid
            row[f'llc_{phase}_pct'] = round(100 * valid / capacity, 6)
    if observation:
        row['llc_sha256'] = observation['digest']
        if observation['during']:
            row['host_llc_samples'] = len(observation['during'])
            row['host_llc_overlapping_samples'] = sum(
                any(s['start_ns'] < int(r['end_ns']) and s['end_ns'] > int(r['start_ns']) for r in samples)
                for s in observation['during'])
        for moment in ('before', 'after'):
            snapshot = observation[moment]
            row[f'host_llc_{moment}_status'] = snapshot['status']
            row[f'host_llc_{moment}_bytes'] = ','.join(
                str(d['occupancy_bytes']) if d['occupancy_bytes'] is not None else '' for d in snapshot['domains'])
    if batch:
        row['batch_source'] = batch['source']
        row['batch_prior_pct'] = ','.join(map(str, batch['prior']))
        row['batch_weights'] = ','.join(f'{v:.6f}' for v in batch['weights'])
        if meta['workload'] == 'chase' and batch['misses_per_step']:
            row['chain_calibration_sha256'] = sha256(CALIBRATION)
        if meta['workload'] == 'lookup' and batch['misses_per_step']:
            row['lookup_calibration_sha256'] = sha256(LOOKUP)
        batch['effective'] = quotas
        (out / 'batch.json').write_text(json.dumps(batch, indent=2) + '\n')
    row.update(warmup_passes=passes, memory_state=state,
               memory_round=args.memory_round or '',
               warmup_policy=sim.get('warmup_policy', 'hash') if passes else '',
               warmup_seed=sim.get('warmup_seed', 0) if passes else '',
               background_interval_cycles=llc_cfg.get('background_interval_cycles', 0),
               background_seed=llc_cfg.get('background_seed', 0),
               background_attempts=llc.get('background_attempts', 0),
               background_evictions=llc.get('background_evictions', 0),
               latency_jitter_ns=cfg['numa'].get('latency_jitter_ns', ''),
               jitter_window_cycles=cfg['numa'].get('jitter_window_cycles', ''),
               jitter_seed=cfg['numa'].get('jitter_seed', ''),
               remote_min_extra_ps=min((p['min_extra_latency_ps'] for p in remote if 'min_extra_latency_ps' in p), default=''),
               remote_max_extra_ps=max((p['max_extra_latency_ps'] for p in remote if 'max_extra_latency_ps' in p), default=''),
               shared_page_tables=cfg['vmem'].get('shared_page_tables', False),
               retention_pct=default_pct if passes else '',
               core_retention_pct=','.join(map(str, quotas)) if passes else '',
               pte_retention_pct=sim.get('warmup_pte_retention_pct', default_pct) if passes else '',
               read_mlp=round(occupied / ticks, 6) if ticks else '',
               keep_recent=sim.get('warmup_keep_recent', False) if passes else '',
               probe_sha256=sha256(args.memory_probes) if estimates else '',
               first_cycle_error_pct=error(max(cycles), row['native_first_cycles']),
               later_cycle_error_pct=error(max(cycles), row['native_later_cycles']))
    if args.memory_round is not None and args.memory_round <= len(rounds):
        selected = rounds[args.memory_round - 1]['cycles']
        row.update(native_round_cycles=selected, round_cycle_error_pct=error(max(cycles), selected))
    for name, records in [('cores', per_core), ('rounds', rounds), ('summary', [row])]:
        with (out / (name + '.csv')).open('x', newline='') as stream:
            writer = csv.DictWriter(stream, fieldnames=list(records[0]))
            writer.writeheader()
            writer.writerows(records)
    print(out / 'summary.csv')


def parse_args(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('capture', type=Path)
    p.add_argument('native', type=Path)
    p.add_argument('--binary', type=Path, default=ROOT / 'bin/champsim')
    p.add_argument('--profile', type=Path, default=ROOT / 'configs/kunpeng.toml')
    p.add_argument('--numa', type=Path, default=ROOT / 'configs/kunpeng-numa.toml')
    p.add_argument('--coherence', type=Path, default=ROOT / 'configs/kunpeng-coherence.toml')
    p.add_argument('--timeout', type=int, default=300)
    p.add_argument('--livelock-period', type=int, help='allow longer IPC windows for dependent memory chains')
    p.add_argument('--memory-state', choices=['auto', 'first', 'repeated'], default='auto',
                   help='auto uses independent repeat probes for supported reads and first-pass replay otherwise')
    p.add_argument('--memory-probes', type=Path, default=MEMORY_PROBES, help='calibration CSV from memory_profile.py')
    p.add_argument('--memory-model', choices=['auto', 'adaptive', 'pressure', 'baseline'], default='auto',
                   help='adapt matching Kunpeng reads, or reproduce the pressure or baseline controls')
    p.add_argument('--memory-round', type=int, metavar='N',
                   help='use probe round N (2 or later) instead of the median repeated state')
    p.add_argument('--warmup-passes', type=int, metavar='N',
                   help='manual warmup with N complete passes, bypassing the automatic probe profile')
    p.add_argument('--set', dest='overrides', action='append', default=[], metavar='KEY=VALUE',
                   help='override a simulator setting in command-line order, preserving native placement')
    p.add_argument('-o', '--output', required=True, type=Path)
    return p.parse_args(argv)


if __name__ == '__main__':
    try:
        evaluate(parse_args())
    except (OSError, ValueError, KeyError, IndexError, TypeError, subprocess.SubprocessError) as exc:
        sys.exit(f'evaluation failed: {exc}')
