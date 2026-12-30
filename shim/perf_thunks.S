// Phase 2B assembly kernels (Stellaris v4.6.2 arm64).

// ---- modifier value lookup, replaces game +0x1344638 ------------------------
// int64 f(obj x0, table x1, uint32 id w2). Instruction-for-instruction the
// game's function, except that the two linear id scans compare 8 ids per step.
// Clobbers a subset of what AAPCS allows (x0, x8-x16, v16-v18, flags).
//
// table: +0x10 int32 ids[], +0x1c int32 count, +0x38 {int64 value, _}[]
// obj:   +0x9c8 hash slots {u8 dist, key @4, value @8}, +0x9d4 mask, +0x9d8 u8

// Find the first \key in int32 \keys[0..x8); x8 >= 1. Falls through if absent.
.macro SCAN keys, key, idx, found
    mov     \idx, #0
    cmp     x8, #8
    b.lo    2f
    dup     v16.4s, \key
1:  add     x16, \keys, \idx, lsl #2
    ldp     q17, q18, [x16]
    cmeq    v17.4s, v17.4s, v16.4s
    cmeq    v18.4s, v18.4s, v16.4s
    orr     v17.16b, v17.16b, v18.16b
    umaxv   s17, v17.4s
    fmov    w16, s17
    cbnz    w16, 2f             // in this block: the scalar loop finds it
    add     \idx, \idx, #8
    add     x16, \idx, #8
    cmp     x16, x8
    b.ls    1b
    cmp     \idx, x8
    b.eq    3f
