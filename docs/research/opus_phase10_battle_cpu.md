# Phase 10: taking the 3,200-ship battle from 42 to 55–60 FPS

**Verdict: 60 FPS at p50 is within reach, but not a 60 FPS lock.** Lossless work should land at about 55–58 FPS. Two optional items for `--play60-max` should reach the 60 cap with roughly 8% to spare. Averages will stay lower, because daily and monthly ticks still cause long frames.

The main item is a GUI draw recorder. In a standalone test it drew the same picture in **0.6–0.9 ms instead of 4.0 ms**.

Target: Stellaris 4.6.2 (9281) arm64, UUID `7187791D-5227-3B7C-A4D1-E39760ED1DA2`. Offsets are from `__TEXT` = `0x100000000`. Hashes are 64-bit FNV-1a over the whole function, as in `shim/gl_opt.c`. Bytes are in memory order.

| Label | Meaning |
|---|---|
| **[P]** | counted in `phase9_battle_42fps.sample.txt`, 3,044 main-thread samples |
| **[D]** | disassembly or RTTI |
| **[L]** | `/tmp/blood_stellaris.log` |
| **[M]** | measured in a standalone GL program on this Mac |
| **[E]** | estimate |

Nothing here has run inside the game.

## 1. Results at a glance

| # | Item | Preset | Saves per frame [E] | Risk |
|---|---|---|---:|---|
| **G1** | GUI recorder and one shared shader | both | **3.1 ms** | medium |
| **U1** | Scan the galaxy's ships once per tick, not per frame | both | 0.34 ms | low |
| **U3** | Re-check ship entities once per tick, not per frame | both | 0.30 ms | low |
| **U2** | Memo for locator name lookups | both | 0.22 ms | very low |
| **U4** | Update small, distant ships every other frame | max only | 1.0 ms | low, visual |
| **U5** | Turn on the existing `BS_HALF_RATE_FX` | max only | 0.4 ms | low, visual |

"Lossless" for U1 and U3 means the same picture, with a new ship or refit appearing up to one tick (or 100–250 ms) later.

### Corrections to the brief

- **`gui_draws_pf=0.0` is a bug in our counter.** These paths do go through `[+0x35d2a68]`. The shim wraps the slot in its constructor, then renderer init `+0x29cd1c8` overwrites it at `+0x29cd3f0`. The wrapper `+0x29e7938` ends in a tail call to `glDrawArrays`, which is why it is missing from the call stacks.
- **No off-system ships are being updated.** Only ships in the viewed system have graphics objects. What does cover the whole galaxy is a scan for ships that need one (U1).
- **Mid-tick updates cannot simply be skipped.** 468 of the 579 update samples are mid-tick, but so are about 63% of the presented frames (678 of 1,079 [L]). Ships would move at about 17 Hz.

## 2. Where the frame goes

Each sample is counted once, under its deepest matching bucket [P].

| Bucket | Samples | Share |
|---|---:|---:|
| **GUI draw** `+0x973b28` | 782 | 25.7% |
| Simulation | 606 | 19.9% |
| **3D graphics update** `+0x970348` | 579 | 19.0% |
| Particle and entity update `+0x7ac284` | 261 | 8.6% |
| Meshes and particles, drawing `+0x9738fc` | 185 | 6.1% |
| Present | 128 | 4.2% |
| Map icon update `+0x9703f0` | 104 | 3.4% |
| Trails, drawing | 78 | 2.6% |
| Events | 60 | 2.0% |
| Everything else | 261 | 8.6% |

**Converting to milliseconds.** The profiler slows the game to about 25 FPS, so I use its shares only. After it stopped, the game ran at 44.3 FPS (22.6 ms per frame) with about 28% of the time in the simulation [L]. That leaves **about 16.3 ms of non-simulation work per frame**, or 0.0067 ms per sample.

## 3. GUI draw

### 3.1 What is being drawn

RTTI names every function. The mix matches `fleet_map_icon` in `interface/mapicons.gui`: **these are the fleet plates floating over the battle**, about 135 of them with about 15 draws each [E].

