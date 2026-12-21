#!/usr/bin/env python3
"""Capture the native calibration loop bodies under QEMU and compare cycles per operation."""

import argparse
import csv
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import tomllib

from estimate import read_measurements


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
TRACER = ROOT / "tracer/qemu"
OPS = 96
INSNS = OPS + 2  # SUBS and B.NE
GUARD = 32      # Extra rounds for in-flight instructions at the end of the ROI.


def run(command, log, timeout=60):
    with log.open("w") as stream:
        result = subprocess.run(command, stdout=stream, stderr=subprocess.STDOUT, timeout=timeout)
    if result.returncode:
        raise ValueError(f"{command[0]} exited with code {result.returncode}, see {log}")
    return log.read_text(errors="replace")


def capture(args, name, path):
    rounds = args.rounds + args.warmup + GUARD
    guest = path / "guest"
    run([args.cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x40080000", "-Wl,--build-id=none",
         f"-DKERNEL={name}", f"-DROUNDS={rounds}", HERE / "capture.S", args.out / "loops.o",
         "-o", guest], path / "build.log")
    options = f"{args.plugin},outdir={path},vcpus=0,roi=markers,arch=aarch64,values=off"
    log = run([args.qemu, "-M", "virt", "-cpu", "cortex-a72", "-m", "128M", "-smp", "1",
               "-display", "none", "-monitor", "none", "-serial", "none", "-nic", "none",
               "-no-reboot", "-kernel", guest, "-plugin", options], path / "qemu.log")
    if "ROI complete" not in log or "ERROR:" in log or "mem ops dropped" in log:
        raise ValueError(f"capture failed, see {path / 'qemu.log'}")
    raw = path / "trace_vcpu0.raw.zst"
    trace = path / "trace_vcpu0.champsim2.zst"
    converted = run([args.converter, raw, trace], path / "converter.log")
    # One NOP after the final branch supplies its successor to the converter.
    expected = {"Written instructions": rounds * INSNS + 1, "Branches": rounds,
                "Decode failures": 0, "Mem op overflows": 0,
                "Memory instructions": rounds * OPS if name.startswith(("load_", "pair_")) else 0}
    for label, count in expected.items():
        if not re.search(rf"^\s*{label}:\s+{count}\b", converted, re.MULTILINE):
            raise ValueError(f"expected {label}={count}, see {path / 'converter.log'}")
    return trace


def compare(args, name, native):
    path = args.out / name
    path.mkdir()
    trace = capture(args, name, path)
    stats = path / "stats.toml"
    command = [args.binary, "--trace-version", "2", "--no-repeat", "--hide-heartbeat"]
    for config in [ROOT / "configs/arm64.toml", *args.config, args.timing]:
        command += ["--config", config]
    command += ["-w", str(args.warmup * INSNS), "-i", str(args.rounds * INSNS), "--toml", stats, "--", trace]
    run(command, path / "sim.log", timeout=180)
    with stats.open("rb") as source:
        roi = tomllib.load(source)["phase"]["simulation"]["roi"]
    core = roi["core"]["cpu0"]
    retired, cycles = core["instructions"], core["cycles"]
    if retired < args.rounds * INSNS or core["aarch64"]["opcode_records"] != retired or cycles <= 0:
        raise ValueError(f"incomplete simulation or missing A64 metadata in {stats}")
    # The final retirement cycle can overshoot the instruction target.
    simulated = cycles / retired * INSNS / OPS
    error = 100 * (simulated / native - 1)
    return {"case": name, "native_cycles_per_op": native, "sim_cycles_per_op": simulated,
            "error_pct": error, "absolute_error_pct": abs(error), "sim_retired": retired,
            "sim_cycles": cycles, "sim_ipc": retired / cycles, "sim_branch_mpki": 1000 * core["total_mispredicts"] / retired,
            "sim_l1d_load_mpki": 1000 * roi["cache"]["cpu0_l1d"]["cpu0"].get("load_miss", 0) / retired}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=Path, help="complete PMU run from calibrate")
    parser.add_argument("--timing", type=Path, required=True, help="timing overlay applied last")
    parser.add_argument("--config", type=Path, action="append", default=[], help="extra overlay after configs/arm64.toml")
    parser.add_argument("-o", "--out", type=Path, required=True, help="new output directory")
    parser.add_argument("--case", action="append", help="restrict to GROUP_CHAINS, e.g. fp_divide_1 (repeatable)")
    parser.add_argument("--warmup", type=int, default=32, help="warmup rounds")
    parser.add_argument("--rounds", type=int, default=256, help="measured rounds")
    parser.add_argument("--binary", type=Path, default=ROOT / "bin/champsim")
    parser.add_argument("--plugin", type=Path, default=TRACER / "plugin/champsim_tracer.so")
    parser.add_argument("--converter", type=Path, default=TRACER / "converter/raw2champsim")
    parser.add_argument("--cc", default=os.environ.get("AARCH64_CC", "gcc" if platform.machine() == "aarch64" else "aarch64-linux-gnu-gcc"))
    parser.add_argument("--qemu", default=os.environ.get("QEMU_AARCH64", "qemu-system-aarch64"))
    args = parser.parse_args()
    args.out, args.plugin = args.out.absolute(), args.plugin.absolute()
    if args.rounds <= 0 or args.warmup < 0 or args.rounds + args.warmup + GUARD > 65535:
        parser.error("need positive rounds and nonnegative warmup with at most 65503 rounds combined")
    if "," in str(args.out) + str(args.plugin):
        parser.error("QEMU plugin and output paths cannot contain commas")
    for path in (args.binary, args.converter, args.plugin, args.timing, *args.config):
        if not path.is_file():
            parser.error(f"missing file {path}")
    try:
        with args.csv.open(encoding="utf-8-sig") as source:
            costs = {f"{g}_{n}": cost for (g, n), cost in read_measurements(source).items()}
        if args.case:
            costs = {case: costs[case] for case in args.case}
        args.out.mkdir(parents=True)
        run([args.cc, "-DCALIBRATION_GUEST", "-c", HERE / "loops.S", "-o", args.out / "loops.o"],
            args.out / "build.log")
        rows = [compare(args, case, native) for case, native in costs.items()]
        with (args.out / "comparison.csv").open("x", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
            writer.writeheader()
            writer.writerows(rows)
    except (OSError, ValueError, KeyError, TypeError, csv.Error, subprocess.TimeoutExpired) as exc:
        print(f"Calibration replay failed: {exc}", file=sys.stderr)
        return 1
    print(f"Compared {len(rows)} cases in {args.out / 'comparison.csv'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
