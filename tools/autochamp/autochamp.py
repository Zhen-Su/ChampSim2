#!/usr/bin/env python3
"""Run ChampSim2 configuration sweeps on single traces or multi-core groups (Python 3.11+)."""

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import csv
from collections import defaultdict
from datetime import datetime
import json
import math
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import time
import tomllib

from multicore import core_count, generate
from stats import FIELDS, WEIGHTED_FIELDS, multicore_fields, read_stats, weighted_stats


HERE = Path(__file__).resolve().parent
PLAN_KEYS = {"binary", "jobs", "warmup", "instructions", "trace_version", "traces",
             "files", "baseline", "config", "metrics", "no_repeat", "segment", "cores", "group"}
COLUMNS = ("job", "config", "trace", "status", "error", "seconds", "ipc_speedup", *FIELDS)
SEGMENT_COLUMNS = ("workload", "cluster", "weight")
WEIGHTED_COLUMNS = ("workload", "config", "segments", "status", "error", "ipc_speedup", *WEIGHTED_FIELDS)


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


def workload_name(name):
    if not isinstance(name, str) or not name.strip() or name.lstrip().startswith(("=", "+", "-", "@")):
        raise ValueError(f"Expected a nonempty spreadsheet-safe workload name, got {name!r}")
    return name


def weight(value):
    if type(value) not in (int, float) or not math.isfinite(value) or value <= 0:
        raise ValueError(f"Expected a finite positive segment weight, got {value!r}")
    return value


def simpoint_weights(path, size):
    """Read the SimPoint weight/cluster format. File order is immaterial."""
    weights = {}
    for number, line in enumerate(path.read_text(encoding="utf-8-sig").splitlines(), 1):
        text = line.partition("#")[0].strip()
        if not text:
            continue
        try:
            fraction, cluster = text.split()
            index = int(cluster)
            value = weight(float(fraction))
        except ValueError as exc:
            raise ValueError(f"{path}:{number}: expected a positive weight and a cluster ID") from exc
        if not 0 <= index < size or index in weights:
            raise ValueError(f"{path}:{number}: duplicate or out-of-range cluster ID {index}")
        weights[index] = value
    if len(weights) != size:
        raise ValueError(f"Expected one SimPoint weight per trace, got {len(weights)} for {size} traces")
    return weights