| Return address | Class or function | Draws | Samples |
|---|---|---|---:|
| `+0x28886f8` | `CInstantTextObject` → `CBitmapFont` `+0x281d9b8` | fleet power, ship counts | 232 |
| ↳ `+0x281dd6c` | | cached strings | 82 |
| ↳ `+0x281eadc` | `+0x28211f8` | icons inside text; upload and draw each time | 67 |
| ↳ `+0x281f038`, `+0x281f050` | | uncached strings | 46 |
| `+0x28bb280` → `+0x28bde74` | `CSprite` → `+0x28bd9f0` | fleet, class and counter icons, frames | 215 |
| `+0x289dd00` → `+0x289d7c8` | `CProgressbarSprite` → `+0x289d568` | shield, armour and hull bars | 104 |
| `+0x284db54` → `+0x284f9cc` | `CCorneredTileSprite` → `+0x284f7bc` | plate background, 54 vertices | 56 |
| `+0x16692b4` → `+0x166a21c` | `CEmpireFlagSprite` → `+0x1669d18` | empire flag, 4 textures | 55 |
| `+0x28bb2e8` | animated `CSprite` | glow overlays | 21 |
| `+0x287d558` | tree walk | | 65 |
| Other | raster state, misc. | | 34 |

**672 of the 782 samples (86%) are GL calls and the engine's GL wrappers.** The rest is the walk (65) and text layout (34).

There is no pathological explosion. The engine already culls icons (`CMapIconManager::CullIcons`). The problem is that each plate element is a separate draw with its own state, at about 2 µs each.

### 3.2 Options compared

| Option | Result | Verdict |
|---|---|---|
| **A1.** Merge neighbouring draws with equal state | Neighbours in a plate almost never share state | No |
| **A2.** Reorder where nothing overlaps, then merge | Simulated: 1,947 draws → **625–1,741**, worst when plates pile up | No |
| **A3.** One shader for all plate elements, up to 16 textures bound at once | **2,035 → 68 draws**, order unchanged | **Build (G1)** |
| **B.** Cache the GUI in a texture | Icons step at ~17 Hz, and there is no gain while the camera moves | Not needed |
| **C.** Hide overlapped plates | Visible change, unknown gain | No |
| `__interpose` on `glDrawArrays` | Too late: uniforms, textures and buffers were already sent | No |

Measured A3 [M]: 135 plates with random textures at 2056×1290, against a copy of the engine's call sequence.

| | Engine-style | G1 |
|---|---:|---:|
| Draws | 2,035 | 68 |
| CPU | 4.0 ms (1.97 µs per draw) | **0.62–0.91 ms** over several runs |
| CPU + GPU, `glFinish` | 5.27 ms | 1.04 ms |
| Colour difference | – | at most 1/255, on 12 of 2.65 M pixels |

The 4.0 ms agrees with the profile: 672 samples are about 4.5 ms per frame. The `glFinish` row used an earlier wording of the same shader. The test shaders on the engine side were rewritten by hand from the game's `.shader` files. The test source is `/tmp/p10/b/gui2.m`, which will not survive a reboot.

### 3.3 G1 design

New file `shim/gui_batch.c`, flag `BS_GUI_BATCH=1`. Apart from two small vertex-buffer hooks (below), no game code is patched. While the GUI list is being drawn, the engine's function table points at our versions, which record instead of drawing.

**Step 0: fix the counter and measure first.** Install the W5 wrappers from the first call of `gui_list`, not from the constructor. Expect 1,500–2,500 GUI draws per frame. **If it is under 800, stop and skip G1.**

**Bracket.** Reuse the W5 call-site hook at `+0x287d560` (`17ffff97`, `bl +0x287d1bc`). Main thread only. On entry, save the 92 table pointers at `+0x35d29d8`–`+0x35d2cb0` and install ours. On exit, flush, then restore them.

`ctx` is a pointer to the state pointer: `S = *(uint8_t **)ctx`.

| Slot | Function | Arguments after `ctx` | While recording |
|---|---|---|---|
| `a10`, `a18`, `9e8` | getters | – | leave alone |
| `a58` | `+0x29e7910` topology | `w1` | leave alone, writes `S+8` |
| `b50` | `+0x29e9ef4` fill constants | `x1` cb, `x2` data, `w3` floats | leave alone, CPU only |
| `b48` | `+0x29e9ea8` bind constants | `x1` cb, `w2` stages, `w3` slot | leave alone, CPU only |
| `ad0` | `+0x29e96ac` program | `x1` | record |
| `b08` | `+0x29e99c0` vertex buffers | `w1` n, `x2` vb[], `w3` first, `x4` offsets, `x5` strides | record |
| `be8` | `+0x29eafb0` textures | `w1` n, `x2` tex[], `w3` stages, `w4` first, `x5` samplers[] | record |
| `b68` | `+0x29e9f94` blend | `x1` | record |
| `ba8` | `+0x29ea568` raster | `x1` | record |
| `b88` | `+0x29ea2d4` depth | `x1` | record |
| `c40` | `+0x29eb4e8` scissor | `x1` = int l, t, r, b | record |
| `af8`, `b00` | `+0x29e9874`, `+0x29e98c4` upload | – | leave alone, `bs_gl_vbup` handles it (below) |
| `a68` | `+0x29e7938` draw | `w1` count (≤ 0 = whole buffer), `w2` first | **append to the batch** |
| **all others** | – | – | flush, apply recorded state, call the original |

