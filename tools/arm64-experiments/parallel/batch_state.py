"""Estimate repeat state from LL read misses. Scored timings never enter this module."""

import argparse
import csv
import json
import math
from collections import defaultdict
from pathlib import Path
from statistics import correlation, linear_regression, median, median_high, median_low

from memory_profile import unique_fraction
from native import sha256
from residency import probe, require

CALIBRATION = Path(__file__).with_name('kunpeng-chain-misses.csv')
LOOKUP = Path(__file__).with_name('kunpeng-lookup-confidence.csv')
COLUMNS = ('cpu_node', 'home', 'kib', 'runs', 'samples', 'min_rate', 'max_rate', 'intercept', 'slope', 'r2')


def calibrate(files, latency, output):
    """Fit independent dependent-load probes, including non-data PMU traffic."""
    require(files and len(set(p.resolve() for p in files)) == len(files), 'expected distinct probes')
    with latency.open(newline='') as f:
        cold = {(int(r['cpu_node']), int(r['memory_node'])): 2.9 * float(r['latency_ns'])
                for r in csv.DictReader(f)}
    groups = defaultdict(list)
    for path in files:
        (kind, kib, nodes, home), _, costs = probe(path)
        require(kind == 'chase' and len(nodes) == 1, 'expected a serial chase probe')
        with path.open(newline='') as f:
            rows = sorted(csv.DictReader(f), key=lambda r: int(r['sample']))
        step = cold[nodes[0], home]
        require(math.isfinite(step) and step > 111, 'invalid cold endpoint')
        # Same 2.9 GHz and 111-cycle fully resident endpoint as memory_profile.
        groups[nodes[0], home, kib].append([(int(r['ll_read_misses']) / int(r['steps']),
                                           (step - cost) / (step - 111))
                                          for r, cost in zip(rows[1:], costs, strict=True)])
    records = []
    for key, runs in sorted(groups.items()):
        require(len(runs) >= 2, 'need independent repetitions for each path')
        x, y = zip(*(point for run in runs for point in run))
        slope, intercept = linear_regression(x, y)
        # Wrong sign or weak correlation cannot justify a large correction.
        confidence = correlation(x, y) ** 2 if slope < 0 else 0.0
        records.append((*key, len(runs), len(x), *(round(v, 9) for v in
                       (min(x), max(x), intercept, slope, confidence))))
    with output.open('x', newline='') as f:
        writer = csv.writer(f, lineterminator='\n')
        writer.writerow(COLUMNS)
        writer.writerows(records)


def lookup_confidence(files, output):
    """Independent, per-reader reliability of the LL miss signal."""
    require(files and len(set(p.resolve() for p in files)) == len(files), 'expected distinct probes')
    groups = defaultdict(list)
    for path in files:
        (kind, kib, nodes, home), _, _ = probe(path)
        require(kind == 'lookup', 'expected lookup probes')
        with path.open(newline='') as f:
            rows = list(csv.DictReader(f))
        for worker in range(len(nodes)):
            pairs = [(int(r['ll_read_misses']) / int(r['steps']), int(r['cycles']) / int(r['steps']))
                     for r in rows if int(r['sample']) and int(r['worker']) == worker]
            groups[','.join(map(str, nodes)), home, kib, worker].append(pairs)
    records = []
    for key, runs in sorted(groups.items()):
        require(len(runs) >= 2, 'need independent repetitions for each reader')
        misses, costs = zip(*(v for run in runs for v in run))
        # A flat signal has no predictive power. Never use a negative association.
        r = correlation(misses, costs) if len(set(misses)) > 1 and len(set(costs)) > 1 else 0
        records.append((*key, len(runs), len(costs), round(max(0, r) ** 2, 9)))
    with output.open('x', newline='') as f:
        writer = csv.writer(f, lineterminator='\n')
        writer.writerow(('cpu_nodes', 'home', 'kib', 'worker', 'runs', 'samples', 'r2'))
        writer.writerows(records)


def lookup_weights(nodes, home, kib):
    placement = ','.join(map(str, nodes))
    with LOOKUP.open(newline='') as f:
        rows = [r for r in csv.DictReader(f) if r['cpu_nodes'] == placement and
                (int(r['home']), int(r['kib'])) == (home, kib)]
    weights = {int(r['worker']): float(r['r2']) for r in rows}
    require(len(rows) == len(nodes) and set(weights) == set(range(len(nodes)))
            and all(0 <= w <= 1 for w in weights.values()), 'invalid lookup confidence')
    return weights


def chain_state(source, home, kib, rate):
    with CALIBRATION.open(newline='') as f:
        rows = [r for r in csv.DictReader(f) if (int(r['cpu_node']), int(r['home']), int(r['kib']))
                == (source, home, kib)]
    require(len(rows) == 1, 'missing or duplicate chain calibration')
    lo, hi, intercept, slope, weight = (float(rows[0][k]) for k in COLUMNS[5:])
    require(all(map(math.isfinite, (lo, hi, intercept, slope, weight))) and
            0 <= lo < hi and 0 <= weight <= 1, 'invalid chain calibration')
    estimate = 100 * (intercept + slope * min(hi, max(lo, rate)))
    return min(100, max(0, estimate)), weight


