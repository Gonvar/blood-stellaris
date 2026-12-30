<img src="assets/icon.svg" width="96" height="96" alt="">

# blood stellaris

**Turning late-game Stellaris on Apple Silicon from a PowerPoint deck into a playable game, with zero edits to your game files on disk.**

It's year 2450. You have 900 corvettes. Your Mac is drawing them one... at... a... time. This fixes that.

| | Vanilla | With this |
|---|---|---|
| One late-game year at Fastest | 84 s | **35 s** |
| 3,200-ship mega-battle (p50 FPS) | 1 | **37**, or **43** with `--play60-max` |

Medians of 3 runs on an M1 Pro. [All the numbers](docs/benchmark_results.md).

## 2-minute quick start

(Two minutes if you already have the tools. Installing them is on top.)

### You need

- A Mac with Apple Silicon (M1 or newer, `arm64`), macOS 15+ for the Blood toolchain
- Steam, running
- Stellaris **Corona Borealis v4.6.2 (9281)**, exactly that version
- Xcode Command Line Tools: `xcode-select --install`
- [Blood](https://github.com/anomalyco/blood) `0.0.26`: `curl -fsSL https://blood-lang.org/install.sh | sh`

### Build it (once)

```bash
git clone https://github.com/Gonvar/blood-stellaris
cd blood-stellaris

mkdir -p build
(cd blood-core && ~/.blood/toolchains/v0.0.26/blood build --release --emit cdylib \
    -o ../build/libblood_stellaris.dylib --emit-header ../build/blood_stellaris.h)
make -C shim
```

### Dry run (nothing launches)

```bash
./scripts/launch_blood_stellaris.sh --play60 --check
```

This checks that the patches match your copy of the game, then exits.

### Play

```bash
./scripts/launch_blood_stellaris.sh --play60       # start here!
```

**`--play60`**: looks like vanilla. 60+ average FPS in late game at Fastest, ~37 p50 FPS in 3,200-ship battles, and no more autosave freezes.

```bash
./scripts/launch_blood_stellaris.sh --play60-max   # the apocalypse button
```

**`--play60-max`**: for 3,000+ ship crisis armadas. Every ship hull stays visible; tiny sub-pixel turrets get hidden, the spark swarms and trails get thinned (steadily, no flicker), and small distant ships animate at half rate. Mega-battles go to ~43 average FPS, with ~31% of frames at 60 or better.

Optional extras:

- `--vblank-pace`: locks frames to your ProMotion or external display's refresh. Cuts judder frames nearly in half, at the cost of some average FPS (63.6 → 54.8 in our one run).
- `--vanilla`: plain untouched Stellaris, for when you miss the slideshow.

Steam library somewhere unusual? Set `STELLARIS_DIR` to your Stellaris folder. Run from a native terminal, not under Rosetta. The log is at `/tmp/blood_stellaris.log`.

## Numbers

Apple M1 Pro, macOS 27.2.1, commit `7d15767`, no profiler attached, medians of 3 alternating runs.

**Peacetime late game, one year at Fastest**

| | Vanilla | `--play60` | `--play60 --vblank-pace` (n=1) |
|---|---|---|---|
| Time | 84.42 s (83.56–85.42) | **35.32 s** (35.14–39.11), 2.39× faster | 34.94 s, 2.42× |
| avg FPS | 31.6 | **63.6** | 54.8 |
| p50 FPS | 39.9 | **58.4** | 54.0 |
| 1% low FPS | 14.8 | **32.2** | 28.5 |
| p99 frame | 58.75 ms | **25.53 ms** | 28.35 ms |
| Frames > 50 ms | 493 | **1** | 1 |

**3,200+ small ships vs Cetana, 30 s of live combat, same full view**

| | Vanilla | `--play60` | `--play60-max` |
|---|---|---|---|
| avg FPS | 1.5 (1.4–1.5) | **32.4** (30.8–33.0) | **43.4** (43.3–44.0) |
| p50 FPS | 1.0 | **37.0** (35.0–37.9) | **42.7** (42.2–42.8) |
| 1% low FPS | 0.6 | **4.0** | **6.0** |
| Average frame | 671.9 ms | 30.8 ms | 23.0 ms |
| p99 frame | 1,552.5 ms | 154.7 ms | 77.4 ms |
| Frames ≥ 60 FPS | 0.0% | 4.7% | **31.5%** |

## "Wait... how much of this is actually Blood?"

Honest answer: not most of it.

This started as a late-night science project called *"what if we port Stellaris to Blood?"* Nobody ported Stellaris to Blood. Instead it turned into fixing 15 years of Clausewitz engine quirks, plus Apple's deprecated OpenGL 2.1 → Metal compatibility wrapper.

**Roughly 95% of the raw speedup** (our estimate) is C, ARM64 asm and GLSL 120 in `shim/`:

- Orphaning Metal vertex buffers: `glBufferSubData` went from 72% of the main thread to 2%.
- Live ship instancing, rigid and animated: 7.7 million ship draws became about 11,000 calls, with up to 2,676–3,630 ships in a single one.
- A GUI uber-batcher with 16 textures: 1,500–2,000 floating fleet-plate draws per frame became about 250.
- Deleting a 630 MB-per-tick copy of fleet targets that nobody needed.
- A real Clausewitz bug: mid-tick frames piled up in the draw queues, so meshes and star and storm particles were drawn **twice**, with pointers to freed memory left lying around.
- Ships updated in chunks of 16, P-core priority, lock-free worker wake-up.
- ARM64 `fsqrt`, NEON and a faster `sin`; caches for targeting, damage, country and opinion checks.
- Rendering that keeps going during autosaves, and frame pacing that knows daily and monthly ticks are expensive.

**Blood** (`blood-core/`, `libblood_stellaris.dylib`) is the memory-safe brain:

- The render pacer, both mid-tick and in the main loop.
- The 60 FPS governor that decides how many sim ticks fit before the next frame.
- The hyperlane hop solver (`bs_graph_all_from`, single source over a compact graph). It runs live in your game: about 31,000 answers per game year in our runs, no traps, and 16,508 rows checked against the game with no mismatches. It cuts path-search miss time about 3.2× and takes the 40–58 ms monthly AI stutter off the menu.

## Handy flags

| Flag | In plain English |
|---|---|
| `--play60` | The everyday preset |
| `--play60-max` | Huge battles: more FPS, fewer effects |
| `--vblank-pace` | Even frame rhythm on your display (add to a preset) |
| `--no-gui-batch` | Turn off the GUI batcher if the interface looks odd |
| `--no-mesh-instance` | Turn off ship instancing if ships look odd |
| `--no-skin-blend` | Exact vanilla animation lighting on instanced ships |
| `--vanilla` | No patches at all |
| `--check` | Verify the patches against your game, don't launch |
| `--help` | Everything else |

Strict simulation parity: `BS_OPINION_CACHE=0 ./scripts/launch_blood_stellaris.sh --play60`

## Read this before you blame the Unbidden

- **Single-player only.** The opinion cache (scoped to one tick) means the simulation is not bit-identical to vanilla. Use `BS_OPINION_CACHE=0` for strict parity on that, and don't use this in multiplayer.
- **Locked to v4.6.2 (9281) arm64.** Each patch checks the target code first (a 64-bit FNV-1a function hash or the exact expected bytes) and skips itself on a mismatch. After a game update you mostly just get vanilla speed back.
- **Your game stays untouched.** Everything is injected in memory with `DYLD_INSERT_LIBRARIES`; the Stellaris `.app` on disk is never modified.
- **Lossless-ish.** `--play60` looks like vanilla, but animated-ship lighting can differ a hair (see `--no-skin-blend`).
- It's a hobby hack on someone else's engine. Keep backups of saves you care about.

## Repo map

| Path | What |
|---|---|
| `blood-core/` | Blood `0.0.26` library: pacer, governor, hyperlane solver, fast math |
| `shim/` | The injected library and all the game patches, with tests |
| `scripts/` | Launcher, auto-benchmark and battle setup scripts |
| `docs/` | [Benchmark results](docs/benchmark_results.md), [mega-battle setup](docs/hyper_armada_bench.md), [Cetana benchmark](docs/cetana_benchmark.md) |
| `docs/research/` | [Reverse engineering notes and plans](docs/research/README.md) |

## Testing

```bash
cd blood-core
~/.blood/toolchains/v0.0.26/blood check
~/.blood/toolchains/v0.0.26/blood lint
~/.blood/toolchains/v0.0.26/blood test --release
cd ..
make -C shim test
./scripts/launch_blood_stellaris.sh --play60 --check
./scripts/launch_blood_stellaris.sh --play60-max --check
```

## License

[MIT](LICENSE). Unofficial fan project, not affiliated with or endorsed by Paradox Interactive. Stellaris is theirs.

Created in [T3 Code](https://t3.codes).
