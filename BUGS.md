# Known bugs

A running task list of the open defects in this fork, most of them found during the
SMT roadmap review (`docs/smt-integration/2026-09-21-roadmap-critique.md` §10, on the
`feat/smt` branch). Each entry states the symptom, the root cause with `file:line`, how
to reproduce it, and the recommended fix.

Only open bugs are listed. When a bug is fixed, delete its entry in the same commit
as the fix, and put the evidence in the commit message. IDs are never reused, so a gap
in the numbering is a fixed bug. `git log -S '## B<n>.' -- BUGS.md` lists the commit
that added an entry and, newest first, the one that fixed it. Fixed so far:

- B1, perfect TLBs mapping every page to physical page 0 (`fcd13089`, before this file
  existed);
- B2, the scheduler's register check running on already-renamed instructions;
- B3, B7 and B8, malformed input, non-seekable v2 streams and end-of-trace
  handling. The reader rejects partial records, drains every complete record
  once per pass, and treats pipes as single-pass sources. Use `--no-repeat`
  with `-i` to enforce a fixed window without replay. `meta.trace_reopens.cpuN`
  counts file reopens, including speculative read-ahead. See
  `test/python/test_trace_integrity.py`.
- B10, the macOS CI job failing without a diagnostic, closed by removing the macOS job
  and `upload_coveralls` from CI rather than fixed (the cause was never found).

The rules for a fix:

- Start with a test that fails for the right reason.
- State whether the fix is inert or non-inert.
  - An inert fix must pass `tools/perf/compare_optimization.py`, including
    `--regression`.
  - A non-inert fix lands alone, with the difference explained and a new baseline
    recorded.
- User-trippable errors throw, so `main()` prints `ERROR: ...` and exits 1.
  Invariants use `CHAMPSIM_ASSERT`.

Line numbers are at `81275433` unless an entry says otherwise.

## Summary

