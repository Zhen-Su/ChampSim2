# AArch64 experiments in ChampSim2

Use this workflow to study a recorded A64 instruction stream on the
out-of-order core. The example parameters are starting points for
experiments. They have no calibration to a specific Arm CPU.

## From trace to statistics

Run from the repository root on Linux after installing the [simulator
dependencies](../README.md#download-dependencies) and the [converter
dependencies](../tracer/qemu/README.md#build-and-test). Set `out` to the
directory containing a finished QEMU capture.

```bash
./config.sh
make -j8
make -C tracer/qemu test

out=/data/arm64
trace="$out/trace_vcpu0.champsim2.zst"
tracer/qemu/converter/raw2champsim "$out/trace_vcpu0.raw.zst" "$trace"
bin/champsim --trace-version 2 --config configs/arm64.toml \
  -w 10000 -i 100000 --toml "$out/arm64.toml" -- "$trace"
```

Use a trace longer than the warmup plus measurement window to avoid
wrapping around. Check the conversion log for decode failures and dropped
memory operations. A final conditional branch without a following PC can
be omitted. The [capture guide](../tracer/qemu/README.md) also covers
Linux guests and a self-contained 20,000-instruction test.

Reconvert older raw files to get the A64 opcode, corrected register
dependencies, address flags and additional memory slots. Untagged v2
records retain the generic path. Tracer ID 4 alone does not select A64.
Older A64-tagged records can supply widths and nonzero physical addresses
but lack the opcode needed for instruction-specific timing. The record
size remains 512 bytes. A normal build reads the A64 metadata even when
the optional memory value payload is disabled.

For address-space changes, enable `capture_asid=on` during EL0/EL1 tracing
and pass the [matching map](../tracer/qemu/README.md#optional-address-space-ids)
to `raw2champsim --asid-map "$out/trace_vcpu0.asid" input.raw.zst output.champsim2.zst`.
Do this separately for each vCPU and chunk. Without a map, translations
use a default address space per core. VMIDs, ASID reuse and TLB invalidations
are outside the model.

## What changes timing

The [example profile](../configs/arm64.toml) targets a single core. Use
`--set ooo_cpu.cpu0.aarch64.<option>=<value>` after `--config` to override
one option. The options have independent defaults in a plain build.

| Option | Plain build | Effect |
| --- | --- | --- |
| `enabled` | `false` | Use [per-class ports and latencies](../configs/README.md#aarch64-execution-example), split combined register pairs where possible, and wake an updated base register at address generation. The example enables this. |
| `pair_agu_cost` | `2` | Address generation ports reserved together by a pair. Choose 1 or 2 within the configured port count. |
| `use_trace_pa` | `true` | Use recorded guest RAM addresses after translation timing. Disabling it selects synthetic page mappings. |
| `ordering` | `true` | Apply ordering stalls to recognized opcodes during measured execution. |
| `mmio_latency` | `100` | Extra core cycles per instruction with device accesses. Device accesses bypass the data cache. |

The load and store queues split accesses at cache-line and page boundaries.
A fully covering store can forward to a load. Partial overlap waits for
the store and still performs a cache access. Two virtual aliases can share
a physical miss once both have reached the cache. An older response cannot
complete a request still waiting for address translation.

Only the first page of a single crossing access has a recorded mapping.
The next page uses synthetic translation unless QEMU emitted a separate
access for it. Instruction fetches and page walks also use synthetic
addresses. Traced and synthetic addresses share one physical number space,
so accidental aliases are possible.

### Page size

Use the guest's page size for both the build and the run. The example
assumes 4 KiB pages and four page-table levels. These are example settings
for other guest configurations.

| Page size | Build argument | Options after `--config configs/arm64.toml` |
| --- | --- | --- |
| 4 KiB | Default build | No override |
| 16 KiB | `CPPFLAGS=-DCHAMPSIM_PAGE_SIZE=16384` | `--set vmem.pte_page_size=16384 --set vmem.num_levels=4` |
| 64 KiB | `CPPFLAGS=-DCHAMPSIM_PAGE_SIZE=65536` | `--set vmem.pte_page_size=65536 --set vmem.num_levels=3` |

Pass the build argument to `make -j8`. The `bin/champsim` alias selects
the latest published build. Rebuild without overrides to restore defaults.

## Ordering and multiple cores

DMB orders memory operations. DSB also holds younger arithmetic, and
ISB pauses fetch until completion. Acquire and release instructions,
exclusive operations, CLREX and LSE atomics use conservative issue rules.
Barrier domains are collapsed. An older store counts as drained when its
cache queue accepts it. Atomic stores reserve recorded physical lines
against conflicting issue on other cores through the last store fragment.
The trace fixes exclusive store success and failure, spin-loop lengths
and each core's control flow.

Use two streams from the same guest run, with guest physical addresses
enabled. Independent VMs can assign the same physical addresses to
unrelated objects. For a two-core build with the example timing on both
cores, run

```bash
make -j8 CPPFLAGS=-DCHAMPSIM_CORE_COUNT=2
bin/champsim --config configs/arm64.toml --set ooo_cpu.cpu1.aarch64.enabled=true \
  --trace-version 2 -w 1000 -i 10000 --toml "$out/dual.toml" -- \
  "$out/trace_vcpu0.champsim2.zst" "$out/trace_vcpu1.champsim2.zst"
```

The second core uses the same built-in unit parameters as the example.
Repeat any custom timing overrides for `cpu1`. The [shared-cache model](arm64-trace-sharing.md)
invalidates peer private lines and forwards writes toward the LLC. It
omits full MESI transitions and does not reconstruct data or explore
alternate Arm memory-order outcomes. Limit conclusions to timing and
traffic on these fixed streams. The [two-vCPU test](../tracer/qemu/converter/tests/atomics/README.md)
checks the captured counter values before replay.

## Check an experiment

Inspect `phase.simulation.roi.core.cpu0.aarch64` in the statistics TOML.
The table appears when the core retires A64 records.

- Compare `instructions`, `opcode_records` and `explicit_asid` to confirm
  which features were present.
- `physical_fragments`, `fallback_fragments` and `mmio_fragments` count
  memory fragments by address source. `split_accesses` counts the extra
  fragments created by splitting, including pairs.
- `dmb`, `dsb`, `isb`, `acquire`, `release`, `exclusive_load`,
  `exclusive_store`, `clrex` and `atomic` count retired opcode classes.
  They remain visible when ordering stalls are disabled.
- Core branch and misprediction totals now include `branch_other`, which
  covers instructions such as SVC and ERET. Compare the seven classes
  separately when reproducing earlier reports.

Run the [AutoChamp comparison](../tools/autochamp/README.md#compare-aarch64-timing-options)
to vary one setting at a time. Use the [native kernels](../tools/arm64-calibration/README.md)
on a target AArch64 Linux processor to estimate execution parameters.
Validate those estimates on separate workloads. QEMU elapsed time cannot
supply target processor cycles.

### Regression checks

With a matching QEMU plugin header, the cross compiler and a single-core
build, these commands exercise the converter, simulator, ASID changes,
atomic instructions and a shared counter without a guest disk.

```bash
make -C tracer/qemu test
make -C tracer/qemu e2e CHAMPSIM_BIN="$PWD/bin/champsim"
make -C tracer/qemu/plugin test-asid
bash tracer/qemu/converter/tests/atomics/run.sh
python3 -m unittest discover -s tools/autochamp
```

The supported input is little-endian A64. AArch32, full SVE/SME
dependencies, device behavior and calibrated hardware timing require
additional modeling. See the [trace limits](../tracer/qemu/README.md#format-and-limits)
before interpreting results.
