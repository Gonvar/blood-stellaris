# Phase 4 · OpenGL submission in the Cetana swarm

**Start at the opaque layer-1 queue.** One submission loop accounts for 729 of the 742 main-thread samples inside ordinary indexed GL draws. The highest-payoff experiment is to count identical, rigid submeshes there and submit many transforms per draw. There is also a separate particle problem and a smaller GUI problem. A sampler-only patch, a shadow toggle or a second GL thread has no demonstrated path to 10 ms.

Scope is Corona Borealis 4.6.2 (9281), macOS arm64, M1 Pro. This is an offline engineering plan. No runtime patch or new battle measurement was made. **[D]** is disassembly of the installed arm64 slice, UUID `7187791D-5227-3B7C-A4D1-E39760ED1DA2`, plus Mach-O stubs, selectors and data references. All `+0x` code and global addresses are relative to the image header (unslid `0x100000000`, sampled `0x104280000`). **[P]** is `profiles/hyper_swarm_play60.sample.txt`, with line numbers, or the matching PID 43635 log marked explicitly. **[A]** is local game assets, settings or source. **[E]** is a conditional engineering estimate. No timings below are GPU measurements.

## Priorities and budget

| Rank | Experiment and first entry points [D] | Main-thread ms/frame saved [E] | Visual impact | Implementation risk |
|---|---|---:|---|---|
| 1 | Rigid opaque ship instancing, grouping by submesh and material at `+0x2559380` → `+0x29e806c` | **12–20** | None intended | High, shader and state parity |
| 2 | Projected-size LOD for weapon attachments and tiny secondaries at `+0x25588e4`, `+0x2559380` | **5–12** standalone | Adaptive | Medium, classification and popping |
| 3 | Reduce particle batch breaks at `+0x2569d14`, `+0x2569ba4`, `+0x25696e4` | **2–5** | None for exact merges, adaptive for distant FX | Medium–high, order and matrix palette |
| 4 | Group opaque runs to reduce program, texture and VB changes at `+0x2559380`, `+0x29eb13c`, `+0x29e99c0` | **1–4** standalone | None intended | Medium, ordering dependencies |
| 5 | Batch adjacent compatible GUI geometry at `+0x28bd9f0`, `+0x289d568`, `+0x281d7fc` → `+0x29e7938` | **1–2.5** | None intended | Medium, clips and painter order |
| 6 | Single data-bearing store replacement at existing `+0x29e98c4` hook | **0–1.5** | None | Low–medium with strict eligibility |
| 7 | Filter identical binds, LOD bias and attribute calls at `+0x29eb13c`, `+0x29e7cf0` | **0–0.8** combined unless downstream A/B proves more | None | Medium, stale state |
| 8 | Trail geometry batching at `+0x1b4d468` | **0–0.2** in this sample | None intended | Medium, strip boundaries |
| 9 | Shadow caster LOD, instrument `+0x29eabdc`, `+0x29eb298` and draw paths | **0 booked** until a second pass is observed | Adaptive | High if the target is misidentified |
| 10 | One-time CGL MP trial after context creation at `+0x26c51dc` | **0 booked**, regression possible | None intended | Medium–high, synchronization |

**Do not sum the rows.** Rows 1, 2, 4 and much of 7 compete for the same ~28 ms. Rows 3 and 6 overlap. Run the census first, then test 6 and 4 as small independent changes while building 1. Keep the unmodified path for each flag. An eligibility rate near zero makes any range start at zero.

### What 50.2 ms means

[P] Lines 24–35, 3292–4950 and 5437 delimit 3,451 main-thread samples, 1,383 in `bs_play_render`. The process log `/tmp/blood_stellaris.log` lines 1838–1842 gives 261 frame intervals over 30.53 s, mean 116.98 ms, p50 10.6 FPS, p95 244.02 ms, tick EMA 19.544 ms, frame EMA 50.209 ms, mean 2 ticks/turn. [A] `shim/play.c:139–178,207–235` feeds the governor **non-tick remainder plus a smoothed presented render**. The frame EMA includes work outside rendering. It is neither the render timer nor the reciprocal of median FPS.

For scale, use `116.98 × samples / 3451`. The short sample and full run cover different intervals, so this is a proxy. Count each stack once, subtract immediate children for self time and exclude the aggregate section and other threads. The disjoint render children reconcile exactly.

| [P] Main-thread subtree | Samples | Approx. ms | Lines |
|---|---:|---:|---|
| Opaque layer 1 | 821 | 27.83 | 3296–3739 |
| Later layer 1, all sampled under particles | 281 | 9.53 | 3740–4081 |
| Other object layers | 21 | 0.71 | 4082–4167 |
| GUI | 166 | 5.63 | 4168–4645 |
| Present | 45 | 1.53 | 4646–4741 |
| Other scene pass and small render branches | 38 + 11 | 1.66 | 4742–4950 |
| **Render total** | **1,383** | **46.88** | **3292–4950** |

