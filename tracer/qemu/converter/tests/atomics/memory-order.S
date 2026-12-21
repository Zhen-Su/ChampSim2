/* Verify successful exclusives and a failed STXR after CLREX. */
    .arch armv8.3-a+lse+rcpc
    .text
    .global _start
_start:
    adrp x8, data
    add x8, x8, :lo12:data
    add x9, x8, #64
    mov x10, #1200
    mov x11, #1
    stp xzr, xzr, [x8]
    str xzr, [x9]
loop:
    ldr x6, [x9]
    add x6, x6, #1
    str x6, [x9]
    dmb ish
    ldxr x0, [x8]
    add x0, x0, #1
    stxr w3, x0, [x8]
    ldaxr x0, [x8]
    stlxr w3, x0, [x8]
    ldxp x0, x1, [x8]
    stxp w3, x0, x1, [x8]
    ldaxp x0, x1, [x8]
    stlxp w3, x0, x1, [x8]
    ldar x0, [x8]
    stlr x0, [x8]
    ldaddal x11, x1, [x8]
    swp x1, x0, [x8]
    cas x1, x0, [x8]
    ldp x0, x1, [x8]
    add x2, x0, #1
    mov x3, x1
    caspal x0, x1, x2, x3, [x8]
    ldapr x0, [x8]
    ldxr x1, [x8]
    clrex
    stxr w3, x1, [x8]        /* no store, status in W3 */
    dsb sy
    isb
    subs x10, x10, #1
    b.ne loop
    mov w0, #8
    movk w0, #0x8400, lsl #16
    hvc #0
    b .
    .bss
    .balign 64
data:
    .skip 128
    .section .note.GNU-stack, "", %progbits
