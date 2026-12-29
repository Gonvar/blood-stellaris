// Signature-agnostic hook thunks. Every argument register (x0-x8, q0-q7, plus
// x9-x15 for compiler-private conventions) and the stack are preserved, so the
// hooked function's prototype does not need to be known.
//
// bs_hook_decide(slot) returns { x0 = continue address or 0, x1 = skip value }.
// x16/x17 are the ABI's intra-procedure scratch registers, free at a call edge.

.macro THUNK n
    .globl _bs_thunk_\n
    .private_extern _bs_thunk_\n
    .p2align 2
_bs_thunk_\n:
    mov     w17, #\n
    b       Lbs_thunk_common
.endm

    .text
THUNK 0
THUNK 1
THUNK 2
THUNK 3
THUNK 4
THUNK 5
THUNK 6
THUNK 7

    .p2align 2
Lbs_thunk_common:
    .cfi_startproc
    stp     x29, x30, [sp, #-16]!
    .cfi_def_cfa_offset 16
    mov     x29, sp
    .cfi_def_cfa w29, 16
    .cfi_offset w30, -8
    .cfi_offset w29, -16
    sub     sp, sp, #256
    stp     x0,  x1,  [sp, #0]
    stp     x2,  x3,  [sp, #16]
    stp     x4,  x5,  [sp, #32]
    stp     x6,  x7,  [sp, #48]
    stp     x8,  x9,  [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     q0,  q1,  [sp, #128]
    stp     q2,  q3,  [sp, #160]
    stp     q4,  q5,  [sp, #192]
    stp     q6,  q7,  [sp, #224]

    mov     w0, w17
    bl      _bs_hook_decide
    mov     x16, x0
    mov     x17, x1

    ldp     x0,  x1,  [sp, #0]
    ldp     x2,  x3,  [sp, #16]
    ldp     x4,  x5,  [sp, #32]
    ldp     x6,  x7,  [sp, #48]
    ldp     x8,  x9,  [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     q0,  q1,  [sp, #128]
    ldp     q2,  q3,  [sp, #160]
    ldp     q4,  q5,  [sp, #192]
    ldp     q6,  q7,  [sp, #224]
    mov     sp, x29
    ldp     x29, x30, [sp], #16
    .cfi_def_cfa wsp, 0
    .cfi_restore w30
    .cfi_restore w29
    cbz     x16, 1f
    br      x16             // run the original with untouched LR
1:  mov     x0, x17         // skipped: return straight to the caller
    ret
    .cfi_endproc