The last row needs one small assembly stub per slot that saves `x0`–`x8`, `q0`–`q7` and `x30`. Every wrapper must first test `pthread_main_np()` and forward untouched from other threads.

**Engine structures [D]**

| Object | Fields |
|---|---|
| `S` | `+0x08` GL mode, `+0x64` vertex count, `+0x70` program, `+0xc8 + 16·i` {int vec4 count, cb*}, `+0x128` vb[4], `+0x168` byte "vertex layout dirty" |
| Constant buffer | `+0x0` floats, `+0x8` data*, `+0x10` version |
| Vertex buffer | `+0x0` stride, `+0x4` capacity, `+0x8` GL name |
| Program | `+0x0` GL name, `+0x10` attributes (0x28 each, location at `+0xc`), `+0x18` attribute count |
| Texture | `+0x0` last sampler id, `+0x4` GL name |
| Sampler | `+0x0` id, `+0x4` **texture unit** (used by `be8` instead of its index), `+0x8` LOD bias |
| Raster state | `+0xc` byte: **scissor on**, `+0xd` byte: culling on |

**CPU copies of vertex buffers.** The batcher needs the vertices, and reading them back from GL could stall.

| Hook | Site | Action |
|---|---|---|
| Create | entry `+0x29e976c`: `x1` data, `w2` count, `w3` stride, returns vb | copy if data ≠ NULL and size ≤ 4 KB |
| Upload | inside the existing `bs_gl_vbup` | copy if stride is 24, then upload as today. **Do not add a second hook here** |
| Destroy | entry `+0x29e9824`: `x0` vb, may be NULL | drop the copy |

**One exception:** the shared text buffer `*(vb **)(base + 0x3602050)`. While recording on the main thread, only copy it and mark it stale, because its uploads are part of the cost being removed. Upload the copy before any unsupported draw that uses it, and once at the end of the list.

Use a mutex-protected map keyed by vb pointer. A buffer with no copy makes its draw unsupported. Install these from the constructor, before any GUI buffer exists.

| Vertex type | Stride | Layout |
|---|---:|---|
| Sprite, bar, tile, flag | 20 | float3 position, float2 uv |
| Text | 24 | float3 position, float2 uv, ubyte4 colour (normalised) |

**Recognising programs.** Once per program, read both sources with `glGetAttachedShaders` and `glGetShaderSource`, as `mesh_inst.c` does. Take the body of `glsl_main` from `{` to its matching `}`, delete all whitespace, and hash it. The engine copies these bodies verbatim; I confirmed that on dumped mesh shaders.

| Kind | Shader file | Vertex body | Fragment body |
|---|---|---|---|
| 0 sprite, tile | `buttonstate`, Up | `0x8282a7fd2258877e` | `0xb5e5007fc478cdb3` |
| 0 text | `text`, Text | `0x49fcde6e1c6c85f2` | `0xaade23ff4bd42853` |
| 1 bar | `progress_startend`, Texture | `0x187c5f764d50f7fd` | `0x5013b18e7281a1fe` |
| 2 flag | `flag_sprite`, Up | `0xa70ff1be41321565` | `0x5da7d89a65a9fd10` |

Reject a program if either source has `#define ANIMATED` or `#define MASKING`. Log every unknown program once with its hash. `buttonstate` is the built-in default for sprites and tiles [D], and `mapicons.gfx` names the bar and flag shaders. That plates normally use the *Up* state is my inference, so confirm this table from the first run's log. Hovered, pressed, disabled and animated elements stay on the original path.

**Building vertices.** `C` is constant slot 0. For text, use slot 1 (matrix and colour) and slot 0 (colour add).

