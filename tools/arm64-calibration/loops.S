/* Linux AArch64. x0 is the trip count, x1 the base of 12 pointer rings.
 * Only caller-saved registers are used. The measured loop body has the
 * same instruction count for one dependency chain and 12 parallel chains. */
    .text

    .macro step kind, gpr, vec
    .ifc \kind,integer
    add x\gpr, x\gpr, x14
    .endif
    .ifc \kind,multiply
    mul x\gpr, x\gpr, x14
    .endif
    .ifc \kind,divide
    /* Feedback through the divisor keeps both operands nonzero. */
    udiv x\gpr, x14, x\gpr
    .endif
    .ifc \kind,fp
    fadd d\vec, d\vec, d30
    .endif
    .ifc \kind,simd
    add v\vec\().4s, v\vec\().4s, v30.4s
    .endif
    .ifc \kind,load
    ldr x\gpr, [x\gpr]
    .endif
    .ifc \kind,pair
    ldp x\gpr, x15, [x\gpr]
    .endif
    .endm

    .macro init_simd vec
    movi v\vec\().4s, #1
    .endm

    .macro kernel kind, chains
    .p2align 6
    .global \kind\()_\chains
    .type \kind\()_\chains, %function
\kind\()_\chains:
    mov x14, #3
    .ifc \kind,divide
    mov x14, #-1
    .endif
    .irp reg,2,3,4,5,6,7,8,9,10,11,12,13
    mov x\reg, #0x1235
    .ifc \kind,load
    add x\reg, x1, #((\reg - 2) * 64)
    .endif
    .ifc \kind,pair
    add x\reg, x1, #((\reg - 2) * 64)
    .endif
    .endr
    .irp reg,16,17,18,19,20,21,22,23,24,25,26,27,30
    .ifc \kind,fp
    fmov d\reg, #1.0
    .endif
    .ifc \kind,simd
    init_simd \reg
    .endif
    .endr
    .p2align 6
1:
    .rept 8
    .if \chains == 1
    .rept 12
    step \kind, 2, 16
    .endr
    .else
    step \kind, 2, 16
    step \kind, 3, 17
    step \kind, 4, 18
    step \kind, 5, 19
    step \kind, 6, 20
    step \kind, 7, 21
    step \kind, 8, 22
    step \kind, 9, 23
    step \kind, 10, 24
    step \kind, 11, 25
    step \kind, 12, 26
    step \kind, 13, 27
    .endif
    .endr
    .if (. - 1b) != (96 * 4)
    .error "Expected 96 A64 operations per iteration"
    .endif
    subs x0, x0, #1
    b.ne 1b
    ret
    .size \kind\()_\chains, . - \kind\()_\chains
    .endm

    .irp kind,integer,multiply,divide,fp,simd,load,pair
    kernel \kind, 1
    kernel \kind, 12
    .endr
    .section .note.GNU-stack,"",%progbits