Even deleting all 1,123 object samples leaves ~8.81 ms in render. On the 50.209 ms scale, holding the implied ~3.33 ms outside render constant leaves ~12.14 ms. Use that subtraction only as a sensitivity check. A strong scenario removing 80% of opaque layer 1, 60% of its particle counterpart and 40% of GUI still spends **~16.65 ms** in render. To reach ~9.5 ms, a stretch budget is 3 ms opaque, 2 ms particles, 2 ms GUI, 2.5 ms everything else including present. That requires roughly 89%, 79%, 64% and 36% cuts respectively. Measure each separately. At 60 Hz a 9.5 ms render leaves 7.17 ms for all serial non-render work. Even one 19.54 ms tick exceeds the entire 16.67 ms interval. Concurrent or less frequent simulation, or much cheaper ticks, are a separate requirement for sustained live 60 FPS.

## Why the return address dominates

[D] The hottest addresses in the sample are **return PCs**. The instructions below precede them. This distinguishes a particular layer from the entire object renderer.

```text
+0x9738f8  bl   +0x973df0          returns +0x9738fc    1123 [P]
+0x973e1c  mov  w2, #1             layer
+0x973e20  bl   +0x253196c         returns +0x973e24     821
+0x253198c ldrb w8, [x8,#0x850]    Draw.OpaqueObjects +0x35c6850
+0x25319a0 mov  w3, #0
+0x25319a4 mov  w4, #0
+0x25319a8 bl   +0x2559380         returns +0x25319ac    821
+0x25597cc blr  x8                 update block +0x3600558 from sp+0x140
+0x25597f4 blr  x8                 bind slot 1, register 0x1c
+0x25597f8..800                    load x8 via +0x35d2a70
+0x2559804..810                    x0 = context wrapper, w1..w3 = 0
+0x2559814 blr  x8                 returns +0x2559818    752
+0x2559818 ldp  x11,x10,[sp,#0xd0] reload loop state
+0x255981c..824                    increment submesh, compare, next object if done
```

[D] `+0x29cd3e4–404` selects legacy `+0x29e806c` or GL4 `+0x29f3694` for that slot. [A] `logs/system.log:11,24–29` reports 2× MSAA, 2056×1290, OpenGL 2.1 Metal 91.7. [D] In the legacy function `D = *(void **)x0`, the zero count selects `D+0x68` at `+0x29e8358`. Six constant slots use block identity/version tests, e.g. `+0x29e8110–158` checks `D+0xe0`, then calls the uniform setter via `+0x3604318`. Dirty vertex input is rebuilt at `+0x29e8304–31c`. With zero base vertex, `+0x29e8418–438` tail-branches to `_glDrawElements` stub `+0x2bdc168` with mode from `D+8`, unsigned short indices and offset 0. A nonzero base takes `+0x29e8324–354`. The tail branch explains the missing backend frame in many stacks. Never entry-hook the reload at `+0x2559818`.

[P] Lines 3298–3679 give **752/3451 = 21.79% ≈ 25.49 ms** inclusive. Two `glDrawElements_ACC_Exec` children contribute 493 + 236 = **729**. The other 23 include vertex setup and uniforms. Layer 0 adds 9 + 4 GL samples at lines 4085–4167, giving 742 overall. The two driver branches are work performed for draws, not evidence of two passes.

| [P] Inside those 752 | Inclusive samples | Approx. ms | Interpretation |
|---|---:|---:|---|
| `setRenderState` | 356 | 12.07 | Includes samplers/textures 208, program uniforms 82, uniform buffers 33, vertex buffers 19 |
| `gldUpdateDispatch` | 210 | 7.12 | Deferred validation including texture state, pipeline keys and vertex layout |
| `flushContext` | 59 | 2.00 | Command submission, including IOKit traps |
| All other work | 127 | 4.30 | Draw encoding, GLEngine, app-side setup and remainder |

[P] Self samples below were recomputed from the tree. Each pair is **whole main thread / hot 752**, followed by hot inclusive samples. Inspect lines 3300–3427, 3428–3442 and 3504–3636.

| Symbol | Self | Hot inclusive |
|---|---:|---:|
| `setTexturesAndSamplersInternal` including lambda | 34 / 32 | 189 |
| `loadCurrentPipelinePrograms` | 34 / 24 | 25 |
| `setRenderUniformBuffers` | 31 / 20 | 33 |
| AGX `setFragmentSamplerState:atIndex:` | 30 / 29 | 29 |
| `buildPipelineStateDescriptor` | 29 / 19 | 24 |
| `iokit_user_client_trap` | 62 / 58 | 58 |

