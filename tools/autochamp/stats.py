"""Extract single-core ROI measurements from ChampSim2 statistics TOML."""

import math
from pathlib import Path
import tomllib


_CACHES = {"l1d": "cpu0_l1d", "l2c": "cpu0_l2c", "llc": "llc"}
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


def read_stats(path: Path, *, trace_version: int, warmup: int, instructions: int, trace: str,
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
    expected = {
        "num_cpus": 1,
        "trace_version": trace_version,
        "warmup_instructions": warmup,
        "simulation_instructions": instructions,
    }
    for key, value in expected.items():
        actual = meta.get(key)
        if type(actual) is not int or actual != value:
            raise ValueError(f"Expected meta.{key} = {value}, got {actual!r}")
    recorded_trace = _table(document, "phase.simulation.trace").get("cpu0")
    if recorded_trace != trace:
        raise ValueError(f"Expected phase.simulation.trace.cpu0 = {trace!r}, got {recorded_trace!r}")

    # Retirement can overshoot the instruction budget on the last cycle.
    core = _table(document, "phase.simulation.roi.core.cpu0")
    retired = _counter(core, "instructions", positive=True)
    if retired < instructions:
        raise ValueError(f"Only {retired} ROI instructions retired, expected at least {instructions}")
    if no_repeat:
        if meta.get("no_repeat") is not True or _counter(_table(meta, "trace_reopens"), "cpu0") != 0:
            raise ValueError("Expected single-pass statistics with no trace reopens")
        if retired != instructions:
            raise ValueError(f"Single pass retired {retired} instructions, expected exactly {instructions}")
    cycles = _counter(core, "cycles", positive=True)
    branches = _counter(core, "total_branches")
    misses = _counter(core, "total_mispredicts")
    if misses > branches:
        raise ValueError("ROI total_mispredicts exceeds total_branches")
    row: dict[str, object] = {
        "instructions": retired,
        "cycles": cycles,
        "ipc": retired / cycles,
        "total_branches": branches,
        "total_mispredicts": misses,
        "branch_mpki": 1000 * misses / retired,
        "branch_accuracy_pct": 100 * (branches - misses) / branches if branches else None,
    }
    for level, name in _CACHES.items():
        cache = _table(document, f"phase.simulation.roi.cache.{name}.cpu0", optional=True)
        hits = _counter(cache, "load_hit") if "load_hit" in cache else None
        misses = _counter(cache, "load_miss") if "load_miss" in cache else None
        loads = hits + misses if hits is not None and misses is not None else None
        row[f"{level}_load_hit"] = hits
        row[f"{level}_load_miss"] = misses
        row[f"{level}_load_hit_pct"] = 100 * hits / loads if loads else None
        row[f"{level}_load_miss_pct"] = 100 * misses / loads if loads else None
    for level in _CACHES:
        misses = row[f"{level}_load_miss"]
        row[f"{level}_load_mpki"] = 1000 * misses / retired if misses is not None else None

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
