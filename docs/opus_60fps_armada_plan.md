# Phase 4: 3,200-ship mega-battle, 10.6 FPS toward 60

Target: Stellaris 4.6.2 (9281), arm64, UUID `7187791D-5227-3B7C-A4D1-E39760ED1DA2`, M1 Pro (8P + 2E). Offsets are from `__TEXT` = `0x100000000`.

| Label | Meaning |
|---|---|
| **[D]** | Read in the disassembly, RTTI or `__DATA` |
| **[P]** | Counted in a `sample` profile |
| **[L]** | From `/tmp/blood_stellaris.log` of the same run |
| **[B]** | Measured on this Mac with a standalone test program, not in the game |
| **[A]** | Counted in the game's asset files |
| **[E]** | Estimate |

**No Phase 4 change has run in the game.** Every "after" number is an estimate.

---

## 0. Verdict

1. **60 FPS with the whole battle on screen is not supported by this evidence.** With every item here, one whole tick per frame gives about **26 FPS lossless** and **33 FPS with visual LOD**.
2. **About 44 FPS at today's battle sim speed looks possible.** It needs the LOD set plus a governor that spreads a tick over several frames (section 4).
3. **Two cheap fixes remove about 5 ms of the 19.4 ms tick:** a chunk-size change (−2.5 ms) and a per-tick target-data memo (−2.4 ms).
4. **The tick lands near 13 ms, not 6–8 ms.** I found no path below 8 ms.
5. **Peacetime at Fastest can hold 60 FPS** at roughly today's sim speed, using a deadline-based batch instead of a fixed `N=2`.

### Where the brief was wrong

| Brief | Evidence |
|---|---|
| The 10.1% sleep is the limiter at `+0x7ac1c8` | It is the **autosave**. All 308 samples return to `+0xc1f380` in `save_game_task`. The limiter has zero samples. **Do not patch it** (section 3) |
| Ships may be drawn twice (shadow + main) | **Drawn once.** 821 of 825 opaque samples are layer 1. No shadow pass to skip |
| `Ships.Merge` may be disabled instancing | **Dead toggle.** Registered at `+0x1b48ad0`, never read |
| `min_n = 1` halves the sim per frame | **It does not.** The loop runs `max(ticks_per_turn, NUM_COMMANDS_PER_TURN)`, and that define is 2. `N=1` still runs 2 ticks and turns the mid-tick pump back on |
| `kCGLCEMPEngine` could take GL off the main thread | It switches on, but gives **no gain** in a realistic synthetic frame: 45.0 ms with it, 43.9 ms without [B]. Its command queue fills and blocks the main thread |
| `memmove` (4.0%) is a battle-sim cost | **About 80% is rendering:** 109 of 138 samples, mostly GL uniform copies per draw |
| 117 ms/frame, 19.5 ms/tick and the profile describe the same moment | They do not (section 1) |

---

## 1. Fix the measurements first

**The profiler halves the frame rate while it runs. [L]** The 10 s `sample` covers about seconds 10.7–20.7 of the 30.5 s window.

| Period of the play60 run | Frames | ms/frame | Ticks/s |
|---|---:|---:|---:|
| Under `sample` (9.87–19.84 s) | 51 | **196** | 10.3 |
| After it (19.84–30.53 s) | 107 | **100** | 19.9 |
| Last 5 s | 53 | **95** | 21.0 |

- The 117 ms mean mixes these periods. **Steady state is 95–100 ms (about 10.3 FPS).**
- Governor averages at exit: tick 19.2–19.5 ms, everything else 50.2 ms, so 2 × 19.35 + 50.2 = **88.9 ms**. The remaining ~6 ms is unattributed.
- 8.83× is the median ratio. The ratio of means is 5.5×. After the sampler stops it is about 8.6×.
- The 42.4 s `one_year` has the same problem: 36 ticks/s under `sample`, about 100 ticks/s otherwise. Without it the run would take **about 36 s** [E].