def load_observation(directory, rows):
    """Bind observations to the validated measurement, including exact row order."""
    meta = json.loads((directory / 'native.json').read_text())
    if 'llc_sha256' not in meta:
        return None
    path = directory / 'llc.json'
    require(sha256(path) == meta['llc_sha256'], 'LLC observation changed')
    doc = json.loads(path.read_text())
    require(doc['version'] == 1 and doc['csv_sha256'] == meta['csv_sha256'], 'LLC batch mismatch')
    during = doc.get('during', [])
    require(len(during) <= 64 and all(0 <= s['start_ns'] <= s['end_ns'] for s in during),
            'invalid LLC monitor window')
    for state in [doc['before'], doc['after'], *(s['snapshot'] for s in during)]:
        require(set(state['cpus']) == set([*meta['cpus_native'], meta['memory_cpu']])
                and state['status'] in ('available', 'partial', 'unavailable'), 'LLC snapshot mismatch')
        for d in state['domains']:
            used, capacity = d['occupancy_bytes'], d['capacity_bytes']
            require(used is None or (type(used) is int and type(capacity) is int and 0 <= used <= capacity
                                     and capacity > 0), 'invalid monitored occupancy')
    runs = doc.get('probe_misses', [])
    if 'probe_misses' in doc:
        require(len(runs) == 2 and doc.get('probe_sha256') and doc['probe_sha256'] != meta['elf_sha256'],
                'expected two separate LLC probes')
    if 'll_read_misses' in rows[0]:
        require(not runs, 'ambiguous LLC observation')
        runs = [[int(row['ll_read_misses']) for row in rows]]
    require(all(len(run) == len(rows) and all(type(x) is int and 0 <= x < 2**64 for x in run)
                for run in runs), 'invalid LLC event samples')
    return dict(digest=meta['llc_sha256'], runs=runs, before=doc['before'], after=doc['after'], during=during)


def joint_counts(run, cores, memory_round):
    # Preserve the worker pair from each actual sample. Include the first run
    # when choosing the same population as the nine-round native score.
    groups = [run[i:i + cores] for i in range(0, len(run), cores)]
    require(len(groups) >= 3 and all(len(g) == cores for g in groups), 'incomplete worker samples')
    if memory_round is not None:
        require(2 <= memory_round <= len(groups), 'missing native LLC round')
        return groups[memory_round - 1]
    totals = list(map(sum, groups))
    central = (median_low(totals), median_high(totals))
    return [median(sum(g[i] for g in groups if sum(g) == v) / totals.count(v) for v in central)
            for i in range(cores)]


def adapt(settings, baseline, kind, nodes, home, kib, steps, observation, memory_round=None):
    """Return effective overrides and diagnostics. Never estimate host bytes from misses."""
    settings = settings.copy()
    runs = observation['runs'] if observation else []
    cores = len(nodes)
    keys = ['sim.warmup_retention_pct'] if cores == 1 else [f'sim.cpu{i}.warmup_retention_pct' for i in range(cores)]
    # Without a batch signal neither legacy nor pressure has a measured advantage.
    # Treat the two estimation methods symmetrically.
    prior = [(settings[k] + baseline[k]) / 2 for k in keys]
    source = 'consensus'
    weights = [0.0] * cores
    rates = []
    estimates = prior
    if runs:
        if kind == 'lookup':
            prior = [settings[k] for k in keys]
            reliability = lookup_weights(nodes, home, kib)
        samples = [joint_counts(run, cores, memory_round) for run in runs]
        rates = [[v / steps for v in worker] for worker in zip(*samples)]
        source = 'same_run' if len(runs) == 1 else 'paired'
        estimates = []
        for i, values in enumerate(rates):
            if kind == 'chase':
                value, confidence = chain_state(nodes[i], home, kib, median(values))
            else:
                # Compare to expected distinct records, not total cache capacity.
                # An empirical cold denominator also includes translation traffic.
                first = median(run[i] / steps for run in runs)
                cold = (unique_fraction(kib, steps) + first) / 2
                value = max(0, 100 * (1 - median(values) / cold))
                confidence = reliability[i]
            if source == 'paired':
                # Different invocations cannot resolve fast pressure changes.
                # At most half the weight, vanishing as the brackets disagree.
                confidence *= 0.5 * max(0, 1 - (max(values) - min(values)) / max(max(values), 1 / steps))
            weights[i] = confidence
            estimates.append(prior[i] + confidence * (value - prior[i]))
    for key, value in zip(keys, estimates):
        settings[key] = max(0, min(100, round(value)))
    if not runs:
        settings['sim.warmup_policy'] = 'hash'
    return settings, dict(source=source, prior=prior, misses_per_step=rates, weights=weights,
                          selected=[settings[k] for k in keys])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('probes', nargs='+', type=Path)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--latency', type=Path, help='long-chain latency matrix for dependent loads')
    mode.add_argument('--lookup', action='store_true', help='estimate lookup counter reliability')
    parser.add_argument('-o', '--output', type=Path, required=True)
    args = parser.parse_args()
    try:
        if args.lookup:
            lookup_confidence(args.probes, args.output)
        else:
            calibrate(args.probes, args.latency, args.output)
    except (ValueError, KeyError, OSError, csv.Error) as exc:
        parser.error(str(exc))
