# AArch64 atomic trace checks

Use the [QEMU tracer build prerequisites](../../../README.md) and an AArch64
GNU toolchain on Linux. From the repository root, run

```bash
bash tracer/qemu/converter/tests/atomics/run.sh
```

The script builds the plugin and converter, boots two bare-metal ELF
programs on QEMU's `virt` board with `-cpu max`, and verifies the converted
traces. Set `QEMU_PREFIX` for the matching plugin header, `QEMU_AARCH64` for
the QEMU executable or `AARCH64_CC` for the guest compiler. The script
prints `RUN=` with a fresh directory under `SCRATCH` (default `/tmp`).
Each guest has a 30-second timeout, adjustable via `QEMU_TIMEOUT_S`.

- `memory-order.S` runs on one vCPU. It exercises acquire and release,
  successful and failed exclusive stores, LSE operations and barriers.
  The checks use QEMU 10's TCG callback widths. A failed STXR after CLREX
  has no memory access.
- `shared-counter.S` starts the second vCPU with PSCI CPU_ON. Both CPUs
  use LDAR and LDADDAL on one aligned counter. The verifier checks all
  2,048 increments per CPU at one shared physical address. CPU 0 must
  read 0, 2, …, 4094 and CPU 1 must read 1, 3, …, 4095. The read callback
  supplies the old value. QEMU's LDADD write callback can report the
  addend instead of the resulting memory value.

Full `trace_vcpu*.raw.zst` and `trace_vcpu*.champsim2.zst` files stay in
each guest's directory. The shared-counter directory also contains
`work_vcpu*.champsim2.zst` starting at each CPU's second atomic increment.
This excludes startup waits. Spin counts depend on host scheduling.

For replay, set `run` to the printed directory and `sim2` to a ChampSim2
binary built with `CHAMPSIM_CORE_COUNT=2`. This example uses 1,000 warmup
and 10,000 simulation instructions per core.

```bash
bin/champsim --config configs/arm64.toml --trace-version 2 -w 1000 -i 10000 -- \
  "$run/memory-order/trace_vcpu0.champsim2.zst"
"$sim2" --config configs/arm64.toml --set ooo_cpu.cpu1.aarch64.enabled=true \
  --trace-version 2 -w 1000 -i 10000 -- \
  "$run/shared-counter/work_vcpu0.champsim2.zst" \
  "$run/shared-counter/work_vcpu1.champsim2.zst"
```

The value checks establish the interleaving observed during capture.
Replay consumes fixed per-core streams. It cannot regenerate alternate
guest control flow or validate the full ARM memory consistency model.
