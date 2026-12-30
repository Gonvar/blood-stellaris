# Benchmark results

Official report for commit `7d15767`: medians of 3 alternating runs per configuration, from real live games.

## Method

| | |
|---|---|
| Machine | Apple M1 Pro (8P + 2E), macOS 27.2.1, 120 Hz display |
| Game | Stellaris `Corona Borealis v4.6.2 (9281)`, arm64 |
| Profiler | None attached (un-sampled) |
| Order | 3 repetitions per configuration, alternating (vanilla, patched, vanilla, …) |
| Vanilla | `--mode probe`: the shim counts and passes every call through |
| Peacetime | Late-game save `2200.04.03_TEST`, `observe;one_year`, Fastest speed, autosaves on |
| Battle | Same save plus `hyper_swarm_armada.txt` and `hyper_swarm_clash.txt` (3,200+ small ships against Cetana), 30 s of unpaused live combat |

The patched battle runs all peaked at `max_recs=14,851` queued meshes, so they drew the same full view. Vanilla runs have no mesh counter; they use the same scripts and camera.

`1% low` is the reciprocal of the mean of the slowest 1% of frames. `p99` is the 99th percentile frame time. Judder frames are counted against the display refresh.

## Peacetime late game, `one_year`

### Medians (min – max)

| Metric | Vanilla | `--play60` | Change | `--play60 --vblank-pace` (n=1) |
|---|---|---|---|---|
| `one_year` | 84.42 s (83.56–85.42) | **35.32 s** (35.14–39.11) | **2.39× faster** | 34.94 s (2.42×) |
| avg FPS | 31.6 (31.2–31.7) | **63.6** (63.1–64.1) | 2.01× | 54.8 |
| p50 FPS | 39.9 (39.9–40.0) | **58.4** (58.3–59.0) | 1.46× | 54.0 |
| 1% low FPS | 14.8 (14.4–15.4) | **32.2** (29.2–32.4) | 2.18× | 28.5 |
| p99 frame | 58.75 ms (58.68–59.79) | **25.53 ms** (25.43–26.63) | 2.30× lower | 28.35 ms |
| Frames > 50 ms | 493 (490–519) | **1** (1–2) | 493× fewer | 1 |

### Per run

| Run | `one_year` | avg | p50 | 1% low | p99 | ≥ 60 FPS | > 25 ms | > 50 ms | Judder |
|---|---|---|---|---|---|---|---|---|---|
| Vanilla 1 | 84.42 s | 31.6 | 39.9 | 15.4 | 58.68 ms | 33.2% | 1416 | 493 | 735 / 2679 |
| Vanilla 2 | 85.42 s | 31.7 | 40.0 | 14.4 | 59.79 ms | 33.7% | 1423 | 519 | 865 / 2736 |
| Vanilla 3 | 83.56 s | 31.2 | 39.9 | 14.8 | 58.75 ms | 33.1% | 1433 | 490 | 721 / 2617 |
| `--play60` 1 | 35.14 s | 63.6 | 58.3 | 32.4 | 25.53 ms | 49.5% | 31 | 1 | 1376 / 2215 |
| `--play60` 2 | 39.11 s | 63.1 | 58.4 | 29.2 | 26.63 ms | 49.7% | 70 | 2 | 1527 / 2430 |
| `--play60` 3 | 35.32 s | 64.1 | 59.0 | 32.2 | 25.43 ms | 50.0% | 36 | 1 | 1350 / 2226 |
| `--play60 --vblank-pace` | 34.94 s | 54.8 | 54.0 | 28.5 | 28.35 ms | 30.8% | 74 | 1 | 774 / 1948 |

`--vblank-pace` trades average FPS for an even cadence: 774 judder frames against a `--play60` median of 1,376. It was run once.

## 3,200+ ship battle against Cetana

### Medians (min – max)

| Metric | Vanilla | `--play60` | `--play60-max` |
|---|---|---|---|
| avg FPS | 1.5 (1.4–1.5) | **32.4** (30.8–33.0), 21.6× | **43.4** (43.3–44.0), 28.9× |
| p50 FPS | 1.0 (1.0–1.0) | **37.0** (35.0–37.9), 37.0× | **42.7** (42.2–42.8), 42.7× |
| 1% low FPS | 0.6 (0.6–0.7) | **4.0** (3.7–4.0), 6.7× | **6.0** (5.7–6.3), 10.0× |
| Average frame | 671.9 ms | 30.8 ms | 23.0 ms |
| p99 frame | 1,552.5 ms | 154.7 ms | 77.4 ms |
| Frames ≥ 60 FPS | 0.0% | 4.7% | **31.5%** |

`--play60-max` keeps 100% of ship hulls. It hides tiny turrets, thins particles and trails, and updates small distant ships every other frame.

### Per run

