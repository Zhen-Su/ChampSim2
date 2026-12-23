#!/usr/bin/env python3
"""Bounded, sequential Linux memory and paired cache-line bandwidth sweeps."""

import argparse
import csv
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
from statistics import median
import subprocess
import sys
import time


def ids(value):
    result = []
    for item in value.strip().split(','):
        first, _, last = item.partition('-')
        if not first.isdecimal() or not (last or item).isdecimal():
            raise ValueError(f'invalid list: {value}')
        low, high = int(first), int(last or first)
        if not low <= high < 1048576:
            raise ValueError(f'invalid range: {value}')
        result.extend(range(low, high + 1))
    if len(result) != len(set(result)):
        raise ValueError(f'duplicate ID in {value}')
    return result


def cpu_info(cpu):
    path = Path(f'/sys/devices/system/cpu/cpu{cpu}')
    node, = path.glob('node[0-9]*')
    topo = path / 'topology'
    return dict(node=int(node.name[4:]), siblings=ids((topo / 'thread_siblings_list').read_text()),
                package=int((topo / 'physical_package_id').read_text()), core=int((topo / 'core_id').read_text()))


def plan(cpus, peers, levels, mode, limit, info, allowed_nodes):
    max_sources = 16 if mode == 'memory' else 8
    if not 1 <= len(cpus) <= max_sources or len(peers) > 8:
        raise ValueError(f'supply 1..{max_sources} source CPUs and up to 8 peers')
    if not levels or levels != sorted(set(levels)) or not 1 <= levels[0] <= levels[-1] <= len(cpus):
        raise ValueError('--threads must be increasing and fit the source CPU list')
    if mode != 'memory' and len(peers) < levels[-1]:
        raise ValueError('supply one --peers CPU per concurrent pair')
    if levels[-1] * (1 if mode == 'memory' else 2) > limit:
        raise ValueError('requested concurrency exceeds --max-workers')
    used = set()
    for group in (cpus, peers):
        for cpu in group:
            if cpu not in info or cpu not in info[cpu]['siblings']:
                raise ValueError(f'CPU {cpu} is unavailable')
            if used.intersection(info[cpu]['siblings']):
                raise ValueError(f'CPU {cpu} reuses a physical core or SMT sibling')
            used.update(info[cpu]['siblings'])
        if len({info[c]['node'] for c in group}) > 1:
            raise ValueError('each CPU group must belong to a single NUMA node')
    source = info[cpus[0]]['node']
    target = info[peers[0]]['node'] if peers else source
    if source not in allowed_nodes or (mode != 'c2c' and target not in allowed_nodes):
        raise ValueError('memory node outside the allowed set')
    cases = []
    if mode != 'c2c':
        cases.append(('read', source, source, cpus[0]))
        if source != target:
            cases.append(('read', source, target, peers[0]))
    if mode != 'memory':
        cases.append(('c2c', source, target, cpus[0]))
    return [(kind, src, dst, touch, n) for kind, src, dst, touch in cases for n in levels]


def parse_output(lines, case, args, page_size):
    kind, source, target, touch, n = case
    pairs = kind == 'c2c'
    if len(lines) != args.samples:
        raise ValueError('incomplete sample group')
    for sample, line in enumerate(lines, 1):
        method, numbers = line.split(',', 1)
        pages, size, elapsed, overlap, checksum = map(int, numbers.split(','))
        expected = n * 16384 * 2 * args.rounds if pairs else args.mib << 20
        mapped = n * (16384 + 128) if pairs else expected
        if (method not in ('mbind', 'first_touch') or pages != (mapped + page_size - 1) // page_size
                or size != expected or not 0 <= overlap <= elapsed or min(elapsed, checksum) <= 0):
            raise ValueError('invalid probe output')
        yield dict(kind=kind, source_node=source, target_node=target, count=n, workers=n * (2 if pairs else 1),
                   cpus=','.join(map(str, args.cpus[:n])), peers=','.join(map(str, args.peers[:n])) if pairs else '',
                   home_node=source if pairs else target, touch_cpu=touch, placement=method, verified_pages=pages,
                   sample=sample, payload_bytes=size, elapsed_ns=elapsed, concurrent_ns=overlap, checksum=checksum,
                   payload_mbps=size * 1000 / elapsed, overlap_pct=100 * overlap / elapsed)


