# Stellaris 4.6.2 (arm64): 60 FPS render, GUI and armada hook blueprint

Target UUID `7187791D-5227-3B7C-A4D1-E39760ED1DA2`, `__TEXT` = `0x100000000`. All offsets are from that base. Instruction bytes are shown in memory order.

Method: `otool -tvV`, `LC_FUNCTION_STARTS`, RTTI/vtables, string and selector xrefs, and call-tree aggregation of the four samples in `profiles/`.
**Nothing here has been hooked or run.** Speed-ups are sample shares, not measured FPS. Labels: **[D]** disassembly, **[P]** profile count, **[I]** inferred.

## 0. Findings that change the plan

1. **The 37.9% `mach_msg2_trap` is not event polling.** It is `glBufferSubData` forcing a Metal command-buffer submit on almost every particle and trail draw (section 1). **[P][D]**
2. **The GL backend writes every dynamic vertex upload at offset 0** of one shared buffer and ignores the engine's ring-buffer offset. A one-function hook can orphan the buffer first. **[D]**
3. **The engine has built-in render toggles** as writable bytes in `__DATA` (`Draw.Trails`, `Draw.Particles`, ...). Adaptive quality needs no code patches (section 5). **[D]**
4. **Vsync is SDL2's own CVDisplayLink wait**, controlled by one atomic int. It can be turned off with a plain function call (section 3). **[D]**
5. **`+0x7ac01c` and `+0x7ac120` are not map-icon functions.** They are return addresses in `CGameIdler::Idle` (after the GUI update and the in-game frame update). Map icons are `+0x1dc2940`. **[D]**
6. **Hidden GUI containers are still recursed**, so "prune hidden subtrees" would change what is drawn (section 4). **[D]**
7. There is **no profile of a 3,000-ship battle**. The armada ranking extrapolates from `phase1_5_turbo`, which draws meshes, particles and trails (a 3D system scene, **[I]**).

## 1. What is under `mach_msg2_trap` (`phase1_5_turbo_one_year`, main thread 4047)

| Caller of the trap | Samples | % of main thread |
|---|---:|---:|
| `gldBufferSubData` → `flushResource` → `flushContext` → `submitCommandBuffer` → IOKit | **1425** | **35.2** |
| `-[NSCursor set]` (AppKit cursor rects, see section 3.4) | 87 | 2.1 |
| `CGLFlushDrawable` / present | 10 | 0.2 |
| framebuffer blit flush | 9 | 0.2 |
| mouse-window lookup | 3 | 0.1 |
| **Total** | **1534** | **37.9** |

`glBufferSubData_Exec` is 1797 samples (44%), of which 1587 are inside `GLDContextRec::flushContext`. Baseline: 141, of which 124.

| Upload path | Samples (SubData) | Toggle |
|---|---:|---|
| `+0x973914` → `+0x17f7ef0` → `+0x1b428f8` → **`+0x1b4d468`** (trail ribbons) | 1147 | `Draw.Trails` |
| `+0x9738f8` → `+0x973df0` → `+0x2531894` → `+0x2569d14` → **`+0x25696e4`** (particle billboards) | 578 | `Draw.Particles` |
| GUI text and sprites | ~70 | - |

### 1.1 Why it flushes

`+0x29e9874` (dynamic vertex update, dispatch slot `+0x35d2af8`, 73 reference sites) forwards to slot `+0x35d2b00` = `+0x29e98c4`. It passes the caller's offset in `x5`, and **`+0x29e98c4` never reads `x5`**:

```
+29e9874 ff 83 00 d1 sub sp, sp, #0x20
+29e9878 fd 7b 01 a9 stp x29, x30, [sp, #0x10]
+29e987c fd 43 00 91 add x29, sp, #0x10
+29e9880 e6 03 05 aa mov x6, x5
+29e9884 e5 03 04 aa mov x5, x4
+29e9888 e2 07 00 f9 str x2, [sp, #0x8]
+29e988c e3 07 00 b9 str w3, [sp, #0x4]
+29e9890 63 00 f8 36 tbz w3, #0x1f, 0x1029e989c
+29e9894 28 04 40 b9 ldr w8, [x1, #0x4]
+29e9898 e8 07 00 b9 str w8, [sp, #0x4]
+29e989c 48 5f 00 b0 adrp x8, 3049 ; 0x1035d2000
+29e98a0 08 01 2c 91 add x8, x8, #0xb00   ; =35d2b00 
+29e98a4 08 01 40 f9 ldr x8, [x8]   ; [global +35d2b00]
+29e98a8 e2 23 00 91 add x2, sp, #0x8
+29e98ac e3 13 00 91 add x3, sp, #0x4
+29e98b0 24 00 80 52 mov w4, #0x1
+29e98b4 00 01 3f d6 blr x8
+29e98b8 fd 7b 41 a9 ldp x29, x30, [sp, #0x10]
+29e98bc ff 83 00 91 add sp, sp, #0x20
+29e98c0 c0 03 5f d6 ret
```
```
+29e98e0 21 08 40 b9 ldr w1, [x1, #0x8]
+29e9904 40 12 91 52 mov w0, #0x8892
+29e9918 f6 03 16 2a mov w22, w22
+29e991c a8 02 40 b9 ldr w8, [x21]
+29e9920 d9 60 00 f0 adrp x25, 3099 ; 0x103604000
+29e9924 39 83 1c 91 add x25, x25, #0x720   ; =3604720 
+29e9928 29 03 40 f9 ldr x9, [x25]   ; [global +3604720]
+29e992c 01 7f 40 93 sxtw x1, w24
+29e9930 6a 02 40 b9 ldr w10, [x19]
+29e9934 42 7d 08 1b mul w2, w10, w8
+29e9938 83 86 40 f8 ldr x3, [x20], #0x8
+29e993c 40 12 91 52 mov w0, #0x8892
+29e9940 20 01 3f d6 blr x9
+29e9944 a8 02 40 b9 ldr w8, [x21]
+29e9948 69 46 40 b8 ldr w9, [x19], #0x4
+29e994c 38 61 08 1b madd w24, w9, w8, w24
+29e9950 d6 06 00 f1 subs x22, x22, #0x1
+29e9954 a1 fe ff 54 b.ne 0x1029e9928
```

