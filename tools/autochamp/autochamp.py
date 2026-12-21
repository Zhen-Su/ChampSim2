#!/usr/bin/env python3
"""Run a matrix of single-core ChampSim2 configurations and traces (Python 3.11+)."""

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import csv
from datetime import datetime
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import time
import tomllib

from stats import FIELDS, read_stats


HERE = Path(__file__).resolve().parent
PLAN_KEYS = {"binary", "jobs", "warmup", "instructions", "trace_version", "traces",
             "files", "baseline", "config", "metrics"}
COLUMNS = ("job", "config", "trace", "status", "error", "seconds", "ipc_speedup", *FIELDS)


def check_keys(table, allowed, label):
    if not isinstance(table, dict):
        raise ValueError(f"Expected a table for {label}")
    unknown = set(table) - allowed
    if unknown:
        raise ValueError(f"Unknown {label} option(s): {', '.join(sorted(unknown))}")


def strings(table, key):
    values = table.get(key, [])
    if not isinstance(values, list) or not all(isinstance(v, str) and v.strip() for v in values):
        raise ValueError(f"{key} must be an array of nonempty strings")
    return values


def count(value, label, minimum=1):
    if type(value) is not int or not minimum <= value <= 2**63 - 1:
        raise ValueError(f"{label} must be an integer >= {minimum} within the simulator's range")
    return value


def input_file(base, filename):
    if not isinstance(filename, str) or not filename.strip():
        raise ValueError("Expected a nonempty file path")
    # ChampSim selects the decompressor from the path suffix. Keep a trace
    # symlink's .zst or .xz even when its target is a content-addressed file.
    path = (base / filename).absolute()
    if not path.is_file():
        raise ValueError(f"File not found: {path}")
    return str(path)


def prepare(args):
    plan_path = args.plan.resolve()
    base = plan_path.parent
    with plan_path.open("rb") as stream:
        plan = tomllib.load(stream)
    check_keys(plan, PLAN_KEYS, "plan")
    workers = count(args.jobs if args.jobs is not None else plan.get("jobs", 1), "jobs")
    if args.timeout is not None:
        count(args.timeout, "timeout")
    warmup = count(plan.get("warmup", 0), "warmup", 0)
    instructions = count(plan.get("instructions"), "instructions")
    version = count(plan.get("trace_version", 2), "trace_version")
    if version not in (1, 2):
        raise ValueError("trace_version must be 1 or 2")

    if args.binary is not None:
        binary = input_file(Path.cwd(), args.binary)
    else:
        binary = input_file(base, plan.get("binary", str(HERE.parents[1] / "bin/champsim")))
    if not os.access(binary, os.X_OK):
        raise ValueError(f"Simulator is not executable: {binary}")

    traces = ([input_file(Path.cwd(), name) for name in args.traces] if args.traces else
              [input_file(base, name) for name in strings(plan, "traces")])
    if not traces or len({Path(path).resolve() for path in traces}) != len(traces):
        raise ValueError("Supply at least one trace, with no duplicate paths")
    for trace in traces:
        name = Path(trace).name
        if name.endswith((".raw", ".raw.zst")):
            raise ValueError(f"Convert {name} with raw2champsim before running a batch")
        expected = 2 if "champsim2" in name else 1 if "champsimtrace" in name else None
        if expected is not None and version != expected:
            raise ValueError(f"Trace name conflicts with trace_version={version}: {name}")

    metrics = strings(plan, "metrics")
    if len(set(metrics)) != len(metrics) or any(
        key in COLUMNS or not all(part.isidentifier() for part in key.split(".")) for key in metrics
    ):
        raise ValueError("metrics must contain unique dotted ROI paths, e.g. cache.llc.prefetch.useful")

    configs = plan.get("config")
    if not isinstance(configs, list) or not configs:
        raise ValueError("Add at least one [[config]] table")
    variants = {}
    common = strings(plan, "files")
    for config in configs:
        check_keys(config, {"name", "files", "set"}, "config")
        name = config.get("name")
        if not isinstance(name, str) or not name.strip() or name in variants:
            raise ValueError(f"Expected a unique nonempty config name, got {name!r}")
        if name.lstrip().startswith(("=", "+", "-", "@")):
            raise ValueError(f"Config names cannot start with a spreadsheet formula prefix: {name!r}")
        flags = []
        for file in common + strings(config, "files"):
            flags += ["--config", input_file(base, file)]
        for setting in strings(config, "set"):
            key, _, value = setting.partition("=")
            if not key.strip() or not value.strip():
                raise ValueError(f"{name}: expected key=value, got {setting!r}")
            flags += ["--set", setting]
        variants[name] = flags

    baseline = plan.get("baseline")
    if baseline is not None and (not isinstance(baseline, str) or baseline not in variants):
        raise ValueError(f"Unknown baseline configuration: {baseline!r}")
    out = args.output or HERE / "results" / datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    out = out.resolve()
    jobs = []
    for name, flags in variants.items():
        for trace in traces:
            directory = out / f"{len(jobs) + 1:05d}"
            argv = [binary, *flags, "--trace-version", str(version), "--hide-heartbeat",
                    "-w", str(warmup), "-i", str(instructions),
                    "--toml", str(directory / "stats.toml"), "--", trace]
            jobs.append({"config": name, "trace": trace, "argv": argv})

    return out, {"format": 1, "cwd": str(Path.cwd()), "workers": workers, "timeout": args.timeout,
                 "warmup": warmup, "instructions": instructions, "trace_version": version,
                 "baseline": baseline, "metrics": metrics, "jobs": jobs}


