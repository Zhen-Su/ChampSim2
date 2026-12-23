#!/usr/bin/env python3
"""Measure the ELF used for a specific guest capture on a native AArch64 host."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess


def sha256(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def measure(args):
    if platform.machine() != 'aarch64':
        raise ValueError('run native measurement on AArch64')
    info = json.loads((args.capture / 'capture.json').read_text())
    cpus = [int(cpu) for cpu in args.cpus.split(',')]
    if len(cpus) != info['cpus'] or not 1 <= len(cpus) <= 2 or len(set(cpus)) != len(cpus):
        raise ValueError('one distinct CPU per captured thread is required')
    memory_cpu = cpus[0] if args.memory_cpu is None else args.memory_cpu
    if not set([*cpus, memory_cpu]) <= os.sched_getaffinity(0) or not 3 <= args.samples <= 15:
        raise ValueError('choose permitted CPUs and 3..15 samples')
    if sha256(args.binary) != info['elf_sha256']:
        raise ValueError('binary differs from the captured ELF')
    out = args.output
    out.mkdir(parents=True, exist_ok=False)
    cmd = [str(args.binary.resolve()), 'native', info['workload'], args.cpus, str(memory_cpu),
           str(info['kib']), str(info['steps']), str(args.samples)]
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=65)
    if result.returncode:
        raise RuntimeError(f'PMU run failed ({result.returncode}) {result.stderr.strip()}')
    rows = list(csv.DictReader(result.stdout.splitlines()))
    if len(rows) != len(cpus) * args.samples or sha256(args.binary) != info['elf_sha256']:
        raise ValueError('incomplete PMU samples or ELF changed')
    meta = dict(info, cpus_native=cpus, memory_cpu=memory_cpu, samples=args.samples,
                kernel=platform.release(), page_bytes=os.sysconf('SC_PAGE_SIZE'),
                manifest_sha256=sha256(args.capture / 'results/manifest.json'))
    (out / 'native.csv').write_text(result.stdout)
    meta['csv_sha256'] = sha256(out / 'native.csv')
    (out / 'native.json').write_text(json.dumps(meta, indent=2) + '\n')
    print(out / 'native.csv')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('capture', type=Path)
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--cpus', required=True, help='comma-separated native CPU IDs in vCPU order')
    p.add_argument('--memory-cpu', type=int, help='CPU that first touches the data, default first worker')
    p.add_argument('--samples', type=int, default=7)
    p.add_argument('-o', '--output', type=Path, required=True)
    try:
        os.nice(10)
        measure(p.parse_args())
    except (KeyError, OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
        p.exit(1, f'native measurement failed: {exc}\n')