`w24` (the GL offset) starts at 0. Trails all use one VB, `[+0x35f90d8]`; particles use `[+0x36005f0]`. The second upload in a frame hits a buffer the pending command buffer still reads, so `AppleMetalOpenGLRenderer` submits it before writing.

Trail draw site:
```
+1b4d7a8 74 d5 00 90 adrp x20, 6828 ; 0x1035f9000
+1b4d7ac 94 62 03 91 add x20, x20, #0xd8   ; =35f90d8 
+1b4d7b0 81 02 40 f9 ldr x1, [x20]   ; [global +35f90d8]
+1b4d7b4 28 d4 00 b0 adrp x8, 6789 ; 0x1035d2000
+1b4d7b8 08 e1 2b 91 add x8, x8, #0xaf8   ; =35d2af8 
+1b4d7bc 08 01 40 f9 ldr x8, [x8]   ; [global +35d2af8]
+1b4d7c0 e0 03 13 aa mov x0, x19
+1b4d7c4 e3 03 15 aa mov x3, x21
+1b4d7c8 04 00 80 52 mov w4, #0x0
+1b4d7cc 05 00 80 52 mov w5, #0x0
+1b4d7d0 00 01 3f d6 blr x8
+1b4d7fc 28 d4 00 b0 adrp x8, 6789 ; 0x1035d2000
+1b4d800 08 a1 29 91 add x8, x8, #0xa68   ; =35d2a68 
+1b4d804 08 01 40 f9 ldr x8, [x8]   ; [global +35d2a68]
+1b4d808 e0 03 13 aa mov x0, x19
+1b4d80c e1 03 15 aa mov x1, x21
+1b4d810 02 00 80 52 mov w2, #0x0
+1b4d814 00 01 3f d6 blr x8
```

Vertex buffer object (from create `+0x29e976c`): `+0x0` int stride, `+0x4` int capacity (elements), `+0x8` GL name. Created with `GL_STATIC_DRAW` (`0x88e4`).

The same function also disables every vertex-attrib array of the current program after each upload and sets `[dev+0x168] = 1`, forcing a rebind on the next draw. **[D]**

### 1.2 HOOK A: orphan the two shared VBs (highest value)

Entry hook on `+0x29e98c4`. Range `+0x29e98c4`–`+0x29e99c0`. No PC-relative instruction in the first 24 bytes:
`fa 67 bb a9 f8 5f 01 a9 f6 57 02 a9 f4 4f 03 a9 fd 7b 04 a9 fd 03 01 91`

```c
struct vb { int32_t stride, capacity; uint32_t name; };
typedef void (*vbup_fn)(void *dev, struct vb *vb, const void **datas, const int32_t *counts, int n);
static vbup_fn orig;
#define G(off) (*(void **)(base + (off)))
static void hk_vbup(void *dev, struct vb *vb, const void **datas, const int32_t *counts, int n) {
    if (vb && (vb == G(0x35f90d8) || vb == G(0x36005f0)) && vb->name && n > 0) {
        void (*bind)(uint32_t, uint32_t)                        = G(0x3604710); /* glBindBufferARB */
        void (*data)(uint32_t, intptr_t, const void *, uint32_t) = G(0x3604718); /* glBufferDataARB */
        bind(0x8892 /*ARRAY_BUFFER*/, vb->name);
        data(0x8892, (intptr_t)vb->stride * vb->capacity, NULL, 0x88E0 /*STREAM_DRAW*/);
    }
    orig(dev, vb, datas, counts, n);
}
```

- Semantics are unchanged: this backend already overwrites from offset 0 and draws from vertex 0.
- Restrict it to the two known VBs first. Widen only after checking that no other caller relies on the old tail of a buffer.
- Variant to A/B: for `n == 1`, one `glBufferData(target, counts[0]*stride, datas[0], STREAM_DRAW)` instead of orphan + SubData (less allocation for large capacities).
- Render thread only (current GL context).
- **Unverified:** that Apple's GL-on-Metal honours orphaning without a submit, and that the freed time is not just moved to a GPU wait at present. Check with a new `sample`: `gldBufferSubData → flushContext` should disappear.
- Upper bound in the sampled scene: ~1,425 of 4,047 main-thread samples. The trail and particle VBs cover 1147 + 578 of the 1797 `glBufferSubData` samples.

## 2. Frame pipeline

### 2.1 `CInGameIdler::Render` `+0x973748`–`+0x973d5c` `(idler x0, bool run_sim w1)`, vtable `+0x130`

Already hooked by `shim/hook_shim.c` (`ingame_render`). Prologue: `ff 83 04 d1 e9 23 0b 6d fc 6f 0c a9 fa 67 0d a9 f8 5f 0e a9 f6 57 0f a9`

