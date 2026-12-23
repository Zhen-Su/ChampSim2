#!/usr/bin/env python3
"""Build a ChampSim2 NUMA latency overlay from a complete measure.py summary."""

import argparse
import csv
from decimal import Decimal, InvalidOperation, ROUND_HALF_UP


def overlay(rows, controller_latency_ns=0):
    if type(controller_latency_ns) is not int or not 0 <= controller_latency_ns <= 1_000_000:
        raise ValueError('controller latency must be an integer in 0..1000000 ns')
    cpus = {}
    delays = {}
    for line, row in enumerate(rows, 2):
        try:
            cpu, source, target = (int(row[k]) for k in ('cpu', 'cpu_node', 'memory_node'))
            delay = Decimal(row['delta_ns'])
        except (KeyError, TypeError, ValueError, InvalidOperation) as exc:
            raise ValueError(f'line {line}: missing or invalid CPU, node or delta_ns') from exc
        if cpu < 0 or not 0 <= source < 64 or not 0 <= target < 64:
            raise ValueError(f'line {line}: expected nonnegative CPU and node IDs in 0..63')
        if cpus.setdefault(source, cpu) != cpu:
            raise ValueError(f'line {line}: multiple CPUs for source node {source}')
        if (source, target) in delays:
            raise ValueError(f'line {line}: duplicate node pair {source} -> {target}')
        if not delay.is_finite() or not 0 <= delay <= 1000000 or (source == target and delay != 0):
            raise ValueError(f'line {line}: delta_ns must be 0..1000000 and zero for local memory')
        delays[source, target] = str(int(delay.to_integral_value(rounding=ROUND_HALF_UP)))

    if not delays:
        raise ValueError('empty measurement matrix')
    if len(set(cpus.values())) != len(cpus):
        raise ValueError('a CPU cannot belong to more than one node')
    nodes = 1 + max(max(pair) for pair in delays)
    try:
        matrix = ';'.join(','.join(delays[i, j] for j in range(nodes)) for i in range(nodes))
    except KeyError as exc:
        raise ValueError(f'missing node pair {exc.args[0]}') from exc
    common = f'controller_latency_ns = {controller_latency_ns}\n' if controller_latency_ns else ''
    return f'[numa]\nenabled = true\nnodes = {nodes}\n{common}extra_latency_ns = "{matrix}"'


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('summary')
    parser.add_argument('--controller-latency-ns', type=int, default=0,
                        help='independently calibrated on-chip overhead common to all memory nodes')
    args = parser.parse_args()
    try:
        with open(args.summary, newline='') as stream:
            print(overlay(csv.DictReader(stream), args.controller_latency_ns))
    except (OSError, ValueError, csv.Error) as error:
        parser.error(str(error))
