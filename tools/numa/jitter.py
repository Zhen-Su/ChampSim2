#!/usr/bin/env python3
"""Estimate directed NUMA jitter bounds from measure.py samples.csv files."""

import argparse
from collections import defaultdict
import csv
from decimal import Decimal, InvalidOperation, ROUND_HALF_UP
from pathlib import Path
from statistics import median
import tomllib


DEFAULT_NUMA = Path(__file__).resolve().parents[2] / 'configs' / 'kunpeng-numa.toml'


def load_limits(path):
    with path.open('rb') as stream:
        numa = tomllib.load(stream).get('numa')
    if not isinstance(numa, dict) or not isinstance(numa.get('extra_latency_ns'), str):
        raise ValueError(f'{path}: expected [numa] with extra_latency_ns matrix')
    nodes = numa.get('nodes')
    if type(nodes) is not int or not 1 <= nodes <= 64:
        raise ValueError(f'{path}: expected numa.nodes in 1..64')
    rows = [[v.strip(' \t') for v in row.split(',')] for row in numa['extra_latency_ns'].split(';')]
    if len(rows) != nodes or any(len(row) != nodes for row in rows):
        raise ValueError(f'{path}: expected {nodes} by {nodes} extra_latency_ns matrix')
    if any(not v.isascii() or not v.isdecimal() or int(v) > 1_000_000 for row in rows for v in row):
        raise ValueError(f'{path}: expected integer extra latency in 0..1000000 ns')
    limits = [list(map(int, row)) for row in rows]
    if any(row[n] for n, row in enumerate(limits)):
        raise ValueError(f'{path}: extra_latency_ns must have a zero diagonal')
    return limits


def read_samples(path, nodes):
    fields = ('cpu', 'cpu_node', 'memory_node', 'sample')
    with path.open(encoding='utf-8-sig', newline='') as stream:
        rows = csv.DictReader(stream, strict=True)
        names = rows.fieldnames or []
        if len(set(names)) != len(names) or not {*fields, 'latency_ns'} <= set(names):
            raise ValueError(f'{path}: expected measure.py samples.csv header')
        seen = set()
        for row in rows:
            try:
                if None in row or None in row.values() or any(not row[k].isdecimal() for k in fields):
                    raise ValueError
                cpu, source, target, sample = (int(row[k]) for k in fields)
                delay = Decimal(row['latency_ns'])
                if (source >= nodes or target >= nodes or sample < 1 or not delay.is_finite()
                        or not 0 < delay < 2**64):
                    raise ValueError
            except (ValueError, InvalidOperation) as exc:
                raise ValueError(f'{path}:{rows.line_num}: invalid CPU, node, sample or latency_ns') from exc
            key = cpu, target, sample
            if key in seen:
                raise ValueError(f'{path}:{rows.line_num}: duplicate sample {key}')
            seen.add(key)
            yield cpu, source, target, delay
        if not seen:
            raise ValueError(f'{path}: no samples')


def overlay(paths, numa=DEFAULT_NUMA):
    limits = load_limits(numa)
    groups = defaultdict(list)
    sources = {}
    files = set()
    for path in paths:
        if path.resolve() in files:
            raise ValueError(f'{path}: repeated input file')
        files.add(path.resolve())
        for cpu, source, target, delay in read_samples(path, len(limits)):
            if sources.setdefault(cpu, source) != source:
                raise ValueError(f'{path}: inconsistent source node for CPU {cpu}')
            groups[cpu, source, target].append(delay)

    # Pool repeated runs for each CPU first, then give each CPU equal weight.
    amplitudes = defaultdict(list)
    for (cpu, source, target), delays in groups.items():
        if len(delays) < 3:
            raise ValueError(f'CPU {cpu} -> node {target}: need at least 3 samples')
        center = median(delays)
        amplitudes[source, target].append(2 * median(abs(v - center) for v in delays))

    matrix = []
    for source, row in enumerate(limits):
        values = []
        for target, cap in enumerate(row):
            if (source, target) not in amplitudes:
                raise ValueError(f'missing node pair {source} -> {target}')
            estimate = median(amplitudes[source, target]).to_integral_value(rounding=ROUND_HALF_UP)
            values.append(str(min(cap, int(estimate))))
        matrix.append(','.join(values))
    return '[numa]\nlatency_jitter_ns = "' + ';'.join(matrix) + '"\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('samples', nargs='+', type=Path, help='one or more measure.py samples.csv files')
    parser.add_argument('--numa', type=Path, default=DEFAULT_NUMA, help='NUMA configuration supplying extra_latency_ns limits')
    parser.add_argument('-o', '--output', type=Path, required=True, help='new TOML overlay file')
    args = parser.parse_args()
    try:
        result = overlay(args.samples, args.numa)
        with args.output.open('x', encoding='utf-8', newline='\n') as stream:
            stream.write(result)
    except (OSError, ValueError, csv.Error) as exc:
        parser.error(str(exc))


if __name__ == '__main__':
    main()
