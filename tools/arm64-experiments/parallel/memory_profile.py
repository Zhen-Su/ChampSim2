"""Build and apply independent probe summaries for the parallel benchmark."""

import argparse
import csv
import math
from pathlib import Path
from statistics import median, median_high, median_low
import sys

from residency import probe, require


LEGACY_FIELDS = ('workload', 'cpu_nodes', 'home', 'kib', 'steps', 'first_cycles', 'later_cycles',
                 'miss_reduction_pct', 'later_step_costs')
PAIRED_FIELDS = LEGACY_FIELDS + ('worker_reductions_pct', 'cold_chain_step', 'hot_chain_step')
FIELDS = PAIRED_FIELDS + ('lookup_misses',)
DEFAULT = Path(__file__).with_name('kunpeng-memory.csv')
LLC_KIB = 56 * 1024


def summarize(path, endpoints=None):
    (kind, kib, placement, home), reduction, costs = probe(path)
    with path.open(newline='') as f:
        rows = list(csv.DictReader(f))
    first = max(int(r['cycles']) for r in rows if int(r['sample']) == 0)
    steps = int(rows[0]['steps'])
    rates = []
    trajectory = ''
    # Pick the central rounds by the *joint* miss count, then recover the
    # workers from those same rounds. Independently sorting each worker
    # can combine both workers' best periods into an unobserved hot state.
    if kind == 'lookup':
        counters = {(int(r['sample']), int(r['worker'])): int(r['ll_read_misses']) for r in rows}
        cpus = range(len(placement))
        totals = {s: sum(counters[s, i] for i in cpus) for s in range(1, len(rows) // len(placement))}
        trajectory = ' '.join(':'.join(str(counters[s, i]) for i in cpus) for s in range(len(totals) + 1))
        central = [median_low(totals.values()), median_high(totals.values())]
        for worker in cpus:
            start = counters[0, worker]
            require(start > 0, 'first sample has no last-level read misses for a worker')
            # Average tied samples to avoid a dependence on CSV order.
            middle = []
            for total in central:
                tied = [counters[s, worker] for s, value in totals.items() if value == total]
                middle.append(sum(tied) / len(tied))
            rates.append(100 * (1 - median(middle) / start))
    cold, hot = '', ''
    if endpoints and kind == 'chase' and len(placement) == 1 and kib > LLC_KIB:
        cold, hot = endpoints[placement[0], home]
    return dict(workload=kind, cpu_nodes=','.join(map(str, placement)), home=home, kib=kib, steps=steps,
                first_cycles=first, later_cycles=median(costs) * steps, miss_reduction_pct=reduction,
                later_step_costs=' '.join(map(str, costs)), worker_reductions_pct=' '.join(map(str, rates)),
                cold_chain_step=cold, hot_chain_step=hot, lookup_misses=trajectory)


def build(paths, output, kunpeng_latency=None):
    require(len(set(p.resolve() for p in paths)) == len(paths) > 0, 'expected distinct probe files')
    endpoints = {}
    if kunpeng_latency is not None:
        with kunpeng_latency.open(newline='') as f:
            for row in csv.DictReader(f):
                key = int(row['cpu_node']), int(row['memory_node'])
                # At 2.9 GHz, the independent long serial chain estimates a
                # DRAM access. A fully retained sparse chain with page walks
                # takes 111 cycles/step on this simulator configuration.
                cold = float(row['latency_ns']) * 2.9
                require(key not in endpoints and math.isfinite(cold) and cold > 111, 'invalid or repeated latency pair')
                endpoints[key] = (cold, 111)
        require(endpoints, 'empty latency table')
    records = [summarize(p, endpoints) for p in paths]
    with output.open('x', newline='') as f:
        writer = csv.DictWriter(f, fieldnames=FIELDS, lineterminator='\n')
        writer.writeheader()
        writer.writerows(records)


def lookup_samples(row, workers, count):
    samples = [list(map(int, s.split(':'))) for s in row['lookup_misses'].split()]
    require(len(samples) == count and all(len(s) == workers and min(s) >= 0 for s in samples)
            and min(samples[0]) > 0, 'invalid lookup miss samples')
    return samples


def unique_fraction(kib, steps):
    # One random record per step. The Kunpeng PMU counts 128-byte lines,
    # even when the simulated cache is split into 64-byte blocks.
    lines = kib * 1024 // 128
    require(lines > 1 and steps > 0, 'invalid lookup footprint')
    return -lines * math.expm1(steps * math.log1p(-1 / lines)) / steps


def lookup_window(group, steps, *, cross_validate):
    """Choose the bandwidth from PMU data alone, holding out whole lengths."""
    def select(pool, target, tight):
        lengths = {int(r['steps']) for r in pool}
        if not min(lengths) <= target <= max(lengths):
            return pool
        if tight:
            lo = max(n for n in lengths if n <= target)
            hi = min(n for n in lengths if n >= target)
            return [r for r in pool if lo <= int(r['steps']) <= hi]
        near = [r for r in pool if 8 * abs(int(r['steps']) - target) <= target]
        if near and min(int(r['steps']) for r in near) <= target <= max(int(r['steps']) for r in near):
            return near
        return pool

    lengths = sorted({int(r['steps']) for r in group})
    require(lengths[0] > 0, 'invalid lookup length')
    # With fewer than two interior folds we cannot compare local windows.
    if not cross_validate or len(lengths) < 4:
        return select(group, steps, False)
    def miss_rate(r):
        samples = lookup_samples(r, 1, 1 + len(r['later_step_costs'].split()))
        require(len(samples) >= 3, 'insufficient lookup samples')
        return median(s[0] for s in samples[1:]) / int(r['steps'])

    records = [dict(steps=int(r['steps']), rate=miss_rate(r)) for r in group]

    def loss(tight):
        total = 0.0
        for n in lengths[1:-1]:
            train = [r for r in records if r['steps'] != n]
            prediction = median(r['rate'] for r in select(train, n, tight))
            errors = [abs(r['rate'] - prediction) for r in records if r['steps'] == n]
            total += sum(errors) / len(errors)
        return total

    return select(group, steps, loss(True) < loss(False))


def repeat_settings(kind, nodes, home, kib, steps, path=DEFAULT, *, memory_round=None, baseline=False):
    """No scored cycles, CPU identifiers or trace names enter the estimate."""
    if kind not in ('chase', 'lookup'):
        return None
    placement = ','.join(map(str, nodes))
    # The packaged profile describes one 56 MiB LLC. A serial chain beyond
    # its capacity needs a time-based estimate: LL misses include page walks.
    streaming = kind == 'chase' and kib > LLC_KIB
    if memory_round is not None:
        require(not baseline, 'baseline uses median probes only')
        require(memory_round >= 2, 'use --memory-state first for the first round')
    with path.open(newline='') as f:
        reader = csv.DictReader(f)
        columns = tuple(reader.fieldnames or ())
        require(columns in (LEGACY_FIELDS, PAIRED_FIELDS, FIELDS), 'invalid memory probe columns')
        # The previous profile is a prefix of this one. Keep an explicit
        # control for cross-machine comparisons without duplicating the CSV.
        if baseline and columns == FIELDS:
            columns = PAIRED_FIELDS
        group = [r for r in reader if r['workload'] == kind and r['cpu_nodes'] == placement and int(r['home']) == home
                 and (int(r['kib']) > LLC_KIB if streaming else int(r['kib']) == kib)]
    if not group:
        return None
    sizes = [int(r['kib']) for r in group]
    lengths = [int(r['steps']) for r in group]
    # Avoid extrapolating to unrelated footprints or tiny timing windows.
    if not (min(sizes) // 2 <= kib <= max(sizes) and min(lengths) // 2 <= steps <= max(lengths)):
        return None
    if kind == 'lookup' and len(nodes) == 1 and 'worker_reductions_pct' in group[0]:
        # Short, noisier paired streams continue to pool all matching lengths.
        group = lookup_window(group, steps, cross_validate=columns == FIELDS)
    if streaming and columns == FIELDS:
        # With a footprint barely larger than the LLC, table initialization
        # can leave most of a short walk resident. Use the out-of-cache
        # probes for the DRAM mixture if we have independent replicates.
        # Require more than one window of distinct 128-byte records outside
        # the LLC. Fall back to the full group if there are too few replicates.
        large = [r for r in group if (int(r['kib']) - LLC_KIB) * 1024 > steps * 128 and r['cold_chain_step']]
        if len(large) >= 2:
            group = large
    rates, costs, workers = [], [], []
    initial, unique, repeated = [], [], []
    endpoint = None
    for r in group:
        n = int(r['steps'])
        points = [float(x) for x in r['later_step_costs'].split()]
        first, later = int(r['first_cycles']), float(r['later_cycles'])
        require(n > 0 and len(points) >= 2 and all(math.isfinite(v) and v > 0 for v in points)
                and math.isclose(median(points) * n, later) and first > 0, 'invalid memory probe cycles')
        if memory_round is not None:
            require(memory_round <= len(points) + 1, 'memory round missing from probe')
            later = points[memory_round - 2] * n
            costs.append(later / n)
        else:
            costs.extend(points)
        if streaming:
            # A short first pass may already hit recently initialized rows.
            # Independent endpoints avoid treating it as a pure DRAM chain.
            measured = r.get('cold_chain_step') or r.get('hot_chain_step')
            if measured:
                cold, hot = float(r['cold_chain_step']), float(r['hot_chain_step'])
                require(math.isfinite(cold) and 0 < hot < cold, 'invalid chain endpoints')
                require(not rates or endpoint == (cold, hot), 'inconsistent chain endpoints')
                endpoint = cold, hot
            else:
                require(endpoint is None and first > 96 * n, 'expected a cold DRAM chain')
                cold, hot = first / n, 96
            rates.append(100 * (cold - later / n) / (cold - hot))
        else:
            rate = float(r['miss_reduction_pct'])
            require(math.isfinite(rate) and rate <= 100, 'invalid miss reduction')
            if kind == 'lookup' and columns == FIELDS:
                seq = lookup_samples(r, len(nodes), len(points) + 1)
                if len(nodes) == 1:
                    initial.append(seq[0][0] / n)
                    unique.append(unique_fraction(kib, n))
                    misses = seq[memory_round - 1][0] if memory_round else median(s[0] for s in seq[1:])
                    repeated.append(misses / n)
                if memory_round:
                    selected = seq[memory_round - 1]
                    rates.append(100 * (1 - sum(selected) / sum(seq[0])))
                    workers.append([100 * (1 - v / start) for v, start in zip(selected, seq[0])])
                    continue
            elif memory_round is not None and kind == 'lookup':
                raise ValueError('memory round requires per-round lookup misses')
            rates.append(rate)
            if kind == 'lookup' and r.get('worker_reductions_pct'):
                per_cpu = [float(v) for v in r['worker_reductions_pct'].split()]
                require(len(per_cpu) == len(nodes) and all(math.isfinite(v) and v <= 100 for v in per_cpu),
                        'invalid worker miss reductions')
                workers.append(per_cpu)
    if initial:
        # A cold PMU count can include page walks or miss recently initialized
        # lines. Give the observed and expected first-touch rates equal weight.
        baseline = (median(initial) + median(unique)) / 2
        rates = [100 * (1 - median(repeated) / baseline)]
    settings = {'sim.warmup_retention_pct': max(0, min(100, round(median(rates)))),
                'sim.warmup_pte_retention_pct': 100}
    if workers and len(nodes) > 1:
        require(len(workers) == len(group), 'incomplete worker miss reductions')
        for i, values in enumerate(zip(*workers)):
            settings[f'sim.cpu{i}.warmup_retention_pct'] = max(0, min(100, round(median(values))))
    if kind == 'chase' and not streaming:
        settings['cache.llc.hit_return_latency'] = max(0, round(median(costs)) - 50)
    return settings


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('probes', nargs='+', type=Path, help='independent, read-only PMU_LL CSV files')
    parser.add_argument('-o', '--output', type=Path, required=True)
    parser.add_argument('--kunpeng-latency', type=Path, help='long-chain latency CSV for the 2.9 GHz Kunpeng profile')
    args = parser.parse_args()
    try:
        build(args.probes, args.output, args.kunpeng_latency)
    except (ValueError, OSError, KeyError, TypeError, csv.Error) as exc:
        sys.exit(f'profile generation failed: {exc}')