def summarize(rows):
    groups = {}
    for row in rows:
        key = row['kind'], row['source_node'], row['target_node'], row['count']
        groups.setdefault(key, []).append(row)
    summary = []
    paths = {}
    for (kind, src, dst, count), group in sorted(groups.items()):
        rates = [r['payload_mbps'] for r in group]
        rate = median(rates)
        overlap = median(r['overlap_pct'] for r in group)
        row = dict(kind=kind, source_node=src, target_node=dst, count=count, samples=len(group),
                   median_mbps=round(rate, 2), min_mbps=round(min(rates), 2), max_mbps=round(max(rates), 2),
                   mad_pct=round(100 * median(abs(v - rate) for v in rates) / rate, 2),
                   overlap_pct=round(overlap, 2))
        summary.append(row)
        paths.setdefault((kind, src, dst), []).append(row)

    recommendations = []
    for (kind, src, dst), curve in paths.items():
        best = max(curve, key=lambda row: row['median_mbps'])
        top = best['median_mbps']
        tail = curve[-3:]
        if len(tail) < 3 or min(r['samples'] for r in tail) < 3:
            status = 'insufficient'
        elif any(r['mad_pct'] > 10 or r['overlap_pct'] < 70 for r in tail):
            status = 'unstable'
        elif all(r['median_mbps'] >= 0.9 * top for r in tail):
            status = 'plateau'
        else:
            status = 'not_reached'
        # The NUMA overlay bypasses local transfers. C2C counts payload in
        # both directions, sharing one link only within the same node.
        option = 'coherence.bandwidth_mbps' if kind == 'c2c' else ('numa.bandwidth_mbps' if src != dst else '')
        sweep = max(1, round(top / (2 if kind == 'c2c' and src != dst else 1))) if option else ''
        recommendations.append(dict(kind=kind, source_node=src, target_node=dst, best_count=best['count'],
                                    observed_mbps=top, status=status, knob=option, sweep_mbps=sweep,
                                    suggested_mbps=sweep if status == 'plateau' else ''))
    return summary, recommendations


def write_csv(file, rows):
    with file.open('x', newline='') as f:
        writer = csv.DictWriter(f, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def measure(args):
    os.nice(10)
    allowed = os.sched_getaffinity(0)
    info = {c: cpu_info(c) for c in args.cpus + args.peers if c in allowed}
    memlist, = (line.split(':')[1] for line in Path('/proc/self/status').read_text().splitlines()
                if line.startswith('Mems_allowed_list:'))
    allowed_nodes = set(ids(memlist)) & set(ids(Path('/sys/devices/system/node/has_memory').read_text()))
    cases = plan(args.cpus, args.peers, args.threads, args.mode, args.max_workers, info, allowed_nodes)
    args.output.mkdir(mode=0o700)
    out = args.output.resolve()
    code = Path(__file__).with_name('probe.c').resolve()
    probe = out / 'probe'
    page = os.sysconf('SC_PAGE_SIZE')
    metadata = dict(utc=datetime.now(timezone.utc).isoformat(), kernel=platform.release(), arch=platform.machine(),
                    page_bytes=page, cpu_info=info, cpus=args.cpus, peers=args.peers, threads=args.threads,
                    mode=args.mode, mib=args.mib, samples=args.samples, rounds=args.rounds, max_workers=args.max_workers,
                    timeout=args.timeout, probe_sha256=hashlib.sha256(code.read_bytes()).hexdigest())
    (out / 'topology.json').write_text(json.dumps(metadata, indent=2) + '\n')
    deadline = time.monotonic() + args.timeout
    subprocess.run([args.cc, '-O3', '-Wall', '-Wextra', '-std=c11', '-pthread', code, '-o', probe],
                   check=True, env=dict(os.environ, TMPDIR=str(out)), timeout=args.timeout)

    rows = []
    for case in cases:
        kind, src, dst, touch, n = case
        print(f'{kind} nodes {src}/{dst}, {n} {"pairs" if kind == "c2c" else "readers"}', flush=True)
        params = [src, dst, touch, args.mib, args.samples, args.rounds if kind == 'c2c' else 0, n, *args.cpus[:n]]
        if kind == 'c2c':
            params.extend(args.peers[:n])
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError('measurement deadline reached')
        run = subprocess.run([probe, *map(str, params)], text=True, check=True, stdout=subprocess.PIPE, timeout=remaining)
        rows.extend(parse_output(run.stdout.splitlines(), case, args, page))
    summary, recommendations = summarize(rows)
    write_csv(out / 'samples.csv', rows)
    write_csv(out / 'summary.csv', summary)
    write_csv(out / 'recommendations.csv', recommendations)
    print(out / 'recommendations.csv')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('-o', '--output', type=Path, required=True, help='new output directory')
    parser.add_argument('--cc', default='cc')
    parser.add_argument('--cpus', type=ids, required=True, help='source physical CPUs on one node')
    parser.add_argument('--peers', type=ids, default=[], help='distinct peer physical CPUs on one node')
    parser.add_argument('--mode', choices=('all', 'memory', 'c2c'), default='all')
    parser.add_argument('--threads', type=ids, default=[1, 2, 4], help='reader or pair counts')
    parser.add_argument('--max-workers', type=int, default=8, help='limit on concurrent measurement threads (1..16)')
    parser.add_argument('--mib', type=int, default=256, help='total read buffer per test in MiB (8..512)')
    parser.add_argument('--samples', type=int, default=5, help='samples per level (1..9)')
    parser.add_argument('--rounds', type=int, default=1024, help='batch round trips per C2C sample (64..8192)')
    parser.add_argument('--timeout', type=int, default=90, help='overall timeout in seconds (1..300)')
    args = parser.parse_args()
    if not (1 <= args.max_workers <= 16 and 8 <= args.mib <= 512 and 1 <= args.samples <= 9
            and 64 <= args.rounds <= 8192 and 1 <= args.timeout <= 300):
        parser.error('check --max-workers, --mib, --samples, --rounds and --timeout against --help')
    try:
        measure(args)
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(f'bandwidth measurement failed: {exc}')


if __name__ == '__main__':
    main()