**Rule:** take FPS numbers without `--profile`. Use profiles for shares only.

**Conversion used below:** 1 tick sample = 0.01154 ms/tick (1,677 samples = 19.35 ms). 1 other main-thread sample = 0.0283 ms/frame (1,774 samples = 50.2 ms).

---

## 2. What the hotspots are

### 2.1 Offsets asked about

| Offset | Identity [D] | Cost [P] |
|---|---|---|
| `+0x7c84a0` | Return address of `bl +0x119c988` in `CGameState::MicroUpdate`: **`CTargeting::BuildPotentialTargetsData(CFleet const*)`** (`+0xd988b4`), run serially once per fleet per tick | 420 = 4.85 ms/tick |
| `+0x7c8720` | Return address of `bl +0x7de540`: the `CShipUpdateParallelFunc` job | 356 = 4.11 ms/tick, 210 of it waiting |
| `+0x1fabd8`, `+0x1fabe4` | Linear modifier-id scan in `+0x1faa58`: sums damage modifiers over the weapon's tags | Main 13+ / workers 96 |
| `+0x12dedf0` | Linear modifier-id scan in `+0x12deb2c`: applies attacker modifiers to weapon damage | Main 10 / workers 51 |
| `+0x2559818` | Return address of the draw call in `+0x2559380`, the textured-mesh loop | 766 = 21.7 ms/frame |
| `+0x7ac1c8` | Frame limiter driven by float `+0x3629d44`. One load, no direct store found: dormant | 0 |

### 2.2 Who causes the 10.6% `swtch_pri`

| Join | Samples of 367 | Share |
|---|---:|---:|
| **`CShipUpdateParallelFunc`** (`+0x7dee08`) | 208 | **57%** |
| `BuildPotentialTargetsData` fill (`+0xd996d4`) | 62 | 17% |
| `UpdateAIParallel` (`+0x106c7b0`) | 31 | 8% |
| Everything else | 66 | 18% |

### 2.3 Who calls `memmove` and `bs_fast_modscan`

- **`memmove`, main thread, 138:** mesh and particle uniform uploads dominate. The largest sim caller is the second deep copy at `+0x7c89dc`, with 10.
- **`bs_fast_modscan`, 85 main + 261 worker samples:** more than half come from the `BuildPotentialTargetsData` fill (`+0xd9cc48`). It redoes about 9 lookups per enemy ship **for every attacking fleet**. The fix is to call it less, not to make it faster.

### 2.4 Main-thread tick, by phase [P]

| Phase | Samples | Serial | Own job work | Wait | Wake | ms/tick |
|---|---:|---:|---:|---:|---:|---:|
| Build target data | 420 | 122 | 137 | 81 | 80 | 4.85 |
| Ship update | 356 | 9 | 136 | 210 | 1 | 4.11 |
| Fleet combat update (`+0x1143a88`) | 162 | 162 | – | – | – | 1.87 |
| Apply queued shots (`+0x12d8ce8`) | 124 | 117 | 1 | 2 | 4 | 1.43 |
| Movement (`+0x11aa858`) | 102 | 10 | 54 | 31 | 7 | 1.18 |
| Second copy + `+0x1168758` | 96 | 66 | 1 | 7 | 22 | 1.11 |
| AI | 49 | 0 | 17 | 31 | 1 | 0.57 |
| Daily, monthly, other | 368 | – | – | – | – | 4.24 |
| **Total** | **1,677** | 702 | 442 | 398 | 135 | **19.35** |

The per-ship loop visits **about 13,560 ships per tick** [L], not 3,200: it covers the whole galaxy.

### 2.5 Everything else in the frame [P]

