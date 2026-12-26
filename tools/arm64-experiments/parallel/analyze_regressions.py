#!/usr/bin/env python3
"""Decompose the sealed and reserve regressions in the historical Kunpeng pressure study."""

import argparse
import csv
import hashlib
import json
from pathlib import Path
from statistics import median


SOURCE = Path(__file__).resolve().parents[3] / 'docs' / 'kunpeng-pressure'
EXTRA = SOURCE.parent / 'kunpeng-adaptive' / 'steady.csv'
COHORTS = ('sealed', 'reserve')
VARIANTS = {'baf1c2d0': 'baseline', 'set_only': 'sets', 'steady': 'steady', 'replay': 'replay'}


def read_rows(path):
    with path.open(encoding='utf-8', newline='') as stream:
        return list(csv.DictReader(stream))


def verify_native(directory, row):
    """Check original samples independently of the saved error columns."""
    meta = json.loads((directory / 'native.json').read_text(encoding='utf-8'))
    path = directory / 'native.csv'
    if hashlib.sha256(path.read_bytes()).hexdigest() != meta['csv_sha256']:
        raise ValueError(f'{path}: native digest mismatch')
    samples = read_rows(path)
    cpus = meta['cpus']
    expected = [(s, w) for s in range(9) for w in range(cpus)]
    if (meta['samples'] != 9 or cpus not in (1, 2)
            or [(int(r['sample']), int(r['worker'])) for r in samples] != expected):
        raise ValueError(f'{path}: incomplete native rounds')
    cycles = [max(int(r['cycles']) for r in samples[i:i + cpus]) for i in range(0, len(samples), cpus)]
    center = median(cycles)
    variation = round(100 * median(abs(x - center) for x in cycles) / center, 3)
    if center != int(row['native']) or variation != float(row['variation_pct']):
        raise ValueError(f'{path}: native median or variation mismatch')


def decompose(controls):
    """Use adjacent replay controls. No inference of hardware occupancy from cycle counts."""
    old, sets, replay = (controls[k] for k in ('baf1c2d0', 'set_only', 'replay'))
    steady = controls.get('steady')
    if sets['quota'] != old['quota'] or (steady and steady['quota'] != replay['quota']):
        raise ValueError(f"{old['case']}: inconsistent control quotas")
    set_delta = int(sets['cycles']) - int(old['cycles'])
    remainder = int(replay['cycles']) - int(sets['cycles'])
    # When the quota is unchanged, set_only itself is the no-jitter control.
    if old['quota'] == replay['quota']:
        steady = sets
    if steady:
        quota_delta = int(steady['cycles']) - int(sets['cycles'])
        jitter_delta = remainder - quota_delta
        unresolved = ''
        mechanism = '+'.join(name for name, delta in [('sets', set_delta), ('quota', quota_delta),
                                                       ('jitter', jitter_delta)] if delta)
    else:
        # The archive has no fixed-delay replay with this new quota.
        quota_delta = jitter_delta = ''
        unresolved = remainder
        mechanism = 'sets+quota_jitter_unseparated'
    return dict(previous_quota=old['quota'], current_quota=replay['quota'],
                previous_requests=int(old['requests']), current_requests=int(replay['requests']),
                set_cycles_delta=set_delta, quota_cycles_delta=quota_delta, jitter_cycles_delta=jitter_delta,
                unresolved_cycles_delta=unresolved, mechanism=mechanism)


def analyze(source=SOURCE, results=None, extra=EXTRA):
    controls = {}
    for row in read_rows(source / 'controls.csv'):
        case, variant = row['case'], row['variant']
        if variant not in VARIANTS:
            continue
        group = controls.setdefault(case, {})
        if variant in group:
            raise ValueError(f'{case}: duplicate control {variant}')
        group[variant] = row
        if results is not None:
            path = results / VARIANTS[variant] / case / 'summary.csv'
            sim, = read_rows(path)
            if (sim['sim_cycles'] != row['cycles'] or sim['core_retention_pct'] != row['quota']
                    or int(sim['local_requests']) + int(sim['remote_requests']) != int(row['requests'])):
                raise ValueError(f'{path}: simulator control mismatch')

    # Additional fixed-latency runs close the gaps in the earlier controls.
    if extra is not None:
        for row in read_rows(extra):
            case = row['case']
            if case not in controls or 'steady' in controls[case] or int(row['cycles']) <= 0:
                raise ValueError(f'{case}: invalid supplemental control')
            controls[case]['steady'] = row
    pairs = {}
    for row in read_rows(source / 'cohorts.csv'):
        case, cohort = row['case'], row['cohort']
        if cohort not in COHORTS:
            continue
        if (case, cohort) in pairs:
            raise ValueError(f'{case}: duplicate cohort {cohort}')
        previous, current, native = (int(row[k]) for k in ('previous', 'current', 'native'))
        group = controls[case]
        if (min(previous, current, native) <= 0 or previous != int(group['baf1c2d0']['cycles'])
                or current != int(group['replay']['cycles'])):
            raise ValueError(f'{case}: invalid cycles or unmatched control')
        if results is not None:
            verify_native(results / cohort / case, row)
        # Match the original report's rounding, including sign reversals.
        before, after = (round(100 * (v / native - 1), 4) for v in (previous, current))
        change = round(abs(after) - abs(before), 4)
        if (before, after, change) != tuple(float(row[k]) for k in ('previous_pct', 'current_pct', 'delta_abs_pp')):
            raise ValueError(f'{case}: inconsistent error columns in {cohort}')
        pairs[case, cohort] = dict(case=case, cohort=cohort, native=native, previous_pct=before,
                                   current_pct=after, delta_abs_pp=change, variation_pct=row['variation_pct'])

    if not controls or set(pairs) != {(c, b) for c in controls for b in COHORTS}:
        raise ValueError('missing cohort or control')
    regressions = []
    for (case, cohort), item in pairs.items():
        if item['delta_abs_pp'] > 0:
            other = COHORTS[1] if cohort == COHORTS[0] else COHORTS[0]
            regressions.append(dict(**item, other_batch_delta_pp=pairs[case, other]['delta_abs_pp'],
                                    **decompose(controls[case])))
    return sorted(regressions, key=lambda r: (-r['delta_abs_pp'], r['case'], r['cohort']))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', nargs='?', type=Path, default=SOURCE, help='directory containing controls.csv and cohorts.csv')
    parser.add_argument('--results', type=Path, help='also verify the original extracted pressure results')
    parser.add_argument('--extra', type=Path, default=EXTRA, help='supplemental fixed-latency controls')
    parser.add_argument('-o', '--output', type=Path, required=True, help='new CSV file')
    args = parser.parse_args()
    try:
        rows = analyze(args.source, args.results, args.extra)
        if not rows:
            raise ValueError('no regressions found')
        with args.output.open('x', encoding='utf-8', newline='') as stream:
            writer = csv.DictWriter(stream, fieldnames=list(rows[0]), lineterminator='\n')
            writer.writeheader()
            writer.writerows(rows)
    except (KeyError, OSError, ValueError, csv.Error) as exc:
        parser.error(str(exc))


if __name__ == '__main__':
    main()