The sampler setter nests under the texture machinery. A descriptor build does not prove a shader compilation or a pipeline cache miss. Of 62 IOKit samples, 58 occur beneath ordinary draws and four beneath present. Line 3438 alone has 57 under command submission. The 70 `glBufferSubData` samples contain **zero** sampled `flushContext` descendants. Reducing submission frequency attacks several costs together. Moving the same flush to swap may save nothing.

## 1. Count and group the actual render records

[D] `+0x973df0` dispatches layers 0–4 to `+0x253196c`, then 0–4 to `+0x2531894`. Only two direct BL/B references to `+0x2559380` were found across arm64 text. The other one, `+0x25318d0`, sets `w3=0,w4=1` under `Draw.TransparentObjects` at `+0x35c6852`. Both use `x0=gfx, x1=camera, w2=layer`. Keep `w3` semantically unknown. The hot path has no count-based switch to an instanced backend. `Ships.Merge` is the string at `+0x311c137`, registered at `+0x1b48ac0–ad4` against byte `+0x35c5922`, already **1** on disk. A direct ADRP/offset scan found registration only. Indirect reads remain possible. Give this switch no performance credit.

[D] `+0x25588e4` builds a queue record from object `x0`, layer `w1` and camera-like `x2`. It tests object flag `+0x68` bit 0, loads resource `R = *(object+0x60)`, copies a matrix from object `+8`, computes distance squared against `x2+0x180` and `+0x188`, and compares against floats via `R+0x138` with count at `R+0x144` (`+0x2558930–980`). It defaults to `[R+0x64]-1`. There is already distance-based LOD selection. Establish which levels actually exist per model.

```text
Q = base + (transparent ? 0x35c6930 : 0x35c6888) + layer*0x18
opaque layer 1 = base + 0x35c68a0
Q + 8   pointer to records      Q + 0x10 capacity      Q + 0x14 count
record stride 0x50      +0 int32 level     +8 object*     +0x10 matrix[16]
G = *(R+0x58) + 0x18*level               geometry list
M = *(object+0xc8) + 0x18*level          material list
g = *(G+8) + 0x158*j                     m = *(M+8) + 0x38*j
eligible = bool(byte[object+0x78] | (byte[g+0x84] & 2)) == bool(w4)
```

[D] Queue appends at `+0x25589ac`, `+0x25589dc`, `+0x25589f8` use `+0x255e7b8`, whose `+0x255e88c–8b8` copies 80 bytes and increments count. A third list at `+0x35c69d8` is also populated and all three are reset by `+0x255dfdc`. Its existence does not establish a shadow draw. The consumer `+0x2559538–600` chooses only the first two. `+0x25596d8–768` checks level against object `+0xd4` and loops up to `[G+0x14]`. `+0x2559828–888` filters by pass and resolves the effect via `+0x29dc150` using `m+0x10+4*layer` or `m+0x34` for the object override. `g+0x28/+0x38` supply vertex streams, `g+0x30` the index buffer (`+0x2559f60–fc4`). Validate signed bounds, counts, pointer lifetimes and observed layouts before dereferencing anything in a probe.

**First build a read-only census.** Scope with a TLS stack at `+0x2559380`, limited initially to `(layer,w3,w4)=(1,0,0)`. Snapshot the ordered predicted list of eligible pairs into preallocated scratch. Count actual backend calls at `+0x29e806c` inside that scope, including effective index count and program. Reconcile one-to-one with GL draws and geometry changes. Reject any unmatched frame for batching. Count distinct resources, level, object flags, material keys, selected programs, VB/IB names and generations, texture/sampler vectors, run lengths, instances per possible key and estimated draws per parent. Resolve object names once using verified resource metadata, never infer ship identity from layer alone. Compare original runs, stable groupings and per-submesh grouping offline. Repeated ship design names do not prove five GPU keys.

**Implement in two steps.**

1. [D] Effect pointer equality at `+0x2559890–904`, texture ID comparisons at `+0x2559908–91c` and `+0x2559a00–a40`, override slots starting at object `+0xf8`, and last-geometry equality at `+0x2559f60` reward adjacent matches. Stable-group only proven order-independent opaque, depth-tested, depth-writing runs within one target and coarse depth bin. Preserve barriers for coplanar ties, blending, stencil, queries, masks, scissor, transitions and unknown state. Use a scoped copy only after proving exclusive ownership, no reentrancy, no consumer mutation or escape, and restore the original pointer/count on every exit. Otherwise work at the producer or replay explicit packets. Never persistently sort the global list. A two-material ship repeated as AB AB AB still alternates after whole-object sorting. Measure switches before spending more time on that sort.
2. **Lift the inner loop across identical objects.** For a verified rigid group, draw submesh A for all its transforms, then B for all transforms. Start with one single-material turret or hull. Equal keys must include pass/target, depth/raster/blend, effect and layout, texture names and sampler values, both streams and index range, and every live constant outside the instance payload. Reject animation at object `+0x70`, special data at `+0xb0/+0xb8`, damage/cloak/dissolve variants and unrecognized overrides initially. [D] `+0x2559694–6cc` copies matrix, object `+0x48` and optional bytes to the block. [A] `gfx/FX/pdxmesh_ship.fxh:10–31` declares **one** WorldMatrix plus erosion, UV, bloom, primary color, ShipVars and lights. `gfx/FX/pdxmesh.shader:3799–3810` selects the standard vertex and ship pixel programs. Simply substituting the instanced call repeats the same transform.

