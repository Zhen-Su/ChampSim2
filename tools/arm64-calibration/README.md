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
The estimator can run on either machine.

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

Use `chains=1` and `cycles_per_op` for dependent latency. Use `chains=12`
and `ops_per_cycle` for sustained issue rate. Compare independent runs on
the same core under similar thermal and power conditions. Check that
doubling the iteration count gives similar medians. Measure different
core types separately on heterogeneous systems.

## Fit and validate ChampSim2

Review the generated TOML before using it. Each group uses the prefix
`ooo_cpu.cpu0.aarch64.<group>`, with `agu` for memory operations. The helper
enables the model and estimates these positive integer knobs.

- `latency` rounds the dependent cost for the five arithmetic groups.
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