| Output (vec4) | Sprite, tile | Text | Bar | Flag |
|---|---|---|---|---|
| `p` | `C[0]·x + C[1]·y + C[2]·z + C[3]` | same, from slot 1 | same | same |
| `t.xy` | `uv + C[5].xy` | `uv` | `uv.x, -uv.y` | `uv + C[5].xy` |
| `t.zw` | – | – | – | `clamp(uv × 1000, 0, 1)` |
| `k` | `C[4]` | vertex colour × slot 1 `[4]` | `C[4]` | `C[4]` |
| `m` | 0, unit, 0, **0** | 0, unit, 0, **add** | 1, unit0, unit1, `C[6].x` | 2, frame, mask, design |

- Expand triangle strips to triangles. Keep submission order.
- Bars: unsupported if `C[5]` is not (1,1,1,1). Text: unsupported if the three add components differ.
- Flag designs go into `F`, 8 vec4 each, deduplicated: `[0]` symbol unit, background unit; `[1]` `C[6].zw`, `C[11].xy`; `[2..4]` `C[7..9]`; `[5]` `C[11].zw`, `C[12].xy`; `[6]` `C[12].zw`, `C[13].xy`.

**Flush when** 16 units or 9 flag designs are full, blend factors or depth state change, or an unsupported call arrives.

- **Blend:** compare enable, source, destination and RGB equation only. Text also sets the alpha equation to MAX, but nothing in the GUI blends against destination alpha.
- **Scissor:** it only counts when the raster state's `+0xc` byte is set. If the item's bounds are fully inside, ignore it. If fully outside, drop the item. If it cuts the item, flush and draw it with the real scissor. Convert bounds to `c40`'s coordinates (pixels, y down).
- **Raster:** flush if anything except `+0xc` changes. Draw batches with the GUI's own unscissored state, `*(void **)(gui + 0xa0)`, where `gui` is the first argument of `gui_list`.

**Flush procedure**

1. Disable the attributes of the program at `S+0x70` (a loop like `+0x29e96dc`).
2. Apply recorded blend, raster, depth and scissor through the **original** functions, so the engine's cache stays right.
3. `glUseProgram` on ours. Bind each texture with `+0x29eb13c(w0 unit, x1 tex, x2 sampler, w3 = *(uint32_t *)(S+0xa8) > 1)`. Bind any valid 2D texture to unused units, or the driver warns.
4. Upload to one of 4 rotating buffers with `glBufferData(GL_STREAM_DRAW)`. Set 4 float attributes with **divisor 0**. Draw `GL_TRIANGLES`.
5. Disable our attributes, `glUseProgram` back to the program at `S+0x70`, set `S+0x168 = 1`.

**Unsupported draw:** flush, apply all recorded state through the originals, then call the original draw. At the end of the list, also apply the last recorded state.

If the same texture appears with two different samplers in one batch, flush: sampler settings live in the texture object.

### 3.4 Shader (tested as written)

```glsl
#version 120
attribute vec4 p, t, k, m;
varying vec4 T, K, M;
void main() { gl_Position = p; T = t; K = k; M = m; }
```