Inlined fps gate, used only when `run_sim != 0`. Mid-tick (pump) renders skip it because the pump checks `+0x973d5c` itself:
```
+09737a0 34 04 00 34 cbz w20, 0x100973824
+09737a4 2d d9 6d 94 bl 0x1024e9c58   ; -> fn +24e9c58
+09737a8 50 d9 6d 94 bl 0x1024e9ce8   ; -> fn +24e9ce8
+09737ac 08 40 60 1e fmov d8, d0
+09737b0 60 6e 40 f9 ldr x0, [x19, #0xd8]
+09737b4 64 f6 6e 94 bl 0x102531144   ; -> fn +2531144
+09737b8 6a 1d 6f 94 bl 0x10253ad60   ; -> fn +253ad60
+09737bc f4 03 00 aa mov x20, x0
+09737c0 60 6e 40 f9 ldr x0, [x19, #0xd8]
+09737c4 60 f6 6e 94 bl 0x102531144   ; -> fn +2531144
+09737c8 ab 1d 6f 94 bl 0x10253ae74   ; -> fn +253ae74
+09737cc c8 03 80 52 mov w8, #0x1e
+09737d0 1f 78 00 71 cmp w0, #0x1e
+09737d4 09 c0 88 1a csel w9, w0, w8, gt
+09737d8 9f 7a 00 71 cmp w20, #0x1e
+09737dc 88 c2 88 1a csel w8, w20, w8, gt
+09737e0 3f 01 08 6b cmp w9, w8
+09737e4 28 b1 88 1a csel w8, w9, w8, lt
+09737e8 00 01 22 1e scvtf s0, w8
+09737ec 01 10 2e 1e fmov s1, #1.00000000
+09737f0 20 18 20 1e fdiv s0, s1, s0
+09737f4 68 6e 40 f9 ldr x8, [x19, #0xd8]
+09737f8 01 69 40 fd ldr d1, [x8, #0xd0]
+09737fc 01 39 61 1e fsub d1, d8, d1
+0973800 00 c0 22 1e fcvt d0, s0
+0973804 88 3f 95 d2 mov x8, #0xa9fc
+0973808 28 5e ba f2 movk x8, #0xd2f1, lsl #16
+097380c a8 49 cc f2 movk x8, #0x624d, lsl #32
+0973810 08 ea f7 f2 movk x8, #0xbf50, lsl #48
+0973814 02 01 67 9e fmov d2, x8
+0973818 00 28 62 1e fadd d0, d0, d2
+097381c 20 20 60 1e fcmp d1, d0
+0973820 eb 22 00 54 b.lt 0x100973c7c
```
`fps = max(30, min(settings[+0x114], settings[+0x118]))` (`+0x253ad60`, `+0x253ae74`: `refreshRate`/`refreshCap`, order **[I]**). Render if `now - [gfx+0xd0] >= 1/fps - 0.001`. `gfx = [idler+0xd8]`.

`CGameIdler::Idle` also has a `sleep_for` limiter at `+0x7ac1c8` driven by the float at `+0x3629d44`.

### 2.2 Every sub-call, in order, with inclusive main-thread samples

B = `baseline_one_year` (3338), P1 = `phase1_one_year` (4443), T = `phase1_5_turbo_one_year` (4047).

| Call site | Target | What | B | P1 | T |
|---|---|---|---:|---:|---:|
| `+0x973798` | `+0xa1421c` | early-out check | – | – | – |
| `+0x973854`, `+0x973860` | `+0x2531c70`, `+0x2531cfc` | gfx begin frame | 12 | – | – |
| `+0x97388c` | `+0x17f77b0` → `+0x17a0dc8` | scene prepare (`scene=[idler+0x188]`, camera `idler+0x208`) | 15 | – | – |
| `+0x973894` | `+0x17f7ee8` → `+0x17a07ac` | scene prepare 2 | – | – | – |
| `+0x9738d4` | slot `+0x35d2a60` → `+0x29e76d0` | clear | 11 | 8 | – |
| `+0x9738e4` | `+0x17f77f8(w2=0)` | world pass 0: background, galaxy (`+0x150469c`, `+0x1754230`) | **315 (9.4%)** | **411 (9.3%)** | <8 |
| `+0x9738f8` | `+0x973df0`, if byte `+0x35b66d8` (`Draw.Objects`) | layers 0–4: meshes `+0x2559380`, particles `+0x2569d14` | 0 | 0 | **1236 (30.5%)** |
| `+0x973908` | `+0x17f77f8(w2=1)` | world pass 1 | <8 | <8 | <8 |
| `+0x973914` | `+0x17f7ef0` | trails `+0x1b428f8`, then tail `+0x17a0b2c` | 79 (2.4%) | 100 (2.3%) | **1400 (34.6%)** |
| `+0x973924`, `+0x973a64` | `vt+0x90`, `+0x252c118` | optional overlay | – | – | – |
| `+0x973a6c` | `+0x973eac` | debug-info text | – | – | – |
| `+0x973a7c` | byte `+0x35f81f0` set → skip GUI | hide-GUI flag | | | |
| `+0x973b14`, `+0x973b1c` | `+0x1a7c0a8`, `+0x15eab24` | 2D setup | – | 11 | – |
| `+0x973b24` | `+0x2531aec` → `+0x287d430` | **GUI draw** | **735 (22.0%)** | **596 (13.4%)** | 225 (5.6%) |
| `+0x973b2c` | `+0x2531bf0` | GUI top layer | 30 | – | – |
| `+0x973b44` | `+0x7ace14` | screenshot | – | – | – |
| `+0x973c30` | `+0x2531d40` | end frame | – | – | – |
| `+0x973c58` | `+0x2531e94` | **present** | **693 (20.8%)** | 248 (5.6%) | 261 (6.4%) |

There is no separate shadow or bloom call in `Render` itself; any such work is inside the `+0x17f77f8` passes and was not identified.

