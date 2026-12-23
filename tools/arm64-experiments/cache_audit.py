#!/usr/bin/env python3
"""Audit L1D load accounting against a single-core PMU baseline.

l1d_read_mpki retains compare.py's original definition. On the simulator
that includes all missed loads, including misses merged into earlier requests.
Subtracting merges counts new load misses. Completed fills can differ from
either metric at ROI boundaries and when other request types share an MSHR.
None of these is guaranteed to match the hardware PMU event.
"""

import argparse
import csv
from pathlib import Path
import sys
import tomllib

from compare import check, native, simulation, verify_capture


LOADS = ('load_miss', 'load_miss_merge', 'load_miss_unmerged', 'load_fill')
PREFETCHER = ('requested', 'issued', 'useful', 'useless', 'fill')
PREFETCH_ACCESSES = ('hit', 'miss', 'miss_merge', 'fill')
FIELDS = (
    'source', 'instructions', 'cycles', 'ipc', 'ipc_error_pct', 'branch_mpki', 'l1d_read_mpki', 'checksum',
    'warm', 'ipc_abs_diff', 'load_hit', *LOADS, *(key + '_mpki' for key in LOADS),
    'load_miss_mpki_error_pct', 'load_miss_mpki_abs_diff',
    'load_miss_unmerged_mpki_error_pct', 'load_miss_unmerged_mpki_abs_diff',
    *('prefetch_' + key for key in PREFETCHER),
    *('prefetch_access_' + key for key in PREFETCH_ACCESSES),
)


def errors(row, key, baseline):
    """Signed percentage error and unsigned difference in the original unit."""
    if baseline is not None:
        row[key + '_abs_diff'] = abs(row[key] - baseline)
        if baseline != 0:
            row[key + '_error_pct'] = 100 * (row[key] / baseline - 1)


def optional_event_check(path):
    # native() handles an unavailable PMU event as seven empty fields.
    # Check every sample, not just the median, before computing differences.
    with path.open(newline='') as stream:
        rows = list(csv.DictReader(stream))
    for key in ('branch_misses', 'l1d_read_misses'):
        check(all(row.get(key) is not None for row in rows), f'missing {key} field')
        values = [row[key] for row in rows if row[key] != '']
        check(not values or len(values) == len(rows), f'partial PMU event: {key}')
        check(all(int(value) >= 0 for value in values), f'negative PMU event: {key}')


def load_counters(path):
    with path.open('rb') as stream:
        cache = tomllib.load(stream)['phase']['simulation']['roi']['cache']['cpu0_l1d']
    access = cache['cpu0']

    def count(table, key):
        value = table[key]
        check(type(value) is int and value >= 0, f'{path}: invalid counter {key}')
        return value

    stats = {key: count(access, key) for key in ('load_hit', 'load_miss', 'load_miss_merge', 'load_fill')}
    check(stats['load_miss_merge'] <= stats['load_miss'], f'{path}: more merged misses than load misses')
    stats['load_miss_unmerged'] = stats['load_miss'] - stats['load_miss_merge']
    # Prefetcher outcomes and accesses tagged PREFETCH use separate counters.
    for key in PREFETCHER:
        stats['prefetch_' + key] = count(cache['prefetch'], key)
    for key in PREFETCH_ACCESSES:
        stats['prefetch_access_' + key] = count(access, 'prefetch_' + key)
    return stats


def audit(directory, pmu, simulations, warm=False):
    checksum, n = verify_capture(directory)
    optional_event_check(pmu)
    base = native(pmu, checksum, n)
    check(bool(simulations), 'expected at least one simulation')
    check(len({'native', *(p.stem for p in simulations)}) == len(simulations) + 1, 'use distinct statistics filenames')

    def summary(label, sample):
        instructions, cycles, ipc, branch, l1d = sample
        row = dict(source=label, instructions=instructions, cycles=cycles, ipc=ipc,
                   branch_mpki=branch, l1d_read_mpki=l1d, checksum=checksum)
        errors(row, 'ipc', base[2])
        return row

    rows = [summary('native', base)]
    for path in simulations:
        row = summary(path.stem, simulation(path, n, warm))
        row['warm'] = int(warm)
        row.update(load_counters(path))
        for key in LOADS:
            row[key + '_mpki'] = row[key] * 1000 / n
        errors(row, 'load_miss_mpki', base[4])
        errors(row, 'load_miss_unmerged_mpki', base[4])
        rows.append(row)

    def format_value(value):
        if value is None:
            return ''
        return f'{value:.6f}' if isinstance(value, float) else value

    return [{key: format_value(row.get(key)) for key in FIELDS} for row in rows]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('capture', type=Path)
    parser.add_argument('native_csv', type=Path)
    parser.add_argument('statistics', type=Path, nargs='+', help='single-core TOML reports with distinct filenames')
    parser.add_argument('--warm', action='store_true', help='expect one full trace copy for warmup')
    parser.add_argument('-o', '--output', type=Path, help='create a new CSV (default stdout)')
    args = parser.parse_args()
    try:
        rows = audit(args.capture, args.native_csv, args.statistics, args.warm)
        if args.output:
            with args.output.open('x', newline='') as stream:
                write(rows, stream)
        else:
            write(rows, sys.stdout)
    except (OSError, ValueError, TypeError, KeyError, OverflowError) as error:
        parser.exit(1, f'cache audit failed: {error}\n')


def write(rows, stream):
    writer = csv.DictWriter(stream, fieldnames=FIELDS)
    writer.writeheader()
    writer.writerows(rows)


if __name__ == '__main__':
    main()