| Work | Samples | ms/frame |
|---|---:|---:|
| Mesh draws, GL side | 766 | 21.7 |
| Mesh draws, engine side | 69 | 2.0 |
| Particles (draw 139, upload 91, other 58) | 288 | 8.2 |
| Ship graphics and entity/particle update (`+0x17f7570`, `+0x7ac284`) | 201 | 5.7 |
| GUI draw | 166 | 4.7 |
| Event poll, of which `-[NSCursor set]` 75 | 86 | 2.4 |
| Present, trails, map icons, misc | 198 | 5.6 |
| **Total** | **1,774** | **50.2** |

---

## 3. The autosave "sleep"

```
+7aba3c blr  x8                 ; vt+0x118 -> +0x96fde8 -> b +0xc1f0b0(task, block = 1)
+c1f340 ldr  x8, [x0, #0x10]    ; still running?
+c1f370 bl   +0x7b3eb8          ; may run a mid-tick frame
+c1f37c bl   std::this_thread::sleep_for   ; 0xF4240 ns = 1 ms, then loop
```

- One `Task_N` worker serialises the live game state for 306 samples while the main thread waits 308. `autosave_2200.07.01.sav` was written at 23:20:19, inside the sample window (23:20:16.8 to about 23:20:27).
- **Skipping the wait would let ticks change the state while it is being written: corrupt saves.**
- Cost: about 1 s per autosave, two per benchmark year. ZIP compression is a separate stage on a `Task_BN` thread.

**Do:** turn autosave off for benchmarks, and suggest a yearly interval for play.

---

## 4. Governor design

### 4.1 Why the current one cannot reach 60

```
+97105c ldr  w8, [NUM_COMMANDS_PER_TURN]     ; +0x35ee5d8 = 2
+971078 cmp  w9, w8                          ; w9 = ticks_per_turn (+0x35b5cfc)
+97107c csel w21, w9, w8, gt                 ; loop limit = max(N, 2)
+9710e8 add  w20, w20, #1
+9710ec cmp  w20, w21
+9710f0 b.eq exit
+971140 ldr  w8, [x23]
+971144 cmp  w8, #2                          ; N < 2: ticks are queued, not run here
+971154 bl   event poll                      ; already hooked: runs before each inline tick
```

Even with a true N=1, today's costs give 69.6 ms (14 FPS). The governor only pays once the render cost falls.

### 4.2 Deadline batching (replaces fixed N)

Keep `ticks_per_turn` at `max_n` and decide **before each tick** whether it is the last one. This gives a true one-tick batch, a fractional average N, and quick reactions to expensive monthly ticks.

```asm
// replaces poll_detour at the BL +0x971154. w20 = index, w21 = loop limit
_bs_poll_cut_thunk:
    stp  x29, x30, [sp, #-32]!
    mov  x29, sp
    stp  x0, x1, [sp, #16]
    mov  w0, w20
    bl   _bs_tick_is_last
    cbz  w0, 1f
    add  w21, w20, #1          // the caller's own limit: exit after this tick
1:  ldp  x0, x1, [sp, #16]
    ldp  x29, x30, [sp], #32
    b    _poll_detour
```

`bs_tick_is_last(i)` returns 1 when `i + 1 >= max_n`, or when `now + 2*tick_ema + render_ema > frame_start + budget`.

### 4.3 Sim-share pump for heavy ticks

When one tick plus one render exceeds the budget, let the game's own mid-tick pump draw frames inside the tick.

- The pump requires `ticks_per_turn == 1`. Set it to 1 on entry to `bs_tick` and restore `max_n` on exit. The loop re-reads it only between ticks.
- Open the redraw gate (`+0x973d5c`) when time since the last present is at least `max(budget − render_ema, render_ema * s / (1 − s))`.
- `s` is the minimum sim share. Expose it as `BS_SIM_SHARE_MIN`, default 0.25.
- Result: `FPS = (1 − s) / render_ema` and `ticks/s = s / tick_ema`.

### 4.4 Expected behaviour [E]