`+0x973df0` calls `+0x253196c(gfx, camera, layer)` for layers 0–4, then `+0x2531894` for layers 0–4:
```
+0973df0 f4 4f be a9 stp x20, x19, [sp, #-0x20]!
+0973df4 fd 7b 01 a9 stp x29, x30, [sp, #0x10]
+0973df8 fd 43 00 91 add x29, sp, #0x10
+0973dfc f4 03 00 aa mov x20, x0
+0973e00 13 20 08 91 add x19, x0, #0x208
+0973e04 00 6c 40 f9 ldr x0, [x0, #0xd8]
+0973e08 e1 03 13 aa mov x1, x19
+0973e0c 02 00 80 52 mov w2, #0x0
+0973e10 d7 f6 6e 94 bl 0x10253196c   ; -> fn +253196c
+0973e14 80 6e 40 f9 ldr x0, [x20, #0xd8]
+0973e18 e1 03 13 aa mov x1, x19
+0973e54 80 6e 40 f9 ldr x0, [x20, #0xd8]
+0973e58 e1 03 13 aa mov x1, x19
+0973e5c 02 00 80 52 mov w2, #0x0
+0973e60 8d f6 6e 94 bl 0x102531894   ; -> fn +2531894
```

### 2.3 Outer-frame costs outside `Render` (B)

| Item | Samples |
|---|---:|
| `+0x2877094` GUI update (returns to `+0x7ac01c`) | 189 |
| `vt+0x110` = `+0x96fe90` in-game frame update (returns to `+0x7ac120`): window updates incl. map icons | 286 |
| `+0x2483fd0` particle simulation (`Update.Particles`) | 57 |
| `+0x24ef994` event poll (from `+0x2482c70`) | 135 |

## 3. VSync, FPS meter, governor, events

### 3.1 Present `+0x2531e94`–`+0x2531fd4` `void(gfx)`

```
+2531ef0 68 42 42 39 ldrb w8, [x19, #0x90]
+2531ef4 68 06 00 34 cbz w8, 0x102531fc0
+2531ef8 3d 4c 08 94 bl 0x102744fec   ; -> fn +2744fec
+2531efc f4 03 00 aa mov x20, x0
+2531f00 60 0a 40 f9 ldr x0, [x19, #0x10]
+2531f04 08 85 00 b0 adrp x8, 4257 ; 0x1035d2000
+2531f08 08 81 28 91 add x8, x8, #0xa20   ; =35d2a20 
+2531f0c 08 01 40 f9 ldr x8, [x8]   ; [global +35d2a20]
+2531f10 00 01 3f d6 blr x8
+2531f14 60 42 02 39 strb w0, [x19, #0x90]
+2531fb0 60 6e 00 fd str d0, [x19, #0xd8]
+2531fb4 29 df fe 97 bl 0x1024e9c58   ; -> fn +24e9c58
+2531fb8 4c df fe 97 bl 0x1024e9ce8   ; -> fn +24e9ce8
+2531fbc 60 6a 00 fd str d0, [x19, #0xd0]
```
`[gfx+0x90]` = present enabled / swap result, `[gfx+0xd0]` = last-present time, `[gfx+0xe8]`, `+0xec`, `+0xf0` = moving averages (0.95/0.05) of frame and swap timings (units **[I]**). Slot `+0x35d2a20` → `+0x29e7850` → SDL swap → `Cocoa_GL_SwapWindow` `+0x26c587c`.

**HOOK B: true FPS meter.** Entry hook at `+0x2531e94`, prologue (no PC-relative): `eb 2b bc 6d e9 23 01 6d f4 4f 02 a9 fd 7b 03 a9 fd c3 00 91 f3 03 00 aa`
Call the original; if `((uint8_t*)gfx)[0x90]`, record `clock_gettime_nsec_np(CLOCK_UPTIME_RAW)`. This counts every presented frame, including mid-tick ones. Prefer this to swapping the `__DATA` slot: the table is filled at renderer init (`+0x29cd1c8`) and `+0x287948c` rewrites the present slot.

### 3.2 VSync

`Cocoa_GL_SwapWindow` waits on an SDL condition variable signalled by a CVDisplayLink callback (`+0x26c4aa4`):
```
+26c58b0 a0 fe 42 f9 ldr x0, [x21, #0x5f8]
+26c58b4 68 5b 14 94 bl 0x102bdc654 ; symbol stub for: _objc_retain   ; -> fn +2bda314 (+2bdc654)
+26c58b8 f5 03 00 aa mov x21, x0
+26c58bc 28 77 00 90 adrp x8, 3812 ; 0x1035a9000
+26c58c0 08 35 81 b9 ldrsw x8, [x8, #0x134]   ; [global +35a9134]
+26c58c4 80 02 08 8b add x0, x20, x8
+26c58c8 be 19 fd 97 bl 0x10260bfc0   ; -> fn +260bfc0
+26c58cc 80 05 00 34 cbz w0, 0x1026c597c
+26c58d0 f6 03 00 aa mov x22, x0
+26c58d4 37 77 00 90 adrp x23, 3812 ; 0x1035a9000
+26c58d8 e8 42 81 b9 ldrsw x8, [x23, #0x140]   ; [global +35a9140]
+26c58dc 80 6a 68 f8 ldr x0, [x20, x8]
+26c58e0 46 31 00 94 bl 0x1026d1df8   ; -> fn +26d1df8
+26c58e4 f6 01 f8 37 tbnz w22, #0x1f, 0x1026c5920
+26c58e8 38 77 00 90 adrp x24, 3812 ; 0x1035a9000
+26c58ec 39 77 00 90 adrp x25, 3812 ; 0x1035a9000
+26c58f0 08 3f 81 b9 ldrsw x8, [x24, #0x13c]   ; [global +35a913c]
+26c58f4 80 6a 68 f8 ldr x0, [x20, x8]
+26c58f8 e8 42 81 b9 ldrsw x8, [x23, #0x140]   ; [global +35a9140]
+26c58fc 81 6a 68 f8 ldr x1, [x20, x8]
+26c5900 0b 32 00 94 bl 0x1026d212c   ; -> fn +26d212c
+26c5904 28 3b 81 b9 ldrsw x8, [x25, #0x138]   ; [global +35a9138]
+26c5908 80 02 08 8b add x0, x20, x8
+26c590c ad 19 fd 97 bl 0x10260bfc0   ; -> fn +260bfc0
+26c5910 08 0c d6 1a sdiv w8, w0, w22
+26c5914 08 81 16 1b msub w8, w8, w22, w0
+26c5918 c8 fe ff 35 cbnz w8, 0x1026c58f0
+26c597c e0 03 15 aa mov x0, x21
+26c5980 55 6b 14 94 bl 0x102be06d4   ; -> fn +2bda314 (+2be06d4)
```
`+0x26d212c` = `SDL_CondWait` (`+0x26d2140` is inside it). Baseline: **613 of 3338 samples (18.4%)** wait here; `flushBuffer` itself is 80. This Mac's settings are `vsync=yes`, `refreshCap=90`, 120 Hz display, so each wait rounds up to the next 8.33 ms.

