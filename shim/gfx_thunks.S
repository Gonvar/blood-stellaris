/*
 * U1 (gfx_opt.h): replaces `ldrsw x8, [x9, #0x324]` at +0x1b42014 with a BL
 * here. x19 = viewed system, x9 = game state, and the result goes in x8. The
 * site is mid-function, so every register C may clobber is preserved, except
 * x16 (already used by the veneer), x8 (the result) and the flags (not read).
 * x30 is saved by the function's own prologue.
 */
.text
.p2align 2
.globl _bs_gfx_scan_thunk
_bs_gfx_scan_thunk:
    stp  x29, x30, [sp, #-32]!
    mov  x29, sp
    str  x9, [sp, #16]
    sub  sp, sp, #512
    stp  x0,  x1,  [sp, #0]
    stp  x2,  x3,  [sp, #16]
    stp  x4,  x5,  [sp, #32]
    stp  x6,  x7,  [sp, #48]
    stp  x10, x11, [sp, #64]
    stp  x12, x13, [sp, #80]
    stp  x14, x15, [sp, #96]
    str  x17,      [sp, #112]
    stp  q0,  q1,  [sp, #128]
    stp  q2,  q3,  [sp, #160]
    stp  q4,  q5,  [sp, #192]
    stp  q6,  q7,  [sp, #224]
    stp  q16, q17, [sp, #256]
    stp  q18, q19, [sp, #288]
    stp  q20, q21, [sp, #320]
    stp  q22, q23, [sp, #352]
    stp  q24, q25, [sp, #384]
    stp  q26, q27, [sp, #416]
    stp  q28, q29, [sp, #448]
    stp  q30, q31, [sp, #480]
    mov  x0, x19                 // viewed system
    mov  x1, x9                  // game state
    bl   _bs_gfx_scan_count      // returns the count, or 0 to skip
    sxtw x8, w0
    ldp  x0,  x1,  [sp, #0]
    ldp  x2,  x3,  [sp, #16]
    ldp  x4,  x5,  [sp, #32]
    ldp  x6,  x7,  [sp, #48]
    ldp  x10, x11, [sp, #64]
    ldp  x12, x13, [sp, #80]
    ldp  x14, x15, [sp, #96]
    ldr  x17,      [sp, #112]
    ldp  q0,  q1,  [sp, #128]
    ldp  q2,  q3,  [sp, #160]
    ldp  q4,  q5,  [sp, #192]
    ldp  q6,  q7,  [sp, #224]
    ldp  q16, q17, [sp, #256]
    ldp  q18, q19, [sp, #288]
    ldp  q20, q21, [sp, #320]
    ldp  q22, q23, [sp, #352]
    ldp  q24, q25, [sp, #384]
    ldp  q26, q27, [sp, #416]
    ldp  q28, q29, [sp, #448]
    ldp  q30, q31, [sp, #480]
    add  sp, sp, #512
    ldr  x9, [sp, #16]
    ldp  x29, x30, [sp], #32
    ret