```glsl
#version 120
uniform sampler2D S[16];
uniform vec4 F[72];             /* 9 flag designs, 8 vec4 each */
varying vec4 T, K, M;

vec4 X(float u, vec2 a) {
    if (u < 7.5) {
        if (u < 3.5) {
            if (u < 1.5) { if (u < 0.5) return texture2D(S[0], a); return texture2D(S[1], a); }
            if (u < 2.5) return texture2D(S[2], a);
            return texture2D(S[3], a);
        }
        if (u < 5.5) { if (u < 4.5) return texture2D(S[4], a); return texture2D(S[5], a); }
        if (u < 6.5) return texture2D(S[6], a);
        return texture2D(S[7], a);
    }
    if (u < 11.5) {
        if (u < 9.5) { if (u < 8.5) return texture2D(S[8], a); return texture2D(S[9], a); }
        if (u < 10.5) return texture2D(S[10], a);
        return texture2D(S[11], a);
    }
    if (u < 13.5) { if (u < 12.5) return texture2D(S[12], a); return texture2D(S[13], a); }
    if (u < 14.5) return texture2D(S[14], a);
    return texture2D(S[15], a);
}

void main() {
    if (M.x < 0.5) {                            /* sprite, tile, text */
        vec4 c = X(M.y, T.xy);
        c.rgb += M.w;                           /* text colour add; 0 for sprites */
        gl_FragColor = c * K;
        return;
    }
    if (M.x < 1.5) {                            /* progress_startend, Texture */
        vec2 v = T.xy, a = v;
        a.y /= 3.0; a.y += 1.0 / 3.0;
        vec2 b = a; b.y += 1.0 / 3.0;
        vec2 e = b; e.y += 1.0 / 3.0; e.x += 1.0 - M.w;
        if (v.x <= M.w) {
            vec4 q = X(M.y, a), mid = X(M.y, b), z = X(M.y, e);
            vec4 c = mix(mid, q, q.a);
            c = mix(c, z, z.a);
            c.a = mid.a;
            gl_FragColor = c * K;
        } else gl_FragColor = X(M.z, v);        /* second colour is (1,1,1,1) */
        return;
    }
    int d = int(M.w + 0.5) * 8;                 /* flag_sprite, Up */
    vec2 v = T.xy, f = T.zw;
    vec4 g = X(F[d].y, (f - F[d + 5].xy) / F[d + 5].zw);
    vec4 c = vec4(0.0, 0.0, 0.0, 1.0);
    c += F[d + 2] * g.r; c += F[d + 3] * g.g; c += F[d + 4] * g.b;
    c = clamp(c, 0.0, 1.0);
    vec2 u = (f - F[d + 1].xy) / F[d + 1].zw;
    if (u.x >= 0.0 && u.x <= 1.0 && u.y >= 0.0 && u.y <= 1.0) {
        vec4 y = X(F[d].x, u);
        c.rgb = mix(c.rgb, y.rgb, y.a);
    }
    c.a = clamp(c.a, 0.0, 1.0);
    c.a *= X(M.z, (f - F[d + 6].xy) / F[d + 6].zw).a;
    vec4 r = X(M.y, v) * K;
    c.rgb = mix(c.rgb * c.a, r.rgb, r.a);
    c.a = max(c.a, r.a);
    gl_FragColor = c;
}
```

## 4. 3D graphics update

### 4.1 What each function does

Names are mine except where RTTI gives them.

| Offset | Role | Samples |
|---|---|---:|
| `+0x17f74f8` | Update the viewed scene. Called at `+0x970344` | 579 |
| `+0x1b41e88` | Ship graphics manager: galaxy scan, then every ship, then its trail | 579 |
| ↳ `+0x1b42014`–`+0x1b420b0` | **Scan of every ship in the galaxy** for ones needing graphics | **82** |
| ↳ `+0x1b3cbbc` | Update one ship | 429 |
| &nbsp;&nbsp;↳ `+0x1b3aa1c` (returns to `+0x1b3d020`) | State, position, turrets | 378 |
| &nbsp;&nbsp;&nbsp;&nbsp;↳ `+0x1b3aec4` (returns to `+0x1b3abb0`) | **Make sure hull and turret entities exist** | 81 |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;↳ `+0x1ac469c` (contains `+0x1ac4864`) | The same, per weapon | 77 |
| &nbsp;&nbsp;&nbsp;&nbsp;↳ `+0x1b3b384` (returns to `+0x1b3abcc`) | Move the ship and aim turrets | 232 |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;↳ `+0x1ac4ad4` (contains `+0x1ac4be0`) | Aim every turret, spawn muzzle flashes | 138 |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;↳ `+0x14109a8` (contains `+0x1410bc0`) | Set the transform, recursively over attachments | 73 |
| ↳ `+0x1b4cf30` | Trail update | 49 |
| &nbsp;&nbsp;↳ `+0x2563544` | **Find a locator by name with `strcmp`** | 33–39 |

### 4.2 Why it is slow

There is no single hot loop. The time is spread over cache misses while chasing ship → design → weapon → target for every weapon, every frame. One load alone (`+0x201a7c`) has 20 samples. So the fix is to do less of it.

**Do not parallelise it.** `+0x14109a8` updates a shared spatial index, effects spawn from shared pools, and removals go to a shared list.

### 4.3 U1: scan once per tick (`BS_GFX_SCAN_TICK=1`)

Replace one instruction at `+0x1b42014` with a `bl` to a thunk:

```
+1b42010  090140f9  ldr   x9, [x8]           ; game state
+1b42014  282583b9  ldrsw x8, [x9, #0x324]   ; ship count   <- replace
+1b42018  e80e0034  cbz   w8, +1b421f4       ; existing skip path
```

```asm
_bs_gfx_scan_thunk:
    stp  x29, x30, [sp, #-32]!
    mov  x29, sp
    str  x9, [sp, #16]
    mov  x0, x19                 // viewed system
    mov  x1, x9                  // game state
    bl   _bs_gfx_scan_count      // returns the count, or 0 to skip
    sxtw x8, w0
    ldr  x9, [sp, #16]
    ldp  x29, x30, [sp], #32
    ret
```