SDL context ivars: `+0x20` mutex, `+0x28` cond, `+0x30` `swapIntervalSetting` (SDL atomic), `+0x34` `swapIntervalsPassed`.

**Override, no patching:** `SDL_GL_SetSwapInterval` implementation `+0x26c5760` = `int (*)(void *unused_this, int interval)`. It uses only `x1` and the current GL context.
`f6 57 bd a9 f4 4f 01 a9 fd 7b 02 a9 fd 83 00 91 f5 03 01 aa 91 5b 14 94`

```c
((int (*)(void *, int))(base + 0x26c5760))(NULL, 0);  /* main thread, from hk_render or hk_present */
```
Re-apply after a graphics-settings change (once per second is cheap: a lock and two atomics).

60 FPS pacing: interval 0 plus `refreshCap=60` in `settings.txt` (gate 2.1 then paces; no hook). Interval 2 on a 120 Hz panel also gives 60, but a 17 ms frame then waits until 33 ms. The window here is borderless, so macOS composites it; exclusive fullscreen may tear **[I]**.

### 3.3 Blood 60 FPS governor: verified offsets

| Item | Offset | Check |
|---|---|---|
| Call of `UpdateTurnTick` | `+0x9701a8` bytes `4a 03 00 94` (`bl +0x970ed0`); `x0=idler`, `s0=[idler+0xd0]` dt; returns bool | [D] |
| `ticks_per_turn` | int `+0x35b5cfc`, on-disk value 1 | [D] |
| `smooth` | byte `+0x35b5d00`, on-disk value 1 | [D] |
| Speed index | int `[idler+0x580]`; interval table `+0x2f18498` = 0.3, 0.15, 0.075, 0.04, **0.0** (4 = fastest) | [D] |
| Paused | byte `[idler+0x584]` | [D] |
| Accumulator / busy | float `[idler+0x5b4]`, byte `[idler+0x5b8]` | [D] |
| `+0x7acaf0` | `ldrb w0,[x0,#0x170]; ret` | **polarity: see below** |

`+0x7acaf0` returns **nonzero in multiplayer [I]**: inside `UpdateTurnTick` the player-lag (1000 ms) check runs only when it returns nonzero (`+0x97101c`–`+0x97104c`). So warp only when it returns **0**. `blood-core`'s export takes `is_singleplayer`: pass the negation, and confirm once in a live single-player game.

```
+0970f94 68 82 85 b9 ldrsw x8, [x19, #0x580]
+0970f98 49 2d 01 90 adrp x9, 9640 ; 0x102f18000
+0970f9c 29 61 12 91 add x9, x9, #0x498   ; =2f18498 
+0970fa0 20 79 68 bc ldr s0, [x9, x8, lsl #2]
+0970fa4 20 20 20 1e fcmp s1, s0
+0970fa8 2b fc ff 54 b.lt 0x100970f2c
+0971064 f7 f2 33 91 add x23, x23, #0xcfc
+0971068 e9 02 40 b9 ldr w9, [x23]
+097106c 4a 01 80 52 mov w10, #0xa
+0971070 1f 29 00 71 cmp w8, #0xa
+0971074 08 b1 8a 1a csel w8, w8, w10, lt
+0971078 3f 01 08 6b cmp w9, w8
+097107c 35 c1 88 1a csel w21, w9, w8, gt
+0971080 bf 06 00 71 cmp w21, #0x1
+0971140 e8 02 40 b9 ldr w8, [x23]
+0971144 1f 09 00 71 cmp w8, #0x2
+0971148 0b fd ff 54 b.lt 0x1009710e8
+097114c b8 f9 6d 94 bl 0x1024ef82c   ; -> fn +24ef82c
+0971150 e1 03 13 aa mov x1, x19
+0971154 10 fa 6d 94 bl 0x1024ef994   ; -> fn +24ef994
```
Loop count = `max(tpt, min([+0x35ee5d8], 10))`. With `tpt >= 2` each tick runs inline with no render in between.

### 3.4 Event polling and `-[NSCursor set]`

`+0x24ef994(event_mgr, idler)` → `+0x27cf91c` → `SDL_PollEvent` `+0x2619154` → `SDL_PumpEvents` `+0x262a7ec` → `Cocoa_PumpEvents` `+0x26c0a6c` → `+0x26c07b0` `nextEventMatchingMask:`. Prologue: `f4 4f be a9 fd 7b 01 a9 fd 43 00 91 f4 03 01 aa f3 03 00 aa b5 7d 0b 94`

