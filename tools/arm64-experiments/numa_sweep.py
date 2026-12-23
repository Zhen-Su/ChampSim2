#!/usr/bin/env python3
"""Record per-process NUMA policies and replay Query or DEFLATE on the four-node profile."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tomllib

from compare import check, compare, native, verify_capture
from query_preparation import query_lines
from replay import replay, ROOT


def check_elf(capture, report):
    expected = (capture / 'SHA256SUMS').read_text().split()
    with (capture / 'query').open('rb') as stream:
        actual = hashlib.file_digest(stream, 'sha256').hexdigest()
    check(expected == [actual, 'query'] == report.read_text().split(), 'ELF digest mismatch')


def placement(text, cpu, node):
    fields = {}
    for line in text.splitlines():
        name, sep, value = line.partition(':')
        if sep:
            check(name not in fields, 'ambiguous numactl policy')
            fields[name] = value.strip()
    check(fields.get('policy') == 'bind' and fields.get('physcpubind') == str(cpu)
          and fields.get('membind') == str(node), 'unexpected CPU or memory binding')
    source = int(fields['cpubind'])
    check(0 <= source < 4, 'CPU node outside the four-node profile')
    return source


def measure(args, nodes, checksum, count):
    check(args.cpu in os.sched_getaffinity(0) and os.sysconf('SC_PAGE_SIZE') == 4096,
          'use a permitted CPU and 4 KiB pages')
    os.nice(10)
    out = args.output
    (out / 'SHA256SUMS').write_bytes((args.capture / 'SHA256SUMS').read_bytes())
    for node in nodes:
        policy = out / f'{node}.policy'
        report = out / f'{node}.csv'
        # Record the policy in the very process that will exec the measured ELF.
        with report.open('xb') as f:
            subprocess.run(['numactl', f'--physcpubind={args.cpu}', f'--membind={node}', 'sh', '-ec',
                            'numactl --show > "$1"; exec "$2"', '_', policy, args.capture / 'query'],
                           env=dict(os.environ, LC_ALL='C'), stdout=f, check=True, timeout=args.timeout)
        placement(policy.read_text(), args.cpu, node)
        native(report, checksum, count)
    check_elf(args.capture, out / 'SHA256SUMS')


def replay_prepared_query(args, cfg, samples, out, prime):
    """Install the data touched by prepare(), leaving code, predictors and page walks cold."""
    trace = args.capture / 'results/trace_vcpu0.champsim2.zst'
    result = out / f'prepared-{cfg.stem}.toml'
    cmd = [args.binary, '--config', cfg, '--set', f'cache.cpu0_l2c.prime_lines={prime}',
           '--trace-version', '2', '--no-repeat', '-w', '0', '--toml', result, '--', trace]
    with result.with_suffix('.log').open('xb') as log:
        subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=args.timeout)
    records = compare(args.capture, samples, [result])
    with (out / 'prepared.csv').open('x', newline='') as f:
        csv.writer(f).writerows(records)


def normalize(rows, anchor_local=False):
    # Normalize within the same cache state. A subset of nodes may omit
    # the local baseline, in which case no relative comparison is justified.
    local = {row['phase']: row for row in rows if row['memory_node'] == row['cpu_node']}
    if anchor_local:
        bindings = {(r['workload'], r['native_cpu'], r['cpu_node'], int(r['native_samples'])) for r in rows}
        check(len(bindings) == 1 and int(rows[0]['native_samples']) == 7, 'expected one CPU and seven samples per node')
        nodes = {r['memory_node'] for r in rows}
        phases = {r['phase'] for r in rows}
        check(len(nodes) > 1 and local.keys() == phases, 'expected local and remote samples for each phase')
        pairs = {(r['memory_node'], r['phase']) for r in rows}
        check(len(pairs) == len(rows) == len(nodes) * len(phases), 'duplicate or incomplete node/phase results')
        check(len({(r['memory_node'], int(r['native_cycles'])) for r in rows}) == len(nodes),
              'PMU baseline changed between phases')
        check(all(int(r['native_cycles']) > 0 and int(r['sim_cycles']) > 0 for r in rows), 'expected positive cycles')
    for row in rows:
        base = local.get(row['phase'])
        if base is None:
            row.update(native_slowdown_pct='', sim_slowdown_pct='', slowdown_error_pp='')
            continue
        hw = 100 * (int(row['native_cycles']) / int(base['native_cycles']) - 1)
        sim = 100 * (int(row['sim_cycles']) / int(base['sim_cycles']) - 1)
        row.update(native_slowdown_pct=round(hw, 6), sim_slowdown_pct=round(sim, 6),
                   slowdown_error_pp=round(sim - hw, 6))
        if anchor_local:
            row.update(anchored_cycles='', anchored_error_pct='')
            if row is not base:
                # Scale by the unrounded simulated ratio. Remote PMU cycles only score the prediction.
                denominator = int(base['sim_cycles'])
                cycles = (int(base['native_cycles']) * int(row['sim_cycles']) + denominator // 2) // denominator
                row.update(anchored_cycles=cycles, anchored_error_pct=round(100 * (cycles / int(row['native_cycles']) - 1), 6))


def verify_samples(args, nodes, checksum, count):
    check_elf(args.capture, args.samples / 'SHA256SUMS')
    source = None
    medians = {}
    for node in nodes:
        current = placement((args.samples / f'{node}.policy').read_text(), args.cpu, node)
        check(source in (None, current), 'CPU node changed between samples')
        source = current
        medians[node] = native(args.samples / f'{node}.csv', checksum, count)[1]
    if args.anchor_local:
        check(source in nodes and len(nodes) > 1, '--anchor-local requires the local node and at least one remote node')
    return source, medians


def compare_nodes(args, nodes, checksum, count, workload):
    source, medians = verify_samples(args, nodes, checksum, count)
    config = args.profile.read_text() + '\n' + (ROOT / 'configs/kunpeng-numa.toml').read_text()
    phases = [('cold', 'cold'), ('warm', 'warm')]
    prime = None
    line_count = 0
    if not args.no_prepared:
        if workload == 'query':
            prime = (args.output / 'prime-lines.txt').resolve()
            line_count = query_lines(args.capture, count, prime)
            phases.append(('prepared', 'prepared'))
        else:
            # DEFLATE prepare() actually runs query() before enabling the PMU.
            # Use the already verified full pass and record its provenance.
            phases.append(('prepared', 'warm'))
    rows = []
    for node in nodes:
        report = args.samples / f'{node}.csv'
        cfg = args.output / f'n{node}.toml'
        cfg.write_text(config + f'\ncpu_to_node="{source}"\nmemory_policy="fixed"\nfixed_node={node}\n')
        out = args.output / f'node{node}'
        replay(argparse.Namespace(capture=args.capture, native_csv=report, output=out,
                                  config=[cfg], binary=args.binary, timeout=args.timeout))
        if prime is not None:
            replay_prepared_query(args, cfg, report, out, prime)
        for phase, origin in phases:
            with (out / f'{origin}.csv').open(newline='') as f:
                hw, sim = csv.DictReader(f)
            check(int(hw['cycles']) == medians[node], 'replay PMU cycles differ from the verified sample set')
            result = tomllib.loads((out / f'{origin}-n{node}.toml').read_text())
            actual = result['config']['cache']['cpu0_l2c'].get('prime_lines', '')
            check(actual == (str(prime) if origin == 'prepared' else ''), 'unexpected L2 initial state')
            numa = result['config']['numa']
            check(numa['enabled'] and str(numa['cpu_to_node']) == str(source)
                  and numa['memory_policy'] == 'fixed' and numa['fixed_node'] == node, 'unexpected routing')
            stats = result['phase']['simulation']['roi']['numa']
            local, remote = stats['local_requests'], stats['remote_requests']
            check((remote if source == node else local) == 0, 'traffic routed to wrong node')
            rows.append(dict(workload=workload, phase=phase, native_cpu=args.cpu, cpu_node=source,
                             memory_node=node, native_samples=7, native_cycles=hw['cycles'], sim_cycles=sim['cycles'],
                             native_ipc=hw['ipc'], sim_ipc=sim['ipc'], ipc_error_pct=sim['ipc_error_pct'],
                             native_mpki=hw['l1d_read_mpki'], sim_mpki=sim['l1d_read_mpki'],
                             local_requests=local, remote_requests=remote,
                             state_source='prepare_l2' if origin == 'prepared' else origin,
                             prime_lines=line_count if origin == 'prepared' else 0))
    normalize(rows, anchor_local=args.anchor_local)
    with (args.output / 'summary.csv').open('x', newline='') as f:
        writer = csv.DictWriter(f, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def run(args):
    check(not args.anchor_local or args.samples, '--anchor-local requires --samples')
    args.capture = args.capture.resolve()
    nodes = [int(n) for n in args.nodes.split(',')]
    check(len(set(nodes)) == len(nodes) and all(0 <= n < 4 for n in nodes), 'choose distinct nodes 0..3')
    check(args.cpu >= 0 and args.timeout > 0, 'invalid CPU or timeout')
    meta = json.loads((args.capture / 'capture.json').read_text())
    check(meta['workload'] in ('query', 'deflate') and meta['kernel_page_bytes'] == 4096,
          'expected a 4 KiB Query or DEFLATE capture')
    check_elf(args.capture, args.capture / 'SHA256SUMS')
    checksum, count = verify_capture(args.capture)
    args.output.mkdir(parents=True, exist_ok=False)
    if args.samples:
        compare_nodes(args, nodes, checksum, count, meta['workload'])
    else:
        measure(args, nodes, checksum, count)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    parser.add_argument('--cpu', type=int, required=True, help='native logical CPU number')
    parser.add_argument('--nodes', default='0,1,2,3', help='comma-separated memory nodes')
    parser.add_argument('--samples', type=Path, help='replay this native sample directory instead of measuring')
    parser.add_argument('--anchor-local', action='store_true',
                        help='estimate remote cycles from the same CPU local PMU median and simulated remote/local ratio')
    parser.add_argument('--binary', type=Path, default=ROOT / 'bin/champsim')
    parser.add_argument('--profile', type=Path, default=ROOT / 'configs/kunpeng.toml',
                        help='single-core base configuration without NUMA overrides')
    parser.add_argument('--no-prepared', action='store_true', help='only run cold and full-trace warm controls')
    parser.add_argument('--timeout', type=int, default=300, help='seconds per process')
    parser.add_argument('-o', '--output', type=Path, required=True)
    try:
        run(parser.parse_args())
    except (ValueError, KeyError, OSError, TypeError, subprocess.SubprocessError) as exc:
        parser.exit(1, f'NUMA comparison failed: {exc}\n')