| Situation | Tick | Rest | Policy | FPS | Ticks/s |
|---|---:|---:|---|---:|---:|
| Battle today | 19.4 | 50.2 | fixed N=2 | 11 | 22 |
| Battle, all LOD work done | 13 | 17.2 | one tick per frame | 33 | 33 |
| Same | 13 | 17.2 | sim share 25% | **44** | **19** |
| Same | 13 | 17.2 | sim share 40% | 35 | 31 |
| Peacetime today | 5.0 | 7.5 | fixed N=2 | 57 | 114 |
| Peacetime | 5.0 | 7.5 | deadline, mean N 1.8 | **60** | **110** |

Peacetime is a trade: 60 FPS costs a few percent of sim speed. Offer `BS_PREFER=fps|speed`.

---

## 5. Attacks

### A1. Ship-update chunk size: −2.5 ms/tick

**Cause [D]:** the scheduler `+0x2795748` uses chunk = ships / 10 threads / 3, about **452 ships**. Battle ships sit next to each other in the array, so a few chunks hold nearly all the work.

**Test [B]:** 13,560 items, 13.5 ms of CPU per tick, 10 threads, 1,400 heavy ships:

| Chunk | Wall | Main waits |
|---:|---:|---:|
| **452 (today)** | **4.23 ms** | **2.26 ms** |
| 193 | 1.92 | 0.48 |
| 64 | 1.83 | 0.41 |
| **16** | **1.50** | **0.05** |
| 1 | 2.32 | 0.04 |

The profile shows 4.11 and 2.42 ms, close to the first row. The heavy-ship count was chosen to fit; across 900–3,100 heavy ships, chunk 16 always gave about 1.5 ms.

**Patch:** wrap the calls to `+0x2795748` at **`+0x7de87c`** (`b3 db 7e 94`) and **`+0x7de72c`** (`07 dc 7e 94`). Call the original, then set `*(int32_t *)(out + 0x18) = 16`.

**Risk: very low.** Random values are generated per ship before the job starts, so results do not depend on chunking.

### A2. Target-data memo: −2.4 ms/tick

**Cause [D]:** `+0xd9cc48` fills two 64-byte records per (attacking fleet, enemy ship). Only two fields depend on the attacker:

| Field | Depends on |
|---|---|
| ship record `+0x30` | Manhattan distance from the attacking fleet |
| target record `+0x3c` | flags, OR-ed into the value already stored |

**Design:** entry hook on `+0xd9cc48(closure, begin, end)`.

- Closure: `[0]` = ship array, `[8]` = target struct (`+0x80` ship records, `+0x98` target records), `[0x10]` = attacker position (two `int64`).
- **Miss:** save the target flags, set them to 0, run the original for that one index, store both records under (tick, ship id), then OR the saved flags back.
- **Hit:** copy both records, recompute the distance, keep target `+0x38`, OR the flags.
- Then force the job serial: wrap the call at `+0xd99408` and set `out + 0x14` (max jobs) to 1. This removes 161 samples of wake and wait.

**Trap:** forcing it serial **without** the memo is slower. The fill is 539 samples of CPU across all threads.

**Risk: medium.** `+0x1143a88` runs between fleets and might change a ship. Ship it first in **shadow mode**: run both, compare all 128 bytes, log the offset of any difference. Re-read any field that differs.

### A3. Country-pair flags memo: −0.5 ms/tick

`+0x13fd20(country_a, country_b)` returns flags and evaluates script triggers each time. It is called for every (fleet, enemy fleet) pair and every shot, 47 main samples in all. Memoise by (a, b, tick), main thread only, like the `GetOpinion` cache. **Risk: low to medium**, because relations could change within a tick.

### A4. Damage memo in weapon scoring: −0.4 ms/tick after A1

`+0x12deb2c` is 31% of ship-update CPU. While one weapon scans targets, its result depends only on the ship, the weapon and the target's 48-bit packed key, yet it runs for every candidate.

