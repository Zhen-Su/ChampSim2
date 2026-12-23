#!/usr/bin/env python3
"""Capture synchronized one- or two-worker regions in a disposable QEMU Linux guest."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from capture import boot, initramfs, QEMU  # noqa: E402


def capture(args):
    out = args.output.resolve()
    if any(',' in str(path) for path in (out, QEMU)):
        raise ValueError("plugin paths must not contain commas")
    elf = args.binary.read_bytes()
    with args.kernel.open('rb') as stream:
        header = stream.read(64)
        if header[56:60] != b'ARM\x64' or (header[24] >> 1) & 3 != 1:
            raise ValueError("expected a 4 KiB AArch64 Linux Image")
        stream.seek(0)
        kernel_digest = hashlib.file_digest(stream, 'sha256').hexdigest()
    if not 1 <= args.steps <= 1000000 or not 4 <= args.kib <= 131072 or args.timeout < 1:
        raise ValueError("invalid workload size or time limit")
    out.mkdir(parents=True, exist_ok=False)
    info = dict(workload=args.workload, cpus=args.cores, kib=args.kib, steps=args.steps,
                elf_sha256=hashlib.sha256(elf).hexdigest(), kernel_sha256=kernel_digest,
                kernel_page_bytes=4096, qemu_cpu=args.cpu, ram_mib=args.ram_mib)
    (out / 'capture.json').write_text(json.dumps(info, indent=2) + '\n')
    (out / 'initrd').write_bytes(initramfs(elf))
    cpus = ','.join(map(str, range(args.cores)))
    argv = f'guest {args.workload} {cpus} 0 {args.kib} {args.steps} 1'
    cmd = [args.qemu, '-M', 'virt', '-cpu', args.cpu, '-m', f'{args.ram_mib}M', '-smp', str(args.cores),
           '-accel', 'tcg', '-icount', 'shift=0,align=off,sleep=off', '-display', 'none',
           '-serial', 'stdio', '-nic', 'none', '-monitor', 'none', '-no-reboot',
           '-kernel', args.kernel.resolve(), '-initrd', out / 'initrd',
           '-append', 'console=ttyAMA0 rdinit=/init quiet panic=-1 -- ' + argv,
           '-plugin', f'{QEMU}/plugin/champsim_tracer.so,outdir={out},vcpus=0-{args.cores - 1},'
                      'roi=markers,capture_asid=on,arch=aarch64']
    log = boot(cmd, out, args.timeout)
    completed = re.findall(r'vCPU (\d+) ROI complete', log.read_text(errors='replace'))
    if sorted(map(int, completed)) != list(range(args.cores)):
        raise ValueError('incomplete vCPU regions')
    lines = (out / 'console.log').read_text(errors='replace').splitlines()
    rows = [line for line in lines if line.startswith(('sample,workload,', '0,' + args.workload + ','))]
    records = list(csv.DictReader(rows))
    if [int(row['worker']) for row in records] != list(range(args.cores)):
        raise ValueError('guest reports are missing or out of order')
    combined = 0
    for row in records:
        combined = (combined * 1000003 + int(row['checksum'])) % (1 << 64)
    if f'guest checksum={combined}' not in lines:
        raise ValueError('guest checksum line differs from the per-worker results')
    (out / 'guest.csv').write_text('\n'.join(rows) + '\n')
    subprocess.run([sys.executable, QEMU / 'scripts/convert_run.py', out, '--log', log,
                    '--require-asid', '--compression-level', '1', '-o', out / 'results'],
                   check=True, timeout=args.timeout)
    segments = json.loads((out / 'results/manifest.json').read_text())['segments']
    if any(s['kernel'] or s['decode_failures'] or s['unresolved_branches'] for s in segments):
        raise ValueError('incomplete user-only window, inspect the manifest and recapture in a new directory')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--cpu', default='cortex-a72')
    parser.add_argument('--qemu', default=os.environ.get('QEMU_AARCH64', 'qemu-system-aarch64'))
    parser.add_argument('--cores', type=int, choices=(1, 2), required=True)
    parser.add_argument('--ram-mib', type=int, choices=(512, 640, 768, 896), default=512)
    parser.add_argument('--workload', choices=('chase', 'packed', 'split', 'mix', 'lookup'), required=True)
    parser.add_argument('--kib', type=int, required=True)
    parser.add_argument('--steps', type=int, required=True)
    parser.add_argument('--timeout', type=int, default=120)
    parser.add_argument('-o', '--output', type=Path, required=True)
    try:
        capture(parser.parse_args())
    except (ValueError, KeyError, OSError, subprocess.SubprocessError, RuntimeError) as exc:
        parser.exit(1, f'capture failed: {exc}\n')