**Prototype without reconstructing the material system.** Preflight every group, resource and shader before emission. Use one representative record per eligible group in an isolated queue copy. At its verified per-submesh draw, retain the engine's setup and substitute a prepared shader variant and instanced draw at the final GL boundary. Reuse matching attribute locations, mirror all active uniforms and sampler units into the new program by reflected name/type, and stream four vec4 matrix attributes with divisor one. Validate matrix order, transformed normals/tangents and any fragment-stage matrix use. Query attribute headroom once. If tight, prototype an indexed uniform matrix palette with a tested shader instance index or one divisor-one lookup attribute. Size it from real uniform limits after existing constants. Use `+0x3603c90` for the resolved ARB draw and `+0x3603c98` for divisors after validation. [A] `logs/system.log:36,45` lists both extensions. Start at groups ≥8 and sweep 4/8/16. Restore program, enabled attributes, pointers, divisors, buffers and active texture before returning. Keep the engine cache coherent. Do not retain client pointers across writes. Ineligible groups follow the original path untouched. Never replay a partially submitted group twice.

[E] With eligible time fraction 0.60–0.85, average groups of 8–32, the 25.49 ms draw branch offers `25.49 × fraction × (1 − 1/group)` ≈ 13.4–21.0 ms gross before grouping, stream and shader costs. Measure weighted time as well as draw count. If ordinary draws remain numerous because of per-ship damage or tint, move only those validated varying fields into the instance stream next. A distant low-poly rigid variant or camera-facing impostor is a separate adaptive fallback if GPU geometry remains high.

## 2. Remove subpixel secondary geometry

[A] `common/global_ship_designs/event_ship_designs_shroud.txt:193–214` gives Mindwarden Corvette one S3 section, two mass drivers and one missile. `common/section_templates/corvette.txt:46–78` enables component drawing and three small turret locators. In `gfx/models/ships/mindwarden_01/`, `_mindwarden_01_ships_meshes.gfx:99–119,798–807,846–855` and the corresponding meshes give two visible section materials, plus one per projectile/missile turret, excluding collision. The frame referenced at `_mindwarden_01_ships_entities.asset:922–923` contains skeleton/locators. Lines 997–1018 describe separate exhaust, light and trail effects.

**Conditional example** — if that graphical culture resolves, all three attachments are present, both section materials survive and each produces one opaque draw, expect **2 + 2 + 1 = 5** indexed submissions, with particles counted separately. The benchmark script does not pin that culture for every corvette. Verify with a one-ship versus zero-ship delta at fixed camera and a 10-ship slope, by pass and resource. Five to two gives 2.5× fewer submissions on that example. Five to one requires a further hull-only LOD. Locators themselves need no GL call.

At `+0x2559380` initially compact only **whole, named attachment records** in the scoped opaque copy. A mixed resource needs a verified inner packet filter. Retain the hull, muzzle transform, weapon effects, simulation, picks and selection. Use the actual post-scale matrix and validated bounds, project to framebuffer pixels with the active camera, keep near-plane intersections, selected/hovered ships, heroes, capital ships and unknowns. Trial hide below 0.75 px diameter, restore above 1.25 px with stable object IDs and hysteresis. Treat >500 visible meshes as a profiling trigger only. Under sustained overload, cap distant optional details per 32 px tile using projected area and deterministic priority. Preserve silhouettes and zoom-in behavior. [E] 20–45% of the opaque budget eliminated gives ~5.6–12.5 ms gross. Re-estimate on the residual after instancing.

## 3. Particles already instance. Find why batches end

[P] Lines 3740–4051 give `+0x973e74 → +0x2531918 → +0x256a260` with 281 → 281 → 229 samples. Of the 229, 135 go to `+0x2569870`, 88 to `+0x256993c`. **All 131** main-thread `glDrawElementsInstanced_ACC_Exec` samples descend from `+0x2569870` across layers. [D] `+0x2531914` calls `+0x2569d14` under `Draw.Particles` at `+0x35c6853`. `+0x2569854–86c` passes the bucket instance count in w2 through `+0x35d2a80` → `+0x29e8464` → `+0x29e8714–740`. This is a different shader and data path from ships.

[D] Instrument the three direct calls to `+0x25696e4` separately. The accumulators already merge instances.

