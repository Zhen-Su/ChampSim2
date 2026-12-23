"""Build and apply independent probe summaries for the parallel benchmark."""

import argparse
import csv
import math
from pathlib import Path
from statistics import median
import sys

from residency import probe, require


FIELDS = ('workload', 'cpu_nodes', 'home', 'kib', 'steps', 'first_cycles', 'later_cycles',
          'miss_reduction_pct', 'later_step_costs')
DEFAULT = Path(__file__).with_name('kunpeng-memory.csv')


def summarize(path):
    (kind, kib, placement, home), reduction, costs = probe(path)
    with path.open(newline='') as f:
        rows = list(csv.DictReader(f))
    first = max(int(r['cycles']) for r in rows if int(r['sample']) == 0)
    steps = int(rows[0]['steps'])
    return dict(workload=kind, cpu_nodes=','.join(map(str, placement)), home=home, kib=kib, steps=steps,
                first_cycles=first, later_cycles=median(costs) * steps, miss_reduction_pct=reduction,
                later_step_costs=' '.join(map(str, costs)))


def build(paths, output):
    require(len(set(p.resolve() for p in paths)) == len(paths) > 0, 'expected distinct probe files')
    records = [summarize(p) for p in paths]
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
        require(tuple(reader.fieldnames or ()) == FIELDS, 'invalid memory probe columns')
        group = [r for r in reader if r['workload'] == kind and r['cpu_nodes'] == placement and int(r['home']) == home
                 and (int(r['kib']) > 56 * 1024 if streaming else int(r['kib']) == kib)]
    if not group:
        return None
    sizes = [int(r['kib']) for r in group]
    lengths = [int(r['steps']) for r in group]
    # Avoid extrapolating to unrelated footprints or tiny timing windows.
    if not (min(sizes) // 2 <= kib <= max(sizes) and min(lengths) // 2 <= steps <= max(lengths)):
        return None
    rates, costs = [], []
    for r in group:
        n = int(r['steps'])
        points = [float(x) for x in r['later_step_costs'].split()]
        first, later = int(r['first_cycles']), float(r['later_cycles'])
        require(n > 0 and len(points) >= 2 and all(math.isfinite(v) and v > 0 for v in points)
                and math.isclose(median(points) * n, later) and first > 0, 'invalid memory probe cycles')
        costs.extend(points)
        if streaming:
            # 96 cycles per hot step = 50 with zero response delay + 46
            # additional LLC return cycles. Estimate an effective hit share.
            require(first > 96 * n, 'expected a cold DRAM chain')
            rates.append(100 * (first - later) / (first - 96 * n))
        else:
            rate = float(r['miss_reduction_pct'])
            require(math.isfinite(rate) and rate <= 100, 'invalid miss reduction')
            rates.append(rate)
    settings = {'sim.warmup_retention_pct': max(0, min(100, round(median(rates)))),
                'sim.warmup_pte_retention_pct': 100}
    if kind == 'chase' and not streaming:
        settings['cache.llc.hit_return_latency'] = max(0, round(median(costs)) - 50)
    return settings


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('probes', nargs='+', type=Path, help='independent, read-only PMU_LL CSV files')
    parser.add_argument('-o', '--output', type=Path, required=True)
    args = parser.parse_args()
    try:
        build(args.probes, args.output)
    except (ValueError, OSError, KeyError, TypeError, csv.Error) as exc:
        sys.exit(f'profile generation failed: {exc}')