- Wrap the call at **`+0xd9c3bc`** (`dc 09 15 94`).
- Thread-local key: tick, ship `x0`, context `x2`, packed key `x3`, weapon `x4`.
- Value: the seven quadwords it writes at `x1+0x00` to `x1+0x30`.

**Risk: low.** Verify in shadow mode. Do it after A1.

### A5. Second deep copy: −0.4 ms/tick

`+0x7c89dc` copies the same struct once per fleet for `+0x1168758`. Pass the map entry instead, as in Phase 3. **First prove** that `+0xd8bb1c` and `+0xa62e30` never write to it. **Risk: medium until proven.**

### B1. Cursor: −2.0 ms/frame

The dedup window is 100 ms and a battle frame is about 95 ms, so nearly every frame passes one call through (219 passed in 261 frames [L]). Each costs about 2 ms in the window server.

**Fix:** raise `CURSOR_WINDOW_NS` in `gl_opt.c` to 1 s. **Risk: very low.** A cursor changed by the system may stay wrong for up to 1 s.

### B2. Regroup mesh draws: about −8.7 ms/frame

**What `+0x2559380` does [D]:** for each object, for each sub-mesh, it uploads 28 `vec4` constants and issues one `glDrawElements`. Each turret is its own object. Textures, programs and buffers are rebound whenever they differ from the previous draw.

**How many draws:** not logged. Dividing 21.7 ms by the benchmarked cost per draw suggests **8,000–9,500 per frame** [E].

| Submission [B], 4,000 draws at 2056×1329, 2× MSAA | µs per draw |
|---|---:|
| Textures and buffers change every draw (closest to today) | 2.24 |
| Sorted: only constants change | **1.34** |
| Instanced | **0.05** |

**Design:** reimplement the opaque path of `+0x2559380` in C, using the same backend function table.

- List: `+0x35c6888 + layer*0x18`, data at `+8`, count at `+0x14`. Elements are 0x50 bytes: `int lod`, object pointer at `+8`, world matrix at `+0x10`.
- Group by (`object+0x60`, lod), then loop sub-mesh first and object second.
- Leave the transparent list (`+0x35c6930`) alone, since its order matters.
- Fall back to the original for skinned objects (`object+0x70` set) and custom constants (`object+0xb0` set).

**Risk: medium.** Opaque order only matters where surfaces have equal depth.

### B3. Instance those groups: about another −12 ms/frame

Rewrite the mesh vertex shader at `glShaderSource` so the per-object constants come from a per-frame float texture indexed by the instance ID, then draw each group once. The pixel shader reads the same constants, so pass the index through as a varying.

**Risk: high.** It touches shaders, and any effect it does not recognise must fall back to B2. Build it only after B2 proves the grouping.

### B4. Small-part culling: up to −13 ms/frame alone, about −8 after B2

**Evidence [A]:** a Mindwarden corvette hull is 2 draws and it carries 2–3 turrets, each its own draw. One small turret has 534–868 triangles; the S3 corvette hull has 954. Across this fleet mix I estimate **about 60% of draws are turrets**. The ship `.gfx` files define no LODs.

**Design:** entry hook on **`+0x25588e4(object, layer, camera)`**, which adds one mesh to the draw list.

- Get the bounding sphere the way the game does at `+0x256c1e8`: object `vt+0x68(object, float out[4], 0)`.
- Skip the mesh when radius / distance to camera (`camera+0x180`) is below a threshold. Start at 0.001, about 1–2 pixels.
- Restore everything when the camera zooms in. Add hysteresis so parts do not flicker.

**Log a histogram first.** The saving depends entirely on zoom, and I do not know how large turrets are on screen in this benchmark.

**Already there [D]:** frustum culling, through a quadtree at `+0x140c050`. It cannot help when the whole battle is in view.

### B5. Particles: −2.0 ms lossless, −3.0 ms more with LOD