def trace_inputs(plan, args, base, cores):
    segments = {}
    if cores > 1:
        if "segment" in plan or args.simpoint_weights or args.workload is not None:
            raise ValueError("Segments and SimPoint weights require a single-core plan")
        if "group" in plan:
            if args.traces or "traces" in plan:
                raise ValueError("Use [[group]] without a trace list or trace overrides")
            groups = plan["group"]
        else:
            # A positional override or top-level list always denotes ONE group.
            groups = [{"name": "default", "traces": args.traces or strings(plan, "traces")}]
        if not isinstance(groups, list) or not groups:
            raise ValueError("Expected one or more [[group]] tables")
        bundles = {}
        for group in groups:
            check_keys(group, {"name", "traces"}, "group")
            name = workload_name(group.get("name"))
            if name in bundles:
                raise ValueError(f"Duplicate group name {name!r}")
            paths = [input_file(Path.cwd() if args.traces else base, p) for p in strings(group, "traces")]
            if len(paths) != cores or len({Path(p).resolve() for p in paths}) != cores:
                raise ValueError(f"Group {name!r} requires {cores} distinct traces in CPU order")
            bundles[name] = paths
        return bundles, segments
    if "group" in plan:
        raise ValueError("[[group]] requires cores > 1")
    if "segment" in plan:
        if args.traces or "traces" in plan or args.simpoint_weights or args.workload is not None:
            raise ValueError("Use [[segment]] alone, without trace overrides, traces or SimPoint flags")
        if not isinstance(plan["segment"], list) or not plan["segment"]:
            raise ValueError("Expected one or more [[segment]] tables")
        weighted = {}
        for segment in plan["segment"]:
            check_keys(segment, {"workload", "trace", "weight", "warmup", "instructions"}, "segment")
            name = workload_name(segment.get("workload"))
            path = input_file(base, segment.get("trace"))
            if path in segments:
                raise ValueError(f"Duplicate segment trace: {path}")
            if weighted.setdefault(name, "weight" in segment) != ("weight" in segment):
                raise ValueError(f"Supply weights for every segment of {name!r}, or none")
            info = {"workload": name, "weight": weight(segment["weight"]) if "weight" in segment else None}
            for key, minimum in (("warmup", 0), ("instructions", 1)):
                if key in segment:
                    info[key] = count(segment[key], key, minimum)
            segments[path] = info
        return {path: [path] for path in segments}, segments

    traces = ([input_file(Path.cwd(), name) for name in args.traces] if args.traces else
              [input_file(base, name) for name in strings(plan, "traces")])
    if args.simpoint_weights:
        name = workload_name(args.workload if args.workload is not None else args.simpoint_weights.stem)
        weights = simpoint_weights(args.simpoint_weights, len(traces))
        segments = {path: {"workload": name, "cluster": i, "weight": weights[i]} for i, path in enumerate(traces)}
    elif args.workload is not None:
        raise ValueError("--workload requires --simpoint-weights")
    if not traces or len({Path(path).resolve() for path in traces}) != len(traces):
        raise ValueError("Supply at least one trace, with no duplicate paths")
    return {path: [path] for path in traces}, segments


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

    cores = core_count(plan.get("cores", 1))
    bundles, segments = trace_inputs(plan, args, base, cores)
    no_repeat = plan.get("no_repeat", bool(segments) or cores > 1)
    if type(no_repeat) is not bool:
        raise ValueError("no_repeat must be a boolean")
    no_repeat = no_repeat or args.no_repeat
    for trace in (path for paths in bundles.values() for path in paths):
        name = Path(trace).name
        if name.endswith((".raw", ".raw.zst")):
            raise ValueError(f"Convert {name} with raw2champsim before running a batch")
        expected = 2 if "champsim2" in name else 1 if "champsimtrace" in name else None
        if expected is not None and version != expected:
            raise ValueError(f"Trace name conflicts with trace_version={version}: {name}")

    metrics = strings(plan, "metrics")
    reserved = {*COLUMNS, *SEGMENT_COLUMNS}
    if cores > 1:
        reserved.update(("group", *multicore_fields(cores)))
    # A named global counter opts into the usual strict metric validation.
    # It should still appear just once in the CSV.
    if len(set(metrics)) != len(metrics) or any(
        (key in reserved and not key.startswith(("numa.", "coherence."))) or
        not all(part.isidentifier() for part in key.split(".")) for key in metrics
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
        for trace, paths in bundles.items():
            directory = out / f"{len(jobs) + 1:05d}"
            segment = segments.get(trace, {})
            argv = [binary, *flags, "--trace-version", str(version), "--hide-heartbeat",
                    *(["--no-repeat"] if no_repeat else []),
                    "-w", str(segment.get("warmup", warmup)), "-i", str(segment.get("instructions", instructions)),
                    "--toml", str(directory / "stats.toml"), "--", *paths]
            jobs.append({"config": name, "trace": trace, "argv": argv, **({"traces": paths} if cores > 1 else {})})

    return out, {"format": 2 if cores > 1 else 1, "cores": cores, "cwd": str(Path.cwd()), "workers": workers, "timeout": args.timeout,
                 "warmup": warmup, "instructions": instructions, "trace_version": version,
                 "no_repeat": no_repeat, "segments": segments,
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


def write_csv(path, columns, rows):
    with tempfile.NamedTemporaryFile(dir=path.parent, mode="w", encoding="utf-8-sig", newline="", delete=False) as stream:
        writer = csv.DictWriter(stream, fieldnames=columns)
        writer.writeheader()
        writer.writerows(rows)
    Path(stream.name).replace(path)


def weighted_summary(rows, segments, baseline):
    """Produce one row per workload and configuration. Never discard failed samples."""
    expected = defaultdict(set)
    for trace, segment in segments.items():
        expected[segment["workload"]].add(trace)
    grouped = defaultdict(list)
    for row in rows:
        grouped[row["workload"], row["config"]].append(row)
    combined = []
    baseline_ipc = {}
    for (name, config), group in grouped.items():
        if len(group) != len(expected[name]) or {row["trace"] for row in group} != expected[name]:
            raise ValueError(f"Missing or duplicate segments in manifest for {name!r}, {config!r}")
        result = {"workload": name, "config": config, "segments": len(group), "status": "ok"}
        failed = [row["job"] for row in group if row["status"] != "ok"]
        if failed:
            result.update(status="failed", error=f"Failed jobs: {', '.join(failed)}")
        else:
            result.update(weighted_stats(group))
            if config == baseline:
                baseline_ipc[name] = result["ipc"]
        combined.append(result)
    for row in combined:
        if row["status"] == "ok" and row["workload"] in baseline_ipc:
            row["ipc_speedup"] = row["ipc"] / baseline_ipc[row["workload"]]
    return combined


def collect(out):
    # Rebuild from local run artifacts only. Never execute commands from a saved manifest.
    manifest = json.loads((out / "manifest.json").read_text(encoding="utf-8"))
    cores = core_count(manifest.get("cores", 1))
    if manifest["format"] != (2 if cores > 1 else 1) or not manifest["jobs"]:
        raise ValueError("Unsupported or empty AutoChamp manifest")
    metrics = tuple(manifest["metrics"])
    segments = manifest.get("segments", {})
    baseline_ipc = {}
    rows = []
    failed = 0
    for index, job in enumerate(manifest["jobs"], 1):
        directory = out / f"{index:05d}"
        row = {"job": directory.name, "config": job["config"], "trace": job["trace"],
               "status": "ok", "error": ""}
        segment = segments[job["trace"]] if segments else {}
        if cores > 1:
            if not isinstance(job["traces"], list) or len(job["traces"]) != cores:
                raise ValueError(f"Expected {cores} traces for group {job['trace']!r}")
            row["group"] = row.pop("trace")
            row.update({f"cpu{i}.trace": p for i, p in enumerate(job["traces"])})
            row["num_cpus"] = cores
        if segments:
            row.update({key: segment.get(key) for key in SEGMENT_COLUMNS})
        try:
            status = json.loads((directory / "status.json").read_text(encoding="utf-8"))
            row["seconds"] = status["seconds"]
            if status["error"]:
                raise ValueError(status["error"])
            row.update(read_stats(directory / "stats.toml", trace_version=manifest["trace_version"],
                                  warmup=segment.get("warmup", manifest["warmup"]),
                                  instructions=segment.get("instructions", manifest["instructions"]),
                                  no_repeat=manifest.get("no_repeat", False),
                                  trace=job["traces"] if cores > 1 else job["trace"],
                                  metrics=metrics, command_line=" ".join(job["argv"])))
            if job["config"] == manifest["baseline"]:
                baseline_ipc[job["trace"]] = row["ipc"]
        except (OSError, ValueError, KeyError, TypeError) as exc:
            failed += 1
            row.update(status="failed", error=str(exc))
            print(f"{directory.name}: {exc} (see {directory / 'sim.log'})", file=sys.stderr)
        rows.append(row)

    for row in rows:
        label = row["group" if cores > 1 else "trace"]
        if row["status"] == "ok" and label in baseline_ipc:
            row["ipc_speedup"] = row["ipc"] / baseline_ipc[label]

    summary = out / "summary.csv"
    columns = ["group" if key == "trace" and cores > 1 else key for key in COLUMNS]
    fields = dict.fromkeys((*columns, *multicore_fields(cores), *metrics, *(SEGMENT_COLUMNS if segments else ())))
    write_csv(summary, tuple(fields), rows)
    if segments:
        weighted = weighted_summary(rows, segments, manifest["baseline"])
        write_csv(out / "weighted.csv", WEIGHTED_COLUMNS, weighted)
        print(f"Weighted results: {out / 'weighted.csv'}")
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
    build = commands.add_parser("generate", help="copy cpu0 settings to all cores in a new runtime TOML")
    build.add_argument("--profile", type=Path, default=HERE.parents[1] / "configs/kunpeng.toml", help="single-core TOML template")
    build.add_argument("--cores", type=int, required=True, help="number of identical cores in the target binary")
    build.add_argument("--cpu-to-node", help="comma-separated node IDs in CPU order, enables NUMA")
    build.add_argument("--nodes", type=int, help="NUMA node count (default 4 with --cpu-to-node), enables NUMA")
    build.add_argument("-o", "--output", type=Path, required=True, help="new TOML file")
    launch = commands.add_parser("run", help="run every configuration against every trace")
    launch.add_argument("plan", type=Path, help="experiment plan in TOML")
    launch.add_argument("traces", nargs="*", metavar="TRACE", help="override the plan's trace list")
    launch.add_argument("--binary", help="override the simulator executable")
    launch.add_argument("--no-repeat", action="store_true", help="fail if any trace cannot supply the requested window in one pass")
    launch.add_argument("--simpoint-weights", type=Path, help="SimPoint weights file, one trace per cluster in cluster ID order")
    launch.add_argument("--workload", help="workload name when using --simpoint-weights (defaults to the weights filename stem)")
    launch.add_argument("-o", "--output", type=Path, help="new directory (default: tools/autochamp/results/<timestamp>)")
    launch.add_argument("-j", "--jobs", type=int, help="maximum concurrent simulations")
    launch.add_argument("--timeout", type=int, help="wall-clock limit per simulation in seconds")
    launch.add_argument("--dry-run", action="store_true", help="check inputs and show commands without writing files")
    gather = commands.add_parser("collect", help="regenerate summary.csv and any weighted.csv without rerunning simulations")
    gather.add_argument("output", type=Path, help="existing AutoChamp run directory")
    args = parser.parse_args()
    try:
        if args.action == "generate":
            return generate(args)
        return run(args) if args.action == "run" else collect(args.output.resolve())
    except (OSError, ValueError, KeyError, TypeError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    sys.exit(main())