| BL site and bytes | Reason to count |
|---|---|
| `+0x256a25c` · `22 fd ff 97` | Common flush. Compare two floats at `+0x256a128–140`, matrix budget `50 - [base+0x35c6c44]` at `+0x256a158–164`, accumulated bucket bytes > `0x20000` at `+0x256a1e4–1f4`. Attribute each reason separately. |
| `+0x256a284` · `18 fd ff 97` | Out-of-range bucket or individual payload >128 KiB at `+0x256a1b8–1d4`. Inspect the fallback, keep it intact. |
| `+0x256a2ac` · `0e fd ff 97` | Tail drain guarded by byte `+0x35c6c49`, initialized to 1. |

[D] `+0x2569ba4` consumes 0x60-byte records. Count/data/stride/bucket are at +0x40/+0x48/+0x50/+0x58. It compares with the last transform, appends matrices via `+0x2569c70`, copies data, then writes a matrix index byte at instance +0x1e (`+0x2569ce0`). Bucket base pointer `+0x35c6c20`, count `+0x35c6c2c`, stride 0x18, fields pointer/bytes/stride/instances at 0/8/12/16. Drain binds texture and constants at `+0x25697a0–850`, then clears buckets and resets the matrix count at `+0x2569a7c`. [A] `gfx/FX/particle.shader:89–91,139,148` has **WorldMatrices[50]**, indexed by tile.z. Never raise just the CPU constant or remove a drain.

Collect fill histograms, flush reasons, matrices reused non-consecutively, empty buckets scanned, textures, instances per call and bytes per call. If matrix-limited, intern exact transforms across the current palette and consistently remap indices in **both** preflight and append. If the two floats dominate, identify their shader semantics and move per-emitter values to instance attributes in a variant. If buckets are sparse, process a bitset of active buckets in original order. Merge only identical-state consecutive runs, or verified commutative additive effects within the same depth/target interval. Keep alpha order. An adaptive alternative thins distant redundant exhaust/light emitters with stable sampling while retaining projectile impacts and hero effects. [E] Eliminate 25–55% of 9.53 ms gross, after checking cost per bucket. Do not expect a larger VB alone to repair matrix or constant boundaries.

### Upload fast path and attribute correctness

[P] The run log at lines 1704–1729 and 1838–1842 shows the FPS meter reset while cumulative GL counters remained at 55,248 orphans, 508 particles, zero trails, 54,740 other. Subtract from 536,238 / 333,832 / 89,569 / 112,837 at exit. Over 261 measured intervals that is **480,990 orphans ≈ 1,843 per interval**, comprising ~1,277 particle, 343 trail and 223 other uploads. These are approximate window averages, not calls observed in the sampled frame. Between frames 154 and 202, the trail counter stayed at 65,398 while particles increased by 65,626. Between 202 and 255, trails rose by 20,337. This explains why cumulative volume can mislead.

[A] `shim/gl_opt.c` currently binds, orphans and always calls the original. PID 43635 had orphan=1, all=1, ring=0. Particle stride/capacity were 1/1,240,640 and trail 20/258 (5,160 bytes). [D] `+0x29e9874–8b4` wraps a single chunk, forces w4=1 and forwards through `+0x35d2b00`. `+0x29e98c4` binds via `+0x3604710`, starts at zero and calls SubData via `+0x3604720` at `+0x29e9940`. It ignores incoming offsets. The sampled particle branch at `+0x2569910–938` zeroes the offset. Exclude the alternate offset path at `+0x25698c0–904` until its draw offsets are proven.

**Implement inside the existing hook, before the orphan path.** Start particle-only. Require tracked live VB, validated zero-based consumption, ring off, n=1, non-null pointers, 0 < count ≤ capacity, checked stride multiplication and known GL function pointers. Preserve the existing chosen store size. Where size equals written bytes, bind and call `glBufferDataARB(0x8892, bytes, datas[0], 0x88e0)` via `+0x3604718`. Then call the original trampoline with **n=0** and return. [D] `+0x29e990c–910` skips the data loop for n<1, retaining a redundant bind and the complete dirty-state epilogue. This gives one storage/upload call, with no second upload. Count this as a separate replacement. Fallback to the existing full path for every other case. Never read capacity bytes from a shorter client payload. For partial small trails, retain orphaning until exact-size consumption is proven or a padded staging buffer is justified. Time the replacement, next draw and present together. [P] 70 SubData and 15 BufferData samples total, with 64 SubData under the zero-offset particle branch. A data-bearing allocation can still copy or stall.

[D] `+0x29e98f4` dereferences x0. **The dirty byte is at `(*wrapper)+0x168`**. `+0x29e9958–99a4` disables the current program's declared locations (count +0x18, array +0x10, stride 0x28, location +0xc) via `+0x3604778`. This is not a sweep of every possible attribute. VB setter `+0x29e99c0–9a3c` independently disables them and writes dirty at `+0x29e9b78`. Program changes at `+0x29e96ac–9748` also disable and dirty. `+0x29e7cf0` rebinds by stream, issues pointer/divisor/enable at `+0x29e7dc4`, `+0x29e7dd4`, `+0x29e7de0`. [P] Only 5 of 16 disable samples sit under the single-chunk wrapper. Removing upload disables alone leaves the other invalidations.

