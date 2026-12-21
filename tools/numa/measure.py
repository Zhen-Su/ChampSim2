#!/usr/bin/env python3
"""Measure one Linux CPU / memory-node pair at a time. No root or libnuma required."""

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
    """Parse a Linux cpulist, including an empty CPU set on a memory-only node."""
    result = []
    for item in value.strip().split(',') if value.strip() else []:
        first, _, last = item.partition('-')
        if not first.isdecimal() or not (last or item).isdecimal():
            raise ValueError(f'invalid CPU/node list: {value}')
        low, high = int(first), int(last or first)
        if not low <= high < 1048576:
            raise ValueError(f'out-of-range CPU/node list: {value}')
        result.extend(range(low, high + 1))
    if len(result) != len(set(result)):
        raise ValueError(f'repeated CPU/node ID: {value}')
    return result


def topology():
    root = Path('/sys/devices/system/node')
    fields = dict(line.split(':', 1) for line in Path('/proc/self/status').read_text().splitlines() if ':' in line)
    allowed = set(os.sched_getaffinity(0))
    memory = set(ids(fields['Mems_allowed_list'])) & set(ids((root / 'has_memory').read_text()))
    nodes = {}
    for node in ids((root / 'online').read_text()):
        path = root / f'node{node}'
        cpus = ids((path / 'cpulist').read_text())
        nodes[node] = dict(cpus=cpus, allowed_cpus=sorted(allowed.intersection(cpus)),
                           memory_allowed=node in memory, distance=list(map(int, (path / 'distance').read_text().split())))
    return nodes


def choose(nodes, cpus, targets):
    sources = {cpu: n for n, node in nodes.items() for cpu in node['allowed_cpus']}
    memory = [n for n, node in nodes.items() if node['memory_allowed']]
    if cpus is None:
        cpus = [node['allowed_cpus'][0] for node in nodes.values() if node['allowed_cpus']]
    if targets is None:
        targets = memory
    if not 1 <= len(cpus) <= 16 or not set(cpus) <= sources.keys():
        raise ValueError('choose 1 to 16 allowed CPUs with --cpus')
    if not 1 <= len(targets) <= 16 or not set(targets) <= set(memory):
        raise ValueError('choose 1 to 16 allowed memory nodes with --nodes')
    return [(cpu, sources[cpu], target, next(iter(nodes[target]['allowed_cpus']), -1))
            for cpu in cpus for target in targets]


def summarize(rows):
    pairs = {}
    for row in rows:
        key = row['cpu'], row['cpu_node'], row['memory_node']
        pairs.setdefault(key, []).append(row)
    latency = {key: median(r['latency_ns'] for r in group) for key, group in pairs.items()}
    for (cpu, source, target), group in pairs.items():
        ns = latency[cpu, source, target]
        local = latency.get((cpu, source, source))
        yield dict(cpu=cpu, cpu_node=source, memory_node=target, samples=len(group),
                   latency_ns=round(ns, 3), delta_ns='' if local is None else round(ns - local, 3),
                   read_gb_s=round(median(r['read_gb_s'] for r in group), 4))


def write_csv(path, rows):
    with path.open('x', newline='') as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def measure(args):
    os.nice(10)
    nodes = topology()
    pairs = choose(nodes, args.cpus, args.nodes)
    args.output.mkdir()
    out = args.output.resolve()
    probe = out / 'probe'
    source_file = Path(__file__).with_name('probe.c').resolve()
    metadata = dict(utc=datetime.now(timezone.utc).isoformat(), arch=platform.machine(), kernel=platform.release(),
                    page_bytes=os.sysconf('SC_PAGE_SIZE'), nodes=nodes, mib=args.mib, samples=args.samples,
                    pairs=[p[:3] for p in pairs], probe_sha256=hashlib.sha256(source_file.read_bytes()).hexdigest())
    (out / 'topology.json').write_text(json.dumps(metadata, indent=2) + '\n')

    deadline = time.monotonic() + args.timeout
    subprocess.run([args.cc, '-O3', '-Wall', '-Wextra', '-std=c11', source_file, '-o', probe],
                   env=dict(os.environ, TMPDIR=str(out)), check=True, timeout=args.timeout)
    rows = []
    for cpu, node, target, touch in pairs:
        print(f'CPU {cpu} (node {node}) -> memory node {target}', flush=True)
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError('measurement deadline reached')
        cmd = [probe, *map(str, (cpu, node, target, touch, args.mib, args.samples))]
        lines = subprocess.run(cmd, check=True, text=True, stdout=subprocess.PIPE, timeout=remaining).stdout.splitlines()
        if len(lines) != args.samples:
            raise ValueError('incomplete sample group')
        for i, line in enumerate(lines, 1):
            method, rest = line.split(',', 1)
            pages, steps, chase, size, scan, checksum = map(int, rest.split(','))
            if (pages * metadata['page_bytes'] != size or steps * 128 != size or size != args.mib * 1048576
                    or min(chase, scan) <= 0):
                raise ValueError('invalid sample')
            rows.append(dict(cpu=cpu, cpu_node=node, memory_node=target, placement=method, sample=i,
                             verified_pages=pages, dependent_loads=steps, chase_ns=chase, read_bytes=size,
                             read_ns=scan, checksum=checksum, latency_ns=chase / steps, read_gb_s=size / scan))
    write_csv(out / 'samples.csv', rows)
    write_csv(out / 'summary.csv', list(summarize(rows)))
    print(out / 'summary.csv')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('-o', '--output', type=Path, required=True, help='new directory with existing parent')
    parser.add_argument('--cc', default='cc')
    parser.add_argument('--cpus', type=ids, help='CPU list, default one allowed CPU per accessible node')
    parser.add_argument('--nodes', type=ids, help='memory node list, default all allowed nodes with memory')
    parser.add_argument('--mib', type=int, default=128, help='buffer size in MiB (8 to 512)')
    parser.add_argument('--samples', type=int, default=3, help='samples per pair (1 to 9)')
    parser.add_argument('--timeout', type=int, default=180, help='total compile and run timeout in seconds (1 to 600)')
    args = parser.parse_args()
    if not (8 <= args.mib <= 512 and 1 <= args.samples <= 9 and 1 <= args.timeout <= 600):
        parser.error('expected 8..512 MiB, 1..9 samples and 1..600 seconds')
    try:
        measure(args)
    except (OSError, ValueError, subprocess.SubprocessError) as e:
        sys.exit(f'NUMA measurement failed: {e}')


if __name__ == '__main__':
    main()
