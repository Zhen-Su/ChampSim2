#ifndef CHAMPSIM_ROI_H
#define CHAMPSIM_ROI_H

/* AArch64 guest markers recognized by champsim_tracer.so,roi=markers.
 * The memory clobber constrains compiler motion of memory operations.
 * Inspect optimized assembly if the measured work is register-only. */
#if !defined(__aarch64__)
#error "ChampSim ROI markers require an AArch64 guest"
#endif

#ifdef __ASSEMBLER__
    .macro champsim_begin
    orr xzr, xzr, xzr, lsl #42
    .endm
    .macro champsim_end
    orr xzr, xzr, xzr, lsl #43
    .endm
#define CHAMPSIM_ROI_BEGIN() champsim_begin
#define CHAMPSIM_ROI_END()   champsim_end
#else
#define CHAMPSIM_ROI_BEGIN() __asm__ volatile("orr xzr, xzr, xzr, lsl #42" ::: "memory")
#define CHAMPSIM_ROI_END()   __asm__ volatile("orr xzr, xzr, xzr, lsl #43" ::: "memory")
#endif

#endif