First suppress duplicate disables only when already known disabled. Preserve dirty semantics. For a fuller cache key by context, VAO, index, enabled state, captured buffer generation, layout, normalization, stride, offset and divisor. Track every writer, including deletes, rebinding and client-array paths. Pass unknowns through. Never globally clear dirty or skip the program transition. Require a drop in total validation time with equal outputs.

**Trails.** [D] `+0x1b4d468` selects textures via `+0x35f90e8` and `+0x35f90f0`, uploads through `+0x1b4d7d0` using VB `+0x35f90d8`, binds at `+0x1b4d7f8` and draws arrays at `+0x1b4d814`. [P] Only six samples at `+0x1b4298c`, one at `+0x1b4d818`. Revisit on a moving-fleet sample. Concatenate consecutive compatible ribbons in a larger owned stream. Verify primitive mode first. For triangle strips use duplicated degenerate endpoints with parity correction, otherwise use distinct first/count ranges or expand into triangles. Flush before material, blend, scale, transform or target changes. Do not join unrelated strips by a visible triangle.

## 4. Texture state, GUI and render targets

**Resolve the conflicting earlier notes.** [D] `+0x29eafb0` calls the slot helper at `+0x29eb014`, `+0x29eb064`, `+0x29eb0b0`, `+0x29eb0f8`. At `+0x29eb13c`, w0 is unit, x1 texture, x2 optional sampler, w3 anisotropy gate. The helper updates three kinds of state.

- `+0x29eb16c` activates unit via `+0x3603d60`, then `+0x29eb18c` binds name at texture +4 to 2D or cube selected by texture +0x18. These happen on each helper invocation. The mesh caller already skips some invocations.
- A null sampler exits. Otherwise `+0x29eb1a0` unconditionally issues **glTexEnvf** for `0x8500/0x8501` (LOD bias, sampler +8). At `+0x29eb1a4–1b0` equal first words of texture and sampler skip all texture parameters.
- Only a miss issues six integer setters from `+0x29eb1c0` through `+0x29eb210`, optionally float anisotropy at `+0x29eb224`, then stores the key at `+0x29eb22c`. Mach-O stubs `+0x2bdc270`, `+0x2bdc288`, `+0x2bdc294` identify Envf/Parameterf/Parameteri. The sampler cache described by `docs/research/re_opengl_metal_layer.md` is real. The every-draw parameter claim in `docs/research/re_60fps_render.md` is too broad.

[P] Across the main tree, active/bind/parameter calls account for 1/2/3 samples and Envf zero, ~0.20 ms directly. Deferred sampler work is substantial, but the trace cannot tell which setters triggered it. Compare original order, sorted order, exact-bind suppression, then per-unit Envf suppression separately. Count helper calls, distinct names, parameter key misses, actual parameter writes, program transitions and draws between transitions. Prioritize programs and materials that alternate. [E] Saving 10–30% of the ~14.2 ms sampler plus dispatch subtrees would yield ~1.4–4.3 ms before sorting overhead. Retain the optimization only if the downstream work falls.

Keep active unit per context, binding per unit/target, LOD bias per unit and sampler parameters per shared texture object/generation. Preserve the final active unit even on a binding hit. Observe all core and ARB writers, creation, deletion/name reuse, uploads, shared contexts and context loss. Bypass unknown, invalid or externally mutated state. Do not elide the whole helper and lose its cache write. Never suppress GL errors or infer equality from a pointer alone.

**GUI.** [P] 114 of 130 `glDrawArrays_ACC_Exec` samples are under `+0x973b28`, versus one under the trail draw. The GUI branch is 166 samples. [D] The return PCs `+0x28bde74`, `+0x289d7c8`, `+0x281d8d4` account for 43, 20, 23 array samples respectively. The first two pass zero count/first through `+0x35d2a68`. The backend `+0x29e7938` substitutes `D+0x64` and tail-branches at `+0x29e7c08`. The third supplies an advancing first vertex. Start at those producers, scope the UI walk at `+0x287d1bc`, record contiguous ranges with identical atlas, uniforms, transform, clip, blend and primitive mode. Combine only complete primitives with identical effective state. Copy dynamic geometry before it is overwritten. Keep painter order, clip boundaries, text and overlays. [E] Remove 25–65% of ~3.86 ms of GUI arrays for ~1–2.5 ms. [P] All 75 `-[NSCursor set]` samples sit outside render under AppKit tracking (line 5348). The existing dedup was active. Do not subtract them from rendering or disable pointer updates.

