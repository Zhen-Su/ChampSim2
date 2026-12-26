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


def collect(cmd):
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=65)
    if result.returncode:
        raise RuntimeError(f'PMU run failed ({result.returncode}) {result.stderr.strip()}')
    return result.stdout


def paired_counts(text, reference):
    """Keep only misses from an independent calibration invocation."""
    fields = ('sample', 'worker', 'workload', 'cpu', 'cpu_node', 'memory_cpu', 'memory_node',
              'kib', 'steps', 'checksum')
    rows = list(csv.DictReader(text.splitlines()))
    if len(rows) != len(reference) or not rows:
        raise ValueError('incomplete LLC probe run')
    counts = []
    for r, expected in zip(rows, reference):
        if any(r[k] != expected[k] for k in fields):
            raise ValueError('LLC probe placement, sample or checksum mismatch')
        if not r.get('ll_read_misses', '').isdigit():
            raise ValueError('LLC probe requires a CHAMPSIM_PMU_LL build')
        counts.append(int(r['ll_read_misses']))
    return counts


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
    if args.llc_probe:
        if info['workload'] not in ('lookup', 'chase'):
            raise ValueError('use the LLC probe with a read-only workload')
        probe_hash = sha256(args.llc_probe)
        if probe_hash == info['elf_sha256']:
            raise ValueError('for a PMU_LL capture use --observe-llc without a second binary')
    out = args.output
    out.mkdir(parents=True, exist_ok=False)
    cmd = [str(args.binary.resolve()), 'native', info['workload'], args.cpus, str(memory_cpu),
           str(info['kib']), str(info['steps']), str(args.samples)]
    if args.llc_probe:
        probe_cmd = [str(args.llc_probe.resolve()), *cmd[1:]]
        before_probe = collect(probe_cmd)
    if args.observe_llc or args.llc_probe:
        from llc_monitor import observe
        text, snapshots = observe([*cpus, memory_cpu], lambda: collect(cmd))
    else:
        text = collect(cmd)
    rows = list(csv.DictReader(text.splitlines()))
    if len(rows) != len(cpus) * args.samples or sha256(args.binary) != info['elf_sha256']:
        raise ValueError('incomplete PMU samples or ELF changed')
    meta = dict(info, cpus_native=cpus, memory_cpu=memory_cpu, samples=args.samples,
                kernel=platform.release(), page_bytes=os.sysconf('SC_PAGE_SIZE'),
                manifest_sha256=sha256(args.capture / 'results/manifest.json'))
    (out / 'native.csv').write_text(text)
    meta['csv_sha256'] = sha256(out / 'native.csv')
    if args.observe_llc or args.llc_probe:
        observation = dict(version=1, csv_sha256=meta['csv_sha256'], **snapshots)
        if args.llc_probe:
            after_probe = collect(probe_cmd)
            if sha256(args.llc_probe) != probe_hash:
                raise ValueError('LLC probe changed during measurement')
            observation.update(probe_sha256=probe_hash, probe_misses=[paired_counts(p, rows)
                               for p in (before_probe, after_probe)])
        path = out / 'llc.json'
        path.write_text(json.dumps(observation, indent=2) + '\n')
        meta['llc_sha256'] = sha256(path)
    (out / 'native.json').write_text(json.dumps(meta, indent=2) + '\n')
    print(out / 'native.csv')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('capture', type=Path)
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--cpus', required=True, help='comma-separated native CPU IDs in vCPU order')
    p.add_argument('--memory-cpu', type=int, help='CPU that first touches the data, default first worker')
    p.add_argument('--samples', type=int, default=7)
    p.add_argument('--observe-llc', action='store_true', help='read existing LLC monitors around and during the run')
    p.add_argument('--llc-probe', type=Path, help='bracket an older capture with a separate PMU_LL executable')
    p.add_argument('-o', '--output', type=Path, required=True)
    try:
        os.nice(10)
        measure(p.parse_args())
    except (KeyError, OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
        p.exit(1, f'native measurement failed: {exc}\n')