- `bs_gfx_scan_count` returns 0 only if (system pointer, `[gs+0x318]`, count, `bs_sim_tick`) match the last scan **and** it was under 100 ms ago. Otherwise it stores them and returns the real count.
- **Safe because** 0 takes the engine's own empty-list path, which restores the byte at `+0x35f8200`. `x30` is already saved by the function. Only `x8` and `x9` are live.
- Needs a small new helper beside `bs_hook_install_call`: check the expected word, then write the `bl` through the same veneer.
- Verify function `+0x1b41e88`, which contains the site.

### 4.4 U2: locator memo (`BS_LOCATOR_MEMO=1`)

Entry hook on `+0x2563544(mesh x0, name x1, int *bone x2, int *locator x3)`, returning `w0`. Names are 0x70-byte `std::string` records at `[mesh+0xf0]`, count at `[mesh+0xfc]`.

```c
/* thread-local, direct-mapped, 1024 entries */
typedef struct { const void *mesh, *names, *key; int32_t count, idx; } ent;

static uint32_t hk(uint8_t *mesh, const char *name, int32_t *bone, int32_t *loc) {
    const uint8_t *names = *(const uint8_t **)(mesh + 0xf0);
    const int32_t count = *(int32_t *)(mesh + 0xfc);
    ent *e = slot(mesh, name);
    if (e->mesh == mesh && e->names == names && e->key == name && e->count == count &&
        !strcmp(string_at(names + 0x70 * e->idx), name)) {
        *bone = -1; *loc = e->idx;
        return 1;
    }
    const uint32_t r = orig(mesh, name, bone, loc);
    if (r && *loc >= 0) *e = (ent){ mesh, names, name, count, *loc };
    return r;
}
```

- Only locator hits are cached, and each hit is confirmed with one `strcmp`.
- `string_at`: if the signed byte at `+0x17` is negative, the text is at `*(char **)p`; otherwise it is inline at `p`.

### 4.5 U3: entity check once per tick (`BS_ENTITY_ENSURE_TICK=1`)

Call-site hook at `+0x1b3abac` (`c6000094`, `bl +0x1b3aec4`): `x0` gfx, `x1` ship, `x2` fleet, `w3` = 2. It is the only caller, and it ignores the result.

```c
int i = clamp(*(int *)(g + 0x38), 0, *(int *)(g + 0x54) - 1);   /* 0 when negative */
uint8_t *sec = *(uint8_t **)(g + 0x48) + i * 0x28;
void *entity = *(void **)(sec + 8);
key = { *(uint32_t *)(g + 0x1c) /* ship id */, i, entity, bs_sim_tick };
```

Skip when the key matches the last run for that ship, `entity` is not NULL, the byte at `g+0xa8` is 0, and the last run was under 250 ms ago. Store entries in a hash table keyed by ship id. Read the key **again after** the original runs, since it may create the entity.

**Safe because** with an existing entity the function only rewrites values it already set: an animation flag (`entity+0x13b`), and each weapon's attach entity and locator name. The 250 ms limit covers changes made while paused.

### 4.6 U4: distant ships at half rate (`BS_SHIP_HALF_RATE=1`, `--play60-max` only)

Two call-site hooks:

| Site | Bytes | Callee | Purpose |
|---|---|---|---|
| `+0x970344` | `6d1c3a94` | `+0x17f74f8(x0 scene, s0, s1)` | count frames, remember the last two `s0`, `s1` |
| `+0x1b42268` | `55eaff97` | `+0x1b3cbbc(x0 gfx, x1, x2, s0, s1)` → `w0` | the skip |

**The two floats swap places on the way down:** `s0` here is the outer `s1`, and the reverse.

```c
static uint32_t hk_ship(uint8_t *g, void *list, void *system, float a, float b) {
    if (!eligible(g)) return orig(g, list, system, a, b);
    if ((*(uint32_t *)(g + 0x1c) ^ F.frame) & 1) return 1;       /* 1 = keep this ship */
    return orig(g, list, system, a + F.prev_s1, b + F.prev_s0);
}
```

`eligible` needs all of these:

| Check | Meaning |
|---|---|
| `[g+0x1e8] == 0`, byte `[g+0x1ec] == 0` | no special state |
| byte `[g+0x20] == 0`, byte `[g+0xa8] == 0` | not being placed for the first time |
| byte `[g+0x21] == 0` | no death animation |
| int `[g+0x1b4] == 0` | no attached effects |
| entity exists (as in U3), seen for at least 2 frames | initialised |
| projected radius under 5 px | small on screen |

