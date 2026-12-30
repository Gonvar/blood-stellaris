# OpenGL → Metal deep dive: what is still on the table after Phase 8

**The biggest remaining loss is a CPU stall, not draw cost.** Every frame the engine re-uploads two small light textures with `glTexImage2D`. The GPU is still reading them, so Apple's driver blocks the main thread until the previous frame's GPU work ends. Rotating between four texture names removes the wait. Expected in the full Cetana view: about **4.4 ms off each frame without a tick, p50 from ~42 to ~51 FPS**, no visual change.

Target: Stellaris 4.6.2 (9281) arm64, UUID `7187791D-5227-3B7C-A4D1-E39760ED1DA2`, M1 Pro 16-core GPU, macOS 27.2.1, `2.1 Metal - 91.7`. Offsets are from `__TEXT` = `0x100000000`; hashes are 64-bit FNV-1a over the whole function, as in `shim/gl_opt.c`.

Evidence labels:

- **[M]** measured in standalone benchmarks on this Mac
- **[L]** read passively from a live Phase 8 run another worker made (PID 2853, `--play60-max`, unpaused full view)
- **[P]** old battle profile `hyper_swarm_play60.sample.txt`, taken before instancing
- **[D]** disassembly
- **[E]** estimate

Nothing here has been patched into the game yet.

## 1. Verdict

### What is left, CPU and GPU separately

| | CPU ms/frame | GPU ms/frame (full clock) | Basis |
|---|---:|---:|---|
| **Lossless** | | | |
| W1 Rotate the light textures | **−4.4** (range 2.4–8.4), only on frames without a tick | 0 | [M] simulator matched to [L] |
| W2 One blended bone matrix + better index order | 0 | **−2.1** | [M] real meshes and shaders |
| W3 Glyph uploads through a PBO | hitch only: up to one GPU frame when a new glyph appears | 0 | [M] |
| W4 No MSAA on the window back buffer | ~0 | −0.36 | [M] |
| W5 Batch GUI quads | −1 to −2 | ~0 | [E], count draws first |
| **Visual trade-off (`--play60-max`)** | | | |
| V1 Automatic mesh LOD at 25% triangles | 0 | **−5.0** including W2 | [M] |
| V2 MSAA off in the 3D scene | 0 | −1.2 | [M] |
| V3 3D scene at 75% scale | 0 | −0.9 | [M] |

### How to read it

- **After W1 the frame is limited by engine CPU work**, at roughly 18–19 ms. 60 FPS in the full view needs about 2 ms more from there (W5, or non-GL work).
- **GPU savings do not raise FPS on their own once W1 is in.** They matter for zoomed-in views, for going past ~90 FPS, and for heat. Without W1 they do help, because the stall lasts as long as the GPU does.
- Do not add W2 and V1. V1's figure already includes W2.

### Premises that turned out wrong

- **The game is not rendering at Retina resolution.** The window is created with flags `0x206` (`+0x2483618`), without `ALLOW_HIGHDPI` (`0x2000`), and `system.log` says 2056×1290. macOS upscales that to the panel. The UI is not native-crisp today either. [D]
- **Bloom is already off** in this install (`bloom quality=0`, `gfx_quality=0`, shaders built with `SHADERQUALITY_LOW`).
- **Draw calls are no longer the problem.** Instancing leaves about 16 instanced ship calls per frame. [L]

## 2. Where the battle frame goes

### 2.1 Live numbers [L]

| Quantity | Value |
|---|---|
| p50 / average FPS | 42.0 / 38.7 |
| p50 frame | 23.8 ms |
| GPU utilisation (`ioreg`, 2 Hz, ~25 s) | 59–66%, mean ~61% |
| GPU busy per frame | ~14 ms, at a reduced GPU clock |
| Mesh records per frame | ~8,660; ~6,470 of them drawn instanced |
| Instanced ship calls per frame | ~16 (rigid + skinned) |
| Trail / particle / other uploads per frame | ~104 / ~121 / ~220 |
| Peacetime GPU utilisation, a separate run | ~11% |

The GPU is idle 39% of the time while the game misses 60 FPS. That means the CPU and GPU are partly taking turns.

### 2.2 The stall