**Prove a shadow pass before cutting casters.** [A] `settings.txt` has shadowSize=2048. `gfx/FX/pdxmesh.shader:3843–3856` has ship shadow variants. [D/P] The two direct mesh callers select opaque/transparent, both w3=0. Only 10 samples under the transparent mesh return `+0x25318d4`. No second comparable indexed branch appears. Neither a third list nor a square target proves a shadow pass. A different renderer, indirect call or GPU-only cost remains possible.

Track read and draw FBOs separately via `+0x3605728`, attachments, storage dimensions, viewport, samples, depth/color masks, clear, program, camera/light projection and subsequent texture consumption. [D] `+0x29eabdc` creates targets. `+0x29eb298` binds read/draw at `+0x29eb2dc` and `+0x29eb2ec`, performs a **color** blit at `+0x29eb320` through `+0x3605718`, restores the target at `+0x29eb334`. [P] 18 blit samples ≈0.61 ms. Correlate the same VB/IB, submesh and transform across passes. Distinguish light-space depth sampled later, camera-space depth prepass, alternate-camera reflection and fullscreen bloom/resolve. A/B one settings change at a time with GPU timing. Resolution reduction alone retains draw count.

If measured caster time is S and the safely removable time fraction is f, budget at most S×f before overhead. Test light-space bounds below one shadow texel, keep large casters and important receivers, retain clears and valid shadow resources. If disabling an entire pass, use the engine's no-shadow variant and neutral fallback, never leave stale depth. Reject a generic “skip every 2048² target above 500 ships” rule.

## 5. CGL multithreading is a controlled experiment

[D] Static SDL Cocoa path `+0x26c51dc` invokes pixel format `initWithAttributes:` at `+0x26c5418` and context `initWithFormat:shareContext:` at `+0x26c5470` (x2 format, x3 optional share). `+0x26c548c` sets parameter 0xde to zero. `makeCurrentContext` occurs at `+0x26c54c8` and `+0x26c56ec`, `clearCurrentContext` at `+0x26c5704`, `flushBuffer` at `+0x26c598c` in `+0x26c587c`. The latter matches [P] `+0x26c5990`. No imported CGLEnable was found. The local SDK declares `kCGLCEMPEngine = 313`. Availability of an enum does not establish support by AppleMetalOpenGLRenderer.

