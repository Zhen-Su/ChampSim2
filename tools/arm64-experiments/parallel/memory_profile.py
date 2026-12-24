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
FIELDS = LEGACY_FIELDS + ('worker_reductions_pct', 'cold_chain_step', 'hot_chain_step')
DEFAULT = Path(__file__).with_name('kunpeng-memory.csv')


def summarize(path, endpoints=None):
    (kind, kib, placement, home), reduction, costs = probe(path)
    with path.open(newline='') as f:
        rows = list(csv.DictReader(f))
    first = max(int(r['cycles']) for r in rows if int(r['sample']) == 0)
    steps = int(rows[0]['steps'])
    rates = []
    # Pick the central rounds by the *joint* miss count, then recover the
    # workers from those same rounds. Independently sorting each worker
    # can combine both workers' best periods into an unobserved hot state.
    if kind == 'lookup':
        counters = {(int(r['sample']), int(r['worker'])): int(r['ll_read_misses']) for r in rows}
        cpus = range(len(placement))
        totals = {s: sum(counters[s, i] for i in cpus) for s in range(1, len(rows) // len(placement))}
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
    if endpoints and kind == 'chase' and len(placement) == 1 and kib > 56 * 1024:
        cold, hot = endpoints[placement[0], home]
    return dict(workload=kind, cpu_nodes=','.join(map(str, placement)), home=home, kib=kib, steps=steps,
                first_cycles=first, later_cycles=median(costs) * steps, miss_reduction_pct=reduction,
                later_step_costs=' '.join(map(str, costs)), worker_reductions_pct=' '.join(map(str, rates)),
                cold_chain_step=cold, hot_chain_step=hot)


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


def repeat_settings(kind, nodes, home, kib, steps, path=DEFAULT):
    """No scored cycles, CPU identifiers or trace names enter the estimate."""
    if kind not in ('chase', 'lookup'):
        return None
    placement = ','.join(map(str, nodes))
    # The packaged profile describes one 56 MiB LLC. A serial chain beyond
    # its capacity needs a time-based estimate: LL misses include page walks.
    streaming = kind == 'chase' and kib > 56 * 1024
    with path.open(newline='') as f:
        reader = csv.DictReader(f)
        require(tuple(reader.fieldnames or ()) in (LEGACY_FIELDS, FIELDS), 'invalid memory probe columns')
        group = [r for r in reader if r['workload'] == kind and r['cpu_nodes'] == placement and int(r['home']) == home
                 and (int(r['kib']) > 56 * 1024 if streaming else int(r['kib']) == kib)]
    if not group:
        return None
    sizes = [int(r['kib']) for r in group]
    lengths = [int(r['steps']) for r in group]
    # Avoid extrapolating to unrelated footprints or tiny timing windows.
    if not (min(sizes) // 2 <= kib <= max(sizes) and min(lengths) // 2 <= steps <= max(lengths)):
        return None
    if kind == 'lookup' and len(nodes) == 1 and 'worker_reductions_pct' in group[0]:
        # Leaving one probe length out favored a local band for the longer
        # single-thread streams. For short, noisier paired streams pool all
        # matching lengths. Never extrapolate a one-sided local estimate.
        near = [r for r in group if 8 * abs(int(r['steps']) - steps) <= steps]
        if near and min(int(r['steps']) for r in near) <= steps <= max(int(r['steps']) for r in near):
            group = near
    rates, costs, workers = [], [], []
    endpoint = None
    for r in group:
        n = int(r['steps'])
        points = [float(x) for x in r['later_step_costs'].split()]
        first, later = int(r['first_cycles']), float(r['later_cycles'])
        require(n > 0 and len(points) >= 2 and all(math.isfinite(v) and v > 0 for v in points)
                and math.isclose(median(points) * n, later) and first > 0, 'invalid memory probe cycles')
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
            rates.append(rate)
            if kind == 'lookup' and r.get('worker_reductions_pct'):
                per_cpu = [float(v) for v in r['worker_reductions_pct'].split()]
                require(len(per_cpu) == len(nodes) and all(math.isfinite(v) and v <= 100 for v in per_cpu),
                        'invalid worker miss reductions')
                workers.append(per_cpu)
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
