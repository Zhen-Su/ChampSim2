# AArch64 experiments in ChampSim2

Use the [generic profile](../configs/arm64.toml) for illustrative
single-core timing or see the [Kunpeng guide](kunpeng.md) for
[parameters estimated on hardware](../configs/kunpeng.toml) and their limits.
Both examples assume a 4 KiB build.

## From trace to statistics

Run from the repository root on Linux with the [simulator
dependencies](../README.md#download-dependencies) and [converter
dependencies](../tracer/qemu/README.md#build-and-test). This example uses
one unfiltered, unrotated vCPU 0 capture with at least 110,000 records. Choose a
fresh output directory for conversion.

```bash
./config.sh
make -j8
make -C tracer/qemu test

out=/data/arm64
python3 tracer/qemu/scripts/convert_run.py "$out" -o "$out/converted"
trace="$out/converted/trace_vcpu0.champsim2.zst"
bin/champsim --trace-version 2 --config configs/arm64.toml \
  --no-repeat -w 10000 -i 100000 --toml "$out/arm64.toml" -- "$trace"
```

The [batch converter](../tracer/qemu/README.md#convert-a-capture-directory)
validates completed segments, pairs each with its `.asid` file when
present and rejects decode failures by default. Save QEMU stderr as
`$out/qemu.log` to check for dropped accesses, output errors and incomplete
regions. For chunked captures, select a file by `segments[].output` and
`written_records` in `converted/manifest.json`. **Keep segments separate.**

`--no-repeat` requires each trace to cover the exact warmup and measurement
counts. Warmup instructions retire before measured instructions enter the
core. To measure an entire marked region, use `-w 0` and omit `-i` to drain
the trace at EOF. With `-i`, regular files can repeat by default, and
omitting `-w` requests 20% warmup. Check `meta.no_repeat` and
`meta.trace_reopens.cpu0` in the statistics TOML. A partial record at EOF
is an error.

### Capture a precise region

Pin the workload to the selected guest vCPU. With the [guest ROI
header](../tracer/qemu/README.md#guest-roi-markers), surround the work
with `CHAMPSIM_ROI_BEGIN()` and `CHAMPSIM_ROI_END()`. Set these variables
when generating the launcher.

- `VCPUS=0 ROI=markers EL=all CAPTURE_ASID=on ROTATE=0` keeps a continuous
  stream including kernel execution and context switches.
- `VCPUS=0 ROI=markers EL=0 ASID_FILTER=roi ROTATE=0` keeps user execution
  under the starting ASID. Each excluded interval ends a chunk, even with
  rotation disabled. Use `EL=1` for kernel execution.

For an existing binary, replace `ROI=markers` with two distinct aligned
guest virtual PCs, e.g. `ROI=0x40080040:0x40080070`. Each vCPU captures
the interval after the first matching start and before the matching stop.
Check for `ROI complete`. The plugin reads PSTATE for EL0/EL1 labels when
`roi=`, `el=` or `asid_filter=` is set. Otherwise privilege is estimated from
the PC. For manual conversion, pass the matching [ASID map](../tracer/qemu/README.md#optional-address-space-ids)
to `raw2champsim --asid-map PATH`. The model omits VMIDs, ASID lifetimes
and TLB invalidations.

### Branches at boundaries

Reconvert older raw captures to get opcode, dependency and context metadata
in the same 512-byte v2 records. Untagged records retain generic handling.
The converter preserves terminal branches and saves known direct targets.
It marks ambiguous outcomes at EOF, privilege or ASID changes and unexpected
successor PCs as unresolved. These instructions retire with their register
dependencies but do not train predictors or contribute to branch misses.
Exceptions within the same EL and ASID can still go undetected.

## What changes timing

Use `--set ooo_cpu.cpu0.aarch64.<option>=<value>` after `--config`.
Defaults below refer to a plain build.

| Option | Default | Effect |
| --- | --- | --- |
| `enabled` | `false` | Enable per-class timing for A64 records with opcodes, split register pairs where possible and wake updated bases at address generation. Both profiles enable this. |
| `pair_agu_cost` | `2` | Reserve 1 or 2 AGU ports together for a pair, within `agu.ports`. |
| `early_load` | `false` | With timing enabled, admit ordinary loads to the data cache queue in the final AGU cycle. |
| `fp_simd_ports` | `0` | A positive value caps combined FP and SIMD starts per cycle. |
| `use_trace_pa` | `true` | Use valid guest RAM addresses for fetch and data after translation timing. |
| `ordering` | `true` | Apply ordering stalls to recognized opcodes during measured execution. |
| `mmio_latency` | `100` | Extra core cycles per instruction with device accesses. Devices bypass the data cache. |

The [execution groups](../configs/README.md#aarch64-execution-example)
`integer`, `multiply`, `divide`, `fp`, `simd` and `agu` each have `latency`,
`ports` and `initiation_interval`. Optional FP and SIMD subgroups such as
`fp_divide` and `simd_fma` inherit parent latency unless overridden. Zero
subgroup ports share the parent's queue and interval. Positive ports give
the subgroup an independent queue and interval. Use the [native calibration
tools](../tools/arm64-calibration/README.md) to fit parameters and validate
on separate workloads. QEMU elapsed time cannot supply target CPU cycles.

### Physical addresses

Loads and stores split at cache-line and page boundaries. A covering store
can forward to a load. Partial overlap waits for the store and still
accesses the cache. Virtual aliases can share a physical miss after
translation.

To supply fetch addresses, missing RAM mappings and second pages of
crossing accesses, add `--page-map pages.txt --page-size 4096` to the
conversion command. Each [static map](../tracer/qemu/README.md#static-guest-ram-map)
row contains `ASID VA PA SIZE` with page-aligned addresses and length.
Use ASID 65535 without an explicit ASID map. The snapshot must remain
valid for every converted segment. Convert separately across remappings
or ASID reuse.

Page walks and unmapped accesses use synthetic addresses. By default these
can alias guest RAM. To [partition DRAM](arm64-trace-sharing.md#optional-address-partition),
set `--set vmem.synthetic_base=4294967296` only if all guest RAM addresses
fit below 4 GiB and enough simulated DRAM remains above it. Choose the
page-aligned boundary for your guest. Overlap or exhaustion stops replay.

### Page size

Match the guest page size across conversion, build and replay. Pass the
build argument to `make -j8`. Choose levels for the guest's address width.

| Page size | Build argument | Example overrides after `--config configs/arm64.toml` |
| --- | --- | --- |
| 4 KiB | Default build | None |
| 16 KiB | `CPPFLAGS=-DCHAMPSIM_PAGE_SIZE=16384` | `--set vmem.pte_page_size=16384 --set vmem.num_levels=4` |
| 64 KiB | `CPPFLAGS=-DCHAMPSIM_PAGE_SIZE=65536` | `--set vmem.pte_page_size=65536 --set vmem.num_levels=3` |

## Ordering and multiple cores

DMB orders memory operations. DSB also holds younger arithmetic, and
ISB pauses fetch until completion. Acquire and release instructions,
exclusive operations, CLREX and LSE atomics use conservative issue rules.
Barrier domains are collapsed. An older store counts as drained when its
cache queue accepts it. Atomic stores reserve recorded physical lines
against conflicting issue on other cores through the last store fragment.

Use two streams from the same guest run with guest physical addresses
enabled. Independent VMs can assign the same PA to unrelated objects.

```bash
make -j8 CPPFLAGS=-DCHAMPSIM_CORE_COUNT=2
bin/champsim --config configs/arm64.toml --set ooo_cpu.cpu1.aarch64.enabled=true \
  --trace-version 2 --no-repeat -w 1000 -i 10000 --toml "$out/dual.toml" -- \
  "$out/converted/trace_vcpu0.champsim2.zst" "$out/converted/trace_vcpu1.champsim2.zst"
```

Repeat custom timing overrides for `cpu1`. Rebuild without overrides to
restore the single-core `bin/champsim` alias. The [shared-cache model](arm64-trace-sharing.md)
invalidates peer private lines and forwards writes toward the LLC.
[Optional directory timing](coherence.md) adds ownership, invalidation
acknowledgements and direct cache-to-cache transfers. Full MESI transitions
are outside its scope. The trace fixes exclusive store outcomes,
spin-loop lengths and control flow. The [two-vCPU test](../tracer/qemu/converter/tests/atomics/README.md)
checks captured counter values before replay.

## Check an experiment

Inspect `phase.simulation.roi.core.cpu0.aarch64` in the statistics TOML
when the core retires A64 records.

- Check `instructions`, `user`, `kernel`, `opcode_records` and `explicit_asid`
  for capture coverage. Compare `unresolved_branches` with the converter
  log for the same interval. Resolved totals include `branch_other`.
- `mapped_instructions` counts instructions using a fetch PA.
  `physical_fragments`, `fallback_fragments` and `mmio_fragments` count
  data fragments by address source. `split_accesses` counts extra fragments.
- `dmb`, `dsb`, `isb`, `acquire`, `release`, `exclusive_load`,
  `exclusive_store`, `clrex` and `atomic` count retired opcode classes
  even when ordering stalls are disabled.

Use [AutoChamp](../tools/autochamp/README.md#compare-aarch64-timing-options)
to compare configurations, or [combine independent segments and weighted
SimPoint samples](../tools/autochamp/README.md#combine-segments-and-simpoint-samples)
with a separate warmup per sample.

### Regression checks

With a matching QEMU plugin header, cross compiler and single-core build,
run these checks without a guest disk.

```bash
make -C tracer/qemu test
make -C tracer/qemu e2e CHAMPSIM_BIN="$PWD/bin/champsim"
make -C tracer/qemu/plugin test-asid test-roi
bash tracer/qemu/converter/tests/atomics/run.sh
python3 -m unittest discover -s tracer/qemu/scripts/tests
python3 -m unittest discover -s test/python -p test_trace_integrity.py
python3 -m unittest discover -s tools/autochamp
make -C tools/arm64-calibration test
```

The supported input is little-endian A64. Capstone 5 supports a
[subset of SVE, SVE2 and SME dependencies](../tracer/qemu/README.md#scalable-vector-and-matrix-dependencies).
Check the [trace limits](../tracer/qemu/README.md#format-and-limits)
before interpreting results.
