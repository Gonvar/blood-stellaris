<img src="assets/icon.svg" width="64" height="64" alt="">

# blood stellaris

Performance patches for Stellaris `Corona Borealis v4.6.2 (9281)` on Apple Silicon. A Blood library and a small injected shim raise frame rate and Fastest-speed simulation throughput without modifying any game file.

## Quick start

Steam must be running. Use a native arm64 terminal.

```bash
./scripts/launch_blood_stellaris.sh --play60       # everyday Fastest-speed play
./scripts/launch_blood_stellaris.sh --play60-max   # 3,200-ship mega-battles
```

| Preset | What it does |
|---|---|
| `--play60` | 100% lossless visuals, aimed at 60 FPS at Fastest speed. The opinion cache makes the simulation **not bit-identical** to vanilla (`BS_OPINION_CACHE=0` turns it off). |
| `--play60-max` | Adds turret-only mesh LOD, a particle cap, trail thinning and a simulation share. Fewer effects and turrets; 100% of ship hulls stay visible. |

- Opt out of ship instancing with `--no-mesh-instance`.
- Check that the patches match your binary, without starting the game: add `--check`.
- `--help` lists every flag. The log is `/tmp/blood_stellaris.log`.

## Architecture

- **`blood-core/`**: Blood `0.0.26` cdylib (`bs_*` symbols) for render pacing, the tick governor, fast math and hyperlane paths.
- **`shim/`**: macOS arm64 library loaded with `DYLD_INSERT_LIBRARIES`. It loads the Blood library and patches the game in memory.
- **Patches**: each site is checked against expected bytes or hashes and refused on mismatch. `--play60-max --check` installs 34 (2 hooks, 19 perf, 6 play, 5 GL, 2 mesh); `--play60` installs 31. `-[NSCursor set]` dedup is added at the first frame.

## Benchmarks

Apple M1 Pro, macOS 27.2.1. Single live runs, not medians. Full table and caveats: [docs/benchmark_results.md](docs/benchmark_results.md).

| Scenario | Vanilla | `--play60` | `--play60-max` |
|---|---|---|---|
| `one_year`, peacetime, Fastest | 83.6 s (automated) | **37.96 s**, 62.1 FPS p50 | not measured |
| 3,200+ ship battle, full view (p50 FPS) | 1.2 | 20.8 | 27.8 (stronger settings) |
| 3,200+ ship battle, 9,768-mesh view (p50 FPS) | not measured | not measured | 43.4 |

## Build and test

```bash
cd blood-core
blood check && blood lint && blood test --release
blood build --release --emit cdylib \
    -o ../build/libblood_stellaris.dylib --emit-header ../build/blood_stellaris.h
cd ..
make -C shim        # build/libstellaris_hook.dylib (the launcher does this itself)
make -C shim test
```

The launcher does not build the Blood library; run `blood build` once first.

## Docs

- [Benchmark results](docs/benchmark_results.md)
- [Performance roadmap](docs/opus_perf_roadmap.md)
- [60 FPS armada plan](docs/opus_60fps_armada_plan.md)
- [OpenGL 60 FPS plan](docs/astra_opengl_60fps_plan.md)
- [Combat simulation reverse engineering](docs/re_armada_combat_sim.md)
- [Render loop reverse engineering](docs/re_60fps_render.md)
- [OpenGL-over-Metal layer](docs/re_opengl_metal_layer.md)
- [Hyper swarm benchmark setup](docs/hyper_armada_bench.md)

The patches are tied to one game build (UUID `7187791D-5227-3B7C-A4D1-E39760ED1DA2`). After a game update they are refused and the game runs unpatched.

Created in [T3 Code](https://t3.codes).
