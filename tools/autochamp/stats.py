"""Extract ROI measurements from ChampSim2 statistics TOML."""

import math
from pathlib import Path
import tomllib


_CACHES = ("l1d", "l2c", "llc")
_SHARED = {
    "numa": ("local_requests", "remote_requests", "queue_full_cycles"),
    "coherence": ("read_requests", "exclusive_requests", "upgrades", "invalidations",
                  "acknowledgements", "transfers", "ownership_changes", "false_sharing_candidates",
                  "remote_transfers", "control_bytes", "data_bytes", "remote_bytes",
                  "service_ps", "queue_delay_ps", "line_wait_ps"),
}
FIELDS = (
    "instructions", "cycles", "ipc", "total_branches", "total_mispredicts",
    "branch_mpki", "branch_accuracy_pct",
    *(f"{level}_load_{field}" for level in _CACHES for field in ("hit", "miss", "hit_pct", "miss_pct")),
    *(f"{level}_load_mpki" for level in _CACHES),
)
WEIGHTED_FIELDS = (
    "measured_instructions", "cpi", "ipc", "branch_mpki", "branch_accuracy_pct",
    *(f"{level}_load_{field}" for level in _CACHES for field in ("mpki", "hit_pct", "miss_pct")),
)


def _table(document: dict, path: str, *, optional: bool = False) -> dict:
    table = document
    for key in path.split("."):
        if optional and key not in table:
            return {}
        table = table.get(key)
        if not isinstance(table, dict):
            raise ValueError(f"Missing or invalid statistics table [{path}]")
    return table


def _counter(table: dict, key: str, *, positive: bool = False) -> int:
    value = table.get(key)
    # TOML booleans must not pass as integer counters.
    if type(value) is not int or value < (1 if positive else 0):
        kind = "positive" if positive else "nonnegative"
        raise ValueError(f"Expected a {kind} integer for ROI {key}, got {value!r}")
    return value


def multicore_fields(cores):
    if cores == 1:
        return ()
    return ("num_cpus", "elapsed_ns", "throughput_mips",
            *(f"cpu{i}.{k}" for i in range(cores) for k in ("trace", "trace_reopens", *FIELDS)),
            *(f"{name}.{k}" for name, keys in _SHARED.items() for k in keys))


def _core_counts(document, cpu, trace, instructions, no_repeat):
    recorded = _table(document, "phase.simulation.trace").get(cpu)
    if recorded != trace:
        raise ValueError(f"Expected phase.simulation.trace.{cpu} = {trace!r}, got {recorded!r}")
    # Retirement can overshoot the instruction budget on the last cycle
    # except when --no-repeat enforces an exact measurement window.
    core = _table(document, f"phase.simulation.roi.core.{cpu}")
    counts = {k: _counter(core, k, positive=True) for k in ("instructions", "cycles")}
    retired = counts["instructions"]
    if retired < instructions:
        raise ValueError(f"{cpu}: only {retired} ROI instructions retired, expected at least {instructions}")
    if no_repeat:
        meta = document["meta"]
        if meta.get("no_repeat") is not True or _counter(_table(meta, "trace_reopens"), cpu) != 0:
            raise ValueError(f"{cpu}: expected single-pass statistics with no trace reopens")
        if retired != instructions:
            raise ValueError(f"{cpu}: single pass retired {retired} instructions, expected exactly {instructions}")
    for key in ("total_branches", "total_mispredicts"):
        counts[key] = _counter(core, key)
    if counts["total_mispredicts"] > counts["total_branches"]:
        raise ValueError(f"{cpu}: ROI total_mispredicts exceeds total_branches")
    for level in _CACHES:
        name = level if level == "llc" else f"{cpu}_{level}"
        cache = _table(document, f"phase.simulation.roi.cache.{name}.{cpu}", optional=True)
        for key in ("load_hit", "load_miss"):
            counts[f"{level}_{key}"] = _counter(cache, key) if key in cache else None
    return counts


def _summarize(counts):
    """Compute rates after summing counters across the participating cores."""
    def total(key):
        values = [c[key] for c in counts]
        return None if None in values else sum(values)

    retired, cycles = total("instructions"), max(c["cycles"] for c in counts)
    branches, wrong = total("total_branches"), total("total_mispredicts")
    row = {
        "instructions": retired, "cycles": cycles, "ipc": retired / cycles,
        "total_branches": branches, "total_mispredicts": wrong,
        "branch_mpki": 1000 * wrong / retired,
        "branch_accuracy_pct": 100 * (branches - wrong) / branches if branches else None,
    }
    for level in _CACHES:
        prefix = f"{level}_load_"
        hits, misses = total(prefix + "hit"), total(prefix + "miss")
        loads = hits + misses if hits is not None and misses is not None else None
        row[prefix + "hit"] = hits
        row[prefix + "miss"] = misses
        row[prefix + "hit_pct"] = 100 * hits / loads if loads else None
        row[prefix + "miss_pct"] = 100 * misses / loads if loads else None
    for level in _CACHES:
        misses = row[f"{level}_load_miss"]
        row[f"{level}_load_mpki"] = 1000 * misses / retired if misses is not None else None
    return row


