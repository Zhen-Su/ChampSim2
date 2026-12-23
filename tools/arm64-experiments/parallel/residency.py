#!/usr/bin/env python3
"""Estimate repeat-run settings from independent parallel -DCHAMPSIM_PMU_LL probes."""

import argparse
import csv
from pathlib import Path
from statistics import median
import sys


def require(ok, message):
    if not ok:
        raise ValueError(message)


def probe(path):
    with path.open(newline='') as stream:
        rows = list(csv.DictReader(stream))
    samples = sorted({int(r['sample']) for r in rows})
    workers = sorted({int(r['worker']) for r in rows})
    require(3 <= len(samples) <= 15 and samples == list(range(len(samples))), 'expected 3..15 complete samples')
    require(workers in ([0], [0, 1]), 'expected one or two workers')
    require(len(rows) == len(samples) * len(workers), 'incomplete or duplicated sample')
    data = {(int(r['sample']), int(r['worker'])): r for r in rows}
    require(len(data) == len(rows), 'duplicate worker')
    first = data[0, 0]
    workload = first['workload']
    require(workload in ('lookup', 'chase'), 'expected a read-only reference')
    keys = ('workload', 'kib', 'steps', 'memory_cpu', 'memory_node')
    for r in rows:
        w = int(r['worker'])
        require(all(r[k] == first[k] for k in keys), 'probe parameters changed')
        require(all(r[k] == data[0, w][k] for k in ('cpu', 'cpu_node', 'checksum')), 'CPU or checksum changed')
        require(int(r['ll_read_misses']) >= 0 and int(r['cycles']) > 0 and int(r['steps']) > 0, 'invalid PMU counters')
    require(len({data[0, w]['cpu'] for w in workers}) == len(workers), 'duplicate CPU')
    placement = tuple(int(data[0, w]['cpu_node']) for w in workers)
    misses = [sum(int(data[i, w]['ll_read_misses']) for w in workers) for i in samples]
    require(misses[0] > 0, 'first sample has no last-level read misses')
    # An effective residency proxy, not the hardware cache hit rate.
    reduction = 100 * (1 - median(misses[1:]) / misses[0])
    costs = [max(int(data[i, w]['cycles']) for w in workers) / int(first['steps']) for i in samples[1:]]
    return (workload, int(first['kib']), placement, int(first['memory_node'])), reduction, costs


def settings(paths, hit_overhead=None):
    require(len(set(p.resolve() for p in paths)) == len(paths) > 0, 'expected distinct input files')
    keys, reductions, costs = zip(*(probe(p) for p in paths))
    require(len(set(keys)) == 1, 'use one workload, footprint and node placement')
    retained = max(0, min(100, round(median(reductions))))
    result = [f'sim.warmup_retention_pct={retained}']
    if hit_overhead is not None:
        require(keys[0][0] == 'chase' and hit_overhead >= 0, 'hit calibration requires a dependent chase and nonnegative overhead')
        # With the current cache builder, latency is divided equally between
        # tag lookup (the part seen on a hit) and fill. Do not fit DRAM misses.
        hit = round(median(v for group in costs for v in group)) - hit_overhead
        require(hit > 0, 'chain too short for the specified overhead')
        result.append(f'cache.llc.latency={2 * hit}')
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('samples', nargs='+', type=Path, help='CSV files from separate calibration runs')
    parser.add_argument('--hit-overhead', type=int, help='only for a cache-resident chase, cycles outside the LLC tag lookup')
    args = parser.parse_args()
    try:
        for setting in settings(args.samples, args.hit_overhead):
            print(setting)
    except (OSError, ValueError, TypeError, KeyError, csv.Error) as exc:
        sys.exit(f'calibration failed: {exc}')
