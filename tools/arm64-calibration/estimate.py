#!/usr/bin/env python3
"""Estimate starting A64 timing knobs from one native calibrate CSV."""

import argparse
import csv
import math

GROUPS = ("integer", "multiply", "divide", "fp", "simd", "load", "pair")


def read_measurements(source):
    costs = {}
    runs = set()
    for row in csv.DictReader(source):
        key = row["group"], int(row["chains"])
        ops, cycles = int(row["operations"]), int(row["median_cycles"])
        if key in costs or min(ops, cycles) <= 0:
            raise ValueError(f"duplicate case or invalid count for {key}")
        runs.add((int(row["cpu"]), ops, int(row["samples"])))
        costs[key] = cycles / ops
    if len(runs) != 1 or costs.keys() != {(g, n) for g in GROUPS for n in (1, 12)}:
        raise ValueError("expected one complete run with all 14 kernel results")
    return costs


def nearest(value):
    return max(1, math.floor(value + 0.5))


def estimate(costs):
    # The independent test measures aggregate rate. Prefer an interval
    # of one for pipelined units, or one port for sub-unit rates.
    ports = {g: nearest(1 / costs[g, 12]) for g in GROUPS}
    pair = min(2, ports["load"], nearest(costs["pair", 12] / costs["load", 12]))
    print("# Initial estimates only. Validate against separate workloads.")
    print("[ooo_cpu.cpu0.aarch64]")
    print("enabled = true")
    print(f"pair_agu_cost = {pair}")
    for group in GROUPS[:-1]:
        name = "agu" if group == "load" else group
        print(f"\n[ooo_cpu.cpu0.aarch64.{name}]")
        if group == "load":
            print(f"# L1 load-use {costs[group, 1]:.3f} cycles includes the cache. Leave agu.latency unchanged.")
        else:
            print(f"latency = {nearest(costs[group, 1])}")
        print(f"initiation_interval = {nearest(costs[group, 12])}")
        print(f"ports = {ports[group]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=argparse.FileType("r", encoding="utf-8-sig"))
    args = parser.parse_args()
    try:
        with args.csv as source:
            costs = read_measurements(source)
    except (csv.Error, KeyError, TypeError, ValueError, OverflowError) as exc:
        parser.error(f"invalid calibration file: {exc}")
    estimate(costs)


if __name__ == "__main__":
    main()