- About **1,355 batches per frame** during the fight [L]. The brief's 2,054 includes the opening. The engine already merges up to 50 emitters per batch.
- **Lossless:** one large buffer per frame, orphaned once, with each batch appended at an offset. The GL backend ignores the engine's offset today, so the draw must use it too.
- **LOD:** skip emitters that are tiny on screen, or cap batches per frame.

### B6. Other visual trade-offs [E]

| Change | Saves |
|---|---:|
| Update ship graphics and entities every second frame while N ships > 1,000 | 2.6 ms |
| Draw the GUI to a texture at 30 Hz | 2.2 ms |

### Rejected

| Idea | Why |
|---|---|
| Skip the shadow pass | There is none for ships |
| Enable `Ships.Merge` | Nothing reads it |
| `kCGLCEMPEngine` | Tested; blocks on its own queue |
| Move target building to Blood | The fix is caching. A Blood call costs 58 ns, a hit should cost less |
| Collision avoidance `+0x12d6280` | All movement is 1.18 ms/tick |

---

## 6. Millisecond budget

Model: `N × tick + rest`. Live results will probably be about 7% higher (the unattributed 6 ms).

### Lossless

| Step | Tick | Rest | N | Frame | FPS |
|---|---:|---:|---:|---:|---:|
| Reported mean | – | – | 2 | 117 | 8.5 |
| Without profiler and opening stall | 19.4 | 50.2 | 2 | 88.9 (95 measured) | 10.5–11 |
| + A1 chunk size | 16.9 | 50.2 | 2 | 83.9 | 12 |
| + A2 target memo | 14.5 | 50.2 | 2 | 79.1 | 13 |
| + A3, A4, A5 | 13.2 | 50.2 | 2 | 76.5 | 13 |
| + B1 cursor | 13.2 | 48.2 | 2 | 74.5 | 13 |
| + one tick per frame | 13.2 | 48.2 | 1 | 61.4 | 16 |
| + B2 regroup | 13.2 | 39.5 | 1 | 52.7 | 19 |
| + B5 particle buffer | 13.2 | 37.5 | 1 | 50.7 | 20 |
| **+ B3 instancing** | 13.2 | 25.5 | 1 | **38.7** | **26** |

### With visual LOD

| Step | Tick | Rest | Frame | FPS |
|---|---:|---:|---:|---:|
| Lossless without B3 | 13.2 | 37.5 | 50.7 | 20 |
| + B4 small-part culling | 13.2 | 29.7 | 42.9 | 23 |
| + B5 particle LOD | 13.2 | 26.7 | 39.9 | 25 |
| + B6 half-rate updates and GUI | 13.2 | 21.9 | 35.1 | 28 |
| **+ B3 instancing** | 13.2 | 17.2 | **30.4** | **33** |
| **Same, sim share 25%** | – | 17.2 | **22.9** | **44** |

**What 60 FPS would take:** render work alone is 17.2 ms at the end of that table, already over the 16.7 ms budget. It needs roughly half the ships on screen, a tighter zoom, or another ~5 ms of render savings I have not found.

**GPU risk, not measured:** each Cetana Harrier hull is 8,114 triangles [A], so about 950 of them is 7–8 million triangles per frame before turrets. Present time is low today (1.3 ms), so the GPU is not the limit at 10 FPS. It could become one above 30. Culling helps here; instancing does not.

---

## 7. Work packages

Ranked by ms/frame saved per unit of risk. Sim savings are doubled while N = 2.

| # | Task | Saves per frame | Risk | Files |
|---|---|---:|---|---|
| **1** | A1 chunk size 16 | 5.0 (N=2) | Very low | `perf_kernels.c` |
| **2** | B1 cursor window, plus counters: mesh draws, sub-meshes, radius/distance histogram | 2.0 | Very low | `gl_opt.c` |
| **3** | Section 4 governor: deadline cut, then sim-share pump | 13–14 | Low to medium | `play.c`, `warp.blood` |
| **4** | A2 target memo in shadow mode, then live, plus A3 | 5.8 (N=2) | Medium | `perf_kernels.c` |
| **5** | B4 small-part culling, using the histogram from task 2 | 8–13 | Low (visual) | `gl_opt.c` |
| **6** | B2 regrouped mesh draw, then B3 instancing | 9, then 12 | Medium, then high | new `mesh_batch.c` |
| 7 | A4, A5, B5, B6 | 1–5 each | Mixed | – |

