#!/usr/bin/env python3
"""Compare an AArch64 raw2champsim trace to the hot loop in microbench.S."""

import argparse
from collections import Counter

from props import Branch, DST_MEM_SIZE, INSTR_TYPE, SIMD, SRC_MEM_SIZE, branch_type, records


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", help="uncompressed or .zst trace")
    parser.add_argument("--limit", type=int, help="requested QEMU instruction limit")
    args = parser.parse_args()

    histogram = Counter()
    loads = stores = simd = 0
    for n, rec in enumerate(records(args.trace), 1):
        histogram[branch_type(rec, n)] += 1
        loads += any(rec[SRC_MEM_SIZE])
        stores += any(rec[DST_MEM_SIZE])
        simd += rec[INSTR_TYPE] == SIMD

    # A conditional branch at the cutoff has no successor to determine its
    # direction, so raw2champsim may intentionally drop that final record.
    if args.limit is not None and n not in (args.limit, args.limit - 1):
        raise SystemExit(f"Expected {args.limit} or {args.limit - 1} records, got {n}")

    calls = histogram[Branch.DIRECT_CALL]
    returns = histogram[Branch.RETURN]
    conditions = histogram[Branch.CONDITIONAL]
    branches = n - histogram[Branch.NOT_BRANCH]
    print(f"records={n} BL={calls} RET={returns} CBNZ={conditions} "
          f"loads={loads} stores={stores} SIMD={simd}")

    # Each nine-instruction iteration has one of each event. Allow for a
    # partial last iteration, one initialization store and two FMOVs.
    if not calls or abs(returns - calls) > 1 or abs(conditions - calls) > 1:
        raise SystemExit("Unbalanced BL, RET and CBNZ counts")
    for name, count, expected in (("branches", branches, 3), ("loads", loads, 1),
                                  ("stores", stores, 1), ("SIMD", simd, 1)):
        if abs(count / n - expected / 9) > 0.02:
            raise SystemExit(f"Unexpected {name} fraction: {count}/{n}, expected about {expected}/9")
    print("MIX OK")


if __name__ == "__main__":
    main()