- Projected radius = `px_per_ratio × R / distance`. Position is float3 at `g+0x118`. The camera is at `*(uint8_t **)(base + 0x35f81e0) + 0x208`, with its position at `+0x180`; `px_per_ratio` is already computed in `mesh_opt.c`.
- `R` = float `[g+0x228]` × float `[*(void **)entity + 0x1a0]`. If either is 0, the ship is not eligible.
- **Why skipping is safe:** nothing is freed or queued by a skip. The entity keeps last frame's transform. The caller looks the ship up again by id, with a null-object fallback, and still updates its trail. This is unlike the emitter bug, where a queue kept a pointer to a freed object.
- Not proven: that no other code hides ship entities every frame. **Flicker in the first test would mean it does.**

### 4.7 U5: half-rate particles

Set `halffx="${BS_HALF_RATE_FX:-1}"` in the `--play60-max` block. It is already implemented and halves the 128 samples under `+0x2484170`. Its 15/16 ms thresholds keep it active at 60 FPS (16.7 ms).

## 5. Other chunks over 3%

| Chunk | Share | Worth doing? |
|---|---:|---|
| Particle simulation `+0x2484170` | 4.2% | Yes, U5 |
| Present `+0x973c5c` | 4.2% | No: 82 of 128 samples are the system call that submits the frame |
| Target building `+0x7c84a0` | 3.8% | Later: already memoised |
| Map icon update `+0x9703f0` | 3.4% | No: spread thin, and skipping it leaves stale icons |
| Fleet combat `+0x7c84ac` | 3.3% | Later: 61 of 101 samples are under `+0xd9a0d0` |
| Entity culling walk `+0x2484144` | 2.9% | No: it feeds the draw lists |

Simulation cost now matters less for FPS than for game speed, because the governor gives it a fixed 30% share.

## 6. FPS projection

With `--sim-share 0.30`, a frame can use at most 70% of its time on everything else: `FPS = 700 / non-simulation ms`, capped at 60. So 60 FPS needs **11.7 ms or less**; today it is about 16.3 ms.

| Step | Non-sim ms | FPS |
|---|---:|---:|
| Today | 16.3 | 43 (42 measured) |
| + G1 | 13.2 | 53 |
| + U1, U2, U3 | 12.3 | **57** |
| + U4, U5 | 10.9 | 64, **capped at 60** |

| Expectation | p50 | Average |
|---|---:|---:|
| Lossless items added to today's `--play60-max` | 55–58 | ~50 |
| All items | 58–60 | ~52–55 |

- **Not a lock.** Daily ticks average 48 ms and monthly ones 139 ms [L]. The 1% low will barely move.
- **The GPU should cope:** 11.0 ms busy per frame, at a clock already lowered by 58% idle time.
- **Plain `--play60` will be lower than this table.** It has no sim share, particle cap or trail thinning.
- **Largest uncertainty: G1.** The draw count is inferred from sample shares, not counted. If G1 saves only 2 ms, lossless lands near 52 FPS and everything together near 58.

## 7. Build order

1. **Counter fix (G1, step 0) and U5.** Small, and it decides whether G1 goes ahead.
2. **U1, U2, U3.** Independent of each other.
3. **G1.** First only record and log: draws, batches, unknown programs, unsupported calls. Then draw.
4. **U4.**

### Acceptance checks

| Item | Check |
|---|---|
| All | 3 runs each way, same save and camera, no profiler. Report p50, average, p95 |
| G1 unit test | In `test_gl.c`: draw each kind with the engine's shader and with ours. Fail if any channel differs by more than 1 |
| G1 in game | Compare paused screenshots with the flag on and off: fleet plates, outliner, tooltips, top bar, a scrolled list, a hovered button, the galaxy map |
| G1 stats | Under 150 draws per frame in battle, unsupported under 5%, no GL errors |
| U1 | Ships jumping in appear within about 100 ms; switching systems shows every ship at once |
| U2 | Shadow mode: 0 mismatches in 1 million calls |
| U3 | Refit a ship while paused; the new hull appears |
| U4 | Look for flicker, stutter when zooming, and ships frozen after a battle |
| Final | New `sample`: GUI draw under 11%, 3D update under 10% |

## 8. Verified hashes

