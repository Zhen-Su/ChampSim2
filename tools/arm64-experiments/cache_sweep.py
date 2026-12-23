#!/usr/bin/env python3
"""Scan L1D prefetchers on a single verified ARM64 capture, cold and warmed."""

import argparse
import csv
from pathlib import Path
import subprocess
import tomllib

from cache_audit import FIELDS, audit, optional_event_check
from compare import check
from replay import ROOT, replay

PREFETCHERS = ('no', 'ip_stride', 'next_line', 'va_ampm_lite', 'spp_dev')


def profiles(directory, names):
    base = (ROOT / 'configs/kunpeng.toml').read_text(encoding='utf-8')
    common = tomllib.loads(base)
    section = '[cache.cpu0_l1d]\n'
    check(base.count(section) == 1 and 'prefetcher' not in common['cache']['cpu0_l1d'],
          'expected one cpu0_l1d section with no explicit prefetcher in kunpeng.toml')
    directory.mkdir()
    paths = []
    for name in names:
        text = base.replace(section, section + f'prefetcher = "{name}"\n')
        candidate = tomllib.loads(text)
        selected = candidate['cache']['cpu0_l1d'].pop('prefetcher')
        check(selected == name and candidate == common, 'profile changed more than the L1D prefetcher')
        path = directory / f'{name}.toml'
        with path.open('x', encoding='utf-8') as stream:
            stream.write(text)
        paths.append(path)
    return paths


def sweep(args):
    names = args.prefetcher or PREFETCHERS
    check(len(set(names)) == len(names), 'select each prefetcher only once')
    check(args.timeout > 0, 'timeout must be positive')
    native_csv = args.native_csv or args.capture / 'native.csv'
    optional_event_check(native_csv)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    configs = profiles(out / 'configs', names)
    runs = out / 'replay'
    replay(argparse.Namespace(capture=args.capture, native_csv=native_csv, output=runs,
                              binary=args.binary, config=configs, timeout=args.timeout))

    # Keep native only once. Publish the combined report only after both
    # windows have passed the startup, trace, PMU and per-run checks.
    rows = []
    for mode in ('cold', 'warm'):
        reports = [runs / f'{mode}-{name}.toml' for name in names]
        measured, *models = audit(args.capture, native_csv, reports, warm=mode == 'warm')
        if not rows:
            rows.append(dict(phase='native', prefetcher='', **measured))
        else:
            check(measured == {k: rows[0][k] for k in FIELDS}, 'native baseline changed during sweep')
        for report, name, model in zip(reports, names, models, strict=True):
            with report.open('rb') as stream:
                recorded = tomllib.load(stream)['config']['cache']['cpu0_l1d']['prefetcher']
            check(recorded == name, f'{report}: unexpected prefetcher {recorded!r}')
            rows.append(dict(phase=mode, prefetcher=name, **model))
    summary = out / 'summary.csv'
    with summary.open('x', newline='') as stream:
        writer = csv.DictWriter(stream, fieldnames=('phase', 'prefetcher', *FIELDS))
        writer.writeheader()
        writer.writerows(rows)
    print(summary)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path, help='single-core capture directory containing results/')
    parser.add_argument('-o', '--output', type=Path, required=True, help='new directory')
    parser.add_argument('--native-csv', type=Path, help='default: CAPTURE/native.csv')
    parser.add_argument('--binary', type=Path, default=ROOT / 'bin/champsim', help='single-core 4 KiB executable')
    parser.add_argument('--prefetcher', choices=PREFETCHERS, action='append', help='repeat to select a subset (default all)')
    parser.add_argument('--timeout', type=int, default=300, help='seconds per replay')
    try:
        sweep(parser.parse_args())
    except (OSError, ValueError, TypeError, KeyError, OverflowError, subprocess.SubprocessError) as error:
        parser.exit(1, f'cache sweep failed: {error}\n')
