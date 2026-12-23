#!/usr/bin/env python3
"""Record per-process NUMA policies and replay Query or DEFLATE on the four-node profile."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tomllib

from compare import check, native, verify_capture
from replay import replay, ROOT


def check_elf(capture, report):
    expected = (capture / 'SHA256SUMS').read_text().split()
    with (capture / 'query').open('rb') as stream:
        actual = hashlib.file_digest(stream, 'sha256').hexdigest()
    check(expected == [actual, 'query'] == report.read_text().split(), 'ELF digest mismatch')


def placement(text, cpu, node):
    fields = {}
    for line in text.splitlines():
        name, sep, value = line.partition(':')
        if sep:
            check(name not in fields, 'ambiguous numactl policy')
            fields[name] = value.strip()
    check(fields.get('policy') == 'bind' and fields.get('physcpubind') == str(cpu)
          and fields.get('membind') == str(node), 'unexpected CPU or memory binding')
    source = int(fields['cpubind'])
    check(0 <= source < 4, 'CPU node outside the four-node profile')
    return source


def measure(args, nodes, checksum, count):
    check(args.cpu in os.sched_getaffinity(0) and os.sysconf('SC_PAGE_SIZE') == 4096,
          'use a permitted CPU and 4 KiB pages')
    os.nice(10)
    out = args.output
    (out / 'SHA256SUMS').write_bytes((args.capture / 'SHA256SUMS').read_bytes())
    for node in nodes:
        policy = out / f'{node}.policy'
        report = out / f'{node}.csv'
        # Record the policy in the very process that will exec the measured ELF.
        with report.open('xb') as f:
            subprocess.run(['numactl', f'--physcpubind={args.cpu}', f'--membind={node}', 'sh', '-ec',
                            'numactl --show > "$1"; exec "$2"', '_', policy, args.capture / 'query'],
                           env=dict(os.environ, LC_ALL='C'), stdout=f, check=True, timeout=args.timeout)
        placement(policy.read_text(), args.cpu, node)
        native(report, checksum, count)
    check_elf(args.capture, out / 'SHA256SUMS')


def compare_nodes(args, nodes, checksum, count, workload):
    check_elf(args.capture, args.samples / 'SHA256SUMS')
    config = (ROOT / 'configs/kunpeng.toml').read_text() + '\n' + (ROOT / 'configs/kunpeng-numa.toml').read_text()
    rows = []
    source = None
    for node in nodes:
        policy = (args.samples / f'{node}.policy').read_text()
        current = placement(policy, args.cpu, node)
        check(source in (None, current), 'CPU node changed between samples')
        source = current
        report = args.samples / f'{node}.csv'
        native(report, checksum, count)
        cfg = args.output / f'n{node}.toml'
        cfg.write_text(config + f'\ncpu_to_node="{source}"\nmemory_policy="fixed"\nfixed_node={node}\n')
        out = args.output / f'node{node}'
        replay(argparse.Namespace(capture=args.capture, native_csv=report, output=out,
                                  config=[cfg], binary=args.binary, timeout=args.timeout))
        for phase in ('cold', 'warm'):
            with (out / f'{phase}.csv').open(newline='') as f:
                hw, sim = csv.DictReader(f)
            result = tomllib.loads((out / f'{phase}-n{node}.toml').read_text())
            numa = result['config']['numa']
            check(numa['enabled'] and str(numa['cpu_to_node']) == str(source)
                  and numa['memory_policy'] == 'fixed' and numa['fixed_node'] == node, 'unexpected routing')
            stats = result['phase']['simulation']['roi']['numa']
            local, remote = stats['local_requests'], stats['remote_requests']
            check((remote if source == node else local) == 0, 'traffic routed to wrong node')
            rows.append(dict(workload=workload, phase=phase, native_cpu=args.cpu, cpu_node=source,
                             memory_node=node, native_samples=7, native_cycles=hw['cycles'], sim_cycles=sim['cycles'],
                             native_ipc=hw['ipc'], sim_ipc=sim['ipc'], ipc_error_pct=sim['ipc_error_pct'],
                             native_mpki=hw['l1d_read_mpki'], sim_mpki=sim['l1d_read_mpki'],
                             local_requests=local, remote_requests=remote))
    with (args.output / 'summary.csv').open('x', newline='') as f:
        writer = csv.DictWriter(f, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def run(args):
    args.capture = args.capture.resolve()
    nodes = [int(n) for n in args.nodes.split(',')]
    check(len(set(nodes)) == len(nodes) and all(0 <= n < 4 for n in nodes), 'choose distinct nodes 0..3')
    check(args.cpu >= 0 and args.timeout > 0, 'invalid CPU or timeout')
    meta = json.loads((args.capture / 'capture.json').read_text())
    check(meta['workload'] in ('query', 'deflate') and meta['kernel_page_bytes'] == 4096,
          'expected a 4 KiB Query or DEFLATE capture')
    check_elf(args.capture, args.capture / 'SHA256SUMS')
    checksum, count = verify_capture(args.capture)
    args.output.mkdir(parents=True, exist_ok=False)
    if args.samples:
        compare_nodes(args, nodes, checksum, count, meta['workload'])
    else:
        measure(args, nodes, checksum, count)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    parser.add_argument('--cpu', type=int, required=True, help='native logical CPU number')
    parser.add_argument('--nodes', default='0,1,2,3', help='comma-separated memory nodes')
    parser.add_argument('--samples', type=Path, help='replay this native sample directory instead of measuring')
    parser.add_argument('--binary', type=Path, default=ROOT / 'bin/champsim')
    parser.add_argument('--timeout', type=int, default=300, help='seconds per process')
    parser.add_argument('-o', '--output', type=Path, required=True)
    try:
        run(parser.parse_args())
    except (ValueError, KeyError, OSError, TypeError, subprocess.SubprocessError) as exc:
        parser.exit(1, f'NUMA comparison failed: {exc}\n')
