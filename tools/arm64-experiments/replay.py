#!/usr/bin/env python3
"""Generate paired cold and warmed single-core replays for a verified guest workload."""

import argparse
import csv
from pathlib import Path
import shutil
import subprocess
import tempfile

from compare import check, compare, native, verify_capture


ROOT = Path(__file__).resolve().parents[2]


def replay(args):
    directory = args.capture.resolve()
    checksum, n = verify_capture(directory)
    native(args.native_csv, checksum, n)
    configs = args.config or [ROOT / 'configs' / f'{name}.toml' for name in ('arm64', 'kunpeng')]
    check(len(set(c.stem for c in configs)) == len(configs), 'give configurations unique filenames')
    trace = directory / 'results' / 'trace_vcpu0.champsim2.zst'
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    with tempfile.TemporaryDirectory(dir=out) as scratch:
        twice = Path(scratch) / 'two-passes.zst'
        # A second zstd frame gives an explicit boundary and EOF. Automatic
        # trace wrapping could conceal unexpected short reads or counts.
        with twice.open('xb') as dest:
            for _ in range(2):
                with trace.open('rb') as stream:
                    shutil.copyfileobj(stream, dest)
        for name, source, warmup in [('cold', trace, 0), ('warm', twice, n)]:
            reports = []
            for config in configs:
                result = out / f'{name}-{config.stem}.toml'
                with result.with_suffix('.log').open('wb') as log:
                    subprocess.run([args.binary, '--config', config, '--trace-version', '2', '--no-repeat',
                                    '-w', str(warmup), '--toml', result, '--', source],
                                   stdout=log, stderr=subprocess.STDOUT, check=True, timeout=args.timeout)
                reports.append(result)
            rows = compare(directory, args.native_csv, reports, warm=bool(warmup))
            with (out / f'{name}.csv').open('x', newline='') as stream:
                csv.writer(stream).writerows(rows)
            print(out / f'{name}.csv')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    parser.add_argument('native_csv', type=Path)
    parser.add_argument('-o', '--output', required=True, type=Path, help='new directory')
    parser.add_argument('--binary', type=Path, default=ROOT / 'bin' / 'champsim')
    parser.add_argument('--config', type=Path, action='append', help='independent profile, repeat to compare')
    parser.add_argument('--timeout', type=int, default=300, help='seconds per run')
    args = parser.parse_args()
    try:
        replay(args)
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError) as exc:
        parser.exit(1, f'replay failed: {exc}\n')
