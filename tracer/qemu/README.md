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

`raw2champsim [-v] [-n COUNT] input.raw.zst [output.champsim2.zst]`
also accepts uncompressed `.raw` files. Use `-n` for a prefix or `-v` for
more frequent progress. A successful conversion replaces an existing
regular output file. Failed conversions leave that file intact.

With rotation enabled, use the per-vCPU manifest to identify completed
files such as `trace_vcpu0_c00000.raw.zst`. Convert each chunk separately.
Each starts with its own CSTF header. A conditional or other branch at the
end of a chunk has no successor to determine its direction, so the converter
reports and omits that record. Check **Written instructions**, **Decode
failures** and **Mem op overflows** before using a trace for experiments.

### Format and limits

- The converter accepts little-endian A64 instructions in CSTF v3
  (`arch=1`). AArch32 and full SVE dependencies are outside its scope.
  An undecodable instruction keeps its PC and memory accesses, with
  integer type and no register dependencies.
- Each v2 record occupies 512 bytes before compression. It carries an
  explicit branch type and tracer ID 4. The format allows four sources
  and two destinations for registers and memory. Extra operands can be lost.
  Scalar FP and vector register operations share the SIMD class.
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
