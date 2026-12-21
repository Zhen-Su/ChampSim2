#!/usr/bin/env python3
"""Read one CPU's Linux sysfs cache geometry and emit a single-core TOML overlay."""

import argparse
from pathlib import Path
import re
import sys


TABLES = {(1, "Data"): "cpu0_l1d", (1, "Instruction"): "cpu0_l1i",
          (2, "Unified"): "cpu0_l2c", (3, "Unified"): "llc"}
BLOCK_SIZE = 64


def field(path, name):
    return (path / name).read_text(encoding="ascii").strip()


def geometry(path):
    level = int(field(path, "level"))
    kind = field(path, "type")
    table = TABLES.get((level, kind))
    if not table:
        raise ValueError(f"unmapped L{level} {kind} cache")
    line = int(field(path, "coherency_line_size"))
    sets = int(field(path, "number_of_sets"))
    ways = int(field(path, "ways_of_associativity"))
    size = field(path, "size")
    if line != BLOCK_SIZE:
        raise ValueError(f"{table} line size {line} differs from {BLOCK_SIZE} bytes")
    if sets <= 0 or sets & (sets - 1):
        raise ValueError(f"{table} sets={sets} is not a positive power of two")
    if ways <= 0 or ways * sets > 0xffffffff:
        raise ValueError(f"{table} sets={sets} ways={ways} outside the simulator's line count range")
    match = re.fullmatch(r"([0-9]+)([KMG]?)", size)
    if not match or int(match[1]) * 1024 ** ("", "K", "M", "G").index(match[2]) != sets * ways * line:
        raise ValueError(f"{table} size={size} disagrees with sets={sets} ways={ways} line={line}")
    shared = field(path, "shared_cpu_list") if (path / "shared_cpu_list").exists() else "unknown"
    return table, sets, ways, size, shared


def overlay(root, cpu):
    directory = root / f"cpu{cpu}" / "cache"
    indices = sorted(directory.glob("index[0-9]*"))
    if not indices:
        raise ValueError(f"no cache indices found under {directory}")
    entries = {}
    warnings = []
    for index in indices:
        try:
            table, *data = geometry(index)
        except (ValueError, OSError) as exc:
            warnings.append(f"Skipped {index.name} ({exc})")
            continue
        if table in entries:
            warnings.append(f"Skipped {table} (multiple sysfs entries map to this level)")
            entries[table] = None
        else:
            entries[table] = data
    lines = [f"# CPU {cpu} cache geometry. Omitted levels keep the earlier configuration.",
             "# Shared caches use the full advertised capacity. Contention and latency require separate measurements."]
    lines.extend(f"# {warning}" for warning in warnings)
    if not any(entries.values()):
        raise ValueError("no usable cache geometry\n" + "\n".join(warnings))
    for table, data in entries.items():
        if data is not None:
            sets, ways, size, shared = data
            lines.extend(["", f"# {size}, shared_cpu_list={shared}", f"[cache.{table}]", f"sets = {sets}", f"ways = {ways}"])
    return "\n".join(lines), warnings


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cpu", type=int, required=True, help="logical CPU used for calibration")
    parser.add_argument("--sysfs-root", type=Path, default=Path("/sys/devices/system/cpu"),
                        help="CPU sysfs root or a copy containing cpuN/cache/index*")
    args = parser.parse_args()
    try:
        document, warnings = overlay(args.sysfs_root, args.cpu)
    except ValueError as exc:
        parser.error(str(exc))
    for warning in warnings:
        print(warning, file=sys.stderr)
    print(document)


if __name__ == "__main__":
    main()
