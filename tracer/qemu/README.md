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

4. Start your workload inside the guest. At the desired point, run the
   exact `touch .../trace_start` command printed by the launcher in another
   **host** terminal. The plugin polls every 10 million instructions across
   selected vCPUs. It records all activity on those vCPUs, including kernel
   and unrelated processes. The limit stops recording. Shut down QEMU
   cleanly to finish the last zstd frame before conversion.

The launcher saves `trace_metadata.txt` and refuses to overwrite previous
runs. Use a fresh directory without commas for each run. Captured memory
values may contain sensitive guest data. Keep traces and metadata private.

| Host setting | Default | Meaning |
| --- | --- | --- |
| `VCPUS` | `0` | vCPU ID or inclusive range, e.g. `0-3`. IDs are 0–15 and must fit `SMP`. |
| `LIMIT` | `1000000000` | Instructions recorded per vCPU. Zero allows unlimited capture. |
| `ROTATE` | `100000000` | Instructions per file per vCPU. Zero creates one file per vCPU. |
| `CAPTURE_ASID` | `off` | Set to `on` when generating the launcher to write an [ASID map](#optional-address-space-ids) per nonempty chunk. |
| `SMP`, `MEM` | `4`, `4G` | Guest resources set when invoking the generated launcher. |

To start at boot instead, attach the plugin directly to your existing
`qemu-system-aarch64 -accel tcg` command using a fresh output directory
and this argument (no trigger file).

```bash
-plugin "$PWD/tracer/qemu/plugin/champsim_tracer.so,outdir=$out,vcpus=0,limit=20000000,arch=aarch64"
```

## Inspect, convert and simulate

For the single-file example above, keep `out` set to the run directory.

```bash
tracer/qemu/plugin/trace_inspector "$out/trace_vcpu0.raw.zst"
tracer/qemu/converter/raw2champsim "$out/trace_vcpu0.raw.zst"
bin/champsim --trace-version 2 -w 1000 -i 10000 -- "$out/trace_vcpu0.champsim2.zst"
```

`raw2champsim [-v] [-n COUNT] [--asid-map PATH] input.raw.zst [output.champsim2.zst]`
also accepts uncompressed `.raw` files. Use `-n` for a prefix or `-v` for
more frequent progress. A successful conversion replaces an existing
regular output file. Failed conversions leave that file intact.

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

### Rotated traces

With rotation enabled, use the per-vCPU manifest to identify completed
files such as `trace_vcpu0_c00000.raw.zst`. Convert each chunk separately.
Each starts with its own CSTF header. A conditional or other branch at the
end of a chunk has no successor to determine its direction, so the converter
reports and omits that record. Check **Written instructions**, **Decode
failures** and **Mem op overflows** before using a trace for experiments.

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

### AArch64 extensions in v2

The converter sets these feature bits in `reserved[1]` as applicable.

| Bit | Meaning |
| --- | --- |
| `0x04` | AArch64. Keep explicit SP writes through scheduling, including arithmetic and pre/post-indexed memory operations. |
| `0x08` | Append up to three destinations in `reserved[3..5]` and two sources in `reserved[6..7]`. Zero denotes an unused slot. |
| `0x10` | A64 opcode and memory masks in bytes 144–191. |
| `0x20` | A 16-bit ASID is present in the metadata. |
| `0x40` | The metadata contains up to five additional memory accesses. |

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
  (`arch=1`). AArch32 and full SVE dependencies are outside its scope.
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
  map to zero. Privilege is estimated from the PC, so bare-metal results
  do not indicate the actual exception level.
- A Linux exception entry can execute `BL`, replace `X30` and use `RET`
  to jump to a kernel vector. This can trigger the simulator's BTB warning
  about returning below a call address. Compare the raw PCs with the
  converted PCs when investigating unexpected returns.

## Source

Adapted from [rahulbera/champsim-infra, tracer/rpoint-cs at e00e89d2](https://github.com/rahulbera/champsim-infra/tree/e00e89d2f697556977f44924be85f59c72e45ae0/tracer/rpoint-cs).
This integration includes the QEMU plugin, inspector, guest and host
scripts, AArch64 converter and tests. It omits the x86 decoder and its
Zydis dependency. The upstream snapshot has no standalone license file.
