# Calibrating an AArch64 core

Run the kernels on the **physical AArch64 Linux CPU you want to model**.
QEMU or a simulator host cannot supply the target's execution timing.
This tool measures user-mode CPU cycles using Linux `perf_event_open`.
The optional Python 3 helper converts a complete run to starting estimates
for the [AArch64 execution model](../../inc/aarch64_execution.h).

## Build and measure

Run these commands from the repository root. Choose an online CPU allowed
by your process affinity mask. This example uses logical CPU 2.

```bash
tool=tools/arm64-calibration
make -C "$tool"
cpu=2
run=$(mktemp -d)
uname -a > "$run/kernel.txt"
lscpu > "$run/cpu.txt"
"$tool/calibrate" "$cpu" 100000 > "$run/cycles.csv" &&
  python3 "$tool/estimate.py" "$run/cycles.csv" > "$run/timing.toml"
echo "$run"
```

The two arguments are optional. The program pins itself to the current
CPU by default and uses 100,000 loop iterations per sample. An affinity
error exits with status 1. If the hardware counter cannot be opened, read
or scheduled continuously, the program reports **PMU cycles unavailable**,
exits with status 2 and emits no CSV rows. Check hardware PMU support and
local permissions for user-mode performance counters. There is no timer
or estimated-frequency fallback.

On a cross-build host with a GNU AArch64 Linux toolchain and target libc
development headers, build with `make -C tools/arm64-calibration CROSS_COMPILE=aarch64-linux-gnu-`.
Copy the resulting `calibrate` executable to the target and run it there.
The estimator can run on either machine. Run `make -C "$tool" test` on a
build host to exercise the estimator and cache reader without PMU access.

### Read cache geometry

On the target, use the same logical CPU as the PMU run.

```bash
python3 "$tool/cache_topology.py" --cpu "$cpu" > "$run/caches.toml"
```

This reads Linux sysfs without altering it. To read a snapshot, pass
`--sysfs-root PATH` where `PATH` contains `cpuN/cache/index*/`. The
overlay maps split L1, unified L2 and unified L3 to the single-core
simulator and reports each cache's sharing group in a comment. Check
the warnings in the file and on stderr. The helper skips incompatible
line sizes, non-power-of-two set counts, out-of-range or inconsistent
capacities, duplicate mappings and unsupported cache levels. The run
fails if there are no usable entries. Omitted levels retain their
configured geometry. Shared caches use the full capacity seen by this
CPU. Actual contention, slicing and hit times need separate study.

## Interpret the CSV

Each group runs once with a single dependency chain, then with twelve
independent chains. Every sample includes 96 target operations per loop
iteration plus loop control, register setup and counter boundaries.
The denominator counts target operations only. The program warms up each
kernel and reports the median of nine samples along with their minimum
and maximum cycles per operation. The load kernels follow twelve disjoint
pointer rings occupying 6 KiB in total. Each pair accesses two adjacent
64-bit words in one aligned 64-byte region.

| CSV group | Kernel | Interpretation |
| --- | --- | --- |
| `integer` | ADD X | Integer add |
| `multiply` | MUL X | Integer multiply |
| `divide` | UDIV X | Unsigned divide with feedback through the divisor |
| `fp` | FADD D | Double-precision scalar add |
| `simd` | ADD V.4S | Four-lane vector integer add |
| `load` | LDR X | Hot pointer chase and load throughput |
| `pair` | LDP X,X | Paired loads, one operation per pair |
| `fp_multiply`, `fp_divide`, `fp_sqrt` | FMUL, FDIV and FSQRT D | Double-precision scalar operations |
| `fp_fma` | FMADD D | Scalar fused multiply-add with accumulator feedback |
| `simd_fp_add`, `simd_fp_multiply` | FADD and FMUL V.2D | Two-lane double-precision vector operations |
| `simd_divide`, `simd_sqrt` | FDIV and FSQRT V.2D | Vector division and square root |
| `simd_fma` | FMLA V.2D | Vector fused multiply-add with accumulator feedback |

The divide chains feed the result back as the next divisor. The square
root chains start just below 1 at the nearest smaller binary64 value.
Under round-to-nearest the result stays at this inexact fixed point.
The multiply kernels use this same factor to avoid overflow. Results
are specific to these operands. Count one vector instruction as one
operation, independent of its lane count.

Use `chains=1` and `cycles_per_op` for dependent latency. Use `chains=12`
and `ops_per_cycle` for sustained issue rate. Compare independent runs on
the same core under similar thermal and power conditions. Check that
doubling the iteration count gives similar medians. Measure different
core types separately on heterogeneous systems.

## Fit and validate ChampSim2

Review the generated TOML before using it. Each group uses the prefix
`ooo_cpu.cpu0.aarch64.<group>`, with `agu` for memory operations. The helper
enables the model and estimates these positive integer knobs.

