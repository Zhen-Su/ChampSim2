# AArch64 calibration and independent workload checks

The historical comparison below used the 4 GHz profile. The
[updated comparison](kunpeng-accuracy/README.md) uses a 2,900 MHz core
and cache clock, four additional cycles for a fully forwarded load and
an explicit model of the work performed before the measured interval.

See the [follow-up measurements](kunpeng-p0/README.md) for L1D miss accounting,
four-node placement, paired workload checks and bandwidth sweeps.

[configs/kunpeng.toml](../configs/kunpeng.toml) is an experimental
single-core profile for the default hierarchy. It combines on-core PMU
measurements with the reported L1 and L2 geometry of one HiSilicon system
(MIDR 0x480fd020, 4 KiB pages, openEuler 24.03). It does not identify a
commercial SKU or reproduce a whole server.

## What the profile changes

- L1I and L1D are 64 KiB, four-way caches. The unified L2 is 1,280 KiB
  and ten-way. The host reports 56 MiB per node with 128-byte lines and
  28 ways. The simulator uses a single 56 MiB LLC with 32,768 sets, 28 ways
  and independent 64-byte blocks. It cannot capture a 128-byte fill, a
  per-node slice or other users competing for that capacity. The 48-cycle
  latency is split between tag lookup and fill. An additional 46 cycles
  (`cache.llc.hit_return_latency`, zero without this profile) delay data
  returned by hits only. This effective value came from independent
  dependent-load loops and includes unmodeled host contention.
- The user windows start after pages have been touched. The profile sets
  `vmem.minor_fault_penalty=0` while retaining TLB misses and page walks.
  Override this setting when the trace needs synthetic first-touch faults.
- Logical instructions with a nonzero register shift use two cycles and
  share the normal integer ports. Without the profile their latency follows
  the integer unit unless `aarch64.logical_shifted.latency` is set.
  [Cross-checks and limitations](kunpeng-fidelity/README.md) cover the
  arithmetic chains, cache settings and warmup experiments.
- Integer, scalar FP, vector and load timings come from the
  [32 calibration cases](../tools/arm64-calibration/README.md). Effective
  issue rates and load overlap can represent several physical designs.
  The measurements do not determine front-end width, branch predictor,
  SMT contention, DRAM timing or cache latencies.
- The basic BTB uses a fixed four-byte link offset for A64 calls. Other
  BTB models have their own return stacks. Remove the `basic_btb` table
  if selecting another module.
- Guest data and optional mapped fetch addresses must be below 2 GiB.
  Synthetic mappings occupy the remainder of simulated DRAM. This fits
  the 512 MiB QEMU virt guest below. For other guests, check the
  [partition and address-map requirements](arm64-trace-sharing.md).

The hardware run used nine samples per case, 100,000 loop iterations
and 96 operations per iteration. For the matching hot-loop replays,
the equal-weight mean absolute percentage error in cycles per operation
was 13.13% for rounded estimates, 4.61% with throughput fitting, and
1.69% after also enabling early load issue. These numbers measure fit
on the **calibration set**. They use the timing overlays in the calibration
guide, before adding the machine's cache geometry.

## Independent results

For separate experiments with **memory placement**, use the optional
[four-node NUMA overlay](numa.md). The comparisons below use the original
single memory backend. Enabling the overlay also changes address placement
and total memory capacity, so use the same topology for local and remote runs.

Both holdouts used identical static ELF files on the guest and the
physical CPU. Neither workload supplied fitting parameters. The first
combines indexed lookups with dense FP updates. The second compresses eight
8 KiB synthetic log blocks using zlib 1.3.1 at level 2. Native IPC is the
median of seven per-task user-mode instruction/cycle ratios on one logical
CPU. Each simulation uses the same converted trace for both profiles.

| Workload | Simulator state | Native IPC | Generic IPC | Kunpeng IPC | Kunpeng IPC error |
| --- | --- | ---: | ---: | ---: | ---: |
| Query | Cold | 2.777 | 1.455 | 1.655 | −40.41% |
| Query | One warmup copy | 2.777 | 2.252 | 2.885 | +3.88% |
| DEFLATE | Cold | 2.214 | 1.673 | 2.046 | −7.60% |
| DEFLATE | One warmup copy | 2.214 | 1.860 | 2.323 | +4.93% |

The native process initializes data before measurement. DEFLATE also
pre-runs the compressor. A cold replay omits those instructions. The
warm sensitivity run feeds one identical copy through ChampSim's fast
warmup before measuring the second copy. It can overtrain caches and
predictors. Keep both results and avoid treating either as the CPU's
general accuracy. In particular, query L1D load misses per thousand
instructions were 71.61 on hardware and 137.59 in the warmed profile.
PMU events, replayed memory fragments and merged requests can count
different events. The IPC match alone cannot validate the cache model.

