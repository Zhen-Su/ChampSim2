# AutoChamp for ChampSim2

Use one compiled single-core simulator to compare runtime configurations on
the same traces. Each configuration runs once per trace, in a separate local
process with its own statistics and log. This tool follows the batch workflow
of [AutoChamp](https://github.com/ChampSim/autochamp) and uses ChampSim2's
runtime TOML interfaces. It needs Python 3.11 or later and no Python packages.

## Compare three L1D prefetchers

[Build ChampSim2](../../README.md) once. Run these commands from the repository
root on Linux, replacing the trace path with a converted
[ARM64 trace](../../tracer/qemu/README.md). The [example plan](prefetch.toml)
uses the same core and memory configuration for all three runs.

```bash
tool=tools/autochamp/autochamp.py
plan=tools/autochamp/prefetch.toml
trace=/data/arm64/trace_vcpu0.champsim2.zst

python3 "$tool" run "$plan" "$trace" --dry-run
python3 "$tool" run "$plan" "$trace" -j 2 -o runs/prefetch-01
```

Open `runs/prefetch-01/summary.csv` in a spreadsheet. Each row compares
`no`, `ip_stride` or `next_line` with the baseline on that trace. To sweep a
directory of traces, pass them as separate arguments. This example sets a
one-hour timeout for each simulation.

```bash
python3 "$tool" run "$plan" /data/arm64/*.champsim2.zst -j 4 --timeout 3600 -o runs/prefetch-02
```

`run` requires a fresh output directory. Omitting `-o` creates a timestamped
directory under `tools/autochamp/results/`. A dry run verifies file paths and
plan structure, then prints the commands without starting any simulator.
ChampSim checks the module names and runtime keys when it starts.

## Compare AArch64 timing options

The [AArch64 plan](arm64.toml) runs the example core and three controls.
Each control changes one setting. They use synthetic page mappings, disable
ordering stalls, or select generic execution timing, respectively. Use a
recent [converted A64 trace](../../docs/arm64.md) with captured guest PAs
and at least 110,000 instructions.

```bash
python3 tools/autochamp/autochamp.py run tools/autochamp/arm64.toml \
  /data/arm64/trace_vcpu0.champsim2.zst -o runs/arm64-01
```

Check the opcode and fragment counts in `summary.csv` before interpreting
cycle differences. Generic execution also disables pair splitting by opcode.
The runs use fixed instruction streams and illustrative timing parameters.

## Combine segments and SimPoint samples

Use one converted trace per sample, including that sample's warmup.
For a single workload with a SimPoint weights file, supply trace paths
in cluster ID order, starting with cluster 0. The file has a positive
weight followed by an integer cluster ID on each line, for example
`0.75 1` and `0.25 0`. File order does not matter. IDs must be unique
and cover all traces. The workload name defaults to the file stem.

```bash
python3 tools/autochamp/autochamp.py run tools/autochamp/arm64.toml \
  /data/c0.champsim2.zst /data/c1.champsim2.zst \
  --simpoint-weights /data/example.weights --workload example -o runs/weighted-01
```

For multiple workloads, replace the plan's `traces` list with
`[[segment]]` tables. Keep the top-level `instructions` default and
the `[[config]]` tables. Each segment can override `warmup` and
`instructions`. Supply either positive relative weights for every segment
of a workload, or omit all its weights to use actual measured instruction
counts. This second mode fits nonoverlapping portions of the same run.
Inline segments cannot be combined with trace overrides or SimPoint flags.

```toml
[[segment]]
workload = "example"
trace = "/data/c0.champsim2.zst"
weight = 0.25

[[segment]]
workload = "example"
trace = "/data/c1.champsim2.zst"
weight = 0.75
instructions = 200000
```

Both modes retain each sample in `summary.csv` and write a separate
`weighted.csv` row per workload and configuration. For normalized
instruction shares `w`, the tool computes `CPI = sum(w * cycles / retired)`
and `IPC = 1 / CPI`. Branch MPKI and cache load MPKI use weighted misses
per instruction times 1,000. Accuracy and hit percentages use ratios of
weighted event rates. Speedups compare aggregate IPC on the same workload.
Custom metrics stay in the sample CSV because their units may differ.
If any job fails, that workload and configuration get a failed aggregate
with no estimates. `collect` rebuilds both files from the saved batch.
This tool consumes existing samples. Sampling and clustering run separately.

## Write an experiment plan

The following plan compares two ROB sizes using a common machine description.
Save it alongside `prefetch.toml` and update the trace paths.

```toml
files = ["../../configs/champsim_config.toml"]
traces = ["/data/a.champsim2.zst", "/data/b.champsim2.zst"]
trace_version = 2
warmup = 10_000
instructions = 100_000
jobs = 2
baseline = "rob_192"
metrics = ["core.cpu0.cycles_on_wrong_path", "cache.llc.prefetch.useful"]

[[config]]
name = "rob_192"
set = ["ooo_cpu.cpu0.rob_size=192"]

[[config]]
name = "rob_384"
set = ["ooo_cpu.cpu0.rob_size=384"]
```

- Set `instructions` to the positive number of retired instructions to
  measure per job. `warmup` defaults to zero.
- Set `no_repeat = true` or add `--no-repeat` to require a single pass with
  exact warmup and measurement lengths. The simulator drains warmup
  instructions before admitting the measured window. A short trace fails.
  The AArch64 plan enables this option. Segmented runs default to it, and
  other plans retain the simulator's normal replay policy.
- `trace_version` applies to the whole plan. Use `2` (default) for
  `.champsim2.zst` and `1` for legacy traces. Convert QEMU raw files first.
  Positional trace paths replace the plan's `traces` list.
- `binary` defaults to the repository's `bin/champsim`. Override it with
  `--binary PATH`. Relative paths in a plan use the plan's directory. Paths
  on the command line use the current directory. ChampSim inherits the
  current directory, including for paths inside simulator configs.
- Give each `[[config]]` a distinct `name`. The tool passes common `files`
  first, then the configuration's optional `files`, each as `--config`.
  It applies that configuration's `set` entries as ordered `--set key=value`
  arguments last. Later values win. A name alone uses the common settings.
  Run `bin/champsim --knobs` to see available keys.
- `jobs` limits the number of simultaneous simulator processes. It defaults
  to one and `-j` overrides it. `--timeout` is optional, in whole seconds.
  Choose a limit that fits the memory and CPU available on the host.
- `metrics` adds numeric fields from each statistics file, relative to
  `phase.simulation.roi`. A missing or nonnumeric requested field marks
  that job as failed. Use a small trial run to inspect available fields.

## Interpret and recover results

Each batch contains `manifest.json` with the original arguments and working
directory. Numbered folders follow configuration order, then trace order.
For example, `00001/` contains `sim.log` (stdout and stderr), `status.json`
(elapsed time and any process error), and `stats.toml` on simulator success.
A successful statistics file includes the effective machine configuration.

`summary.csv` uses UTF-8 with a byte order mark for Excel. The columns include
the full trace path, configuration, status, error, wall time and ROI counters.

| Measurement | Definition |
| --- | --- |
| `ipc` | Actual retired instructions divided by cycles |
| `ipc_speedup` | IPC divided by the named baseline's IPC for the same trace. A value of 1.05 means a 5% increase. |
| `branch_mpki` | Branch mispredictions per 1,000 retired instructions |
| `{l1d,l2c,llc}_load_mpki` | Load misses per 1,000 retired instructions |
| `branch_accuracy_pct` | Percentage of correctly predicted branches |
| `{l1d,l2c,llc}_load_hit_pct` | Load hits divided by load hits plus load misses, in percent |

Default ratios use the underlying counters. Without single-pass mode, ChampSim
may retire a few extra instructions on the last cycle. Undefined ratios and missing optional cache
statistics are blank. Speedup is blank when `baseline` is omitted or fails
for that trace. Plain trace lists stay independent unless you request weighting.

A failed process, timeout, missing file or mismatched result leaves a failed
row and a nonzero command exit code. Other jobs can complete. Inspect the
job's log for simulator diagnostics. Recreate the CSV after copying a run
directory or losing the summary with the command below. It only reads the
manifest, statuses and statistics, so the original binary and traces can be
offline.

```bash
python3 tools/autochamp/autochamp.py collect runs/prefetch-01
```

## Test the tool

The tests use a small stand-in simulator and TOML fixtures. They run without
a ChampSim build.

```bash
python3 -m unittest discover -s tools/autochamp -v
```
