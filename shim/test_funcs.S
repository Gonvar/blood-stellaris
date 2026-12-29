// Hot functions with deliberately awkward prologues for the relocator.
.macro FUNC name
    .globl _\name
    .p2align 2
_\name:
.endm

    .text
    // own pages: the engine must never share a page with a hook target
    .p2align 14

// realistic: stp/add/stp/mov. Ten integer args (two on the stack) + two doubles.
// returns a0+2*a1+...+10*a9 + (uint64)(d0*d1)
FUNC t_hot
    stp     x29, x30, [sp, #-32]!
    add     x29, sp, #0
    stp     x19, x20, [sp, #16]
    mov     x19, x0
    add     x19, x19, x1, lsl #1
    mov     x9, #3
    madd    x19, x2, x9, x19
    add     x19, x19, x3, lsl #2
    mov     x9, #5
    madd    x19, x4, x9, x19
    mov     x9, #6
    madd    x19, x5, x9, x19
    mov     x9, #7
    madd    x19, x6, x9, x19
    add     x19, x19, x7, lsl #3
    ldp     x10, x11, [x29, #32]
    mov     x9, #9
    madd    x19, x10, x9, x19
    mov     x9, #10
    madd    x19, x11, x9, x19
    fmul    d0, d0, d1
    fcvtzu  x9, d0
    add     x19, x19, x9
    adrp    x9, _g_hot_runs@PAGE
    ldr     x10, [x9, _g_hot_runs@PAGEOFF]
    add     x10, x10, #1
    str     x10, [x9, _g_hot_runs@PAGEOFF]
    mov     x0, x19
    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp], #32
    ret

// adrp inside the patched 16 bytes. returns g_value + x0
FUNC t_adrp
    adrp    x8, _g_value@PAGE
    ldr     x9, [x8, _g_value@PAGEOFF]
    add     x0, x0, x9
    nop
    ret

// adr. returns (address of Ladr_data loaded) + x0
FUNC t_adr
    adr     x8, Ladr_data
    ldr     x9, [x8]
    add     x0, x0, x9
    nop
    ret
    .p2align 3
Ladr_data:
    .quad   1000

// ldr literal, 64/32/signed. returns 0x100000000 + 7 + (-5)
FUNC t_ldrlit
    ldr     x8, Llit64
    ldr     w9, Llit32
    ldrsw   x10, Llits
    prfm    pldl1keep, Llit64
    add     x0, x8, x9
    add     x0, x0, x10
    ret
    .p2align 3
Llit64:
    .quad   0x100000000
Llit32:
    .long   7
Llits:
    .long   -5

// SIMD literals; x16/x17 must survive. returns 2+3+4+11+13
FUNC t_ldrsimd
    mov     x17, #13
    ldr     s0, Lf32
    ldr     d1, Lf64
    ldr     q2, Lf128
    fcvtzs  x8, s0
    fcvtzs  x9, d1
    fmov    x10, d2
    add     x0, x8, x9
    add     x0, x0, x10
    add     x0, x0, #11
    add     x0, x0, x17
    ret
    .p2align 4
Lf128:
    .quad   4
    .quad   0
Lf64:
    .double 3.0
Lf32:
    .float  2.0

// conditional branches inside the patch. result depends on the argument
FUNC t_cbz
    mov     x8, #1
    cbz     x0, Lcbz_zero
    cbnz    w0, Lcbz_nz
    nop
    ret
Lcbz_zero:
    mov     x0, #100
    ret
Lcbz_nz:
    add     x0, x0, #200
    ret

FUNC t_tbz
    mov     x8, #0
    tbz     x0, #0, Ltbz_even
    tbnz    x0, #1, Ltbz_three
    nop
    mov     x0, #1
    ret
Ltbz_even:
    mov     x0, #2
    ret
Ltbz_three:
    mov     x0, #3
    ret

FUNC t_bcond
    cmp     x0, #10
    b.lt    Lbc_less
    b.eq    Lbc_eq
    nop
    mov     x0, #30
    ret
Lbc_less:
    mov     x0, #10
    ret
Lbc_eq:
    mov     x0, #20
    ret

// BL inside the patch. returns x0*2 + 1
FUNC t_bl
    stp     x29, x30, [sp, #-16]!
    mov     x29, sp
    bl      _t_double
    add     x0, x0, #1
    ldp     x29, x30, [sp], #16
    ret

FUNC t_double
    add     x0, x0, x0
    nop
    nop
    nop
    ret

// tail B as fourth instruction. returns (x0+3)*2
FUNC t_btail
    add     x0, x0, #1
    add     x0, x0, #1
    add     x0, x0, #1
    b       _t_double

// x16 and x17 live across the jump back into the original body. returns 12
FUNC t_ip_live
    mov     x16, #5
    nop
    nop
    nop
    add     x0, x16, #7
    ret
FUNC t_ip17_live
    mov     x17, #7
    nop
    nop
    nop
    add     x0, x17, #5
    ret

// call site: returns t_double(x0) + 1; label marks the BL
FUNC t_caller
    stp     x29, x30, [sp, #-16]!
    mov     x29, sp
    .globl  _t_callsite
_t_callsite:
    bl      _t_double
    add     x0, x0, #1
    ldp     x29, x30, [sp], #16
    ret

// shape of the redraw gate: bool(const uint64_t *due, double slack)
FUNC t_gate
    stp     x29, x30, [sp, #-16]!
    mov     x29, sp
    fcmp    d0, #0.0
    cset    w9, gt
    ldr     x8, [x0]
    cmp     x8, #0
    cset    w0, ne
    and     w0, w0, w9
    ldp     x29, x30, [sp], #16
    ret

// ---- shapes that must be refused (never executed) ----
FUNC t_bad_short
    mov     x0, #0
    ret
    nop
    nop
FUNC t_bad_loop
    nop
Lbad_loop:
    subs    x0, x0, #1
    nop
    nop
    b.ne    Lbad_loop
    ret
FUNC t_bad_pcrel
    .long   0x74000000      // FEAT_CMPBR compare-and-branch
    nop
    nop
    nop
    ret
    .p2align 14

// void t_render(void *idler, uint64_t run_sim): bumps idler[run_sim != 0]
FUNC t_render
    sub     sp, sp, #32
    stp     x29, x30, [sp, #16]
    cmp     w1, #0
    cset    x8, ne
    ldr     x9, [x0, x8, lsl #3]
    add     x9, x9, #1
    str     x9, [x0, x8, lsl #3]
    ldp     x29, x30, [sp, #16]
    add     sp, sp, #32
    ret