The guest windows had 585,847 and 2,667,762 user instructions, zero
kernel instructions and zero decode failures. Native instruction counts
were 585,861 and 2,667,732. PMU enable/disable and marker boundaries
differ, and library dispatch may depend on the CPU. Matching output
checksums establish equivalent results for these inputs. They cannot
prove identical dynamic paths. Newly booted guests can allocate different
physical pages. Preserve the trace and its manifest for exact comparisons.

## Reproduce the comparison

Use Python 3.11+, a single-core 4 KiB build, the
[QEMU dependencies](../tracer/qemu/README.md#build-and-test), a GNU
AArch64 Linux toolchain with static libc, and an uncompressed arm64 Linux
`Image` supporting PL011, initramfs and ELF. The guest uses one TCG vCPU,
no networking or disk, and an in-memory initramfs. The harness builds
the guest executable from [workload.c](../tools/arm64-experiments/workload.c).
Run from the repository root. Use fresh output directories.

```bash
make -C tracer/qemu plugin converter
tool=tools/arm64-experiments
python3 "$tool/capture.py" --kernel "$IMAGE" -o "$run/query"
python3 "$tool/capture.py" --kernel "$IMAGE" --workload deflate \
  --compression-level 3 -o "$run/deflate"
```

Set `run` to a private working directory and `IMAGE` to the kernel
path first. DEFLATE needs a target zlib header and static library.
Use `C_INCLUDE_PATH` and `AARCH64_LIBZ=/path/to/arm64/libz.a` for a
separate sysroot. The guest program is always named `query`, including
the DEFLATE variant. QEMU uses instruction-based virtual time to reduce
timer interrupts during tracing. The script stops its own guest when the
serial checksum arrives and checks for the plugin's completion marker.

Transfer each directory's `query` and `SHA256SUMS` to the physical target
in separate folders. Verify the digests. Choose an available logical CPU
in your process affinity mask. Set `cpu` and the target's `run` first.
Do not change system-wide PMU settings.

```bash
for name in query deflate; do
  (cd "$run/$name" && sha256sum -c SHA256SUMS &&
    nice -n 15 taskset -c "$cpu" ./query > native.csv) || exit 1
done
```

Copy each `native.csv` back to its matching capture directory. On the
simulator host run the paired comparison.

```bash
for name in query deflate; do
  python3 "$tool/replay.py" "$run/$name" "$run/$name/native.csv" \
    -o "$run/$name/replay" || exit 1
done
```

Read `cold.csv` and `warm.csv` alongside each TOML report. Pass repeated
`--config FILE` options for independent profiles. To check previously
generated reports, use `compare.py CAPTURE NATIVE.csv STATS.toml ...`
and add `--warm` for one warmup copy. The checks require all seven native
samples, matching checksums, a user-only trace with matching SHA-256,
zero decode failures and unresolved branches, no wraparound and exact
retirement. A 128-instruction tolerance applies only to PMU counters for
these short workloads. Missing optional hardware events yield empty
fields. IPC error is signed as `100 * (replay / native - 1)`.

## Page size and long runs

The same query ELF ran under Debian 6.12 arm64 kernels with 4 and 16 KiB
pages and an Ubuntu 6.8 arm64 kernel with 64 KiB pages. All three retired
585,847 instructions and printed checksum `4356326852201`. Use
`capture.py --cpu max` for the larger pages. Verify the kernel page
size recorded from the Image header in `capture.json`. A different
page size requires its own binary and matching page-walk geometry.

```bash
# Use bytes=65536 and levels=3 for a 64 KiB guest.
bytes=16384
levels=4
make -j2 CPPFLAGS="-DCHAMPSIM_PAGE_SIZE=$bytes"
bin/champsim --config configs/kunpeng.toml --trace-version 2 --no-repeat \
  --set vmem.pte_page_size="$bytes" --set vmem.num_levels="$levels" \
  -w 0 --toml "$run/page-$bytes.toml" -- "$trace"
```

Set `trace` to the matching converted file. Run `make` without the override
to restore the 4 KiB alias. Each build has one base page size. Mixed
huge pages and live TLBI effects are outside this experiment.

For a throughput and integrity check, use `capture.py --rounds 1510
--compression-level 1 --timeout 600` with a 4 KiB kernel. Keep the full
stream, including kernel execution. One capture wrote 284,417,498
records with 108,268,740 user and 176,148,758 kernel instructions,
three unresolved branches, no decode failures and no memory overflows.
Use `--no-repeat -w 0 -i 100000000` for a bounded prefix, or omit
`-i` for the entire file. Check `meta.trace_reopens.cpu0` and retired
counts. Guest interrupts and kernel execution vary between captures.
Use these mixed traces for stability tests and keep them separate from
the user-only accuracy comparisons.
