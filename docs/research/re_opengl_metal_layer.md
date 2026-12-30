# Stellaris OpenGL → Metal layer: reverse-engineering and Phase 3 blueprint

Target: Corona Borealis v4.6.2 (9281), arm64, UUID `7187791D-5227-3B7C-A4D1-E39760ED1DA2`, image base `0x100000000`. All addresses below are unslid vmaddrs.
Host of the measurements: Apple M1 Pro, macOS 27.2, `OpenGL 2.1 Metal - 91.7`.

## TL;DR

1. **The biggest translator stall is one function.** `0x1029e98c4` updates a vertex buffer with `glBufferSubDataARB` at offset 0, with no orphaning. When the buffer is still referenced by the unsubmitted command buffer, Apple commits that command buffer on the spot. Share of main thread: 4.2% (baseline), 8.2% (opus), **44% (turbo)**, 0.7% (phase1). It depends heavily on the scene.
2. **Fix is one line in a shim:** `glBufferDataARB(target, size, NULL, GL_STREAM_DRAW)` before the offset-0 upload. An offscreen microbenchmark on this Mac showed 4–15× faster upload loops at 64 KB (table below).
3. **State is already mostly shadowed.** A redundant-state filter is worth well under 1%.
4. **The live backend is the legacy `gfx_opengl.cpp`** (GL 2.1 + ARB/EXT), not `gfx_opengl_4.cpp`.
5. **In the baseline, 20.8% of the main thread is inside SDL's swap**, almost all of it waiting on vsync (not translator cost).

## 1. Where the samples go

Method: parsed the `sample` call trees, main thread only. "GL total" counts each stack once at its outermost GL/Metal/driver frame.

| Profile | Main-thread samples | Inside GL/driver | `glBufferSubData` | `glDrawArrays` | `glDrawElements` | `…Instanced` | `CGLFlushDrawable` | `glBlitFramebufferEXT` | `glClear` |
|---|---|---|---|---|---|---|---|---|---|
| baseline | 3338 | 891 (26.7%) | 141 | 505 | 1 | 15 | 80 | 50 | 25 |
| phase1 | 4443 | 997 (22.4%) | 31 | 693 | 1 | 24 | 93 | 65 | 17 |
| phase1_5_turbo (with hook dylib) | 4047 | 2782 (68.7%) | **1797** | 313 | 268 | 298 | 22 | 9 | 6 |
| opus_tpt30 | 2699 | 315 (11.7%) | 222 | 63 | 5 | 13 | 4 | 3 | 3 |

Other baseline entries: `glTexImage2D` 12, `glUniform4fv(ARB)` 16, vertex-attrib calls ~16, `glBindBuffer` 7, `glUseProgramObjectARB` 6, `glBindTexture` 3, everything else ≤3.
**Zero samples:** `glFinish`, `glFlush`, `glGetError`, `glMapBuffer*`, `glBufferData`.

Inclusive cost of driver internals (% of main thread; rows overlap):

| Frame | baseline | turbo |
|---|---|---|
| SDL swap `0x1026c587c` (includes vsync wait and flush) | 20.8 | 6.4 |
| `__psynch_cvwait` | 18.4 | 5.9 |
| `GLDContextRec::flushContext` | 5.5 | **39.5** |
| `-[_MTLCommandQueue submitCommandBuffer:]` | 5.2 | **36.4** |
| `gldUpdateDispatch` (validation at draw) | 5.8 | 3.8 |
| `setRenderState` | 4.9 | 5.3 |
| `beginRenderPass` | 1.7 | 9.9 |
| `semaphore_wait_trap` | – | 3.4 |

Baseline stalls inside `flushContext`: 124 samples under `glBufferSubData`, 41 under the framebuffer blit, 20 under present.

The turbo stall chain (705 samples in one stack, more in siblings):

```
0x1029e9944 (stellaris)
  glBufferSubData_Exec
    gldBufferSubData
      GLDContextRec::flushResource
        GLDContextRec::flushContext
          submitCommandBuffer → IOConnectCallMethod → mach_msg2_trap   (556)
```

`semaphore_wait_trap` under `-[_MTLCommandBuffer initWithQueue:…]` (59 samples in the instanced path) is the queue running out of free command buffers. This is probably a side effect of the extra commits.

## 2. Dispatch

### Two kinds of call

