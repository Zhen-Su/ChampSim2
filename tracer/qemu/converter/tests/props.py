#!/usr/bin/env python3
"""Check AArch64 register and branch encoding in raw2champsim v2 output."""

import argparse
from contextlib import contextmanager
from enum import IntEnum
import subprocess


# input_instr_v2 (inc/trace_instruction.h). Branch types are zero-based on disk.
RECORD_SIZE = 512
IS_BRANCH = 8
TAKEN = 9
SRC_MEM_SIZE = slice(112, 116)
DST_MEM_SIZE = slice(116, 118)
INSTR_TYPE = 119
SIMD = 2
BRANCH_TYPE = 120  # reserved[0]
FEATURES = 121
TRACER_ID = 122
EXTRA_DST = slice(123, 126)
EXTRA_SRC = slice(126, 128)
EXPLICIT_BRANCH_TYPE = 0x01
FLAGS_REGISTER = 0x02
EXTENDED_REGISTERS = 0x08
QEMU_RAW2CHAMPSIM = 4

SP, PC, LR = 6, 26, 94
SCALABLE_IDS = set(range(128, 146))  # P0-P15, FFR and ZA. Z0-Z31 alias V0-V31.
VALID_IDS = {0, SP, 25, PC, 200, *range(64, 95), *range(96, 128), *SCALABLE_IDS}


class Branch(IntEnum):
    DIRECT_JUMP = 0
    INDIRECT = 1
    CONDITIONAL = 2
    DIRECT_CALL = 3
    INDIRECT_CALL = 4
    RETURN = 5
    OTHER = 6
    NOT_BRANCH = 7


@contextmanager
def open_trace(path):
    """Stream uncompressed or zstd data without materializing a full trace."""
    if not path.endswith(".zst"):
        with open(path, "rb") as trace:
            yield trace
        return

    with subprocess.Popen(["zstd", "-dc", "--", path], stdout=subprocess.PIPE) as proc:
        try:
            yield proc.stdout
        finally:
            # Close before waiting, including when a failed check ends the scan.
            proc.stdout.close()
        if proc.wait():
            raise SystemExit(f"Failed to decompress {path}")


def records(path):
    with open_trace(path) as trace:
        count = 0
        while True:
            rec = trace.read(RECORD_SIZE)
            if not rec:
                break
            count += 1
            if len(rec) != RECORD_SIZE:
                raise SystemExit(f"Record {count} truncated to {len(rec)} bytes")
            yield rec
        if not count:
            raise SystemExit("Empty trace")


def branch_type(rec, index):
    # A zero type is a direct jump only when explicitly advertised.
    required = EXPLICIT_BRANCH_TYPE | FLAGS_REGISTER
    if rec[FEATURES] & required != required or rec[TRACER_ID] != QEMU_RAW2CHAMPSIM:
        raise SystemExit(f"Record {index}: missing QEMU v2 feature bits or tracer ID")
    try:
        kind = Branch(rec[BRANCH_TYPE])
    except ValueError:
        raise SystemExit(f"Record {index}: invalid branch type {rec[BRANCH_TYPE]}")
    if rec[IS_BRANCH] != int(kind != Branch.NOT_BRANCH):
        raise SystemExit(f"Record {index}: is_branch={rec[IS_BRANCH]} disagrees with {kind.name}")
    if rec[TAKEN] > 1 or (kind == Branch.NOT_BRANCH and rec[TAKEN]):
        raise SystemExit(f"Record {index}: invalid branch_taken={rec[TAKEN]}")
    if kind not in (Branch.CONDITIONAL, Branch.OTHER, Branch.NOT_BRANCH) and not rec[TAKEN]:
        raise SystemExit(f"Record {index}: {kind.name} must be taken")
    return kind


def check_record(rec, index):
    kind = branch_type(rec, index)
    dst = rec[10:12]
    src = rec[12:16]
    if rec[FEATURES] & EXTENDED_REGISTERS:
        dst += rec[EXTRA_DST]
        src += rec[EXTRA_SRC]
    if not VALID_IDS.issuperset(src + dst):
        raise SystemExit(f"Record {index}: invalid AArch64 register in {list(src + dst)}")
    if not SCALABLE_IDS.isdisjoint(src + dst) and rec[INSTR_TYPE] != SIMD:
        raise SystemExit(f"Record {index}: predicate, FFR or ZA register on a non-SIMD instruction")
    for regs in (src, dst):
        ids = list(filter(None, regs))
        if len(set(ids)) != len(ids):
            raise SystemExit(f"Record {index}: duplicate register in {ids}")
    if kind != Branch.NOT_BRANCH and PC not in dst:
        raise SystemExit(f"Record {index}: {kind.name} missing PC destination")
    if kind in (Branch.DIRECT_CALL, Branch.INDIRECT_CALL) and LR not in dst:
        raise SystemExit(f"Record {index}: call missing LR destination")
    # RET Xn names the return register. RETAA/RETAB also read SP.
    if kind == Branch.RETURN and not (64 <= src[0] <= 94 and not any(src[1:]) or
                                      sorted(filter(None, src)) == [SP, LR]):
        raise SystemExit(f"Record {index}: invalid return dependencies")
    if kind in (Branch.DIRECT_CALL, Branch.INDIRECT_CALL, Branch.RETURN) and SP in dst:
        raise SystemExit(f"Record {index}: unexpected SP write in {kind.name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", help="uncompressed or .zst trace")
    args = parser.parse_args()
    for count, rec in enumerate(records(args.trace), 1):
        check_record(rec, count)
    print(f"{count} records: ALL PROPERTIES HOLD")


if __name__ == "__main__":
    main()