Tasks 1 and 2 can run in parallel. Task 5 needs task 2's data. Task 3 changes how every later result reads, so record before/after with the same governor setting.

### Verified bytes

FNV-1a 64 over the unpatched binary, same function as the shim. I confirmed it reproduces two hashes already in the shim.

| Site | Offset | Length | Hash |
|---|---|---:|---|
| Ship update, `ticks_per_turn == 1` path | `+0x7de710` | `0x24` | `0x1ce1b01f3d247105` |
| Ship update, warp path | `+0x7de864` | `0x34` | `0x6df374899474db44` |
| Scheduler init | `+0x2795748` | `0x138` | `0x22585e0733d4f964` |
| Target fill function | `+0xd9cc48` | `0x214` | `0x978b132b94f1b482` |
| Target fill scheduling | `+0xd993e8` | `0x44` | `0xff44b1dc52028e7b` |
| Country-pair flags | `+0x13fd20` | `0x264` | `0x24ca1fe876bb6bec` |
| Damage call site | `+0xd9c3ac` | `0x18` | `0xb33be713ee28fdfd` |
| Damage function | `+0x12deb2c` | `0x4ec` | `0x107673b2cb27f782` |
| Second copy site | `+0x7c89d0` | `0x30` | `0x3d27fc3c94a24d44` |
| Mesh push | `+0x25588e4` | `0x12c` | `0xec8a22e58c66155d` |
| Mesh draw | `+0x2559380` | `0xd20` | `0xaa8ba78be844c1c9` |
| Tick loop body | `+0x9710e4` | `0x78` | `0x77286506a0eb84ed` |

First 16 bytes of the entry-hook targets (none is PC-relative):

| Function | Bytes |
|---|---|
| `+0xd9cc48` | `ff 43 03 d1 fc 6f 07 a9 fa 67 08 a9 f8 5f 09 a9` |
| `+0x13fd20` | `ff 43 01 d1 f8 5f 01 a9 f6 57 02 a9 f4 4f 03 a9` |
| `+0x25588e4` | `ff 03 02 d1 f6 57 05 a9 f4 4f 06 a9 fd 7b 07 a9` |
| `+0x2559380` | `fc 6f ba a9 fa 67 01 a9 f8 5f 02 a9 f6 57 03 a9` |

The tick loop body contains `+0x971154`, which `event_coalesce` already patches. Check that hash before installing it, and replace the existing hook instead of stacking a second one.

---

## 8. Acceptance checks

1. **Baseline:** three 30 s battle runs without `--profile`, same save, zoom and camera, autosave off. Report the median.
2. **After task 1:** in a new profile, `swtch_pri` under `+0x7c8720` should fall from 208 samples to under 30. If it does not, the chunk theory is wrong.
3. **Before task 4 goes live:** zero shadow-mode mismatches over at least 1,000 battle ticks.
4. **After task 2:** compare the logged mesh draw count with the 8,000–9,500 estimate. If it is far off, redo the B2–B4 numbers.
5. **Before starting B3:** run once with `multi_sampling=0` and once at half resolution. If FPS rises, the GPU is the limit and instancing will not pay.
6. **Determinism:** compare saves from two vanilla runs first. Compare patched against vanilla only if those two match.

## 9. Still unknown

- Mesh draws, visible ships and turret size on screen per frame.
- GPU time per frame.
- Whether a ship's combat values can change between fleets within one tick (decides A2).
- How evenly the mid-tick pump points are spread through a 13 ms tick (decides how smooth section 4.3 looks).