| Function | Offset | Size | FNV-1a | First 16 bytes |
|---|---|---:|---|---|
| GUI list draw | `+0x287d1bc` | `0x274` | `d562f35923020233` | `ff0303d1 e923056d fc6f06a9 fa6707a9` |
| Table setup | `+0x29cd1c8` | `0xa24` | `974892e3acbc0828` | `08781f12 1f090071 c1500054 c80000b0` |
| Draw arrays | `+0x29e7938` | `0x3b8` | `0b89ec3fe92cbb7f` | `ff8305d1 f65713a9 f44f14a9 fd7b15a9` |
| Program | `+0x29e96ac` | `0xb4` | `d45fe2bf4b5110c8` | `f85fbca9 f65701a9 f44f02a9 fd7b03a9` |
| VB create | `+0x29e976c` | `0xb8` | `24feee16ccddbf66` | `f85fbca9 f65701a9 f44f02a9 fd7b03a9` |
| VB destroy | `+0x29e9824` | `0x50` | `5a449a6512260d56` | `600200b4 f44fbea9 fd7b01a9 fd430091` |
| VB upload (already hooked) | `+0x29e98c4` | `0xfc` | `21703248067104f8` | `fa67bba9 f85f01a9 f65702a9 f44f03a9` |
| VB bind | `+0x29e99c0` | `0x200` | `91ef9131464cf2ca` | `ff8306d1 fc6f14a9 fa6715a9 f85f16a9` |
| Constants bind | `+0x29e9ea8` | `0x4c` | `a616bdd21fc999ef` | `080040f9 bf040031 40010054 a90c0011` |
| Constants fill | `+0x29e9ef4` | `0x4c` | `ea8bfd5baf307efa` | `410200b4 f44fbea9 fd7b01a9 fd430091` |
| Blend | `+0x29e9f94` | `0x260` | `ea53fdeaf19f9e48` | `f657bda9 f44f01a9 fd7b02a9 fd830091` |
| Depth | `+0x29ea2d4` | `0x1cc` | `2dcb2dcfb1789ec4` | `f657bda9 f44f01a9 fd7b02a9 fd830091` |
| Raster | `+0x29ea568` | `0x180` | `1a75738de7ed7f31` | `f657bda9 f44f01a9 fd7b02a9 fd830091` |
| Textures | `+0x29eafb0` | `0x18c` | `29b6d6cc4fa3f345` | `ffc301d1 fc6f01a9 fa6702a9 f85f03a9` |
| Bind one texture | `+0x29eb13c` | `0x104` | `8ac591181fdb996d` | `f657bda9 f44f01a9 fd7b02a9 fd830091` |
| Scissor | `+0x29eb4e8` | `0x30` | `225b1f7e022c0678` | `080040f9 29284129 202c4029 2901004b` |
| Scene update | `+0x17f74f8` | `0x22c` | `4f2778fc46fa6910` | `ffc303d1 e9230a6d f85f0ba9 f6570ca9` |
| Ship graphics manager | `+0x1b41e88` | `0x544` | `67698c3493dacdfe` | `eb2bb86d e923016d fc6f02a9 fa6703a9` |
| Ship update | `+0x1b3cbbc` | `0x77c` | `3bc5fe94b16d0497` | `ff8305d1 ef3b0c6d ed330d6d eb2b0e6d` |
| Ship state, position, turrets | `+0x1b3aa1c` | `0x438` | `2258212770d70b97` | `ff0303d1 e923076d f85f08a9 f65709a9` |
| Entity check | `+0x1b3aec4` | `0x4c0` | `ca3a928a6b9b79dd` | `ff8303d1 e923076d fc6f08a9 fa6709a9` |
| Move and aim | `+0x1b3b384` | `0x47c` | `2d2a237e1d30e488` | `ff4303d1 eb2b066d e923076d fa6708a9` |
| Aim one turret | `+0x1ac30b0` | `0x9f4` | `f6761ce59a5cff6d` | `ff8304d1 eb2b0a6d e9230b6d fc6f0ca9` |
| Set transform | `+0x14109a8` | `0x230` | `12bd5cef2cc7ff97` | `ff8302d1 f44f08a9 fd7b09a9 fd430291` |
| Locator lookup | `+0x2563544` | `0xcc` | `a8724deb36fec7e0` | `fa67bba9 f85f01a9 f65702a9 f44f03a9` |

`+0x29e9824` starts with `cbz`, which `bs_a64_relocate` already handles (as for W1). The other entry-hook targets, `+0x29e976c` and `+0x2563544`, have nothing PC-relative in the 16 patched bytes.