- **GL 1.x: direct Mach-O imports** from `OpenGL.framework` through `__stubs` (37 symbols, e.g. `glDrawArrays`, `glDrawElements`, `glBindTexture`, `glEnable`, `glGetError`). `glFinish` and `glFlush` are **not imported**.
- **Everything newer: GLEW**, statically linked.
  - Loader `0x1029f7864` does `dlopen("/System/Library/Frameworks/OpenGL.framework/Versions/Current/OpenGL")` + `dlsym`. It is also inlined about 2,300 times.
  - The `dlopen` handle is cached at `0x103ba11e0`.
  - `glewInit` results land in a pointer table in `__DATA,__common`, roughly `0x103602848`–`0x1036072f8`.

Slots that matter (call: `ldr x8,[slot]; blr x8`):

| Function | Slot | Function | Slot |
|---|---|---|---|
| `glBindBufferARB` | `0x103604710` | `glUseProgramObjectARB` | `0x103604348` |
| `glBufferDataARB` | `0x103604718` | `glUniform4fvARB` | `0x103604318` |
| `glBufferSubDataARB` | `0x103604720` | `glActiveTextureARB` | `0x103603d60` |
| `glDeleteBuffersARB` | `0x103604728` | `glBindFramebufferEXT` | `0x103605728` |
| `glDrawElementsBaseVertex` | `0x103603890` | `glBlitFramebufferEXT` | `0x103605718` |
| `glDrawElementsInstancedARB` | `0x103603c90` | `glVertexAttribDivisorARB` | `0x103603c98` |

The engine also calls its backend through its own function-pointer table (around `0x1035d2af8`), so callers of `0x1029e98c4` do not show up as direct `bl`.

### Interposition

Use `__DATA,__interpose` on the `OpenGL.framework` symbols. It covers both kinds of call. **Verified on this Mac:** an inserted interposer for `glBufferSubDataARB` was hit when a program obtained the pointer with `dlsym` from that framework path. No slot patching and no version-specific offsets are needed. Patching the slots after `glewInit` is the fallback.

### `gfx_opengl_4.cpp` is compiled in but dead here

- `system.log` shows only `gfx_opengl.cpp` and a 2.1 context, and no profile has a sample in the GL4 code (`0x1029f1xxx`–`0x1029f7xxx`).
- It calls GL 4.5 entry points (`glCreateBuffers`, `glNamedBufferStorage`, `glNamedBufferSubData`; e.g. `0x1029f4c68`). macOS stops at GL 4.1, so switching to it is not an optimisation path.

## 3. Bottlenecks in the legacy backend

### 3.1 Buffer uploads (the real problem)

| Function | What it does |
|---|---|
| `0x1029e976c` create VB | `glBufferDataARB(ARRAY, stride*count, data, GL_STATIC_DRAW)`, even for buffers updated later |
| `0x1029e98c4` **update VB** | bind `ARRAY_BUFFER`, then loop over *n* chunks: `glBufferSubDataARB(ARRAY, running_offset, count*stride, ptr)` starting at 0; then disables vertex attribs and sets the dirty byte `dev+0x168` |
| `0x1029e9bcc` / `0x1029e9d00` index buffers | `glBufferDataARB(ELEMENT_ARRAY, …)`: this re-specifies the store, so it already orphans |

`0x1029e98c4` holds the only `glBufferSubDataARB` call site of the legacy backend. The pattern *draw from B, overwrite B at 0, draw again* forces a command-buffer commit per batch. In turbo, almost all of it comes from the batched-geometry builder `0x101b4d468` (caller `0x101b428f8`). I did not identify which visual element that is.

`glMapBufferRange` is never used by this backend.

Microbenchmark (offscreen CGL legacy context, one draw between uploads, 500–1000 iterations; µs per upload):

| Buffer / bytes written | in-flight `SubData` | orphan + `SubData` |
|---|---|---|
| 64 KB / 64 KB | 53–57 | 13–17 |
| 64 KB / 1 KB | 56 | 1.2–1.7 |
| 1 MB / 4 KB | 70 | 12–13 |
| 4 MB / 4 KB | 57 | 31 |
| 4 MB / 4 MB | 178 | 210–219 (worse) |

`STATIC` and `STREAM` usage hints behaved the same. This is a synthetic test, not an in-game result.

### 3.2 Redundant state

