/*
 * G1 catch-all stubs, one per device table slot (gui_batch.c). Each calls
 * bs_gui_forward(slot, x0), which flushes and applies the recorded state when the
 * main thread is recording and returns the slot's saved function, then tail
 * jumps there with x0-x8, q0-q7, x29, x30 and the stack as they arrived.
 *
 * Stub i is at bs_gui_stubs + 8 * i.
 */
    .text
    .p2align 2
    .globl _bs_gui_stubs
    .private_extern _bs_gui_stubs
_bs_gui_stubs:
    .set slot, 0
    .rept 92
    movz w16, #slot
    b Lbs_gui_common
    .set slot, slot + 1
    .endr

Lbs_gui_common:
    .cfi_startproc
    stp x29, x30, [sp, #-224]!
    .cfi_def_cfa_offset 224
    .cfi_offset x29, -224
    .cfi_offset x30, -216
    mov x29, sp
    .cfi_def_cfa_register x29
    stp x0, x1, [sp, #16]
    stp x2, x3, [sp, #32]
    stp x4, x5, [sp, #48]
    stp x6, x7, [sp, #64]
    str x8, [sp, #80]
    stp q0, q1, [sp, #96]
    stp q2, q3, [sp, #128]
    stp q4, q5, [sp, #160]
    stp q6, q7, [sp, #192]
    mov x1, x0
    mov w0, w16
    bl _bs_gui_forward
    mov x16, x0
    ldp q6, q7, [sp, #192]
    ldp q4, q5, [sp, #160]
    ldp q2, q3, [sp, #128]
    ldp q0, q1, [sp, #96]
    ldr x8, [sp, #80]
    ldp x6, x7, [sp, #64]
    ldp x4, x5, [sp, #48]
    ldp x2, x3, [sp, #32]
    ldp x0, x1, [sp, #16]
    .cfi_def_cfa sp, 224
    ldp x29, x30, [sp], #224
    .cfi_def_cfa_offset 0
    .cfi_restore x29
    .cfi_restore x30
    br x16
    .cfi_endproc
