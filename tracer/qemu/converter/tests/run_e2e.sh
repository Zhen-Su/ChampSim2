#!/usr/bin/env bash
# Run the AArch64 microbenchmark through QEMU, the TCG plugin and raw2champsim.
# Each run keeps its logs and traces in a new directory under SCRATCH or TMPDIR.
set -euo pipefail

tests=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root=$(cd "$tests/../.." && pwd)
limit=${INSN_LIMIT:-20000}
qemu=${QEMU_AARCH64:-qemu-system-aarch64}
if [[ -z ${QEMU_AARCH64:-} && -n ${QEMU_PREFIX:-} && -x $QEMU_PREFIX/bin/qemu-system-aarch64 ]]; then
    qemu=$QEMU_PREFIX/bin/qemu-system-aarch64
fi
cc=${AARCH64_CC:-aarch64-linux-gnu-gcc}
if [[ -z ${AARCH64_CC:-} && $(uname -m) == aarch64 ]]; then
    cc=gcc
fi

for tool in "$cc" "$qemu" make timeout zstd python3; do
    command -v "$tool" >/dev/null || { echo "Missing executable: $tool" >&2; exit 2; }
done
# Allow for startup instructions and stop before the loop finishes.
if [[ ! $limit =~ ^[1-9][0-9]{0,7}$ ]] || (( limit < 1000 || limit > 90000000 )); then
    echo "INSN_LIMIT must be an integer from 1000 to 90000000" >&2
    exit 2
fi

scratch=${SCRATCH:-${TMPDIR:-/tmp}}
mkdir -p -- "$scratch"
work=$(mktemp -d -- "$scratch/champsim-aarch64.XXXXXXXX")
echo "Run directory: $work"
mkdir "$work/raw"
trace="$work/mb.champsim2.zst"

make -C "$root/plugin" plugin
make -C "$root/converter"

# Link inside the virt board's RAM, which starts at 0x40000000.
"$cc" -nostdlib -static -no-pie -Wl,-Ttext=0x40080000 -Wl,--build-id=none \
    -o "$work/microbench" "$tests/microbench.S"

timeout "${QEMU_TIMEOUT_S:-120}s" "$qemu" \
    -M virt -cpu cortex-a72 -m 128M -smp 1 \
    -display none -monitor none -serial none -nic none \
    -kernel "$work/microbench" -no-reboot \
    -plugin "$root/plugin/champsim_tracer.so,outdir=$work/raw,vcpus=0,limit=$limit,arch=aarch64" \
    2>&1 | tee "$work/qemu.log"

timeout "${CONV_TIMEOUT_S:-900}s" "$root/converter/raw2champsim" \
    "$work/raw/trace_vcpu0.raw.zst" "$trace" 2>&1 | tee "$work/converter.log"
grep -Eq '^Format:.*arch aarch64' "$work/converter.log" || {
    echo "Expected a raw AArch64 trace" >&2
    exit 1
}
grep -Eq '^[[:space:]]*Decode failures:[[:space:]]+0[[:space:]]*$' "$work/converter.log" || {
    echo "Expected zero decode failures" >&2
    exit 1
}

python3 -B "$tests/props.py" "$trace"
python3 -B "$tests/mix_stats.py" "$trace" --limit "$limit"
if [[ -n ${CHAMPSIM_BIN:-} ]]; then
    # Use a single-core build and stay within the records in this trace.
    warmup=$((limit / 20))
    simulate=$((limit / 2))
    timeout "${SIM_TIMEOUT_S:-120}s" "$CHAMPSIM_BIN" --trace-version 2 \
        -w "$warmup" -i "$simulate" --toml "$work/smoke.toml" -- "$trace" \
        > "$work/champsim.log" 2>&1 || { tail -n 30 "$work/champsim.log" >&2; exit 1; }
    grep -F 'ChampSim completed all CPUs' "$work/champsim.log" || {
        echo "Simulation incomplete. See $work/champsim.log" >&2
        exit 1
    }
fi
echo "TRACE=$trace"