[Apple’s archived concurrency guide](https://developer.apple.com/library/archive/documentation/GraphicsImaging/Conceptual/OpenGL-MacProgGuide/opengl_threading/opengl_threading.html) describes a worker for some GL computations, parameter copying, a flush on toggling and continued synchronous waits. It makes no promise of moving Metal encoding or assigning a P-core.

Use an opt-in `BS_GL_MT` experiment once per confirmed main render context generation at initialization or the first known render boundary, outside timed frames. Use `CGLGetCurrentContext`, require non-null and confirmed owner, log current `CGLIsEnabled`, check `CGLEnable` result and read back. Leave pre-enabled contexts alone. Fail closed on errors, unexpected sharing or context migration. Leave loaders untouched and never call into one context concurrently. Compare separate process runs with identical settings. Inspect worker stacks, main-thread GL time, waits at draw/present, p95, CPU utilization, tick throughput, memory growth, resize and context recreation. Accept only if wall time improves without latency or simulation regression. A success return alone is insufficient.

## Validation and entry guards

1. **Baseline** with existing orphan-all and cursor settings, same save, seed where controllable, camera, zoom, resolution, speed and warm-up. Measure still, moving, paused, battle and non-battle scenes separately. Record ship count over time. Take counter deltas at the same present boundaries via the existing `+0x2531e94` detour. Keep a second timer around `+0x973748` and separate simulation, nested render, swap and event time. No additional hook on already patched code.
2. **Census only**, then one flag at a time, then combine winners. Use preallocated per-thread counters, sample timings sparsely and emit summaries outside the hot path. Verify hook coverage against the selected backend slots and GL totals. Use Instruments Metal System Trace or supported asynchronous elapsed queries, check availability in later frames and never block for current-frame results. Avoid per-draw getters, readbacks and `glFinish`. Measure instrumentation overhead against uninstrumented runs.
3. **Acceptance.** Use at least three paired repeats per variant, compare median/p95/p99 render and present intervals, GPU duration, ticks/s, CPU stalls and RSS. Require improvement larger than run-to-run spread. Compare fixed-time captures for normals, empire tint, cloak/damage, weapons, exhaust, trails, UI clipping and selection. Check zoom transitions, pause/resume, map changes and context loss. Unknown state reverts to stock. Set a separate 60 FPS gate on full frame intervals and simulation progress.
4. **Install safely.** [D] Verify UUID, text bounds, entire function length/hash and entry bytes before any patches, then verify the active function table after initialization. For opaque-only instrumentation `bs_hook_install_call` can target `+0x25319a8` (`76 9e 00 94`). The transparent comparison is `+0x25318d0` (`ac 9e 00 94`). Do not use the BL hook on `blr x8` (`00 01 3f d6`) at `+0x2559814` or `+0x256986c`. Use the backend entry or public GL boundary instead. Respect `shim/arm64_hook.h` relocation checks and install before concurrent execution. Preserve the existing VB hook and use independent opt-in flags.

[D] Entry fingerprints below come from the arm64 slice using consecutive LC_FUNCTION_STARTS boundaries. Lengths are hex bytes. Hash is 64-bit FNV-1a over the original function, as in `shim/gl_opt.c`. Prologues are the first 16 bytes in memory order grouped by instruction. Identical prologues occur at distinct functions. The existing VB hash independently matches.

```text
entry        size   FNV-1a 64          prologue
+0x0973748   0614   32db7f481f448c4c   ff8304d1 e9230b6d fc6f0ca9 fa670da9
+0x0973df0   00bc   aa17d90c9a66fde8   f44fbea9 fd7b01a9 fd430091 f40300aa
+0x253196c   0180   ee5668e9aa88f562   f657bda9 f44f01a9 fd7b02a9 fd830091
+0x2531894   00d8   0d3252f2cfa78df3   f657bda9 f44f01a9 fd7b02a9 fd830091
+0x25588e4   012c   ec8a22e58c66155d   ff0302d1 f65705a9 f44f06a9 fd7b07a9
+0x255e7b8   06d4   26c9364e2b9fd1ac   ffc302d1 fc6f05a9 fa6706a9 f85f07a9
+0x2559380   0d20   aa8ba78be844c1c9   fc6fbaa9 fa6701a9 f85f02a9 f65703a9
+0x29e806c   03f4   6e76d6fc15374928   ff8305d1 f65713a9 f44f14a9 fd7b15a9
+0x29e8464   02e0   9159111e7e3d6ab2   f657bda9 f44f01a9 fd7b02a9 fd830091
+0x29e7938   03b8   0b89ec3fe92cbb7f   ff8305d1 f65713a9 f44f14a9 fd7b15a9
+0x29eafb0   018c   29b6d6cc4fa3f345   ffc301d1 fc6f01a9 fa6702a9 f85f03a9
+0x29eb13c   0104   8ac591181fdb996d   f657bda9 f44f01a9 fd7b02a9 fd830091
+0x29e96ac   00b4   d45fe2bf4b5110c8   f85fbca9 f65701a9 f44f02a9 fd7b03a9
+0x29e99c0   0200   91ef9131464cf2ca   ff8306d1 fc6f14a9 fa6715a9 f85f16a9
+0x29e7cf0   037c   d94f8e1e47508ed8   ff0302d1 fc6f02a9 fa6703a9 f85f04a9
+0x29e9874   0050   f01dccee2f8f00f1   ff8300d1 fd7b01a9 fd430091 e60305aa
+0x29e98c4   00fc   21703248067104f8   fa67bba9 f85f01a9 f65702a9 f44f03a9
+0x2569d14   0600   d86cab750dc32457   fc6fbaa9 fa6701a9 f85f02a9 f65703a9
+0x2569ba4   0170   9088d835c5615c96   fc6fbaa9 fa6701a9 f85f02a9 f65703a9
+0x25696e4   03bc   725972902c1fd7e5   ff8302d1 fc6f04a9 fa6705a9 f85f06a9
+0x1b4d468   03e0   cf504aa0883945cd   f657bda9 f44f01a9 fd7b02a9 fd830091
+0x287d1bc   0274   d562f35923020233   ff0303d1 e923056d fc6f06a9 fa6707a9
+0x28bd9f0   0500   0b56f7c7aa5a806a   e923b96d fc6f01a9 fa6702a9 f85f03a9
+0x289d568   029c   69e13340c03598e3   ff4303d1 fc6f07a9 fa6708a9 f85f09a9
+0x281d7fc   01ac   1abfc0b75e2d5f85   ff4302d1 e923026d fc6f03a9 fa6704a9
+0x29eabdc   0340   125c0f301cbf6f1e   ff0302d1 fc6f02a9 fa6703a9 f85f04a9
+0x29eb298   00d8   bbb05ed8db63c1f9   ff0301d1 f65701a9 f44f02a9 fd7b03a9
+0x26c51dc   04bc   66fba2d7835bced6   ff0304d1 fa670ba9 f85f0ca9 f6570da9
+0x26c5698   008c   d75b2fcc07a3561c   f657bda9 f44f01a9 fd7b02a9 fd830091
+0x26c587c   015c   6e71f5445db74065   fa67bba9 f85f01a9 f65702a9 f44f03a9
+0x2531e94   0140   d1868822993a9d54   eb2bbc6d e923016d f44f02a9 fd7b03a9
```