| State | Shadowed? | Evidence |
|---|---|---|
| Blend, blend equation, alpha, colour mask | yes, per-field diff | `0x1029e9f94` |
| Depth mask/test/func, stencil | yes | `0x1029ea2d4` |
| Scissor, polygon mode, cull, front face | yes | `0x1029ea568` |
| Program | yes (pointer compare) | `0x1029e96ac` |
| `glUniform4fvARB` | yes: per program, (block pointer, version) | `0x1029e7938`, `0x1029e806c`, `0x1029e8464` |
| Vertex attribs | dirty flag `+0x168`; when set, every attrib is re-specified (pointer + divisor + enable) | `0x1029e7cf0` |
| Sampler params | cached per texture | `0x1029eb13c` |
| `glActiveTextureARB` + `glBindTexture` | **no**: unconditional per slot | `0x1029eb13c`, loop in `0x1029eafb0` |
| VAOs | not used | no `glBindVertexArray` load in legacy code |

Texture rebinds are the only spam found, and they are ≤0.3% in every profile. Clear (`0x1029e76d0`) resets masks and scissor on each call; it is cheap.

`glGetError` is called only in shader compile (`0x1029e8ec0`) and adapter init (`0x1029eb8d8`). **There is nothing to strip per frame.**

### 3.3 Draw calls and instancing

Both styles are present:

- **Instanced:** `0x1029e8464` → `glDrawElementsInstancedARB`, driven by `0x1025696e4` / `0x102569d14`.
- **One call per mesh:** `0x1029e806c` → `glDrawElements` / `glDrawElementsBaseVertex` (16-bit indices), driven by `0x102559380` (the textured-mesh draw; it logs "Attempt to draw textured mesh…").
- **Non-indexed batches:** `0x1029e7938` → `glDrawArrays`. This dominates baseline and phase1 (callers `0x10150469c`, `0x1028bd9f0`).

Sample counts cannot say how many draws or instances there are per frame, or which objects use which path. The profiler below answers that. Merging draws from a shim is **not** safe and is not proposed.

### 3.4 VSync, swap, context

- `settings.txt`: `renderer=2`, `vsync=yes`, `refreshRate=120`, `shadowSize=2048`, `multi_sampling=2`, `maxanisotropy=16`.
- Swap is `0x1026c587c` (matches SDL 2.26.5 `Cocoa_GL_SwapWindow`): a mutex/condition loop waits for the CVDisplayLink interval, then `-[NSOpenGLContext flushBuffer]`. So vsync is SDL's own wait, not a driver swap interval.
- Consequence: interposing `CGLSetParameter` or `setValues:forParameter:` will **not** turn vsync off. SDL is static and exports nothing. Set vsync off in the game settings instead.
- No `CGL*` imports and no `CGLEnable` string: `kCGLCEMPEngine` is never enabled by the game.

### 3.5 MSAA and shadows

- MSAA targets are built with `glRenderbufferStorageMultisampleEXT` (`0x1029eabdc`) and resolved with `glBlitFramebufferEXT` (`0x1029eb298`, 1.5% of baseline main thread, mostly the flush it triggers).
- `gfx/FX/pdxmesh.shader` declares `…Shadow` effects, so meshes have a shadow variant. **Not established:** whether small ships are redrawn in the shadow pass, how often, or what MSAA and shadows cost on the GPU. `sample` sees CPU only. The profiler's per-render-target draw counts will show the shadow pass (2048² target).

## 4. Ranked optimisations

| # | Change | Expected effect | Risk |
|---|---|---|---|
| 1 | Orphan before offset-0 `glBufferSubDataARB` | Upper bound: the `flushContext` time under `SubData`, about 39% of main thread in turbo (1587/4047) and 4% in baseline (124/3338). Real gain will be lower; needs A/B | Low (see below) |
| 2 | VSync off (game settings, no code) | Removes up to ~18% main-thread *wait* in baseline. Whether sim speed improves depends on what that thread blocks; measure days/s | Tearing, more GPU power |
| 3 | A/B `multi_sampling=0` and lower `shadowSize` (settings) | GPU-side, unmeasured | Visual quality |
| 4 | Experiment: `CGLEnable(ctx, kCGLCEMPEngine)` (`BS_GL_MT=1`, off by default) | Could move GL/AGX encode work (the other ~20% of draw cost) off the main thread | Untested here; may crash or add sync. Note that the SDL context and any loader-thread context need care |

The redundant-state filter is deliberately not in this list: well under 1%.

## 5. Phase 3 module: `shim/gl_opt.c`

Link with `-framework OpenGL`, add to the `$(DYLIB)` sources, define `GL_SILENCE_DEPRECATION`. Use the header prototypes: on macOS `GLhandleARB` is a pointer type, not an integer.

### Environment