def simulate(directory, job, timeout):
    directory.mkdir()
    start = time.monotonic()
    error = ""
    with (directory / "sim.log").open("wb") as log:
        try:
            proc = subprocess.run(job["argv"], stdout=log, stderr=subprocess.STDOUT,
                                  stdin=subprocess.DEVNULL, timeout=timeout)
            if proc.returncode:
                error = f"Simulator exited with code {proc.returncode}"
        except subprocess.TimeoutExpired:
            error = f"Timeout after {timeout}s"
        except OSError as exc:
            error = str(exc)
    status = {"seconds": round(time.monotonic() - start, 4), "error": error}
    (directory / "status.json").write_text(json.dumps(status) + "\n", encoding="utf-8")
    return error


def collect(out):
    # Rebuild from local run artifacts only. Never execute commands from a saved manifest.
    manifest = json.loads((out / "manifest.json").read_text(encoding="utf-8"))
    if manifest["format"] != 1 or not manifest["jobs"]:
        raise ValueError("Unsupported or empty AutoChamp manifest")
    metrics = tuple(manifest["metrics"])
    baseline_ipc = {}
    rows = []
    failed = 0
    for index, job in enumerate(manifest["jobs"], 1):
        directory = out / f"{index:05d}"
        row = {"job": directory.name, "config": job["config"], "trace": job["trace"],
               "status": "ok", "error": ""}
        try:
            status = json.loads((directory / "status.json").read_text(encoding="utf-8"))
            row["seconds"] = status["seconds"]
            if status["error"]:
                raise ValueError(status["error"])
            row.update(read_stats(directory / "stats.toml", trace_version=manifest["trace_version"],
                                  warmup=manifest["warmup"], instructions=manifest["instructions"],
                                  trace=job["trace"], metrics=metrics, command_line=" ".join(job["argv"])))
            if job["config"] == manifest["baseline"]:
                baseline_ipc[job["trace"]] = row["ipc"]
        except (OSError, ValueError, KeyError, TypeError) as exc:
            failed += 1
            row.update(status="failed", error=str(exc))
            print(f"{directory.name}: {exc} (see {directory / 'sim.log'})", file=sys.stderr)
        rows.append(row)

    for row in rows:
        if row["status"] == "ok" and row["trace"] in baseline_ipc:
            row["ipc_speedup"] = row["ipc"] / baseline_ipc[row["trace"]]

    summary = out / "summary.csv"
    with tempfile.NamedTemporaryFile(dir=out, mode="w", encoding="utf-8-sig", newline="", delete=False) as stream:
        writer = csv.DictWriter(stream, fieldnames=(*COLUMNS, *metrics))
        writer.writeheader()
        writer.writerows(rows)
    Path(stream.name).replace(summary)
    print(f"{len(rows) - failed} succeeded, {failed} failed. Summary: {summary}")
    return int(bool(failed))


def run(args):
    out, manifest = prepare(args)
    jobs = manifest["jobs"]
    if args.dry_run:
        for job in jobs:
            print(f"{job['config']}: {shlex.join(job['argv'])}")
        print(f"{len(jobs)} jobs, up to {manifest['workers']} at once")
        return 0

    out.mkdir(parents=True, exist_ok=False)
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"Running {len(jobs)} jobs in {out}", flush=True)
    with ThreadPoolExecutor(max_workers=manifest["workers"]) as pool:
        pending = {pool.submit(simulate, out / f"{i:05d}", job, args.timeout): i
                   for i, job in enumerate(jobs, 1)}
        try:
            for finished, future in enumerate(as_completed(pending), 1):
                index = pending[future]
                try:
                    error = future.result()
                except OSError as exc:
                    # A job could not create its directory, log or status.
                    # Collection marks missing status files as failed rows.
                    error = str(exc)
                print(f"[{finished}/{len(jobs)}] {index:05d} {jobs[index - 1]['config']} "
                      f"{error or 'finished'}", flush=True)
        except KeyboardInterrupt:
            for future in pending:
                future.cancel()
            raise
    return collect(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    launch = commands.add_parser("run", help="run every configuration against every trace")
    launch.add_argument("plan", type=Path, help="experiment plan in TOML")
    launch.add_argument("traces", nargs="*", metavar="TRACE", help="override the plan's trace list")
    launch.add_argument("--binary", help="override the simulator executable")
    launch.add_argument("-o", "--output", type=Path, help="new directory (default: tools/autochamp/results/<timestamp>)")
    launch.add_argument("-j", "--jobs", type=int, help="maximum concurrent simulations")
    launch.add_argument("--timeout", type=int, help="wall-clock limit per simulation in seconds")
    launch.add_argument("--dry-run", action="store_true", help="check inputs and show commands without writing files")
    gather = commands.add_parser("collect", help="regenerate summary.csv without rerunning simulations")
    gather.add_argument("output", type=Path, help="existing AutoChamp run directory")
    args = parser.parse_args()
    try:
        return run(args) if args.action == "run" else collect(args.output.resolve())
    except (OSError, ValueError, KeyError, TypeError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    sys.exit(main())