def read_stats(path: Path, *, trace_version: int, warmup: int, instructions: int, trace: str | list[str],
               metrics: tuple[str, ...] = (), command_line: str | None = None,
               no_repeat: bool = False) -> dict[str, object]:
    """Validate run identity and compute ratios from unrounded counters.

    Undefined percentages and unavailable cache measurements are None, which
    csv.DictWriter emits as empty cells. Percentages use a 0–100 scale.
    Extra metrics are numeric TOML fields relative to phase.simulation.roi.
    """
    with path.open("rb") as stream:
        document = tomllib.load(stream)

    meta = _table(document, "meta")
    # Schema 2 adds Ramulator2 details and preserves the core and cache tables.
    schema = meta.get("schema_version")
    if type(schema) is not int or schema not in (1, 2):
        raise ValueError(f"Expected meta.schema_version 1 or 2, got {schema!r}")
    # main.cc joins the original argv with spaces. Check it against the saved
    # invocation so swapping two configs of the same trace cannot skew speedup.
    if command_line is not None and meta.get("command_line") != command_line:
        raise ValueError("Statistics command line does not match this job")
    traces = [trace] if isinstance(trace, str) else trace
    expected = {
        "num_cpus": len(traces),
        "trace_version": trace_version,
        "warmup_instructions": warmup,
        "simulation_instructions": instructions,
    }
    for key, value in expected.items():
        actual = meta.get(key)
        if type(actual) is not int or actual != value:
            raise ValueError(f"Expected meta.{key} = {value}, got {actual!r}")
    counts = [_core_counts(document, f"cpu{i}", name, instructions, no_repeat) for i, name in enumerate(traces)]
    row = _summarize(counts)
    if len(traces) > 1:
        # One common cycle unit is needed for sum(instructions)/max(cycles).
        frequencies = [_table(document, f"config.ooo_cpu.cpu{i}", optional=True).get("frequency")
                       for i in range(len(traces))]
        frequency = frequencies[0]
        if any(f != frequency for f in frequencies):
            raise ValueError("Multi-core IPC requires identical core frequencies")
        if frequency is not None:
            # Match static_environment.cc, which truncates the period to whole ps.
            if type(frequency) not in (int, float) or not 0 < frequency <= 1_000_000:
                raise ValueError("Invalid core frequency in MHz")
            elapsed_ps = row["cycles"] * int(1_000_000 / frequency)
            row["elapsed_ns"] = elapsed_ps / 1_000
            row["throughput_mips"] = row["instructions"] * 1_000_000 / elapsed_ps
        row["num_cpus"] = len(traces)
        for i, core in enumerate(counts):
            row[f"cpu{i}.trace"] = traces[i]
            row[f"cpu{i}.trace_reopens"] = _counter(_table(meta, "trace_reopens"), f"cpu{i}")
            row.update({f"cpu{i}.{key}": value for key, value in _summarize([core]).items()})
        for section, keys in _SHARED.items():
            table = _table(document, f"phase.simulation.roi.{section}", optional=True)
            if _table(document, f"config.{section}", optional=True).get("enabled") is True and not table:
                raise ValueError(f"Missing enabled ROI statistics for {section}")
            for key in keys:
                row[f"{section}.{key}"] = _counter(table, key) if key in table else None

    for metric in metrics:
        value = document["phase"]["simulation"]["roi"]
        for key in metric.split("."):
            if not isinstance(value, dict) or key not in value:
                raise ValueError(f"Missing ROI metric {metric!r}")
            value = value[key]
        if type(value) not in (int, float):
            raise ValueError(f"Expected a numeric ROI metric for {metric!r}")
        row[metric] = None if isinstance(value, float) and math.isnan(value) else value
    return row


def weighted_stats(rows):
    """Combine one workload/configuration using instruction shares, not time shares."""
    # Each weight represents a fraction of the workload's dynamic instructions.
    # For contiguous segments without weights, use measured instruction counts.
    weights = [row["instructions"] if row["weight"] is None else row["weight"] for row in rows]
    if not all(type(w) in (int, float) and math.isfinite(w) and w > 0 for w in weights):
        raise ValueError("Invalid segment weight")
    # Scaling first also allows large, unnormalized weights without overflowing their sum.
    largest = max(weights)
    shares = [w / largest for w in weights]
    total = math.fsum(shares)
    scales = [share / total / row["instructions"] for share, row in zip(shares, rows)]

    def rate(counter):
        return math.fsum(scale * row[counter] for scale, row in zip(scales, rows))

    cpi = rate("cycles")
    branches = rate("total_branches")
    mispredicts = rate("total_mispredicts")
    result = {
        "measured_instructions": sum(row["instructions"] for row in rows),
        "cpi": cpi,
        "ipc": 1 / cpi,
        "branch_mpki": 1000 * mispredicts,
        "branch_accuracy_pct": 100 * (branches - mispredicts) / branches if branches else None,
    }
    for level in _CACHES:
        prefix = f"{level}_load_"
        hits, misses = (rate(key) if all(row[key] is not None for row in rows) else None
                        for key in (prefix + "hit", prefix + "miss"))
        loads = hits + misses if hits is not None and misses is not None else None
        result[prefix + "mpki"] = 1000 * misses if misses is not None else None
        result[prefix + "hit_pct"] = 100 * hits / loads if loads else None
        result[prefix + "miss_pct"] = 100 * misses / loads if loads else None
    return result