Inner tick poll: `+0x971154` (`10 fa 6d 94`). Main loop poll: `+0x2482c70` (`49 b3 01 94`), whose result is the quit flag.

The game does **not** call `-[NSCursor set]`. Stack in the sample: `nextEventMatchingMask` → run-loop observer → `CA::Transaction::commit` → `_NSTrackingAreaAKManager displayCycleUpdateStructuralRegions` → `setCursorForMouseLocation` → `-[NSCursor set]` → window-server mach call. It runs once per display-cycle flush. Cost: 65/3338 (B), 89/4047 (T). The rest of the event poll is small (101 samples total in T, cursor included).

**HOOK C** (no code patch): swizzle `-[NSCursor set]`; return early if `self == last_set && now - last_ns < 100 ms`, else call the original. Risk: a cursor changed by the system is restored up to 100 ms late. Throttling `+0x971154` to 60 Hz is optional and worth little (20 of 2699 samples at tpt 30).

## 4. GUI tree (`+0x2531aec` → `+0x287d430` → walk `+0x287ce34` + draw `+0x287d1bc`)

The walk traverses `C2dObject`/`CGraphicalObject` nodes (graphics objects under the GUI), starting from the root embedded at `gui+0xc0`.

### 4.1 Node layout

| Offset | Field |
|---|---|
| `+0x00` | vtable |
| `+0x4e`, `+0x4f` | byte flags (`vt+0x288` = visible && `[+0x4f]`) |
| `+0x58` | float2 local position |
| `+0x60` | float2 absolute position (**written by the walk**) |
| `+0x68` / `+0x70` | prev / **next sibling** |
| `+0x78` / `+0x80` | **first** / last child |
| `+0x88` | **parent** |
| `+0x90` | pointer; non-null adds the node to an extra list |
| `+0xa0..0xaf` | int clip rect |
| `+0xb0` | clip mode (0/1/2) |
| `+0xb1` | **visible** (whole byte, 0/1) |
| `+0xb2` | moved/dirty |
| `+0xb3` | scissor flag |
| `+0xf8` | "recurse children" byte (`CGraphicalObject` overrides `vt+0x2c0` to return 1) |

### 4.2 Virtuals and mutators

| vtable | Offset | Function |
|---|---|---|
| `+0x70` | `+0x2872434` | Show: `[+0xb1]=1`. Overrides: `+0x28bb090` (CSprite family), `+0x1a75dd8` (CPortraitObject), `+0x2882f34` (CInstantSprite), `+0x28d5270` (CTextSprite) |
| `+0x78` | `+0x2872440` | Hide: `[+0xb1]=0`. Overrides: `+0x28bb0f4`, `+0x1a75e30`, `+0x28d53f8` |
| `+0x80` | `+0x15eac58` | IsVisible: `ldrb w0,[x0,#0xb1]` |
| `+0xe0` | `+0x28722f8` | AddChild (append): `x0`=child, `x1`=parent |
| `+0xe8` | `+0x2872354` | AddChild (prepend) |
| `+0xf0` | `+0x28723b4` | insert before sibling |
| `+0xf8` | `+0x2872260` | RemoveFromParent |
| `+0x2c0` | `+0x15ead40` | recurse flag `[+0xf8]` |

The only two `strb ..., #0xb1` in the whole binary are Show and Hide (wider stores in constructors or copies were not ruled out). Show is 12 bytes and Hide 8, so hook them through the 21 vtables, not with a 16-byte trampoline.

```
+2872434 28 00 80 52 mov w8, #0x1
+2872438 08 c4 02 39 strb w8, [x0, #0xb1]
+287243c c0 03 5f d6 ret
+2872440 1f c4 02 39 strb wzr, [x0, #0xb1]
+2872444 c0 03 5f d6 ret
+2872374 68 3e 40 f9 ldr x8, [x19, #0x78]
+2872378 08 01 00 b4 cbz x8, 0x102872398
+287237c 88 3a 00 f9 str x8, [x20, #0x70]
+2872380 14 8d 06 f8 str x20, [x8, #0x68]!
+2872384 74 3e 00 f9 str x20, [x19, #0x78]
+2872388 93 46 00 f9 str x19, [x20, #0x88]
+287238c fd 7b 41 a9 ldp x29, x30, [sp, #0x10]
+2872390 f4 4f c2 a8 ldp x20, x19, [sp], #0x20
```

### 4.3 The walk

`+0x287ce34(x0=gui, x1=parent state (0x40 bytes), x2=node, x3=clip*, x4, x5, x6 = output lists)`, recursive. Prologue: `ff 43 03 d1 e9 23 06 6d fc 6f 07 a9 fa 67 08 a9 f8 5f 09 a9 f6 57 0a a9`

