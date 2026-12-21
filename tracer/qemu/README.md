# ARM64 traces for ChampSim2

Capture a full-system AArch64 workload under QEMU TCG. The plugin writes a
compressed **raw v3** file per selected vCPU. The offline converter uses
Capstone to decode A64 instructions and writes **ChampSim v2** records.
Give ChampSim the converted `.champsim2.zst` file with `--trace-version 2`.

These optional tools build separately from the simulator. Run the commands
below from the repository root on a little-endian Linux host.

## Build and test

For converting existing traces, install a C compiler, Make, pkg-config,
libcapstone and libzstd. The tests also use C++17, Python 3 and the zstd CLI.

```bash
# Debian or Ubuntu
sudo apt install build-essential pkg-config libcapstone-dev libzstd-dev python3 zstd
make -C tracer/qemu converter inspector
make -C tracer/qemu test
```

`test` checks A64 dependencies, branch directions, malformed input handling
and compatibility with [the simulator's record type](../../inc/trace_instruction.h).
It runs without a VM. Both Capstone 4.0.2 and 5.0.7 work for the basic
instruction set. Prefer 5 for authenticated branches such as RETAA.

For capture, add GLib development headers, a plugin-enabled
`qemu-system-aarch64` and its matching `qemu-plugin.h`. Memory value capture
uses [QEMU 9.2's plugin API](https://github.com/qemu/qemu/blob/v9.2.0/include/qemu/qemu-plugin.h)
(version 4). Tested with QEMU 10.0.13. Check the package version on your
distribution. If the header is missing, point `QEMU_PREFIX` at the matching
QEMU source tree. The build searches `include/`, `include/qemu/` and
`include/plugins/` under this prefix.

```bash
sudo apt install libglib2.0-dev qemu-system-arm
qemu-system-aarch64 --version
export QEMU_PREFIX=/usr   # or the path to your QEMU source tree or installation
make -C tracer/qemu
```

### Try a microbenchmark without a guest disk

The test cross-compiles [a small A64 program](converter/tests/microbench.S),
runs it on QEMU's virt board, converts 20,000 instructions and checks the
branch, memory and SIMD counts. It prints `TRACE=` with the output path.
Logs and both traces stay in a fresh directory under `$SCRATCH` or `/tmp`.

```bash
# On a non-AArch64 host
sudo apt install gcc-aarch64-linux-gnu
make -C tracer/qemu e2e

# With an existing single-core simulator build, also run 1,000 warmup
# and 10,000 simulation instructions and save champsim.log and smoke.toml.
make -C tracer/qemu e2e CHAMPSIM_BIN="$PWD/bin/champsim"
```

Set `QEMU_AARCH64` or `AARCH64_CC` to select a different binary or compiler
for this test. Use `make -C tracer/qemu clean` to remove build artifacts.

## Capture a Linux workload

1. Copy [probe_guest.sh](scripts/capture-kit/probe_guest.sh) into your
   AArch64 Linux guest. Inside the guest, run `sh probe_guest.sh > guest_config.txt`.
   Copy the text file back to the host and shut down that guest before
   reusing its disk. The probe collects metadata such as kernel, CPU,
   page size and SVE support.
2. On the host, create a run directory and generate a launcher. Here
   `guest_config.txt` is the copy from step 1. Set `QEMU` to an absolute
   executable path if QEMU is outside `PATH`.

   ```bash
   out=$(mktemp -d "$HOME/arm64-trace.XXXXXXXX")
   VCPUS=0 LIMIT=20000000 ROTATE=0 \
     bash tracer/qemu/scripts/capture-kit/configure_tracer.sh guest_config.txt "$out"
   ```

3. Run the generated script with the boot arguments for **your** guest.
   This example assumes a kernel with built-in virtio drivers and a raw
   whole-disk ext4 root filesystem. Replace the kernel, disk and root
   device as needed. The launcher supplies the virt machine, TCG, memory,
   vCPU count, serial console and plugin.

   ```bash
   SMP=1 MEM=4G "$out/run_trace.sh" -cpu cortex-a72 \
     -kernel /path/to/Image -drive file=/path/to/rootfs.img,format=raw,if=virtio \
     -append 'console=ttyAMA0 root=/dev/vda rw' -nic none
   ```

4. For the default host trigger, start your workload inside the guest. At the desired point, run the
   exact `touch .../trace_start` command printed by the launcher in another
   **host** terminal. The plugin polls every 10 million instructions across
   selected vCPUs. It records all activity on those vCPUs, including kernel
   and unrelated processes. The limit stops recording. Shut down QEMU
   cleanly to finish the last zstd frame before conversion. To start at a
   specific guest instruction, use [guest ROI markers](#guest-roi-markers)
   instead of this step.

The launcher saves `trace_metadata.txt` and refuses to overwrite previous
runs. Use a fresh directory without commas for each run. Captured memory
values may contain sensitive guest data. Keep traces and metadata private.

| Host setting | Default | Meaning |
| --- | --- | --- |
| `VCPUS` | `0` | vCPU ID or inclusive range, e.g. `0-3`. IDs are 0–15 and must fit `SMP`. |
| `LIMIT` | `1000000000` | Instructions recorded per vCPU. Zero allows unlimited capture. |
| `ROTATE` | `100000000` | Maximum instructions per file per vCPU. Zero disables size-based rotation. |
| `CAPTURE_ASID` | `off` | Set to `on` when generating the launcher to write an [ASID map](#optional-address-space-ids) per nonempty chunk. |
| `ROI` | unset | `markers` or `START:STOP` guest virtual PCs in hexadecimal. Replaces the host trigger. |
| `EL` | unset | `0` for user instructions, `1` for kernel, `all` to keep both and read PSTATE. |
| `ASID_FILTER` | unset | `roi` selects the ASID at the first guest marker. A decimal value selects a fixed ASID. Both enable ASID maps. |
| `SMP`, `MEM` | `4`, `4G` | Guest resources set when invoking the generated launcher. |

To start at boot instead, attach the plugin directly to your existing
`qemu-system-aarch64 -accel tcg` command using a fresh output directory
and this argument (no trigger file).

```bash
-plugin "$PWD/tracer/qemu/plugin/champsim_tracer.so,outdir=$out,vcpus=0,limit=20000000,arch=aarch64"
```

### Guest ROI markers

For one region of interest (ROI), include
[`champsim_roi.h`](scripts/capture-kit/champsim_roi.h) in the guest
workload and surround the measured section with these calls.

```c
#include "champsim_roi.h"

void workload(void)
{
    CHAMPSIM_ROI_BEGIN();
    measured_work();
    CHAMPSIM_ROI_END();
}
```

The header works in C, C++ and preprocessed AArch64 assembly. Its
`orr xzr, xzr, xzr, lsl #42` and `#43` markers have no architectural
effect. Check the optimized disassembly for compiler motion around
register-only work. For an existing binary, use the loaded guest virtual
addresses of two distinct, aligned boundary instructions, for example
`ROI=0x40080040:0x40080070`. Account for address randomization.

Run step 2 above with these settings, then boot the guest as in step 3.
Save the launcher stderr in `"$out/qemu.log"` for batch validation. Within
the guest, pin the marked workload to the selected vCPU, for example with
`taskset -c 0 ./workload`. No host trigger file is needed.

```bash
out=$(mktemp -d "$HOME/arm64-roi.XXXXXXXX")
VCPUS=0 ROI=markers EL=0 ASID_FILTER=roi ROTATE=0 \
  bash tracer/qemu/scripts/capture-kit/configure_tracer.sh guest_config.txt "$out"
```

For direct plugin use the equivalent arguments are
`vcpus=0,roi=markers,el=0,asid_filter=roi,rotate=0`. Each vCPU captures
one interval after the first matching start and before the next matching
stop. Both boundary instructions are excluded. Use the markers once per
vCPU. A fixed ASID also scopes the start marker. The selected ASID scopes
the stop marker. The EL selector applies to the interior, so a user
program can delimit a kernel-only capture. ASIDs can be shared or reused
and cannot uniquely identify a process or thread.

Supplying any of `roi=`, `el=` or `asid_filter=` enables actual EL0/EL1
classification via PSTATE. Check the plugin's per-vCPU user, kernel and
filtered counts. These options require AArch64 EL0/EL1 execution during
capture and cannot be combined with profiling or periodic sampling.
Check for `ROI complete` before using the result. A missing start,
migration or a limit reached before the stop can leave an incomplete
capture even if QEMU exits normally.

Filters close the current file at each excluded interval. The next match
starts a new chunk even with `rotate=0`. This keeps the converter from
inferring a branch across a gap. Manifest offsets include skipped
instructions and begin at zero just after the start marker. A workload
with frequent system calls can produce many short chunks. Choose
`ROI=markers EL=all CAPTURE_ASID=on` without `ASID_FILTER` for one
continuous stream that includes context switches and kernel activity.

Run `make -C tracer/qemu/plugin test-roi` for guest tests of the marker
and PC boundaries, ASID changes, an SVC handler, rotation and the launcher.

## Inspect, convert and simulate

For the single-file example above, keep `out` set to the run directory.

```bash
tracer/qemu/plugin/trace_inspector "$out/trace_vcpu0.raw.zst"
tracer/qemu/converter/raw2champsim "$out/trace_vcpu0.raw.zst"
bin/champsim --trace-version 2 -w 1000 -i 10000 -- "$out/trace_vcpu0.champsim2.zst"
```

`raw2champsim [-v] [-n COUNT] [--compression-level N] [--asid-map PATH] [--page-map PATH] [--page-size BYTES] input.raw.zst [output.champsim2.zst]`
also accepts uncompressed `.raw` files. Use `-n` for a prefix or `-v` for
more frequent progress. A successful conversion replaces an existing
regular output file. Failed conversions leave that file intact.

Both `raw2champsim` and `convert_run.py` accept `--compression-level N`
from 1 to 19. The default remains 19. For faster conversion of large traces,
try `--compression-level 3`. Lower levels may increase output size. The
decompressed records stay identical.

### Convert a capture directory

After QEMU has exited, this command converts a completed capture with
one or more vCPUs. Choose a fresh output directory whose parent exists.

```bash
python3 tracer/qemu/scripts/convert_run.py "$out" -o "$out/converted"
```

The script checks plugin errors, memory-event drops, ROI completion and
per-vCPU totals in `qemu.log`, `capture.log` or `plugin.log` (first
available). Pass `--log PATH` for another location. When no log is
available, a warning identifies the missing checks. Save plugin stderr
when invoking QEMU, for example by adding `2>"$out/qemu.log"` to the
launcher command.

The converter keeps each file separate. For chunked captures it requires
the per-vCPU manifests and checks file names, compressed sizes, order,
non-overlap and instruction counts. It attaches matching `.asid` files
automatically. Use `--require-asid` if all maps could be missing and
there is no launcher metadata or log. Decode failures stop the batch by
default. Use `--allow-decode-failures` only after inspecting their impact.

All conversions must succeed before the directory is published.
`manifest.json` reports each input and output, SHA-256 digests, user and
kernel counts, unresolved branches, mapping coverage and decode failures. Each stream has a converter
log. Check the written count against the simulation window before replay.
Never concatenate separated chunks. A chunk producing no records fails
conversion. To apply the same [static guest map](#static-guest-ram-map)
to every segment, add `--page-map PATH --page-size BYTES`.

With the converter built, run
`python3 -m unittest discover -s tracer/qemu/scripts/tests` to check
batch handling with small synthetic inputs.

### Optional address-space IDs

For an AArch64 guest running at EL0/EL1, add `capture_asid=on` to the QEMU
plugin arguments. The default is off. Use a fresh output directory on a
filesystem that supports hard links. For example, use this plugin argument
and then convert the completed trace with its matching map.

```bash
-plugin "$PWD/tracer/qemu/plugin/champsim_tracer.so,outdir=$out,vcpus=0,limit=20000000,arch=aarch64,capture_asid=on"

tracer/qemu/converter/raw2champsim --asid-map "$out/trace_vcpu0.asid" \
  "$out/trace_vcpu0.raw.zst" "$out/tagged.champsim2.zst"
```

At each recorded instruction the plugin reads the current EL1 translation
registers through the [QEMU register API](https://github.com/qemu/qemu/blob/v10.0.13/include/qemu/qemu-plugin.h).
[`TCR_EL1.A1` and `AS`](https://support.arm.com/documentation/ddi0601/2024-12/AArch64-Registers/TCR-EL1--Translation-Control-Register--EL1-)
select TTBR0_EL1 or TTBR1_EL1 and the 8-bit or 16-bit ASID. The map records
the first ID and subsequent changes. This adds register reads to capture
and leaves the raw v3 layout unchanged. An ASID can be reused by the OS.
The map does not track VMIDs, TLB invalidations or process lifetimes.

Each nonempty vCPU file gets a separate map, including each rotated chunk
and sampling window (for example, `trace_vcpu0_c00000.asid`). Indices begin
at zero in each file and exclude instructions skipped before the trigger
or between sample windows. Use only completed files and check the QEMU log
for `ERROR:` or `[output failed]`. A register or output error stops that
vCPU's capture even if QEMU exits normally. AArch32, EL2/EL3 execution and
`profile=on` are unsupported with this option.

Run `make -C tracer/qemu/plugin test-asid` to check a bare-metal guest
that switches TTBRs and ASID widths, including rotation and sampling.
This test uses the same dependencies as the microbenchmark above.

You can also provide your own map. Supply two decimal integers per line, the zero-based raw
instruction index in this file and the ASID (0–65535). Start at index 0
and use strictly increasing indices. Blank lines and `#` comments are
allowed. Each ID applies up to the next change or the end of the file.
For example, the following map assigns ASID 7 to the first 1,000 instructions
and ASID 300 to the rest.

```bash
printf '0 7\n1000 300\n' > "$out/asids.txt"
tracer/qemu/converter/raw2champsim --asid-map "$out/asids.txt" \
  "$out/trace_vcpu0.raw.zst" "$out/tagged.champsim2.zst"
```

Without a map the converter leaves the ASID feature unset. An explicit
ASID of zero is valid. Each rotated file starts at index 0. The converter
validates the whole map even when converting only a prefix with `-n`.

### Static guest RAM map

An optional map supplies guest physical addresses for instruction fetches,
missing RAM mappings and the second page of a crossing data access. Use a
trusted snapshot valid throughout the converted interval. Each line
contains four integers in decimal or `0x` hexadecimal order.

```text
# ASID  guest-VA    guest-PA    byte-count
65535   0x40000000  0x40000000  0x08000000
```

This identity mapping is for a bare-metal guest using 128 MiB of RAM at
`0x40000000` with the MMU disabled and no explicit ASID map. Use the
actual addresses and ASIDs for your workload. A missing ASID map selects
65535. For example, after saving the above as `bare.txt`, run

```bash
tracer/qemu/converter/raw2champsim --page-map bare.txt --page-size 4096 \
  "$out/trace_vcpu0.raw.zst" "$out/mapped.champsim2.zst"
```

Use the same page size as the guest and simulator build. Supported values
are 4096 (default), 16384 and 65536. Align both addresses and the positive
size to that granule. Ranges for the same ASID must not overlap. The
converter rejects conflicts with captured RAM addresses or MMIO. If
addresses change between chunks, convert each separately with its own
snapshot. Do not apply a single snapshot across remappings or ASID reuse.

### Rotated traces

With rotation enabled, use the per-vCPU manifest to identify completed
files such as `trace_vcpu0_c00000.raw.zst`. Convert each chunk separately.
Each starts with its own CSTF header. The converter keeps terminal branches
for dependency replay. Direct unconditional branches have a known target
encoded in the instruction. **Unresolved branches** counts records with
an unobservable direction or target, excluded from predictor training.
This includes a trailing conditional branch and ambiguous transitions
detected using privilege, ASID or the expected target. This check cannot
identify all exceptions within the same EL and ASID. Check **Written
instructions**, **Decode failures** and **Mem op overflows** as well.

### Updating older AArch64 traces

Rebuild the converter and the simulator. Convert the original `.raw.zst`
again to recover register dependencies, opcode and memory metadata. No
new capture is needed. Use a separate filename to keep the old conversion
for comparison.

```bash
make -C tracer/qemu converter
tracer/qemu/converter/raw2champsim "$out/trace_vcpu0.raw.zst" "$out/arm64.champsim2.zst"
python3 tracer/qemu/converter/tests/props.py "$out/arm64.champsim2.zst"
bin/champsim --trace-version 2 -w 1000 -i 10000 -- "$out/arm64.champsim2.zst"
```

For example, `LDP X29, X30, [SP], #16` reads SP and writes X29, X30 and SP.
The simulator now renames all three destinations. A later instruction that
reads SP waits until writeback. With [A64 execution timing](../../configs/arm64.toml)
enabled on a new conversion the address unit can make SP ready before the
load returns. Without it the writes complete together. **Extended registers** counts instructions
that needed additional slots.

The decoder also corrects Capstone operand directions for flag-setting
arithmetic and bitfield aliases. For example, `CMP X4, X10` reads both
registers and writes only NZCV. `ADDS W2, W2, #1` writes both W2 and NZCV.
`SXTW X6, W2` and `LSR X5, X4, #32` have a single input, while `BFI`
reads the previous destination to preserve the other bits.

### Scalable vector and matrix dependencies

Use Capstone 5 for SVE, SVE2 and SME. The converter has explicit operand
rules for common instructions because Capstone 5.0.7 can decode them with
empty access flags. The [decoder tests](converter/tests/decode_aarch64_test.c)
cover predicate setup and testing, predicated loads and stores, arithmetic,
first-fault state, outer products and ZA slice transfers.

| Register | Trace IDs | Dependency model |
| --- | --- | --- |
| Z0–Z31 | 96–127 | Each Z register shares the corresponding V register's ID. |
| P0–P15 | 128–143 | Independent predicate registers |
| FFR | 144 | First-fault and non-faulting loads conservatively read and update FFR. |
| ZA | 145 | One array. Partial writes preserve the previous ZA dependency. |

For example, `LD1W {Z17.S}, P3/Z, [X4]` reads P3 and X4 and writes Z17.
Merging operations such as `ABS Z1.S, P2/M, Z3.S` also read the old Z1.
The decoder tracks whole registers. It does not simulate individual lanes,
vector length, streaming-mode transitions or the contents of ZA.

Check **Decode failures** after conversion. Unsupported SVE and SME
encodings count as failures, including forms with no established operand
roles. The v2 limits still apply. For example, an indexed ST4W with four
vectors, a predicate, a base and an index needs seven source registers
and stops conversion. Check the plugin log for dropped memory accesses
when tracing long vectors.

### AArch64 extensions in v2

The converter sets these feature bits in `reserved[1]` as applicable.

| Bit | Meaning |
| --- | --- |
| `0x04` | AArch64. Keep explicit SP writes through scheduling, including arithmetic and pre/post-indexed memory operations. |
| `0x08` | Append up to three destinations in `reserved[3..5]` and two sources in `reserved[6..7]`. Zero denotes an unused slot. |
| `0x10` | A64 opcode and memory masks in bytes 144–191. |
| `0x20` | A 16-bit ASID is present in the metadata. |
| `0x40` | The metadata contains up to five additional memory accesses. |
| `0x80` | Branch boundary information, mapped fetch PA or second-page PAs are present. |

The QEMU plugin captures at most 16 bytes per value. With bit `0x10` set,
the remaining 48 bytes of `source_memory_value[0]` carry metadata even for
instructions without a load. The simulator excludes these bytes when
copying memory values. All offsets below are zero-based within the 512-byte
record. Integers are little-endian.

| Bytes | Contents |
| --- | --- |
| 144–147 | Original four instruction bytes, including on decode failure. |
| 148–149 | RAM physical address valid masks, first reads then writes. |
| 150–151 | MMIO masks, first reads then writes. |
| 152–153 | Captured value valid masks, first reads then writes. |
| 154–155 | Optional ASID. |
| 156–173, 174–191, 220–237, 238–255, 284–301 | Extra accesses in callback order, two per source value tail. Each contains VA (8 bytes), PA (8), width (1) and flags (1). Flag bits `0x01`, `0x02`, `0x04` mean write, valid RAM PA and MMIO. Unused slots are zero. |
| 336 | With feature `0x80`, flag bits `0x01`, `0x02`, `0x04` mark an unresolved branch, saved branch target and mapped instruction PA respectively. |
| 337–338, 339 | Second-page valid mask and page shift (12, 14 or 16). Slots 0–3 denote reads, 4–5 writes, 6–10 extra accesses. |
| 344–351, 352–359 | Mapped instruction PA and saved branch target. |
| 400–447, 464–503 | Second-page PA per slot, six in the first destination value tail and five in the second. |

Each mask bit corresponds to the original slot in that direction. These
bits distinguish valid zero addresses and values from missing data.
MMIO accesses keep the guest virtual address and have a zero PA with
the MMIO bit set. For tagged records, a nonzero width marks an occupied
slot even if its virtual address is zero.

Untagged records keep the previous stack-pointer folding behavior. Tracer
ID 4 alone does not identify the guest ISA. Older simulators can read the
record layout but ignore the new bits and dependencies.

### Format and limits

- The converter accepts little-endian A64 instructions in CSTF v3
  (`arch=1`). AArch32 is outside its scope.
  An undecodable instruction keeps its PC and memory accesses, with
  integer type and no register dependencies.
- Each v2 record occupies 512 bytes before compression. It carries an
  explicit branch type and tracer ID 4. The converter supports up to six
  distinct source and five destination registers. If a decoded register
  list exceeds these limits, conversion stops and reports the PC.
  Scalar FP and vector register operations share the SIMD class.
- Base slots hold up to four reads and two writes. Five additional slots
  are shared between reads and writes and carry addresses, widths and flags.
  **Extra memory ops** counts accesses saved in these slots. This covers any
  mix of the raw plugin's maximum seven accesses per instruction. Check the
  plugin log for drops before conversion.
- The plugin captures guest virtual addresses, available guest physical
  addresses and values up to 16 bytes. Invalid and MMIO physical addresses
  map to zero. Without `el=`, `roi=` or `asid_filter=`, privilege is
  estimated from the PC. Use `el=all` for exact EL0/EL1 labels on bare metal.
- A Linux exception entry can execute `BL`, replace `X30` and use `RET`
  to jump to a kernel vector. This can trigger the simulator's BTB warning
  about returning below a call address. Compare the raw PCs with the
  converted PCs when investigating unexpected returns.

## Source

Adapted from [rahulbera/champsim-infra, tracer/rpoint-cs at e00e89d2](https://github.com/rahulbera/champsim-infra/tree/e00e89d2f697556977f44924be85f59c72e45ae0/tracer/rpoint-cs).
This integration includes the QEMU plugin, inspector, guest and host
scripts, AArch64 converter and tests. It omits the x86 decoder and its
Zydis dependency. The upstream snapshot has no standalone license file.