| Variable | Default | Effect |
|---|---|---|
| `BS_GL_PROFILE=1` | 0 | count and time, pass everything through |
| `BS_GL_OPT=1` | 0 | enable orphaning |
| `BS_GL_ORPHAN=0` | 1 under `OPT` | kill switch |
| `BS_GL_FILTER=1` | 0 | texture-bind filter (measurement only) |
| `BS_GL_MT=1` | 0 | MP engine experiment |

With all unset, each wrapper is one predictable branch and a tail call.

### Entry points to interpose

- **Draw / frame:** `glDrawArrays`, `glDrawElements`, `glDrawElementsBaseVertex`, `glDrawElementsInstancedARB`, `glClear`, `glBlitFramebufferEXT`, `glBindFramebufferEXT`, `CGLFlushDrawable`
- **Buffers:** `glBindBufferARB`, `glBufferDataARB`, `glBufferSubDataARB`, `glDeleteBuffersARB`
- **Program / uniforms:** `glUseProgramObjectARB`, `glUniform4fvARB`, `glUniform4iARB`, `glUniform1i`
- **Attribs:** `glVertexAttribPointerARB`, `glVertexAttribDivisorARB`, `glEnableVertexAttribArrayARB`, `glDisableVertexAttribArrayARB`
- **Textures:** `glActiveTextureARB`, `glBindTexture`, `glTexParameteri`, `glDeleteTextures`
- **State (profile only):** `glEnable`, `glDisable`, `glBlendFunc`, `glBlendFuncSeparate`, `glDepthFunc`, `glDepthMask`, `glColorMask`, `glCullFace`, `glViewport`, `glScissor`
- **Errors:** `glGetError` (count only; never fake a result)

`CGLFlushDrawable` is called by AppKit, not by the game. I only verified interposing for `dlsym`, so log once when it first fires. If it never does, mark frames from the existing render hook.

### Profiler output (`/tmp/blood_stellaris.log`)

Keep counters in thread-local storage. Print per-frame averages every 300 frames (`BS_GL_PROFILE=2`: every frame). Open with `O_APPEND` and write one `write()` per line.

```
[gl] f=12000 draws: arrays=… elements=… basevtx=… instanced=…(inst=…) clears=… blits=…
[gl] subdata: calls=… bytes=… bufsize_max=… off0=… off0_after_draw=… ms=… orphaned=…
[gl] redundant%: prog=… tex=… activetex=… buf=… enable=… blend=… depth=…
[gl] rt: fbo=… vp=2048x2048 draws=… | fbo=… vp=… draws=…
[gl] swap_ms=… geterror=…
```

`off0_after_draw` (offset-0 upload to a buffer drawn from since its last orphan) is the stall predictor. Time only `SubData`, blit and swap with `mach_absolute_time`, to keep overhead low.

### Orphaning rule

```c
// size[name] is recorded from glBufferDataARB; bound[] from glBindBufferARB
static void bs_BufferSubDataARB(GLenum t, GLintptrARB off, GLsizeiptrARB n, const GLvoid *p) {
    if (g_orphan && t == GL_ARRAY_BUFFER_ARB && off == 0 && n > 0) {
        GLsizeiptrARB sz = buf_size(bound_array);          // 0 if unknown
        if (sz >= n && sz <= g_orphan_max)                 // BS_GL_ORPHAN_MAX, default 2 MB
            glBufferDataARB(t, sz, NULL, GL_STREAM_DRAW_ARB);
    }
    glBufferSubDataARB(t, off, n, p);
}
```

Why this is safe for the one call site: it always writes chunks contiguously from 0, and later chunks have `off > 0`, so they are not orphaned.

**Caveat:** orphaning discards the old contents. A draw that reads *past* the newly written range and relies on older data would render garbage. I found no evidence of that, but did not prove it absent. Check visually, and keep `BS_GL_ORPHAN=0` available. Set `g_orphan_max` from the profiler's real buffer sizes.

### State shadow

Keep one shadow per `CGLContextObj` (re-check with `CGLGetCurrentContext`, or interpose `CGLSetCurrentContext`). For the texture filter, track `[unit][target] → name` and invalidate on `glDeleteTextures`. Anything that is not tracked must reset the shadow to "unknown".

## 6. Validation order

1. `BS_GL_PROFILE=1` on the armada benchmark: confirm `off0_after_draw` and `SubData` ms in the heavy scene.
2. `BS_GL_OPT=1`, same save and camera: compare `SubData` ms, frame time, days/s, and take a new `sample`.
3. VSync, MSAA and shadow A/B, one at a time.
4. `BS_GL_MT=1` last.

Keep the camera fixed. The 0.7% to 44% spread across the four profiles shows that the scene dominates the result.
