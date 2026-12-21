/*
 * Bare-metal AArch64 microbenchmark from champsim-infra/tracer/rpoint-cs.
 * QEMU virt starts this ELF at EL1. The hot loop executes nine instructions:
 * BL, ADD, RET, LDR, ADD, STR, FADD, SUBS, CBNZ. Each iteration has one
 * direct call, return and conditional branch, one load, one store and one
 * SIMD-class instruction. The plugin normally stops recording mid-loop.
 * PSCI SYSTEM_OFF then gives QEMU a chance to finalize the trace.
 */

    .text
    .global _start

    .equ ITERS, 10000000

_start:
    /* ---- one-time setup (not part of the per-iteration oracle) ---- */
    adrp    x0, stack_top
    add     x0, x0, :lo12:stack_top
    mov     sp, x0

    adrp    x19, databuf
    add     x19, x19, :lo12:databuf
    mov     x20, #0
    str     x20, [x19]

    mov     x3, #0               /* leaf()'s accumulator, initialized once */

    /* Bare-metal gotcha: at EL1 reset, CPACR_EL1.FPEN traps all FP/SIMD
     * instructions (synchronous exception -> VBAR_EL1+0x200, which is
     * 0 since we never set up a vector table -> infinite fault loop on
     * the all-zero "instruction" there). Enable FP/SIMD access for
     * EL0+EL1 before the first `fmov`. */
    mrs     x0, cpacr_el1
    orr     x0, x0, #(3 << 20)   /* FPEN = 0b11: no trapping */
    msr     cpacr_el1, x0
    isb

    fmov    s0, #1.0
    fmov    s1, #2.0

    mov     x21, #(ITERS & 0xffff)
    movk    x21, #(ITERS >> 16), lsl #16

    /* ---- hot loop: 9 instructions/iteration, see oracle above ---- */
.Lloop:
    bl      leaf                 /* 1: call  (type 3)                 */

    ldr     x2, [x19]            /* 4: load                            */
    add     x2, x2, #1           /* 5: int add                         */
    str     x2, [x19]            /* 6: store                           */

    fadd    s2, s0, s1           /* 7: scalar FP -> SIMD instr_type    */

    subs    x21, x21, #1         /* 8: int, decrement + set flags      */
    cbnz    x21, .Lloop          /* 9: conditional back-edge (type 2) */

    /* ---- loop finished: clean shutdown via PSCI SYSTEM_OFF ---- */
    mov     w0, #0x0008
    movk    w0, #0x8400, lsl #16 /* w0 = PSCI_SYSTEM_OFF (0x84000008) */
    hvc     #0

.Lhang:
    b       .Lhang               /* fallback spin if PSCI didn't stop us */

    /* ---- leaf: trivial 2-instruction call/return pair ---- */
leaf:
    add     x3, x3, #1           /* 2: int (body of the leaf function) */
    ret                          /* 3: return (type 5)                 */

    .section .bss
    .align 4
databuf:
    .skip 8
    .align 4
stack_bottom:
    .skip 0x4000
stack_top:

    .section .note.GNU-stack,"",%progbits
