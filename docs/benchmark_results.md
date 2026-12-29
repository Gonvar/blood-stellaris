# Benchmark results

Apple M1 Pro, macOS 27.2.1, Stellaris `Corona Borealis v4.6.2 (9281)` arm64. All numbers come from real live runs.

## How to read these

- Each row is a single run, not a median. Treat small differences as noise.
- "Sampled" runs had `sample` attached, which slows the game. Do not compare them closely with un-sampled runs.
- `--play60` keeps visuals lossless, but its opinion cache makes the simulation not bit-identical to vanilla.

## Peacetime / late-game, Fastest speed

`2200.04.03_TEST.sav`, `one_year`. Lower time is better. Speedup is against automated vanilla (83.6 s) / manual vanilla (78.0 s).

| Run | `one_year` | Speedup (auto / manual) | FPS (avg / p50) |
|---|---|---|---|
| Manual vanilla | 78.0 s | - / 1.00× | - |
| Automated vanilla (`--probe`) | 83.6 s | 1.00× / - | - |
| Phase 1: mid-tick redraw gate @ 4 Hz ¹ | 51.45 s | 1.62× / 1.52× | - |
| Phase 1.5: `--turbo` (10 Hz outer render) | 46.4 s | 1.80× / 1.68× | - |
| Raw `ticks_per_turn 30` ² | 32.36 s | 2.58× / 2.41× | 6 |
| Phase 2: `--play60`, before Metal VB orphaning | 78.03 s | 1.07× / 1.00× | 28.8 / 26.6 |
| Phase 3: `--play60` ³ | 52.79 s | 1.58× / 1.48× | 42.2 / 51.9 |
| Phase 3 + `BS_GL_ORPHAN_ALL=1 BS_WARP_MIN_N=2` | 42.42 s | 1.97× / 1.84× | 36.3 / 53.2 |
| Phase 4: `--play60`, un-sampled ⁴ | 38.86 s | 2.15× / 2.01× | 43.6 / 53.2 |
| **Phase 6B: `--play60`, un-sampled** ⁵ | **37.96 s** | **2.20× / 2.05×** | **48.0 / 62.1** |

Phase 6B also had 63.2% of frames at 60 FPS or better, a 3.71 ms render tail and 3.90 ms per tick.

1. Taken on a loaded machine; see [opus_perf_roadmap.md](opus_perf_roadmap.md).
2. A proof of the batching model: about 6 FPS, a slideshow.
3. Metal VB orphaning, the 630 MB/tick deep-copy fix, 128-bit `GetOpinion` cache and cursor dedup.
4. Adds A1 chunk-16, A3/A4 memos and the deadline governor.
5. Adds B3 rigid ship instancing and the A2 target memo.

## 3,200+ small ships against Cetana

`hyper_swarm_armada.txt` + `hyper_swarm_clash.txt`, 30 s of live combat. Higher FPS is better. The "× vanilla" column is a ratio of p50 FPS; the last column is the same ratio for average FPS.

| Run | p50 FPS | avg FPS | ms/frame | p50 × vanilla | avg × vanilla |
|---|---|---|---|---|---|
| Vanilla (`--probe`) | 1.2 | 1.5 | 648.9 | 1.0× | 1.0× |
| Phase 3: `--play60` + `ORPHAN_ALL` + `MIN_N=2`, sampled | 10.6 | 8.5 | 117.0 | 8.8× | 5.7× |
| **Phase 6B: `--play60`**, full 14,851-mesh view | **20.8** | **18.5** | 54.1 | **17.3×** | 12.3× |
| **Phase 6B: `--play60-max`**, full 14,851-mesh view ⁶ | **27.8** | **24.0** | 41.7 | **23.2×** | 16.0× |
| **Phase 6B: `--play60-max`** defaults, 9,768-mesh view ⁷ | **43.4** | **37.8** | 26.5 | **36.2×** | 25.2× |

6. `--particle-cap 60 --trail-thin 8 --sim-share 0.25`, stronger than the preset defaults.
7. A smaller view than the vanilla run, so its ratios are **not like-for-like**. Render tail 15.1 ms.

What changed:

- `glBufferSubData` fell from 72.2% of the main thread (vanilla) to 2.0% (Phase 3).
- With `--play60`, instancing drew 3.14M ship meshes in 3,009 instanced calls, with visuals lossless.
- The largest single instanced draw call held 3,630 ships (full-view `--play60-max`).
- `--play60-max` keeps 100% of ship hulls: the LOD only drops turrets (`max-r=1.35`). It also caps particles, thins trails and gives the simulation a share of each frame.

### Remaining ceiling

- About 1.1M draws per 30 s are skinned, animated Cetana Harriers (8,114 triangles each). Instancing skips them (`b3_skip_anim`).
- Combat simulation costs about 11–14 ms per tick across 13,560 ships in the galaxy.

## Verification

| Check | Result |
|---|---|
| Integer sqrt, 21M inputs × 3 register forms | 0 mismatches |
| Sine, 157k inputs against the game's bytes | 0 mismatches |
| NEON modifier scan, 640k lookups | 0 mismatches |
| Target memo, live shadow run, 32.7M hits | 0 mismatches |
| Damage memo, live shadow run, 122.7M hits | 0 mismatches |
| Instancing on all 3 real GLSL 120 ship shaders | 0 of 1,466 pixels differ |
| Instancing in the Phase 6B live runs | 0 GL errors, 0 program fallbacks, 0 layout mismatches |
| `emitter_guard` | removes the particle-queue crash |

The opinion cache is not in this list: it is not bit-identical by design.