2:  ldr     w16, [\keys, \idx, lsl #2]
    cmp     w16, \key
    b.eq    \found
    add     \idx, \idx, #1
    cmp     x8, \idx
    b.ne    2b
3:
.endm

.macro LOAD_DEFS reg
    adrp    \reg, _bs_modscan_defs_slot@PAGE
    ldr     \reg, [\reg, _bs_modscan_defs_slot@PAGEOFF]
    ldr     \reg, [\reg]
.endm

    .text
    .globl _bs_fast_modscan
    .private_extern _bs_fast_modscan
    .p2align 4
_bs_fast_modscan:
    ldr     w8, [x1, #0x1c]
    cmp     w8, #1
    b.lt    Lfirst_none
    ldr     x10, [x1, #0x10]
    SCAN    x10, w2, x9, Lfirst_found
Lfirst_none:
    mov     x9, #0
    b       Lhash
Lfirst_found:
    and     x9, x9, #0xffffffff
    LOAD_DEFS x10
    mov     w11, #0x98
    smaddl  x10, w2, w11, x10
    ldr     x11, [x1, #0x38]
    lsl     x9, x9, #4
    ldr     x9, [x11, x9]
    ldrb    w10, [x10, #0x90]
    mov     w11, #0x86a0
    movk    w11, #0x1, lsl #16
    cmp     x9, x11
    csel    x11, x9, x11, lo
    cmp     x9, #0
    csel    x11, xzr, x11, lt
    tst     w10, #0x20
    csel    x9, x9, x11, eq
Lhash:
    and     w10, w2, #0xff
    mov     w11, #0x9dc5
    movk    w11, #0x811c, lsl #16
    eor     w10, w10, w11
    mov     w11, #0x193
    movk    w11, #0x100, lsl #16
    mul     w10, w10, w11
    ubfx    w12, w2, #8, #8
    eor     w10, w10, w12
    mul     w10, w10, w11
    ubfx    w12, w2, #16, #8
    eor     w10, w10, w12
    mul     w10, w10, w11
    eor     w10, w10, w2, lsr #24
    mul     w10, w10, w11
    ldr     w12, [x0, #0x9d4]
    and     w11, w12, w10
    ldr     x10, [x0, #0x9c8]
    mov     w13, #12
    smaddl  x11, w11, w13, x10
    ldrb    w14, [x11]
    cbz     w14, Ldefault_id
    mov     w14, #1
Lprobe:
    ldr     w15, [x11, #0x4]
    cmp     w15, w2
    b.eq    Lslot
    add     w14, w14, #1
    ldrb    w15, [x11, #0xc]!
    cmp     w15, w14, uxtb
    b.hs    Lprobe
    b       Ldefault_id
Lslot:
    ldrb    w13, [x0, #0x9d8]
    add     w12, w12, w13
    add     w12, w12, #1
    sxtw    x12, w12
    mov     w13, #12
    madd    x10, x12, x13, x10
    cmp     x11, x10
    b.eq    Ldefault_id
    ldr     w10, [x11, #0x8]
    b       Lsecond
Ldefault_id:
    mov     w10, #0x25f
Lsecond:
    cmp     w8, #1
    b.lt    Lsecond_none
    ldr     x12, [x1, #0x10]
    SCAN    x12, w10, x11, Lsecond_found
Lsecond_none:
    mov     x8, #0
    add     x0, x8, x9
    ret
Lsecond_found:
    and     x8, x11, #0xffffffff
    LOAD_DEFS x11
    mov     w12, #0x98
    smaddl  x10, w10, w12, x11
    ldr     x11, [x1, #0x38]
    lsl     x8, x8, #4
    ldr     x8, [x11, x8]
    ldrb    w10, [x10, #0x90]
    tbz     w10, #5, 4f
    mov     w10, #0x86a0
    movk    w10, #0x1, lsl #16
    cmp     x8, x10
    csel    x10, x8, x10, lo
    cmp     x8, #0
    csel    x8, xzr, x10, lt
4:  add     x0, x8, x9
    ret

// ---- per-ship weapon loop prefetch, at the BL at game +0x7c8784 -------------
// At that site x8 = ship pointer array, x22 = byte offset, x20 = end offset.
// Only x9, x16, x17 and flags are touched: all dead at a call boundary, and the
// callee (+0x12d8ce8) reads none of them. PRFM cannot fault.
    .globl _bs_weapon_prefetch_thunk
    .private_extern _bs_weapon_prefetch_thunk
    .p2align 4
_bs_weapon_prefetch_thunk:
    adrp    x16, _bs_prefetch_calls@PAGE
    ldr     x17, [x16, _bs_prefetch_calls@PAGEOFF]
    add     x17, x17, #1                    // main thread only: plain counter
    str     x17, [x16, _bs_prefetch_calls@PAGEOFF]
    add     x9, x22, #64                    // 8 ships ahead
    cmp     x9, x20
    b.hs    1f
    ldr     x9, [x8, x9]
    prfm    pldl1keep, [x9]
    prfm    pldl1keep, [x9, #0x558]
    prfm    pldl1keep, [x9, #0xaa0]
    prfm    pldl1keep, [x9, #0xb40]
1:  adrp    x16, _bs_weapon_orig@PAGE
    ldr     x16, [x16, _bs_weapon_orig@PAGEOFF]
    br      x16

// ---- deadline cut, at the BL +0x971154 (event poll before each inline tick) --
// The tick loop's w20 is the index of the tick about to run, w21 its limit.
// w21 = w20 + 1 makes that tick the last of the frame. x0/x1 go to the poll.
    .globl _bs_poll_cut_thunk
    .private_extern _bs_poll_cut_thunk
    .p2align 4
_bs_poll_cut_thunk:
    stp     x29, x30, [sp, #-32]!
    mov     x29, sp
    stp     x0, x1, [sp, #16]
    mov     w0, w20
    adrp    x16, _bs_deadline_is_last@PAGE
    ldr     x16, [x16, _bs_deadline_is_last@PAGEOFF]
    blr     x16
    cbz     w0, 1f
    add     w21, w20, #1
1:  ldp     x0, x1, [sp, #16]
    ldp     x29, x30, [sp], #32
    adrp    x16, _bs_deadline_next@PAGE
    ldr     x16, [x16, _bs_deadline_next@PAGEOFF]
    br      x16

// ---- 8-ahead prefetch in the other serial entity loops ----------------------
// Each sits on a BL inside the loop. Only x9-x17 and flags are touched (dead at
// a call boundary; no callee takes an argument in them). Every load repeats one
// the game makes 8 iterations later, behind the same bounds checks. All of these
// loops run on the main thread, so the counters are plain.

.macro PF_COUNT kind
    adrp    x16, _bs_prefetch_all_calls@PAGE
    add     x16, x16, _bs_prefetch_all_calls@PAGEOFF
    ldr     x17, [x16, #(8 * \kind)]
    add     x17, x17, #1
    str     x17, [x16, #(8 * \kind)]
.endm

.macro PF_NEXT slot
    adrp    x16, _bs_prefetch_next@PAGE
    add     x16, x16, _bs_prefetch_next@PAGEOFF
    ldr     x16, [x16, #(8 * \slot)]
    br      x16
.endm

// x11 = the object whose id is w10, looked up in the table at [\global], as the
// game's loop does it. Branches to 1f when there is none.
.macro PF_RESOLVE global
    ldr     x11, [\global]
    cbz     x11, 1f
    and     x12, x10, #0xffffff
    ldr     w13, [x11, #0x20]
    cmp     w12, w13
    b.hs    1f
    ldr     x11, [x11, #0x18]
    add     x11, x11, x12, lsl #4
    ldr     x11, [x11, #0x8]
    cbz     x11, 1f
.endm

.macro THUNK name
    .globl  \name
    .private_extern \name
    .p2align 4
\name:
.endm

// BL +0x7d0b9c. Country pointer array [x19+0x1010], index x26, count [x19+0x18].
THUNK _bs_pf_countries_thunk
    PF_COUNT 1
    add     x9, x26, #8
    ldr     x10, [x19, #0x18]
    cmp     x9, x10
    b.hs    1f
    ldr     x10, [x19, #0x1010]
    ldr     x10, [x10, x9, lsl #3]
    prfm    pldl1keep, [x10]
    prfm    pldl1keep, [x10, #0x1ed0]
    prfm    pldl1keep, [x10, #0x2000]
    prfm    pldl1keep, [x10, #0x2e18]
    prfm    pldl1keep, [x10, #0x2f40]
    prfm    pldl1keep, [x10, #0x36f8]
    prfm    pldl1keep, [x10, #0x3700]
1:  PF_NEXT 0

// The serial planet loops +0x12b3890 / +0x12b39c4: pointer array [x21+8], byte
// offset x27, end x24. One thunk per callee.
.macro PLANET name, slot
THUNK \name
    PF_COUNT 4
    add     x9, x27, #64
    cmp     x9, x24
    b.hs    1f
    ldr     x10, [x21, #0x8]
    ldr     x10, [x10, x9]
    prfm    pldl1keep, [x10]
    prfm    pldl1keep, [x10, #0xd0]
    prfm    pldl1keep, [x10, #0x2f0]
    prfm    pldl1keep, [x10, #0x598]
1:  PF_NEXT \slot
.endm
PLANET _bs_pf_planet_a_thunk, 1
PLANET _bs_pf_planet_b_thunk, 2
PLANET _bs_pf_planet_c_thunk, 3

// BL +0x7d4244. Ship ids [x19+0x1300], index x24, count x22, table [x25].
THUNK _bs_pf_ships_thunk
    PF_COUNT 0
    add     x9, x24, #8
    cmp     x9, x22
    b.hs    1f
    ldr     x10, [x19, #0x1300]
    ldr     w10, [x10, x9, lsl #2]
    PF_RESOLVE x25
    prfm    pldl1keep, [x11]
    prfm    pldl1keep, [x11, #0x100]
    prfm    pldl1keep, [x11, #0x558]
1:  PF_NEXT 4

// BL +0x7d5e1c. Fleet ids [x19+0x1428], byte offset x23, end x22, table [x27].
THUNK _bs_pf_fleets_thunk
    PF_COUNT 2
    add     x9, x23, #32
    cmp     x9, x22
    b.hs    1f
    ldr     x10, [x19, #0x1428]
    ldr     w10, [x10, x9]
    PF_RESOLVE x27
    prfm    pldl1keep, [x11]
    prfm    pldl1keep, [x11, #0x328]
    prfm    pldl1keep, [x11, #0x11c8]
    prfm    pldl1keep, [x11, #0x1298]
1:  PF_NEXT 5

// BL +0x7c8704. Ship ids at x24, x25 bytes left, table [x26].
THUNK _bs_pf_rebuild_thunk
    PF_COUNT 3
    cmp     x25, #32
    b.ls    1f
    ldr     w10, [x24, #32]
    PF_RESOLVE x26
    prfm    pldl1keep, [x11]
1:  PF_NEXT 6

// ---- per-weapon range prefilter (+0xd9be84) ---------------------------------
// The game function returns through x8; hand it to C as a fifth argument.
THUNK _bs_range_filter_thunk
    mov     x4, x8
    b       _bs_range_filter

// Call the original with x8 = the fifth argument.
THUNK _bs_range_call
    mov     x8, x4
    adrp    x16, _bs_range_orig@PAGE
    ldr     x16, [x16, _bs_range_orig@PAGEOFF]
    br      x16
