/* Linux AArch64. x0 is the trip count, x1 the base of 12 pointer rings.
 * Only caller-saved registers are used. The measured loop body has the
 * same instruction count for one dependency chain and 12 parallel chains. */
#ifdef CALIBRATION_GUEST
#include "../../tracer/qemu/scripts/capture-kit/champsim_roi.h"
#endif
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
    .ifc \kind,fp_multiply
    fmul d\vec, d\vec, d29
    .endif
    .ifc \kind,fp_divide
    fdiv d\vec, d30, d\vec
    .endif
    .ifc \kind,fp_sqrt
    fsqrt d\vec, d\vec
    .endif
    .ifc \kind,fp_fma
    fmadd d\vec, d30, d31, d\vec
    .endif
    .ifc \kind,simd
    add v\vec\().4s, v\vec\().4s, v30.4s
    .endif
    .ifc \kind,simd_fp_add
    fadd v\vec\().2d, v\vec\().2d, v30.2d
    .endif
    .ifc \kind,simd_fp_multiply
    fmul v\vec\().2d, v\vec\().2d, v29.2d
    .endif
    .ifc \kind,simd_divide
    fdiv v\vec\().2d, v30.2d, v\vec\().2d
    .endif
    .ifc \kind,simd_sqrt
    fsqrt v\vec\().2d, v\vec\().2d
    .endif
    .ifc \kind,simd_fma
    fmla v\vec\().2d, v30.2d, v31.2d
    .endif
    .ifc \kind,load
    ldr x\gpr, [x\gpr]
    .endif
    .ifc \kind,pair
    ldp x\gpr, x15, [x\gpr]
    .endif
    .endm

    .macro init_vector kind, vec
    .ifc \kind,simd
    movi v\vec\().4s, #1
    .else
    fmov v\vec\().2d, #1.5
    .ifc \kind,fp_sqrt
    fmov d\vec, x16
    .endif
    .ifc \kind,simd_sqrt
    dup v\vec\().2d, x16
    .endif
    .endif
    .endm

    .macro init_fp kind
    /* sqrt(1 - 2^-53) rounds back to 1 - 2^-53 in binary64 under
     * round-to-nearest. This avoids converging to an exact sqrt(1).
     * The same factor keeps repeated multiplies finite and normal.
     * FDIV alternates between two nonzero, non-unit divisors. */
    mov x16, #0x3ff0000000000000
    sub x16, x16, #1
    dup v29.2d, x16
    fmov v30.2d, #3.25
    fmov v31.2d, #1.25
    .irp reg,16,17,18,19,20,21,22,23,24,25,26,27
    init_vector \kind, \reg
    .endr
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
    init_vector \kind, \reg
    .endif
    .endr
    .irp group,fp_multiply,fp_divide,fp_sqrt,fp_fma,simd_fp_add,simd_fp_multiply,simd_divide,simd_sqrt,simd_fma
    .ifc \kind,\group
    init_fp \kind
    .endif
    .endr
    .p2align 6
#ifdef CALIBRATION_GUEST
    /* Mark only the repeated instructions. Keep the loop aligned. */
    .rept 15
    nop
    .endr
    CHAMPSIM_ROI_BEGIN()
#endif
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
#ifdef CALIBRATION_GUEST
    /* Give the last conditional branch a visible fall-through PC. */
    nop
    CHAMPSIM_ROI_END()
#endif
    ret
    .size \kind\()_\chains, . - \kind\()_\chains
    .endm

    .irp kind,integer,multiply,divide,fp,simd,load,pair,fp_multiply,fp_divide,fp_sqrt,fp_fma,simd_fp_add,simd_fp_multiply,simd_divide,simd_sqrt,simd_fma
    kernel \kind, 1
    kernel \kind, 12
    .endr
    .section .note.GNU-stack,"",%progbits
