#!/usr/bin/env python3
"""Run a Linux cache-line ping-pong on one physical core pair at a time."""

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


def cpu_info(cpu):
    path = Path(f'/sys/devices/system/cpu/cpu{cpu}')
    node, = path.glob('node[0-9]*')
    topology = path / 'topology'
    siblings = []
    for part in (topology / 'thread_siblings_list').read_text().strip().split(','):
        first, _, last = part.partition('-')
        siblings.extend(range(int(first), int(last or first) + 1))
    if cpu not in siblings:
        raise ValueError(f'cannot identify thread siblings of CPU {cpu}')
    return dict(node=int(node.name[4:]), siblings=siblings,
                package=int((topology / 'physical_package_id').read_text()),
                core=int((topology / 'core_id').read_text()))


def select_pairs(requested, cpus):
    if requested is None:
        by_node = {}
        for cpu, info in sorted(cpus.items()):
            pair = by_node.setdefault(info['node'], [])
            if len(pair) < 2 and not set(info['siblings']).intersection(pair):
                pair.append(cpu)
        pairs = [by_node[node] for node in sorted(by_node)]
    else:
        pairs = [list(map(int, pair.split(':'))) for pair in requested.split(',')]

    if not 1 <= len(pairs) <= 16:
        raise ValueError('choose 1 to 16 CPU pairs')
    used = set()
    for node, pair in enumerate(pairs):
        if len(pair) != 2:
            raise ValueError(f'node {node} requires two physical cores')
        for cpu in pair:
            if cpu not in cpus or cpus[cpu]['node'] != node:
                raise ValueError(f'CPU {cpu} must be allowed on node {node}')
            if used.intersection(cpus[cpu]['siblings']):
                raise ValueError(f'CPU {cpu} reuses a physical core (same CPU or SMT sibling)')
            used.update(cpus[cpu]['siblings'])
    return pairs


def jobs(pairs):
    for i, (a, b) in enumerate(pairs):
        for j in range(i, len(pairs)):
            yield i, j, a, b if i == j else pairs[j][0]


def summarize(rows, count):
    groups = {}
    for row in rows:
        key = row['node_a'], row['node_b'], row['cpu_a'], row['cpu_b']
        groups.setdefault(key, []).append(row['elapsed_ns'] / (2 * row['rounds']))
    matrix = [[None] * count for _ in range(count)]
    summary = []
    for (i, j, a, b), values in groups.items():
        delay = median(values)
        if matrix[i][j] is not None or not 0.5 <= delay <= 1_000_000:
            raise ValueError(f'invalid or duplicate measurement for nodes {i} and {j}')
        matrix[i][j] = matrix[j][i] = str(int(delay + 0.5))
        summary.append(dict(node_a=i, node_b=j, cpu_a=a, cpu_b=b, samples=len(values), median_handoff_ns=delay))
    if any(None in row for row in matrix):
        raise ValueError('incomplete pair matrix')
    encoded = ';'.join(','.join(row) for row in matrix)
    return summary, f'[coherence]\nhandoff_ns = "{encoded}"\n'


def write_csv(path, rows):
    with path.open('x', newline='') as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def measure(args):
    os.nice(10)
    allowed = os.sched_getaffinity(0)
    cpus = {cpu: cpu_info(cpu) for cpu in sorted(allowed)}
    pairs = select_pairs(args.pairs, cpus)
    args.output.mkdir(mode=0o700)
    out = args.output.resolve()
    source = Path(__file__).with_name('pingpong.c').resolve()
    metadata = dict(utc=datetime.now(timezone.utc).isoformat(), kernel=platform.release(), arch=platform.machine(),
                    pairs=pairs, cpus={c: cpus[c] for pair in pairs for c in pair},
                    rounds=args.rounds, samples=args.samples, probe_sha256=hashlib.sha256(source.read_bytes()).hexdigest())
    (out / 'topology.json').write_text(json.dumps(metadata, indent=2) + '\n')

    deadline = time.monotonic() + args.timeout
    probe = out / 'pingpong'
    subprocess.run([args.cc, '-std=c11', '-O3', '-Wall', '-Wextra', '-pthread', source, '-o', probe],
                   env=dict(os.environ, TMPDIR=str(out)), check=True, timeout=args.timeout)
    rows = []
    for i, j, a, b in jobs(pairs):
        print(f'CPU {a} (node {i}) <-> CPU {b} (node {j})', flush=True)
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError('measurement deadline reached')
        cmd = [probe, *map(str, (a, i, b, j, args.rounds, args.samples))]
        lines = subprocess.run(cmd, check=True, text=True, stdout=subprocess.PIPE, timeout=remaining).stdout.splitlines()
        if len(lines) != args.samples:
            raise ValueError('incomplete sample group')
        for sample, line in enumerate(lines, 1):
            elapsed = int(line)
            if elapsed <= 0:
                raise ValueError('invalid sample duration')
            rows.append(dict(node_a=i, node_b=j, cpu_a=a, cpu_b=b, sample=sample, rounds=args.rounds,
                             elapsed_ns=elapsed, handoff_ns=elapsed / (2 * args.rounds)))
    summary, overlay = summarize(rows, len(pairs))
    write_csv(out / 'samples.csv', rows)
    write_csv(out / 'summary.csv', summary)
    (out / 'coherence.toml').write_text(overlay)
    print(out / 'coherence.toml')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('-o', '--output', type=Path, required=True, help='new directory with existing parent')
    parser.add_argument('--cc', default='cc')
    parser.add_argument('--pairs', help='two CPUs per node in node order, e.g. 0:2,64:66')
    parser.add_argument('--rounds', type=int, default=50000, help='round trips per sample')
    parser.add_argument('--samples', type=int, default=5)
    parser.add_argument('--timeout', type=int, default=60, help='total compilation and measurement timeout in seconds')
    args = parser.parse_args()
    if not (1000 <= args.rounds <= 500000 and 1 <= args.samples <= 15 and 1 <= args.timeout <= 180):
        parser.error('expected 1000..500000 rounds, 1..15 samples and 1..180 seconds')
    try:
        measure(args)
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(f'cache-line measurement failed: {exc}')
