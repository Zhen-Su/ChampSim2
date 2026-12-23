# AutoChamp for ChampSim2

Use one compiled simulator to compare runtime configurations on single traces
or ordered [multi-core groups](#kunpeng-multicore). Each configuration runs once
per trace or group, in a separate local process with its own statistics and log.
This tool follows the batch workflow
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

<a id="kunpeng-multicore"></a>

## 鲲鹏多核对照

使用相同的双核输入，分别把两个核心放在同一 NUMA 节点和不同插槽。
在仓库根目录构建模拟器，按[双核原子测试](../../tracer/qemu/converter/tests/atomics/README.md)
准备同一次虚拟机运行的两条 trace。将测试打印的 `RUN=` 赋值复制到当前 shell。

```bash
make -j4 CPPFLAGS=-DCHAMPSIM_CORE_COUNT=2
tool=tools/autochamp/autochamp.py
out=$(mktemp -d)
python3 "$tool" generate --cores 2 --cpu-to-node 0,2 -o "$out/dual.toml"
cat >"$out/plan.toml" <<EOF
cores = 2
warmup = 0
instructions = 10000
files = ["dual.toml", "$PWD/configs/kunpeng-numa.toml", "$PWD/configs/kunpeng-coherence.toml"]
baseline = "same"
metrics = ["core.cpu0.aarch64.opcode_records", "core.cpu1.aarch64.opcode_records"]

[[config]]
name = "same"
set = ["numa.cpu_to_node=0,0"]

[[config]]
name = "remote"
EOF
python3 "$tool" run "$out/plan.toml" \
  "$RUN/shared-counter/work_vcpu0.champsim2.zst" \
  "$RUN/shared-counter/work_vcpu1.champsim2.zst" \
  --binary bin/champsim -j 1 -o "$out/results"
python3 "$tool" collect "$out/results"
```

**生成同构配置。** `generate` 以 [configs/kunpeng.toml](../../configs/kunpeng.toml)
为默认单核模板，也可通过 `--profile FILE` 指定普通运行时 TOML。按 CPU 编号复制
`ooo_cpu.cpu0`、`cache.cpu0_*`、`ptw.cpu0_ptw` 及子表。LLC、内存和虚拟地址配置
保留一份。输出文件须为新文件。模板中的已校准参数仅代表单核测量结果。
运行前检查客体物理地址是否满足模板中的 [2 GiB 分区](../../docs/arm64-trace-sharing.md#optional-address-partition)。

- `--cores` 要与模拟器编译时的核心数及实验计划的 `cores` 一致。普通单核计划可以省略 `cores`。
  调整核心数需重新构建。当前 QEMU 采集插件支持 vCPU 0 至 15。
- 给出 `--cpu-to-node` 或 `--nodes` 会开启 NUMA。前者为按核心排序的节点编号，
  省略节点总数时优先使用模板中的值，否则按四节点处理。只给 `--nodes 4` 时，
  默认模板按核心编号在节点 0 至 3 之间循环分配。例如
  `python3 "$tool" generate --cores 8 --nodes 4 -o "$out/eight.toml"`。
  后续叠加的时延矩阵需与最终节点数相符。
- 模板只在生成时展开一次。后续实验若只设置 `ooo_cpu.cpu0.rob_size`，仅第一个核心会变化。
  若需要整机对照，请为所有核心设置同一参数或从两份模板分别生成配置。

**批量指定多组输入。** 设置 `cores > 1` 后，命令行中的所有 trace 组成一组，
按 `cpu0`、`cpu1` 依次分配。每组需要恰好 `cores` 个不同文件。多个工作负载可在计划中
加入以下表格，去掉命令行中的 trace 路径。每个配置都会在每个组上独立运行。

```toml
[[group]]
name = "counter"
traces = ["counter/work_vcpu0.champsim2.zst", "counter/work_vcpu1.champsim2.zst"]

[[group]]
name = "query"
traces = ["query/work_vcpu0.champsim2.zst", "query/work_vcpu1.champsim2.zst"]
```

`[[group]]`、顶层 `traces` 和位置参数三种写法中，显式分组不能与其他写法混用。
多核模式不接受分段或 SimPoint 权重。多核默认开启 `no_repeat`，每核都要完成指定的
预热和测量长度，任一 trace 重开、顺序不符、计数缺失或测量长度不符均会标记该次实验失败。
显式设置 `no_repeat = false` 时允许循环，查看 `cpuN.trace_reopens` 核对次数。

**结果口径。** `summary.csv` 每行对应一个配置和输入组。相同组内比较基线。
缓存命中率及 MPKI 使用全核合计的原始计数计算，任一核缺失所需的缓存计数时留空。

| 列 | 含义 |
|---|---|
| `cpuN.trace`、`cpuN.instructions`、`cpuN.cycles`、`cpuN.ipc` | 各核输入路径和各自的测量窗口。分支及缓存指标也按核提供 |
| `instructions`、`cycles`、`ipc` | 总退休指令数、各核周期数的最大值、前两者相除得到的整体 IPC。要求同频 |
| `elapsed_ns`、`throughput_mips` | 模拟时间和每秒百万条指令。按模拟器取整到皮秒的时钟周期换算，缺少频率时留空。宿主运行时长另见 `seconds` |
| `numa.*`、`coherence.*` | [NUMA](../../docs/numa.md) 全局请求与排队、[一致性](../../docs/coherence.md) 全局计数，仅统计一次。关闭对应模型时留空 |

如需分路径指标可在 `metrics` 中添加 `numa.node0.to_node2.reads`。若手动列出已自动输出的
NUMA 或一致性全局字段，该字段在每组每次运行中都必须存在，CSV 中只保留一列。
同一次运行的多条 trace 可共享物理地址，回放中每核的动态指令序列和自旋次数保持固定。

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
  measure per core. `warmup` defaults to zero.
- Set `no_repeat = true` or add `--no-repeat` to require a single pass with
  exact warmup and measurement lengths. The simulator drains warmup
  instructions before admitting the measured window. A short trace fails.
  The AArch64 plan enables this option. Segmented and multi-core runs default to it, and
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
for that trace or group. Single-core trace lists stay independent unless you request weighting.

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
