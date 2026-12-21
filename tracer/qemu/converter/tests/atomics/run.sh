#!/usr/bin/env bash
# Full-system TCG atomic traces. Invoke from any directory with bash.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
qemu=${QEMU_AARCH64:-qemu-system-aarch64}
cc=${AARCH64_CC:-aarch64-linux-gnu-gcc}
if [[ -z ${AARCH64_CC:-} && $(uname -m) = aarch64 ]]; then cc=gcc; fi
make -C "$root" plugin converter
out=$(mktemp -d "${SCRATCH:-/tmp}/champsim-atomics.XXXXXXXX")
echo "RUN=$out"

capture() {
    local name=$1 cpus=$2 limit=$3 dir="$out/$1"
    mkdir "$dir"
    "$cc" -nostdlib -static -no-pie -Wl,-Ttext=0x40080000 -Wl,--build-id=none \
        -o "$dir/guest" "$here/$name.S"
    timeout "${QEMU_TIMEOUT_S:-30}s" "$qemu" \
        -M virt -cpu max -accel tcg,thread=multi -smp "$cpus" -m 128M \
        -display none -monitor none -serial none -nic none -no-reboot \
        -kernel "$dir/guest" \
        -plugin "$root/plugin/champsim_tracer.so,outdir=$dir,vcpus=0-$((cpus-1)),limit=$limit,arch=aarch64" \
        2>&1 | tee "$dir/qemu.log"
    for ((i = 0; i < cpus; ++i)); do
        "$root/converter/raw2champsim" "$dir/trace_vcpu$i.raw.zst" | tee "$dir/convert$i.log"
        grep -Eq '^ *Decode failures: +0$' "$dir/convert$i.log"
        grep -Eq '^ *Mem op overflows: +0$' "$dir/convert$i.log"
    done
}

capture memory-order 1 30000
capture shared-counter 2 1000000
python3 -B "$here/verify.py" "$out"