```
+287ce90 02 3d 40 f9 ldr x2, [x8, #0x78]
+287ce94 e1 43 00 91 add x1, sp, #0x10
+287ce98 e0 03 19 aa mov x0, x25
+287ce9c e3 03 16 aa mov x3, x22
+287cea0 e4 03 15 aa mov x4, x21
+287cea4 e5 03 14 aa mov x5, x20
+287cea8 e6 03 13 aa mov x6, x19
+287ceac e2 ff ff 97 bl 0x10287ce34
+287ceb0 e8 2f 40 f9 ldr x8, [sp, #0x58]
+287ceb4 00 39 40 f9 ldr x0, [x8, #0x70]
+287ceb8 e0 2f 00 f9 str x0, [sp, #0x58]
+287cebc 60 13 00 b4 cbz x0, 0x10287d128
+287cec0 08 00 40 f9 ldr x8, [x0]
+287cec4 08 41 40 f9 ldr x8, [x8, #0x80]
+287cec8 00 01 3f d6 blr x8
+287cecc fb 03 00 aa mov x27, x0
+287ced0 e0 2f 40 f9 ldr x0, [sp, #0x58]
+287ced4 08 3c 40 f9 ldr x8, [x0, #0x78]
+287ced8 28 01 00 b4 cbz x8, 0x10287cefc
+287cedc 08 00 40 f9 ldr x8, [x0]
+287cee0 08 61 41 f9 ldr x8, [x8, #0x2c0]
+287cee4 00 01 3f d6 blr x8
+287cee8 fc 03 00 aa mov x28, x0
+287ceec 68 03 1c 2a orr w8, w27, w28
+287cef0 1f 05 00 71 cmp w8, #0x1
+287cef4 e1 fd ff 54 b.ne 0x10287ceb0
+287cf0c 00 07 40 ad ldp q0, q1, [x24]
+287cf10 e0 87 00 ad stp q0, q1, [sp, #0x10]
+287cf14 01 03 41 ad ldp q1, q0, [x24, #0x20]
+287cf18 e1 83 01 ad stp q1, q0, [sp, #0x30]
+287cf1c e0 2f 40 f9 ldr x0, [sp, #0x58]
+287cf20 00 2c 40 fd ldr d0, [x0, #0x58]
+287cf24 e1 23 40 fd ldr d1, [sp, #0x40]
+287cf28 20 d4 20 0e fadd.2s v0, v1, v0
+287cf2c e0 23 04 6d stp d0, d8, [sp, #0x40]
+287cf30 00 30 00 fd str d0, [x0, #0x60]
+287d0c4 7c ef ff 34 cbz w28, 0x10287ceb0
+287d0c8 e8 2f 40 f9 ldr x8, [sp, #0x58]
+287d0cc 09 c1 42 39 ldrb w9, [x8, #0xb0]
+287d0d0 3f 05 00 71 cmp w9, #0x1
+287d0d4 00 01 00 54 b.eq 0x10287d0f4
+287d0d8 3f 09 00 71 cmp w9, #0x2
+287d0dc a1 ed ff 54 b.ne 0x10287ce90
+287d0e0 02 3d 40 f9 ldr x2, [x8, #0x78]
```

- Skipped node (`IsVisible == 0 && recurse == 0`): two virtual calls and a `+0x70` load, no side effects.
- Hidden node with `recurse == 1`: position is updated, it is not drawn, **its children are still walked and can draw**. Do not prune subtrees.

[P] Baseline: walk 407 samples (12.2%), 383 self: `+0x287ceb8` 121, `+0x287cefc` 76, `+0x287ced4` 45 (stalls around the `+0x70`/`+0x78` loads and calls). Phase 1: 218 (4.9%). Turbo scene: 28. The rest of GUI draw (~330 in B) is `+0x287d1bc` drawing sprites (`+0x28bd9f0`) and text (`+0x281d9b8`).

### 4.4 Plan (in this order)

1. **Probe** (pass-through hook on `+0x287ce34`): per top call, count nodes, hidden leaves and the longest sibling chains. Huge hidden lists may be fixable with a UI mod.
2. **Prefetch experiment.** At `+0x287ceb4` (`00 39 40 f9`, `ldr x0,[x8,#0x70]`) a single `b stub` (stub within ±128 MB): do the load, then `cbz x0; ldr x9,[x0,#0x70]; prfm pldl1keep,[x9]; prfm pldl1keep,[x9,#0x80]`, branch to `+0x287ceb8`. `x9` is dead there. A linked list limits the look-ahead to one node, so **expect a small gain (guess: under 2% of main)**.
3. **Visible-child cache** (only if the probe justifies it): per parent, an array of children with `visible || recurse`, invalidated on Show/Hide/AddChild/Remove (all vtable entries above plus the raw link setters `+0x28722d8`–`+0x28722f0`). It requires re-implementing the walk. Medium-high risk; validate in shadow mode by comparing output lists.

Widget update scan `+0x28775a8` (in `+0x2877094`): array `[mgr+0x148]`, count `[mgr+0x154]`; element `+0x8` disabled, `+0x9` active, `vt+0x40` update, `+0x10/+0x11` hover now/previous. About 20–55 self samples: not worth a hook.

## 5. Armada rendering

### 5.1 Built-in toggles (registered through `+0x2724a68`; all `__DATA`, default 1 unless noted)

| Name | Byte | Read at |
|---|---|---|
| `Draw.Trails` | `+0x35c5920` | `+0x1b42910` |
| `Draw.Particles` | `+0x35c6853` | `+0x2531900` |
| `Draw.OpaqueObjects` | `+0x35c6850` | `+0x253198c` |
| `Draw.Arrows` | `+0x35c6851` | `+0x25319b0` |
| `Draw.TransparentObjects` | `+0x35c6852` | `+0x25318b4` |
| `Draw.Objects` (whole `+0x973df0` pass) | `+0x35b66d8` | `+0x9738ec` |
| `Particle.Instancing` (already on) | `+0x35c6c49` | `+0x256a100` |
| `Particle.UseRingbuffer` | `+0x35c6c48` | `+0x2569eac` |
| `Update.Particles` | `+0x35c62e8` | `+0x2484150` |
| `Draw.Background` / `Draw.Names` / `Draw.SystemLines` | `+0x35c50b8` / `b9` / `ba` | `+0x17f77f8` |
| `Draw.Stars` / `Dust` / `Nebula` | `+0x35c5050` / `51` / `52` | `+0x1754a9c`, `+0x17545f0`, `+0x1754324` (galaxy, in `+0x1754230`) |
| `Ships.NLIPS`, `Ships.Merge` | `+0x35c5921`, `+0x35c5922` | no direct reader found; effect unknown |

