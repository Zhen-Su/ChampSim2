#!/usr/bin/env python3
"""Build a standalone A64 workload and capture its measured region on Linux."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import selectors
import stat
import subprocess
import sys
import time


ROOT = Path(__file__).resolve().parents[2]
QEMU = ROOT / 'tracer/qemu'


def initramfs(elf):
    """A newc archive in memory. Device nodes exist only inside the VM."""
    archive = bytearray()

    def add(name, mode, data=b'', device=(0, 0)):
        fields = (len(archive) + 1, mode, 0, 0, 1, 0, len(data), 0, 0, *device,
                  len(name) + 1, 0)
        archive.extend(('070701' + ''.join(f'{x:08x}' for x in fields) + name + '\0').encode())
        archive.extend(bytes(-len(archive) % 4))
        archive.extend(data)
        archive.extend(bytes(-len(archive) % 4))

    add('dev', stat.S_IFDIR | 0o755)
    add('dev/console', stat.S_IFCHR | 0o600, device=(5, 1))
    add('init', stat.S_IFREG | 0o755, elf)
    add('TRAILER!!!', 0)
    return archive


def capture(args):
    out = args.output.resolve()
    if ',' in str(out) or ',' in str(QEMU):
        raise ValueError('QEMU plugin paths cannot contain commas')
    if not args.kernel.is_file() or not (QEMU / 'plugin/champsim_tracer.so').is_file():
        raise ValueError('provide a Linux arm64 Image and build the QEMU plugin first')
    out.mkdir(parents=True, exist_ok=False)
    binary = out / 'query'
    codec = args.workload == 'deflate'
    subprocess.run([args.cc, '-std=c11', '-O3', '-Werror', '-Wall', '-Wextra',
                    '-march=armv8-a', '-static', '-no-pie', f'-DROUNDS={args.rounds}',
                    *(['-DDEFLATE_WORKLOAD=1'] if codec else []),
                    Path(__file__).with_name('workload.c'), *([os.getenv('AARCH64_LIBZ', '-lz')] if codec else []),
                    '-o', binary], check=True)
    elf = binary.read_bytes()
    (out / 'SHA256SUMS').write_text(f'{hashlib.sha256(elf).hexdigest()}  query\n')
    with args.kernel.open('rb') as image:
        header = image.read(64)
        image.seek(0)
        digest = hashlib.file_digest(image, 'sha256').hexdigest()
    page_bits = (header[24] >> 1) & 3 if header[56:60] == b'ARM\x64' else 0
    info = dict(workload=args.workload, rounds=args.rounds, cpu=args.cpu, kernel_sha256=digest,
                kernel_page_bytes=[None, 4096, 16384, 65536][page_bits])
    (out / 'capture.json').write_text(json.dumps(info, indent=2) + '\n')
    (out / 'initrd').write_bytes(initramfs(elf))
    # Bound virtual time per instruction. Host plugin overhead must not
    # induce thousands of guest timer interrupts inside a short window.
    cmd = [args.qemu, '-M', 'virt', '-cpu', args.cpu, '-m', '512M', '-smp', '1',
           '-accel', 'tcg', '-icount', 'shift=0,align=off,sleep=off',
           '-display', 'none', '-serial', 'stdio', '-nic', 'none', '-monitor', 'none',
           '-kernel', args.kernel.resolve(), '-initrd', out / 'initrd', '-no-reboot',
           '-append', 'console=ttyAMA0 rdinit=/init quiet nokaslr',
           '-plugin', f'{QEMU}/plugin/champsim_tracer.so,outdir={out},vcpus=0,roi=markers,capture_asid=on,arch=aarch64']
    log = boot(cmd, out, args.timeout)
    subprocess.run([sys.executable, QEMU / 'scripts/convert_run.py', out, '--log', log,
                    '--compression-level', str(args.compression_level), '-o', out / 'results'], check=True)
    print('Run the same query ELF on the target:', binary)


def boot(cmd, out, timeout):
    """Stop the guest after its complete checksum line and flush the plugin."""
    log = out / 'qemu.log'
    console = bytearray()
    with selectors.DefaultSelector() as sel, log.open('wb') as stream:
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=stream)
        try:
            sel.register(proc.stdout, selectors.EVENT_READ)
            deadline = time.monotonic() + timeout
            while not re.search(rb'guest checksum=\d+\r?\n', console):
                if not sel.select(max(0, deadline - time.monotonic())):
                    raise TimeoutError('guest checksum timeout')
                block = os.read(proc.stdout.fileno(), 4096)
                if not block:
                    raise RuntimeError('guest exited without a checksum')
                console.extend(block)
                if len(console) > 1024 * 1024:
                    raise RuntimeError('unexpectedly large guest console')
        finally:
            (out / 'console.log').write_bytes(console)
            if proc.poll() is None:
                proc.terminate()
            try:
                proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise
    if 'ROI complete' not in log.read_text(errors='replace'):
        raise RuntimeError(f'incomplete capture, see {log}')
    return log


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('-o', '--output', type=Path, required=True)
    parser.add_argument('--qemu', default=os.getenv('QEMU_AARCH64', 'qemu-system-aarch64'))
    parser.add_argument('--cc', default=os.getenv('AARCH64_CC', 'gcc' if platform.machine() == 'aarch64' else 'aarch64-linux-gnu-gcc'))
    parser.add_argument('--cpu', default='cortex-a72', help='QEMU CPU model (try max for a 16 KiB kernel)')
    parser.add_argument('--workload', choices=['query', 'deflate'], default='query')
    parser.add_argument('--compression-level', type=int, choices=range(1, 20), default=19)
    parser.add_argument('--rounds', type=int, default=8)
    parser.add_argument('--timeout', type=int, default=180)
    args = parser.parse_args()
    if not 1 <= args.rounds <= 1000000 or args.timeout < 1:
        parser.error('expected 1..1000000 rounds and a positive timeout')
    try:
        capture(args)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as exc:
        parser.exit(1, f'capture failed: {exc}\n')
