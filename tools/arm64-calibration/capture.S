/* Single-core QEMU virt guest. KERNEL names the exact loops.S function
 * used by the PMU harness. Its two arguments are rounds and ring base. */
    .text
    .global _start
_start:
    mrs x0, cpacr_el1
    orr x0, x0, #(3 << 20)
    msr cpacr_el1, x0
    isb

    /* Same 8 x 12 array as calibrate.c. Advance three rows modulo eight,
     * preserving the column of each 64-byte node. */
    adrp x1, rings
    add x1, x1, :lo12:rings
    mov x2, x1
    mov x5, #(8 * 12 * 64)
    add x6, x1, x5
1:
    add x3, x2, #(3 * 12 * 64)
    sub x4, x3, x5
    cmp x3, x6
    csel x3, x3, x4, lo
    str x3, [x2], #64
    cmp x2, x6
    b.ne 1b

    mov x0, #ROUNDS
    bl KERNEL
    mov w0, #8
    movk w0, #0x8400, lsl #16
    hvc #0
    b .
    .bss
    .balign 64
rings:
    .skip 8 * 12 * 64
    .section .note.GNU-stack,"",%progbits