```
+1b4290c 08 d4 00 f0 adrp x8, 6787 ; 0x1035c5000
+1b42910 08 81 64 39 ldrb w8, [x8, #0x920]   ; [global +35c5920]
+1b42914 88 05 00 34 cbz w8, 0x101b429c4
+25318fc a8 84 00 b0 adrp x8, 4245 ; 0x1035c6000
+2531900 08 4d 61 39 ldrb w8, [x8, #0x853]   ; [global +35c6853]
+2531904 a8 00 00 34 cbz w8, 0x102531918
+2531908 e0 03 15 aa mov x0, x21
+253190c e1 03 14 aa mov x1, x20
+2531910 e2 03 13 aa mov x2, x19
+2531914 00 e1 00 94 bl 0x102569d14   ; -> fn +2569d14
```
Writing these bytes changes drawing only **[I for side effects]**; restore them when the quality controller steps back up.

### 5.2 What scales with ship count

| Work | Function | Cost seen | Scaling |
|---|---|---|---|
| Trail ribbons: 1 upload + 1 `glDrawArrays` per trail, up to 128 points | `+0x1b4d468` (trail object `0xe50` bytes: ring head/tail `+0xe14/+0xe18`, points `+0x600`, effect `+0xe48`) | **1378 (34%)**: 1151 upload, 206 draw | per engine/missile trail [I] |
| Trail simulation | `+0x17f74f8` → `+0x1b41e88` | 73 (1.8%) | per trail |
| Particle billboards | `+0x2569d14` → `+0x25696e4` flush | **924 (23%)** | per emitter/batch; explosions, weapon fire |
| Particle simulation | `+0x2483fd0` | 63 (1.6%) | per emitter |
| Meshes (ships, turrets) | `+0x2559380` (`pdxmeshobject.cpp`) → `glDrawElements` | 307 (7.6%), 268 in the draw | per mesh draw |
| Fleet/map icons | `+0x189d268` → `+0x1dbdb50` → `+0x1dbf464` → `+0x1dc2940` `UpdateIcons` → per icon `+0x1d8cbe0` | 179 (B, 5.4%) | per fleet/icon, not per ship |

Not located: per-ship turret/animation update (`ship_graphics.cpp` is `+0x1b3c024`, `+0x1b3e040`, `+0x1b4064c`; `pdx_entity.cpp` is around `+0x140d5c8`–`+0x141aec4`; neither is significant in these samples), beam rendering (`CBeamProjectileGfx`), healthbars. A battle sample is needed.

GL state: program binds (`+0x29e96ac`, cached in `[dev+0x70]`) and blend state (`+0x29e9f94`) are cached. Redundant work: every upload disables and re-enables all attribs (1.1), and texture bind `+0x29eb13c` re-issues `glActiveTexture`/`glBindTexture`/`glTexParameter*` each time. No `glFlush`/`glFinish` imports. Under 1% of samples besides the upload path.

### 5.3 Ranked 60 FPS armada hooks

| # | Hook | Offset | Expected effect (sample shares, unmeasured) | Risk |
|---|---|---|---|---|
| 1 | Orphan the trail and particle VBs (HOOK A) | `+0x29e98c4` | removes up to ~35% of main-thread time in the 3D scene; keeps visuals identical | low |
| 2 | VSync off + 60 cap | call `+0x26c5760(NULL,0)` | removes up to 18% blocked time (B); no 8.3 ms rounding | low |
| 3 | Adaptive trail LOD | byte `+0x35c5920` | up to 34% if #1 is not enough (overlaps #1) | visual only |
| 4 | Adaptive particle LOD | byte `+0x35c6853` | up to 23% (overlaps #1); explosions vanish, so last resort | visual only |
| 5 | Cursor-set dedupe (HOOK C) | `-[NSCursor set]` | ~2% | very low |

Next in line: map icons at 30 Hz (`+0x1dc2940`, prologue `ff 43 02 d1 f8 5f 05 a9 f6 57 06 a9 f4 4f 07 a9 fd 7b 08 a9 fd 03 02 91`; ~4%, but icons would lag camera motion, so only while the camera is still), then GUI walk (section 4).

Trail LOD finer than on/off: entry hook on `+0x1b4d468` `(trail x0, camera x1)`, returning early for every other trail or for far ones. Prologue: `f6 57 bd a9 f4 4f 01 a9 fd 7b 02 a9 fd 83 00 91 ff 83 01 d1 68 ba 00 90` (first PC-relative instruction is at byte 20, after the 16 needed).

Quality controller (in `hk_present`): p90 frame time over 1 s; above 18 ms step down (trails far → trails off → particles off); below 14 ms for 3 s step up.

## 6. Implementation order and checks

1. HOOK B (FPS meter). Record baseline FPS and frame-time percentiles in a battle (`docs/hyper_armada_bench.md`), and take a `sample`.
2. HOOK A. Re-sample: `flushContext` under `gldBufferSubData` should be near zero. Look for flickering or stale trails/particles.
3. VSync off, `refreshCap=60`.
4. Sample the battle again before building LOD or GUI work. Also try `multi_sampling=0` once: if FPS rises, the scene is GPU-bound and CPU hooks will not reach 60.
5. LOD controller, cursor dedupe, then GUI probe.

For every hook: verify the UUID and prologue bytes, run on the main thread only, forward all arguments, do not swallow exceptions. Existing hooks (`+0x973d5c`, `+0x973748`) do not overlap these.