| ID | Bug | Severity | Status |
|---|---|---|---|
| [B4](#b4-a-tlb-prefetcher-deadlocks-the-walk-path) | A TLB prefetcher deadlocks the walk path | Medium | Open |
| [B5](#b5-an-mshr-merge-of-two-virtual-addresses-strands-a-waiter) | An MSHR merge of two virtual addresses strands a waiter | Medium (latent) | Open |
| [B6](#b6-exhausting-physical-memory-silently-aliases-pages) | Exhausting physical memory silently aliases pages | Low | Open |
| [B9](#b9-small-defects) | Small defects (no-op flag, wrong overload, dead declaration, no CI bounds checks, a buffer missing from deadlock dumps) | Low | Open |
| [B11](#b11-v1-traces-name-partial-gpr-views-as-separate-registers) | v1 traces name partial GPR views as separate registers | Medium–High | Open |
| [B12](#b12-the-pin-tracer-overflows-its-register-lists-and-keeps-partial-register-names) | The Pin tracer overflows its register lists and keeps partial register names | Medium | Open |

---

## B4. A TLB prefetcher deadlocks the walk path

**Status: open.** Severity: medium. Found while reviewing the perfect-TLB fix; the binary
from before that fix deadlocks identically.

**Symptom.** Giving a DTLB a prefetcher deadlocks when the STLB is not perfect,
for example:

```
--set cache.cpu0_dtlb.prefetcher=next_line --set cache.cpu0_dtlb.pq_size=8 --set cache.cpu0_stlb.pq_size=8
```

The deadlock came at cycles 3580 and 6631, depending on configuration. The same
setup completes with a perfect STLB.

**Likely cause** (inferred): TLB prefetch misses are forwarded to the lower level's
prefetch queue, and the page table walker drains only its RQ (`src/ptw.cc:170-180`).
The TLB `pq_size` defaults to 0, so default runs never reach this.

**Fix.** Either have the walker serve its upper levels' PQ, or refuse a prefetcher on
a TLB whose lower level cannot serve prefetches, naming the key. Add a regression
test with a DTLB `next_line` prefetcher.

---

## B5. An MSHR merge of two virtual addresses strands a waiter

**Status: open.** Severity: medium, but latent: it needs two virtual blocks on one
physical block. That is reachable today through [B6](#b6-exhausting-physical-memory-silently-aliases-pages),
and was reachable through the perfect-TLB bug, now fixed. The code is upstream
ChampSim.

**Root cause.**

- `fill_type::merge` keeps a single `v_address`, the successor's (`src/cache.cc:118`).
- The core then completes returns by virtual block. The L1I path erases a waiter
  whose block check fails (`src/ooo_cpu.cc:725, 735`); the L1D path matches loads by
  virtual block (`:748`).
- A load or fetch is issued only once (`:240`, `:592`).

So the non-retained waiter never completes, and the run deadlocks. An L1D load can
be rescued by a later access to the same virtual block, so there the outcome is a
wrong latency or a deadlock.

**Fix.** Complete waiters by `instr_id` together with the block, as the L1I path
already does. Or keep a per-waiter virtual address through the merge. Either fix
changes one-context timing, so land it with a re-baseline. It is also part of the
SMT roadmap's load-completion decision (critique §8.2, on `feat/smt`).

---

## B6. Exhausting physical memory silently aliases pages

**Status: open.** Severity: low.

**Root cause.** When the free list runs out, `ppage_pop` refills it with every frame
without unmapping anything (`src/vmem.cc:122-130`). It prints only
`[VMEM] WARNING: Out of physical memory, freeing ppages`, and later faults get frames
that are still mapped. Distinct pages then share cache lines and legacy-DRAM
write-forwarding, and can trigger [B5](#b5-an-mshr-merge-of-two-virtual-addresses-strands-a-waiter).

The default legacy capacity is 16 GiB, so SPEC runs are unlikely to hit it. Test
fixtures use 16 MiB (`pmem.bank_rows=64`), and multi-core and SMT runs put several
footprints in one pool.

**Fix.** Make exhaustion fatal (throw, naming the capacity keys), or at least record
it in the statistics document.

---

## B9. Small defects

**Status: open.** Severity: low.

- `--hide-heartbeat` sets `O3_CPU::show_heartbeat`, which nothing reads
  (`src/main.cc:336-339`), so the flag does nothing.
- `champsim::program_ordered::matches_id(const T&)` returns `precedes(...)` instead
  of an ID match (`inc/instruction.h:73`). It is unused today, and wrong if anyone
  calls it.
- `O3_CPU::do_sq_forward_to_lq` is declared and never defined (`inc/ooo_cpu.h:182`).
- `CACHE::end_phase` self-assigns its unused argument (`src/cache.cc:915`,
  `finished_cpu = finished_cpu;`).
- No CI build checks `std::array` or `std::vector` bounds, which is how B2's
  out-of-bounds RAT read went unseen. The `native_sanitize` job's
  `-fsanitize=address,undefined` misses such a read when it stays inside the
  enclosing object, and so does `-fsanitize=bounds` (GCC 13.3). Add a non-native
  job built with `-D_GLIBCXX_ASSERTIONS`, or `-fsanitize=bounds-strict`.
- `O3_CPU::print_deadlock` prints the IFETCH, DECODE and DISPATCH buffers, the ROB,
  the LQ and the SQ, but not `DIB_HIT_BUFFER` (`src/ooo_cpu.cc`, `print_deadlock`),
  so an instruction on the DIB-hit route between fetch and dispatch appears in no
  buffer of a deadlock dump. Print it like the others. Diagnostics only, so the fix
  is inert.

---

## B11. v1 traces name partial GPR views as separate registers

**Status: open.** Severity: medium–high. It distorts every result from a v1 trace
whose register file is under pressure, which includes the default 128 registers, and
any register-file or SMT sizing study on v1 traces. Found while investigating issue #3.

**Root cause.** The v1 tracer stores each operand register as Pin's `REG` enum value,
taken straight from `INS_RegR`/`INS_RegW` and cast to `unsigned char`, without
`REG_FullRegName` (`tracer/pin/champsim_tracer.cpp:220-233`; the 2017 tracer that made
the DPC-3 traces did the same). Pin names the register an instruction uses, so
`mov eax, esi` records `REG_EAX` (56) and `REG_ESI` (47), not RAX (10) and RSI (4).
`ooo_model_instr` copies the IDs unchanged (`inc/instruction.h:166-167`), and the
register allocator renames each ID independently. Two effects follow:

- **Register footprint.** Every view keeps its own committed physical register. In
  649.fotonik3d_s-1B the first 4M instructions use 45 IDs: 16 GPRs (3–18), FS (23),
  RFLAGS (25), RIP (26), 23 partial views of those same GPRs (27–82: AL, AX, CL, DL,
  EDI, DIL, ESI, SIL, EBP, BPL, EBX, EDX, ECX, EAX, R8D–R15D, R11B) and three XMM
  registers (100, 101, 108). That is about 22 distinct x86 registers. It is why issue
  #3 needs a 47-entry file where canonical names would need about 24. At the default
  128 registers, mapping each view to its 64-bit parent cuts ROI cycles by about 5% on
  fotonik3d and 22% on 605.mcf_s-1536B; stock mcf at 134 registers matches the mapped
  version at 128 (8,787,618 against 8,803,389 cycles).
- **Dependences.** A read is linked to the last writer of the same ID, not of the same
  register, so a read of RAX after a write of EAX is linked to an older writer or to
  none. In the first 4M instructions, 15.0% of fotonik3d's GPR reads and 11.1% of
  mcf's are not linked to their newest x86 producer (13.9% and 9.2% without the
  `xor r32,r32` zero idioms hardware breaks anyway); the true producer is within 352
  instructions in over 99% of them. With 2048 registers, so that pressure plays no
  part, the timing effect is about 1–2% and its sign depends on the workload: a
  missed link lets a consumer issue early, and a stale link to an older load can
  make it wait for nothing.

**Scope.** IDs below 83 mean the same in every Pin kit from 2.14 to 4.0 (RSP 6,
RFLAGS 25, RIP 26, partial views 27–82). Above that the numbering depends on the Pin
version; the DPC-3 traces fit Pin 3.0 (XMM0 = 100, MXCSR = 204), so fotonik3d's XMM
IDs are XMM0, XMM1 and XMM8. The v2 SPEC26 traces use full register names only: none
of the 32 has a partial-view ID in its first 4M records.

**Reproduction.** Count the distinct nonzero register bytes (record offsets 10–15) in
the first 4M records of the public DPC-3 `649.fotonik3d_s-1B.champsimtrace.xz`: 45,
23 of them in 27–82. For the dependence count, track the last writer of each ID and of
each 64-bit parent, and count GPR reads where the two differ.

**Fix options (a decision, since every v1 result changes).**

- Canonicalize v1 IDs 27–82 to their 64-bit parent when `ooo_model_instr` is built from
  an `input_instr`. An 8/16-bit write should also read its parent (a merge); zero
  idioms could be recognized too. The table is Pin-version independent. It is
  non-inert for every v1 run, so either make it the default with a re-baseline, or put
  it behind a runtime key so recorded v1 results stay reproducible.
- Leave v1 traces as they are, and use v2 traces for register-file and SMT work.
- New traces: see B12.

**Tests to add.** A v1 record naming EAX followed by one reading RAX must depend on
it after canonicalization. A trace using EAX and RAX must hold one committed register,
not two.

---

## B12. The Pin tracer overflows its register lists and keeps partial register names

**Status: open.** Severity: medium, for any trace recorded with `tracer/pin` today.
The 2017 tracer behind the DPC-3 traces bounded its loops and dropped extra registers
silently instead.

- **Overflow.** `WriteToSet` writes `*std::find(begin, set_end, r) = r`
  (`tracer/pin/champsim_tracer.cpp:132-137`). When the list is full, `set_end` is
  `end`, so it writes one element past the array: a third distinct destination
  overwrites `source_registers[0]`, and a fifth source overwrites byte 0 of
  `destination_memory[0]`. Built against Pin 4.0, `div ecx` is recorded as
  destinations EAX, EDX and sources RFLAGS, EAX, EDX: ECX is lost and RFLAGS appears
  as a source. `mul rcx` records sources RFLAGS, RAX instead of RCX, RAX.
- **Partial names.** The tracer never calls `REG_FullRegName`, so new traces carry
  B11.
- **CET.** Pin 4.0 decodes `endbr64` as `nop edx, edi`, so every CET function entry
  records reads of EDX and EDI (695 of 135,063 records for a trivial program).

**Fix.** Canonicalize with `REG_FullRegName`, and decide how vector registers are named
(v2 uses the widest, ZMM). Bound `WriteToSet`: drop, or better report, a register that
does not fit. Record no register operands for `endbr64`. Add a tracer test that
decodes a few known instructions (`div`, `mul`, `mov eax, esi`, `endbr64`).
