/* QEMU virt, AArch64 EL1. Each vCPU owns one parity of a shared counter.
 * vCPU 0 consumes even values, vCPU 1 consumes odd values. */
    .arch armv8.1-a+lse
    .text
    .global _start
    .equ ITERS, 2048
_start:
    adrp x8, counter
    add x8, x8, :lo12:counter
    stlr xzr, [x8]
    mov w0, #3
    movk w0, #0xc400, lsl #16   /* PSCI CPU_ON (64 bit) */
    mov x1, #1                  /* target MPIDR */
    adr x2, secondary
    mov x3, #1                  /* context passed to secondary in x0 */
    hvc #0
    cbnz x0, poweroff
    b worker
secondary:
    adrp x8, counter
    add x8, x8, :lo12:counter
worker:
    mov x10, #ITERS
    mov x11, #1
    mov x12, x0
wait_turn:
    ldar x6, [x8]
    cmp x6, x12
    b.ne wait_turn
    ldaddal x11, x1, [x8]
    cmp x1, x12
    b.ne poweroff
    add x12, x12, #2
    subs x10, x10, #1
    b.ne wait_turn
    cbnz x0, park
wait_last:
    ldar x6, [x8]
    cmp x6, x12
    b.ne wait_last
poweroff:
    mov w0, #8
    movk w0, #0x8400, lsl #16   /* PSCI SYSTEM_OFF */
    hvc #0
park:
    wfi
    b park

    .bss
    .balign 64
counter:
    .skip 64
    .section .note.GNU-stack,"",%progbits