`glTexImage2D` on a texture the GPU is still reading waits for that GPU work to finish. Time spent in the call with ~12 ms of GPU work in flight [M]:

| Call | Median wait |
|---|---:|
| `glTexImage2D` 64×64 RGBA8 (engine's light index map) | **10.8 ms** |
| `glTexImage2D` 128×1 RGBA32F (engine's light data map) | **11.3 ms** |
| `glTexSubImage2D`, same texture | 11.4 ms |
| `glTexImage2D(NULL)`, then `glTexSubImage2D` | same stall |
| Rotate 4 textures | **0.01–0.03 ms** |
| `glBufferData` (current orphan path) | 0.003 ms |

The engine does this on every scene render [D]:

```
+0x97388c → +0x17f77b0 → +0x17a0dc8 → +0x179c47c (tiled point lights)
  +0x179cc04 blr [+0x35d2bf0] = +0x29ea964 (data, 64, 64, 4,  *(scene+0x4910))
  +0x179cc28 blr [+0x35d2bf0] = +0x29ea964 (data, 128, 1, 16, *(scene+0x4918))
```

Both textures are bound for every mesh pass by `+0x179ffd8`, so they are always in flight.

### 2.3 Simulated frame

I built a windowed program with the engine's targets (RGBA16F, 2× MSAA, 2056×1290), call order and dumped ship shader. It spins 8 ms of CPU before the upload and 10 ms after.

| | FPS | p50 frame | Upload wait | GPU utilisation |
|---|---:|---:|---:|---:|
| **Live game** [L] | 42.0 | 23.8 ms | not measured | 61% |
| Simulator, stock upload | 41.8 | 23.8 ms | 4.5 ms | 63% |
| Simulator, 4 rotated names | **50.9** | 18.7 ms | 0.03 ms | 76% |

**Caveat.** I chose the 8 + 10 split to match the live frame time, so the match is a calibration, not proof. The old profile supports about 10 ms of non-render work. Other plausible splits gave stalls of 2.4 to 8.4 ms. W0 below settles it in one run.

The stall is absent on frames that run a simulation tick first, because the GPU finishes during the tick. Those frames will not improve.

### 2.4 What the GPU does

Same resolution and formats, GPU kept at full clock. The first rows use a stand-in mesh with the live triangle counts [M]:

| Scene | GPU ms |
|---|---:|
| Clear + MSAA resolve only | 0.68 |
| Live-like battle, ~17M triangles | 10.95 |
| … MSAA off | 9.78 |
| … scene at 75% scale | 10.16 |
| … RGBA8 instead of RGBA16F | 10.63 |
| … skinned hulls at 25% triangles | **3.67** |

**The GPU cost is geometry, not pixels.** Per frame there are about 1,180 Harriers (8,114 triangles each) and about 300 larger skinned hulls (probably Royal Guard, 15,792 triangles), mostly a few dozen pixels long or less. About 6,000 more objects are 1–2.5 pixels wide, but those cost only ~0.2 ms.

## 3. The six angles

### 3.1 Render targets and post-processing [D]

The 3D scene **already has its own framebuffer** and is composited before the GUI.

| Step | Offset | Notes |
|---|---|---|
| Create targets | `+0x179fa20(dev, rts*, w, h, hdr, samples)` | size from `[gfx+0x60/+0x64]` |
| Bind scene target | `+0x17a07ac` | viewport follows the target's size (`+0x29eb448`) |
| Resolve MSAA | `+0x179d8f0` → `+0x29eb298` | one forced commit |
| Half-res downsample | `+0x179db2c` | runs even with bloom off |
| Luminance chain | `+0x179ce38` | only when HDR is on (byte `+0x35b96d8`, default 1) |
| Bloom, lens flare | `+0x179d3a8` | skipped at quality 0 |
| Composite to back buffer | `+0x179ddb0` | samples the scene with Point filtering |
| GUI | `+0x973b24` | drawn into the window back buffer |

- `rts[0]` is the scene: RGBA16F (format `0x15`), depth24/stencil8, 2× MSAA. `rts[1..5]` are half size.
- `glReadPixels` and `glGetTexImage` have no per-frame caller that I found. `glFinish` and `glFlush` are not imported.
- The window back buffer also gets 2× MSAA and 32-bit depth, although it only receives the composite and the GUI.
- The second particle path `+0x25690b4` (one upload and draw per ribbon emitter) has **zero** samples in the battle profile. Not worth a hook.

### 3.2 Driver cost per call [M]

Added CPU cost per draw, using the real ship shader:

| Extra work per draw | µs |
|---|---:|
| Clean draw | 0.14 |
| `glUniform4fv`, changed **or identical** data | +1.6 |
| Re-specify all attributes, same buffer | +0.48 |
| Switch buffer through 4 pointers / through a VAO | +0.33 / +0.45 |
| Rebind the same 4 textures | +1.0 |
| Switch program | +2.6 |

The driver does not filter identical uniforms or texture binds. With only a few hundred draws left, a filter would save well under 1 ms.

What forces a commit:

| Call between draws | Commits | CPU µs |
|---|---:|---:|
| `glBufferSubData` (busy or idle buffer) | 2 | 60–66 |
| MSAA resolve blit | 1 | 69 |
| `glTexImage2D` on a used texture | 1 | 236, plus the wait above |
| `GL_EXT_timer_query` pair | 3 | 78 |
| `glFlush` | 1 | 36 |
| Framebuffer switch with a draw | ~0.1, plus a render pass | 40 |
| `glBufferData`, 5 KB / 256 KB / 1 MB | ~0 | 0.5 / 6.4 / 31 |
| Unsynchronised map (`GL_APPLE_flush_buffer_range`), 256 KB | 0 | 4.8 |

Usage hints (`STREAM`, `STATIC`, `DYNAMIC`) make no useful difference.

### 3.3 Shaders [M]

Real Harrier and Royal Guard meshes, live instance counts, 25 px Harriers:

| Variant | GPU ms | Lit pixels off by more than 8/255 |
|---|---:|---:|
| Stock | 8.00 | – |
| Better index order | 6.70 | 0.0% |
| One blended bone matrix | 6.47 | 0.0% |
| Both | **5.70** | 0.0% |
| Dead varyings removed | 7.88 | 0.0% |
| Trivial fragment shader (lower bound) | 4.50 | – |

- Removing dead varyings does nothing: the driver already strips them.
- Dropping the particle shader's second texture fetch saves 1.4 ms only at an extreme overdraw (3,000 particles of 200 px). At the live cap the gain is unknown and probably small.
- I did not test `lowp`/`mediump`.

### 3.4 Resolution scaling

Technically clean (one hook, section 6), but it saves only ~0.9 ms of GPU in this view. See V3.

### 3.5 What the driver does in Metal [M]

- Command buffers are `AGXG13XFamilyCommandBuffer`. Commits come from `GLDContextRec::flushContext` through `commitAndWaitUntilSubmitted`.
- Presentation goes through `CGLFlushDrawable` → `gldPresentFramebufferData`. **`-[CAMetalLayer nextDrawable]` is never called**, so `maximumDrawableCount`, `displaySyncEnabled` and `allowsNextDrawableTimeout` have nothing to act on.
- The resolve is a full-screen draw that reads the stored MSAA target. There is no GL-side way to turn it into a tile resolve.

## 4. Build order

| Order | Item | Mode | Flag |
|---|---|---|---|
| 1 | W0 Metal profiler | diagnostic | `BS_MTL_PROFILE=1` |
| 2 | W1 Light texture rotation | `--play60` and max | `BS_TEX_ROTATE=1` |
| 3 | W2 Blended matrix, index order | both | `BS_SKIN_BLEND=1`, `BS_INDEX_OPT=1` |
| 4 | V1 Mesh LOD | max only | `BS_MESH_AUTO_LOD=1` |
| 5 | W3 Glyph PBO | both | `BS_GLYPH_PBO=1` |
| 6 | W4 Back-buffer MSAA | both | `BS_BACKBUFFER_MSAA=0` |
| 7 | W5 GUI batching | both | only after counting draws |

## 5. Specs

### W0. Metal profiler

New file `shim/mtl_prof.m`. No game offsets. Overhead was below noise at 239 FPS [M].

1. Create a queue and command buffer from `MTLCreateSystemDefaultDevice()` to discover the real class.
2. For each selector, walk up from that class and swizzle **only the first class that implements it**. Hooking the superclass too caused infinite recursion in my prototype.
3. Hook `commit` and `renderCommandEncoderWithDescriptor:`.

```objc
static void h_commit(id<MTLCommandBuffer> b, SEL s) {
    atomic_fetch_add(&commits, 1);
    [b addCompletedHandler:^(id<MTLCommandBuffer> c) {   /* must be added before commit */
        add_busy_interval(c.GPUStartTime, c.GPUEndTime); /* merge overlaps, under a lock */
    }];
    ((void (*)(id, SEL))orig_commit)(b, s);
}
```

Log per frame, from the present hook (`+0x2531e94`): merged GPU busy ms, utilisation, commits, render passes, time in the present call, and **time inside `+0x29ea964`**.

GPU ms alone misleads, because the GPU lowers its clock when partly idle: the same scene measured 10.3 ms at 100% utilisation and ~14–15 ms at ~61%. Always log utilisation beside it.

**The deciding run:** profiler on, `BS_TEX_ROTATE=0`, battle save. If p50 time in `+0x29ea964` is over 1 ms on frames without a tick, W1 is confirmed.

### W1. Rotate the light textures

| Function | Size | Hash | Prologue |
|---|---|---|---|
| `+0x29ea964` full texture update | `0x90` | `b38689131879de84` | `650400b4 ff0301d1 f65701a9 f44f02a9` |

Entry hook. The first instruction is `cbz x5`; `bs_a64_relocate` has a CBZ path.

Arguments: `x0` device, `x1` data, `w2` width, `w3` height, `w4` bytes per pixel, `x5` texture.

Texture fields: `+0x0` id of the last sampler applied (0 = none), `+0x4` GL name, `+0x18` cube flag, `+0x1c/+0x20/+0x24` internal format, format, type, `+0x34` bytes per pixel.

```c
enum { RING = 4 };
typedef struct { uint32_t sampler_id, name; } tex_head;
typedef struct { tex_head *tex; uint32_t name[RING], cur; } ring;   /* 8 entries */

static void hk_texupdate(void *dev, const void *data, int w, int h, int bpp, tex_head *t) {
    const bool light = (w == 64 && h == 64 && bpp == 4) || (w == 128 && h == 1 && bpp == 16);
    ring *r = t && light ? ring_for(t) : NULL;     /* NULL when the table is full */
    if (r) {
        r->cur = (r->cur + 1) % RING;
        t->name = r->name[r->cur];
        t->sampler_id = 0;                         /* engine re-applies filter and wrap */
    }
    orig(dev, data, w, h, bpp, t);
}
```

`ring_for(t)`:

- **First sight:** keep the engine's name as `name[0]`, generate three more, and set `glTexParameteri(GL_TEXTURE_2D, 0x813d /*MAX_LEVEL*/, 0)` on each. Leave `GL_TEXTURE_2D` unbound afterwards, as the original does.
- **`t->name` is not in the ring** (the engine recreated the texture): delete every ring name **except the last installed one**, which the engine already deleted, then start again.

Why it is safe [D]:

- Both textures are fully re-specified each time, so old contents never matter.
- `+0x179ffd8` re-reads both pointers at every mesh pass, and `+0x29eb13c` always binds by the name at `+0x4`.
- If all four names are busy, the driver waits as it does today. Nothing is corrupted.

Use four names. Two still stalled 1.3 ms at high GPU load [M].

**Check:** weapon and explosion light on hulls looks the same; the ship designer preview works; no GL errors; `BS_TEX_ROTATE=0` restores stock.

### W2. Cheaper skinned vertices

**Blended matrix.** Extend `bs_inst_rewrite` in `shim/mesh_inst.c`. In the skinned `glsl_main`, replace the `for( int i = 0; i < PDXMESH_MAX_INFLUENCE; ++i )` loop:

```glsl
mat4 M_ = GetConstantBufferArrayEntry_matBones(int(v.vBoneIndex.x)) * vWeight.x
        + GetConstantBufferArrayEntry_matBones(int(v.vBoneIndex.y)) * vWeight.y
        + GetConstantBufferArrayEntry_matBones(int(v.vBoneIndex.z)) * vWeight.z
        + GetConstantBufferArrayEntry_matBones(int(v.vBoneIndex.w)) * vWeight.w;
mat3 R_ = mat3(M_);
vSkinnedPosition  = M_ * vPosition;
vSkinnedNormal    = R_ * v.vNormal;
vSkinnedTangent   = R_ * v.vTangent.xyz;
vSkinnedBitangent = cross(vSkinnedNormal, vSkinnedTangent) * v.vTangent.w;
```

- Replace only when the loop text matches exactly. Otherwise keep the current instanced shader.
- Position, normal and tangent are mathematically identical. The bitangent can differ slightly where bones with different rotations or scales blend.
- Tested with 50 rotated and translated bones, not with the game's own animation data.

**Index order.** Run `meshopt_optimizeVertexCache` on each instanced index buffer. It uses the V1 machinery with a ratio of 100%. Triangle order changes, so at 150 px about 0.1% of lit pixels moved by more than 8/255. Visually lossless, not bit-identical.

### V1. Automatic mesh LOD

No game offsets. Insertion point: the `glDrawElementsInstancedARB(mode, count, …, n - 1)` call at `shim/mesh_inst.c:584`.

1. **Key** on (index buffer name, vertex buffer name, `count`). Consider groups with `count` ≥ 4,500 and `n` ≥ 8.
2. **Read back once**, one mesh per frame, with `glGetBufferSubData`. Find the position and normal layout with `glGetVertexAttribiv` / `glGetVertexAttribPointerv`. Time this step; I did not test whether it can stall.
3. **Simplify off the main thread** with `meshopt_simplifyWithAttributes` (normal weight 0.3, `meshopt_SimplifyPermissive`), then optimise the order. Vertices are unchanged, so only a new index buffer is needed.
4. **Draw:** bind the LOD index buffer, draw with its count, rebind the engine's buffer.
5. **Choose a level** by projected error: use the smallest level where `error × diameter_px ≤ 0.5`. Take the largest ship in the group, and add 20% hysteresis.

| Level | Relative error | Largest diameter by that rule | GPU ms at 25 px | Lit pixels off by more than 8/255 |
|---|---:|---:|---:|---:|
| 50% | 0.0032 | 156 px | 4.34 | 3.0% |
| 25% | 0.0100 | 50 px | 3.05 | 8.7% |
| 10% | 0.0213 | 23 px | 2.03 | 22.4% |

At 5× zoom, 25% looked practically the same as stock. My test used placeholder textures, so check with the real ones.

[meshoptimizer](https://github.com/zeux/meshoptimizer) is MIT-licensed. Vendor `simplifier.cpp`, `vcacheoptimizer.cpp`, `allocator.cpp` and the header. The Makefile would need a C++ step.

The engine's bounding sphere for Harriers (r = 37.2) is roughly twice the model's own extent, so this rule errs towards more detail.

### W3. Glyph uploads through a PBO

| Function | Size | Hash | Prologue |
|---|---|---|---|
| `+0x29eaa34` partial texture update | `0xa0` | `e4a730e62dde12ea` | `e70400b4 ff4301d1 f85f01a9 f65702a9` |

Called by the glyph atlas flush `+0x286fc10` when new glyphs appear. It stalls like W1: 9.9 ms with the GPU busy, against 0.03 ms through a PBO [M].

Arguments: `x1` data, `w2` x0, `w3` x1, `w4` y1, `w5` y0, `x7` texture.

1. `bytes = (w3 - w2) * (w4 - w5) * [tex+0x34]`. Fall through to the original if that is ≤ 0 or `[tex+0x34]` is 0.
2. Bind a PBO to `0x88EC` through `[+0x3604710]`, then fill it with `glBufferDataARB` (`[+0x3604718]`, usage `0x88E0`).
3. Call the original with `x1 = 0`, which is now an offset into the PBO.
4. Unbind the PBO.

This fixes hitches, not average FPS. Count the calls first; if they are rare in battle, skip it.

### W4. Back buffer without MSAA

`+0x24834ec` (size `0x2b0`, hash `173df0088a356887`, prologue `ff0302d1 fa6703a9 f85f04a9 f65705a9`) sets the SDL GL attributes.

Hook two `bl +0x261a5c4` sites with `bs_hook_install_call`: `+0x2483608` (`ef5b0694`, attribute 13) and `+0x2483614` (`ec5b0694`, attribute 14). The signature is `int (int attr, int value)`; pass 0 as the value. The hook must be installed before the window is created.

The 3D scene keeps its own MSAA. Compare rotated GUI elements and lines afterwards.

### W5. GUI batching (measure first)

- GUI drawing was 5.6 ms per frame in the old battle profile, 4.7 of it in GL. [P]
- A separate small quad costs 1.7–1.9 µs; merged into one draw, 0.07 µs. [M]
- Those figures imply far more GUI draws than the ~220 uploads. **Count `glDrawArrays` calls under `+0x287d1bc` before designing anything.**

If the count is over ~1,000, merge consecutive draws with identical program, texture, uniforms, scissor and blend, keeping painter order. The approach is in `ideas_astra_ceiling.md` §5.

## 6. Optional scaling knobs

**V2, MSAA.** Use the game's own `multi_sampling` setting. No hook needed.

**V3, scene scale.** Build only if W0 shows a pixel-bound view.

- Entry hook on `+0x179fa20` (size `0x5b0`, hash `fdde110bd2b3066d`, prologue `ff0302d1 fc6f02a9 fa6703a9 f85f04a9`).
- Call the original at full size. Then free `rts[0]` through `[+0x35d2bd8]` and recreate it through `[+0x35d2bc8](dev, w*s, h*s, hdr ? 0x15 : 0xd, 1, samples, file_string)`. Keep the half-size targets as they are.
- The composite samples the scene with Point filtering, so its sampler (`+0x20` mag, `+0x24` min) must become `GL_LINEAR` (`0x2601`).
- The GUI is unaffected.

## 7. Dead ends

| Idea | Why not |
|---|---|
| `CAMetalLayer` tuning | the driver never calls `nextDrawable` |
| VAO caching | no faster than attribute pointers |
| Uniform or bind filtering | too few draws left |
| Unsynchronised map ring for uploads | works with no commits, but saves only ~25% of an upload cost that is already under 1 ms |
| Usage hints | no useful difference |
| Removing dead varyings | the driver already does it |
| RGBA8 scene target | −0.3 ms, and it breaks HDR |
| LOD for 1–2.5 px hulls | their total cost is ~0.2 ms |
| Skipping simulation of thinned trails | trail simulation is only ~0.6 ms; the rest of that 4.1 ms branch is mostly ship graphics |
| Second particle path `+0x25690b4` | zero battle samples |
| `GL_EXT_timer_query` for profiling | adds 3 commits per query |
| Extra `glFlush` to start the GPU earlier | splits the MSAA pass, and W1 removes the reason |

### Harder ideas I considered

- **Own Metal renderer for ships.** Only ~16 ship calls remain, so there is little CPU to win, and sharing targets with GL adds synchronisation. V1 gets the GPU gain for far less.
- **GL on a separate thread.** The engine changes shared state during rendering, and Apple's version of this (`kCGLCEMPEngine`) already lost in our test.
- **Native-resolution UI.** Possible in principle: add `ALLOW_HIGHDPI` and use V3 to hold the 3D scene at today's size. It is a quality feature that costs GPU, and the GUI's point-versus-pixel handling is unexamined.

## 8. How to validate

1. Same save, camera, speed and settings, with no `sample` attached. At least three runs per variant, alternating.
2. **W0 alone**, then **W0 + W1**. Report p50, p95, GPU ms, utilisation, and time in `+0x29ea964`, split into frames with and without a tick.
3. Expect after W1: time in `+0x29ea964` near zero, GPU utilisation up, and p50 FPS up. If the wait simply moves to the present call, the GPU is the limit: go straight to W2 and V1.
4. Take a fresh `sample` after W1. The only battle profile predates instancing, so the split of the remaining ~18 ms of CPU is not known precisely.
5. For W2 and V1, compare fixed-camera captures close up and zoomed out, including cloaked, damaged and dying ships.

### What I could not verify

- The size of the stall inside the running game.
- LOD appearance with real textures and animation.
- Peacetime gain from W1. With an almost empty scene the simulator saved ~0.6 ms per frame.

The benchmark sources are in `/tmp/glmtl/` and will not survive a reboot.