- `latency` rounds the dependent cost for each arithmetic group.
  UDIV latency can vary with the dividend and divisor.
- `ports / initiation_interval` gives the modeled issue rate. For rates
  above one the helper rounds the operations per cycle to a port count.
  Below one it sets one port and rounds the cycles per operation to an
  interval. Several port and interval combinations can fit the same rate.
- `agu.ports` and `agu.initiation_interval` come from the LDR throughput.
  The dependent LDR cost includes the L1 hit and return path, so the
  helper leaves `agu.latency` unchanged. Tune it against an equivalent
  hot-load trace after configuring the cache hierarchy.
- `ooo_cpu.cpu0.aarch64.pair_agu_cost` uses the ratio of independent LDP
  cost to LDR cost, rounded to 1 or 2 and capped at `agu.ports`.

The estimator accepts complete runs of 32 cases and older runs of 14
cases. A legacy run retains the original six groups. Each extra group in
a current run gets dedicated ports. Set `--fp-simd-ports N` if separate
experiments identify a combined scalar and vector issue limit. These
single-operation loops cannot establish a shared limit.

### Fit fractional throughput

The optional throughput fit searches one through four effective ports
for the nearest ratio of integer issue interval to port count, preferring
fewer ports on ties. For example, 0.75 cycles per operation corresponds
to four ports with interval three. These parameters describe aggregate
throughput. Different port arrangements can have different burst behavior.

```bash
python3 "$tool/estimate.py" --fit-throughput "$run/cycles.csv" > "$run/fit.toml"
```

This option also budgets load queue and cache tag bandwidth for
`ceil(max(LDR per cycle, 2 * LDP per cycle))` fragments per cycle, bounded
to 2–8. In the default single-core simulator each pair generates two data
fragments, L1D divides tag bandwidth between the CPU and the page table
walker, and DTLB tag checking overlaps two batches. The helper uses twice
the fragment budget for both `max_tag_check` settings. Inspect these values
before combining the overlay with a custom cache hierarchy.

For dependent loads, separately test `--early-load` with the estimator.
It enables [AGU and queue overlap](../../configs/README.md#aarch64-execution-example)
for ordinary A64 loads. With the same cache settings, compare `load_1`
and `pair_1` before and after this switch. Retain it only if independent
workloads support the same choice.

Apply the overlay to the simulator with an [A64 trace carrying instruction
bytes](../../tracer/qemu/README.md). Replace the trace path as needed.

```bash
bin/champsim --config configs/champsim_config.toml --config "$run/timing.toml" \
  --trace-version 2 -w 1000 -i 10000 -- /data/workload.champsim2.zst
```

Use separate workloads to validate the resulting IPC and memory behavior.
Out-of-order cores can share ports across instruction classes, split an
operation into multiple micro-ops or hit front-end and load-queue limits.
Twelve chains may still leave some units idle. Treat estimates as effective
parameters for this model. A match on the kernels alone cannot establish
the physical port topology or predict workload accuracy.

## Compare hot loops with PMU measurements

Run this stage on the simulator host with Python 3.11+, a current
single-core binary and the [QEMU capture prerequisites](../../tracer/qemu/README.md#build-and-test).
Only the CSV and TOML files need to move from the physical target.
Use the matching source revision on both machines.

```bash
make -C tracer/qemu plugin converter
python3 -B "$tool/compare.py" "$run/cycles.csv" --timing "$run/timing.toml" -o "$run/replay"
python3 -B "$tool/compare.py" "$run/cycles.csv" --timing "$run/fit.toml" -o "$run/replay-fit"
```

The script builds one bare-metal guest per selected case. It uses the
same [loop bodies](loops.S) and pointer rings as the native harness.
Guest markers delimit only the loop and a trailing NOP that gives the
final conditional branch a successor. The script checks instruction,
branch and memory counts, rejects decode failures and overflows, and
uses `--no-repeat` on the simulator. Default replay includes 32 warmup
rounds, 256 measured rounds and 32 spare rounds for the pipeline.

Use `--case fp_divide_1 --case pair_12` to select cases, `--rounds` and
`--warmup` to adjust the windows, and `--config "$run/caches.toml"` to add
an overlay after `configs/arm64.toml` and before the timing overlay.
Select alternative tools with `--cc`, `--qemu`, `--plugin`, `--converter`
and `--binary`. The output directory must be new. Each case keeps its
guest, logs, raw and converted traces and statistics.

Read `comparison.csv` for native and simulated cycles per target
operation. Each loop retires 96 target instructions plus SUBS and B.NE.
The simulator estimate uses `cycles / retired * 98 / 96` to account for
possible final-cycle overshoot. Native measurements include a small
counter and setup cost. A positive `error_pct` means replay took more
cycles per operation. IPC and MPKI columns describe simulation only.
These are calibration-set errors. Validate on independent workloads
before making processor-level performance claims.
