#!/usr/bin/env python3
"""Estimate starting A64 timing knobs from one native calibrate CSV."""

import argparse
import csv
import math

BASE_GROUPS = ("integer", "multiply", "divide", "fp", "simd", "load", "pair")
EXTRA_GROUPS = ("fp_multiply", "fp_divide", "fp_sqrt", "fp_fma", "simd_fp_add",
                "simd_fp_multiply", "simd_divide", "simd_sqrt", "simd_fma")
GROUPS = BASE_GROUPS + EXTRA_GROUPS


def read_measurements(source):
    costs = {}
    runs = set()
    for row in csv.DictReader(source):
        key = row["group"], int(row["chains"])
        ops, cycles = int(row["operations"]), int(row["median_cycles"])
        cpu, samples = int(row["cpu"]), int(row["samples"])
        if key in costs or cpu < 0 or min(ops, cycles, samples) <= 0:
            raise ValueError(f"duplicate case or invalid count for {key}")
        runs.add((cpu, ops, samples))
        costs[key] = cycles / ops
    complete = any(costs.keys() == {(g, n) for g in groups for n in (1, 12)}
                   for groups in (BASE_GROUPS, GROUPS))
    if len(runs) != 1 or not complete:
        raise ValueError("expected one complete run with all 32 kernel results or all 14 legacy results")
    return costs


def nearest(value):
    return max(1, math.floor(value + 0.5))


def resources(cost, fit):
    if not fit:
        return nearest(1 / cost), nearest(cost)
    # Match the independent chains' cycles per operation with a ratio
    # of integers. Break ties in favor of fewer effective ports.
    candidates = [(n, nearest(n * cost)) for n in range(1, 5)]
    return min(candidates, key=lambda p: abs(p[1] / p[0] - cost))


def estimate(costs, fp_simd_ports=None, fit_throughput=False, early_load=False):
    groups = [g for g in GROUPS if (g, 12) in costs]
    rates = {g: resources(costs[g, 12], fit_throughput) for g in groups}
    pair = min(2, rates["load"][0], nearest(costs["pair", 12] / costs["load", 12]))
    print("# Initial estimates only. Validate against separate workloads.")
    if fit_throughput:
        # Each pair is two data fragments in the timing model. The L1D
        # divides its tag budget between the PTW and core. The one-cycle
        # DTLB admits new requests before releasing the previous batch.
        fragments = max(1 / costs["load", 12], 2 / costs["pair", 12])
        width = min(8, max(2, math.ceil(fragments)))
        print("# Effective throughput limits for the default single-core topology.")
        print("# Port counts and intervals jointly fit rates, without identifying physical units.")
        print(f"[ooo_cpu.cpu0]\nlq_width = {width}")
        print(f"[cache.cpu0_l1d]\nmax_tag_check = {2 * width}")
        print(f"[cache.cpu0_dtlb]\nmax_tag_check = {2 * width}\n")
    print("[ooo_cpu.cpu0.aarch64]")
    print("enabled = true")
    if early_load:
        print("early_load = true")
    print(f"pair_agu_cost = {pair}")
    if fp_simd_ports is not None:
        print(f"fp_simd_ports = {fp_simd_ports}")
    for group in groups:
        if group == "pair":
            continue
        name = "agu" if group == "load" else group
        print(f"\n[ooo_cpu.cpu0.aarch64.{name}]")
        if group == "load":
            print(f"# L1 load-use {costs[group, 1]:.3f} cycles includes the cache. Leave agu.latency unchanged.")
        else:
            print(f"latency = {nearest(costs[group, 1])}")
        ports, interval = rates[group]
        print(f"initiation_interval = {interval}")
        print(f"ports = {ports}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=argparse.FileType("r", encoding="utf-8-sig"))
    parser.add_argument("--fp-simd-ports", type=int, help="known shared FP and vector issue limit per cycle")
    parser.add_argument("--fit-throughput", action="store_true",
                        help="fit fractional issue rates and size the load queue and cache tag bandwidth")
    parser.add_argument("--early-load", action="store_true",
                        help="overlap queue admission of ordinary A64 loads with the last AGU cycle")
    args = parser.parse_args()
    if args.fp_simd_ports is not None and not 1 <= args.fp_simd_ports <= 65535:
        parser.error("--fp-simd-ports must be in the range 1 to 65535")
    try:
        with args.csv as source:
            costs = read_measurements(source)
    except (csv.Error, KeyError, TypeError, ValueError, OverflowError) as exc:
        parser.error(f"invalid calibration file: {exc}")
    estimate(costs, args.fp_simd_ports, args.fit_throughput, args.early_load)


if __name__ == "__main__":
    main()