| Run | avg | p50 | 1% low | ms/frame | p95 | p99 | ≥ 60 FPS | Frames |
|---|---|---|---|---|---|---|---|---|
| Vanilla 1 | 1.5 | 1.0 | 0.6 | 671.88 | 1445.09 ms | 1565.40 ms | 0.0% | 46 |
| Vanilla 2 | 1.4 | 1.0 | 0.6 | 693.00 | 1435.37 ms | 1552.51 ms | 0.0% | 45 |
| Vanilla 3 | 1.5 | 1.0 | 0.7 | 666.50 | 1400.09 ms | 1442.11 ms | 0.0% | 46 |
| `--play60` 1 | 33.0 | 37.0 | 4.0 | 30.34 | 35.51 ms | 147.19 ms | 4.4% | 989 |
| `--play60` 2 | 32.4 | 37.9 | 3.7 | 30.84 | 42.22 ms | 169.44 ms | 6.6% | 978 |
| `--play60` 3 | 30.8 | 35.0 | 4.0 | 32.50 | 40.08 ms | 154.70 ms | 4.7% | 940 |
| `--play60-max` 1 | 44.0 | 42.8 | 6.0 | 22.75 | 27.48 ms | 85.34 ms | 32.7% | 1344 |
| `--play60-max` 2 | 43.3 | 42.7 | 5.7 | 23.08 | 28.05 ms | 77.39 ms | 30.7% | 1303 |
| `--play60-max` 3 | 43.4 | 42.2 | 6.3 | 23.03 | 27.12 ms | 68.32 ms | 31.5% | 1320 |

The battle is not a 60 FPS lock: combat ticks still cause long frames (worst 0.5–0.7 s).

## How we got here

Everything above the last row is a **historical single run** (some sampled, some on a loaded machine, and before the Phase 10F fix). Use it as a diary, not a comparison. Peacetime is `one_year` at Fastest; battle is p50 / avg FPS in the full view.

| Milestone | Peacetime `one_year` | Battle FPS | What landed |
|---|---|---|---|
| Vanilla, early measurement | 83.6 s | 1.2 / 1.5 | Starting point |
| Phase 1 | 51.45 s | – | Mid-tick redraw gate |
| Phase 1.5 | 46.4 s | – | Outer render pacing (`--turbo`) |
| Phase 3 | 52.79 s | 10.6 / 8.5 (sampled) | Metal buffer orphaning, deep-copy fix |
| Phase 6B | 37.96 s | 20.8 / 18.5 (`--play60`), 27.8 / 24.0 (`-max`, stronger settings) | Memos, rigid ship instancing |
| Phase 8/9 | – | 42.0 / 38.7 (profiling runs) | Animated ship instancing, smooth autosave, Blood hyperlanes, GL to Metal wins |
| **Phase 10F (3-run medians)** | **35.32 s** | **37.0 / 32.4**, **42.7 / 43.4** (`-max`) | GUI batcher, mid-tick queue fix |

## The mid-tick flicker and use-after-free fix

Clausewitz renders extra frames in the middle of a sim tick (the "pump"). Each one left its culled queues behind, and the next normal frame appended to them. Meshes and additive particles were drawn twice, stars and storms flickered, and freed particle emitters stayed in the list. The `queue_reset@0x7ac280` patch clears the leftovers.

| Signal | Before | After | Source |
|---|---|---|---|
| `max_recs`, battle, `--play60` | 29,696–29,702 | **14,851** | Benchmark logs |
| `emitter_guard dropped`, battle, `--play60` | 1,399–3,830 | **0** | Benchmark logs |
| `emitter_guard dropped`, diagnostic A/B | 2,687 | **0** | Fix verification run |
| `ping_pong` flicker metric, diagnostic A/B | 0.511 | **0.024** | Fix verification run |

`emitter_guard dropped` was 0 in all 10 patched runs of this report.

## Correctness and shadow checks

A shadow check runs the original code next to the replacement and compares results. These were dedicated runs; the benchmark runs above do not shadow.

| Check | Result |
|---|---|
| Integer sqrt, 21M inputs × 3 register forms | 0 mismatches |
| Sine, 157k inputs against the game's bytes | 0 mismatches |
| NEON modifier scan, 640k lookups | 0 mismatches |
| Target memo, 32.7M hits | 0 mismatches |
| Damage memo, 122.7M hits | 0 mismatches |
| Range prefilter, 202.8M | 0 mismatches |
| Blood hyperlane rows, 16,508 | 0 mismatches |
| Locator memo, 1.95M | 0 mismatches |
| Instanced rigid and skinned ship shaders | 0 differing pixels (without `--skin-blend`) |
| GUI batcher, all 11 real game shader variants | at most 1/255 colour difference |
| `gl_errors` in every benchmark run | 0 |

Two things are **not** bit-identical by design:

- The `GetOpinion` cache is scoped to one tick, so the simulation can differ from vanilla (`BS_OPINION_CACHE=0` turns it off).
- `--skin-blend` (on in the presets) blends one bone matrix for instanced animated ships. Lighting can differ slightly where bones rotate apart (`--no-skin-blend` turns it off).
