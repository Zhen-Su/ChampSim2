#!/usr/bin/env python3
"""Compare a Linux guest capture with seven native PMU runs and single-pass replays."""

import argparse
import csv
import hashlib
import json
from pathlib import Path
import re
from statistics import median
import sys
import tomllib


def check(condition, message):
    if not condition:
        raise ValueError(message)


def verify_capture(directory):
    result = directory / 'results'
    manifest = json.loads((result / 'manifest.json').read_text())
    check(manifest['trace_version'] == 2 and manifest['capture_log'], 'expected verified v2 capture')
    segment, = manifest['segments']
    n = segment['written_records']
    check(n > 0 and segment['user'] == segment['raw_records'] == n and not segment['kernel'],
          'expected one complete user-only window')
    check(not segment['decode_failures'] and not segment['unresolved_branches'],
          'incomplete instruction or branch metadata')
    check(segment['output'] == 'trace_vcpu0.champsim2.zst', 'expected a vCPU 0 capture')
    with (result / segment['output']).open('rb') as stream:
        check(hashlib.file_digest(stream, 'sha256').hexdigest() == segment['output_sha256'],
              'converted trace digest mismatch')
    checksum, = re.findall(r'guest checksum=(\d+)', (directory / 'console.log').read_text(errors='replace'))
    return int(checksum), n


def native(path, checksum, n):
    with path.open(newline='') as stream:
        rows = list(csv.DictReader(stream))
    check([int(row['sample']) for row in rows] == list(range(7)), 'expected all seven samples')
    for row in rows:
        check(int(row['checksum']) == checksum, 'native and guest checksums differ')
        check(int(row['cycles']) > 0 and int(row['instructions']) > 0, 'invalid PMU sample')
        # The ioctl and marker boundaries differ. Tolerate a small fixed
        # instruction delta and report the actual counts alongside IPC.
        check(abs(n - int(row['instructions'])) <= 128, 'PMU and trace instruction counts differ by more than 128')

    def mpki(key):
        if all(row[key] == '' for row in rows):
            return None
        return median(1000 * int(row[key]) / int(row['instructions']) for row in rows)

    return (median(int(row['instructions']) for row in rows), median(int(row['cycles']) for row in rows),
            median(int(row['instructions']) / int(row['cycles']) for row in rows),
            mpki('branch_misses'), mpki('l1d_read_misses'))


def simulation(path, n, warm):
    with path.open('rb') as stream:
        stats = tomllib.load(stream)
    meta = stats['meta']
    check(meta['no_repeat'] and meta['trace_reopens']['cpu0'] == 0 and
          meta['num_cpus'] == 1 and meta['warmup_instructions'] == (n if warm else 0) and meta['trace_version'] == 2,
          f'{path}: expected one v2 pass, single core and the specified warmup')
    roi = stats['phase']['simulation']['roi']
    core = roi['core']['cpu0']
    arm = core['aarch64']
    check(core['instructions'] == arm['opcode_records'] == arm['user'] == n and
          not arm['kernel'] and not arm['unresolved_branches'] and core['cycles'] > 0,
          f'{path}: incomplete replay or mismatched ROI')
    misses = roi['cache']['cpu0_l1d']['cpu0']['load_miss']
    return n, core['cycles'], n / core['cycles'], 1000 * core['total_mispredicts'] / n, 1000 * misses / n


def compare(directory, pmu, simulations, warm=False):
    checksum, n = verify_capture(directory)
    baseline = native(pmu, checksum, n)
    samples = [('native', baseline)] + [(p.stem, simulation(p, n, warm)) for p in simulations]
    check(len(set(name for name, _ in samples)) == len(samples), 'use distinct statistics filenames')
    rows = [('source', 'instructions', 'cycles', 'ipc', 'ipc_error_pct', 'branch_mpki', 'l1d_read_mpki', 'checksum')]
    for label, (ins, cycles, ipc, branch, l1d) in samples:
        values = (ipc, 100 * (ipc / baseline[2] - 1), branch, l1d)
        rows.append((label, ins, cycles, *('' if x is None else f'{x:.6f}' for x in values), checksum))
    return rows


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    parser.add_argument('native_csv', type=Path)
    parser.add_argument('--warm', action='store_true', help='expect one full trace copy for warmup')
    parser.add_argument('statistics', type=Path, nargs='+', help='ChampSim TOML files with distinct stems')
    parser.add_argument('-o', '--output', type=Path, help='create a new CSV (default stdout)')
    args = parser.parse_args()
    try:
        records = compare(args.capture, args.native_csv, args.statistics, args.warm)
        if args.output:
            with args.output.open('x', newline='') as stream:
                csv.writer(stream).writerows(records)
        else:
            csv.writer(sys.stdout).writerows(records)
    except (OSError, ValueError, TypeError, KeyError) as error:
        parser.exit(1, f'comparison failed: {error}\n')
