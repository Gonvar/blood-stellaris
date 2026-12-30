# blood-stellaris: performance roadmap after Phase 1

Target: Stellaris 4.6.2 (9281), arm64 slice, UUID `7187791D-5227-3B7C-A4D1-E39760ED1DA2`, M1 Pro (8P + 2E).
Offsets are from `__TEXT` base `0x100000000`. This builds on `docs/research/re_hotspots.md` and does not repeat it.

Evidence labels:

| Label | Meaning |
|---|---|
| **[D]** | Read directly in the disassembly or RTTI |
| **[P]** | Counted in a profile |
| **[B]** | Benchmarked on this Mac |
| **[M]** | Output of my timing model |
| **[I]** | Inferred, not proven |

No hook proposed here has been run in the game.

---

## 1. Read this first

1. **The pure-sim budget is about 17 s, not 35 s. [P]** Only 740 of 3,338 baseline main-thread samples (22%) are simulation. The rest of the "40% non-render" share is the outer-loop render (315), event polling (115) and UI update (131).

2. **Phase 1 moves render cost instead of removing it. [D]** `CInGameIdler::Render` (`+0x973748`) has its own *inlined* copy of the fps gate at `+0x9737a0`–`+0x973820`. Hooking `+0x973d5c` never touches it. With the pump gone, the outer loop renders almost every time 10 ms have passed.
   - Before seeing any Phase 1 result, my model gave **47 s (44–50)** for "pump throttled, outer loop untouched".
   - `game.log` reports **51.45 s** for the 4 Hz run.

3. **The game already ships a warp mode. [D]** `ticks_per_turn N` is a console command that writes the int at `+0x35b5cfc`. All pump call sites require that int to be `1`, so any `N >= 2` disables the pump **and** runs N ticks per outer frame. Modelled result: **about 23 s at N=30 with no code at all**.

4. **Workers are about 8% busy. [P]** Making worker jobs faster only helps where the main thread waits on them. The main thread's serial code is the limit.

5. **The best surprise is arithmetic. [D][P][B]** About 80% of the ship-movement kernel is software `sin`/`cos` built from 64-bit divides, plus an integer Newton square root that starts from `n/2`. That square root is inlined at **60 places** in the binary. I have replacements for both that are bit-exact in testing and 3.6x and 5–10x faster.

6. **Realistic end point: 13–16 s, with 11–12 s as a stretch.** Nothing in this evidence supports getting below 10 s without parallelising the serial parts of DailyUpdate and MonthlyUpdate.

### The 51.45 s Phase 1 run needs repeating

That run was taken on a loaded machine, and **my own analysis scripts were part of the load**. The Phase 1 profile has worker stacks frozen at a single instruction for about 200 samples on several threads at once, which is what preempted threads look like. The baseline profile has none of these. Treat 51.45 s as an upper bound, and Phase 1 worker counts as unreliable.

Every `one_year` run also contains **two autosaves**. This run wrote `autosave_2200.07.01.sav` at 22:08:55 and `autosave_2201.01.01.sav` at 22:09:25, both inside the timed window. Their cost is not yet measured. Turn autosave off for benchmarks.

---

## 2. Where the time goes

Baseline main thread: 3,338 samples in 10 s. Scaled to the 78 s run, **1 sample = 23.4 ms**.

| Bucket | Samples | s/year | Removed by |
|---|---:|---:|---|
| Mid-tick pump | 2,007 | 46.9 | Attack 1 |
| of which vsync wait (`+0x26d2140`) | 505 | 11.8 | `vsync=no` or Attack 1 |
| Outer render | 315 | 7.4 | Attack 1 |
| of which vsync wait | 108 | 2.5 | `vsync=no` or Attack 1 |
| Outer UI and map-icon update (`+0x7ac120`, `+0x7ac01c`) | 131 | 3.1 | Attack 1 |
| OS event poll (`+0x24ef994`) | 115 | 2.7 | Attack 1 |
| **Simulation** | **740** | **17.3** | Attacks 2–8 |
| Other | 30 | 0.7 | – |

Simulation split:

| Part | Samples | s/year |
|---|---:|---:|
| Serial code | 401 | 9.4 |
| Main thread doing its share of parallel jobs | 250 | 5.8 |
| Waiting for or waking workers | 89 | 2.1 |

By stage: DailyUpdate 278, MicroUpdate 212, MonthlyUpdate 151, AI 22, commands and other 77.

**Tick structure [D]:** `+0x7c6a5c` runs MicroUpdate on every tick, DailyUpdate when `tick % 10 == 0`, and AI on tick 4. A year is 3,600 ticks. `NUM_COMMANDS_PER_TURN = 2` in `00_defines.txt` gives 2 ticks per outer frame.

**Limits of this data**
- Each profile is one 10 s window. Monthly work in particular could be off by about 30%.
- Counts under 30 samples carry roughly ±20% noise or more.
- 273 pump samples sit inside parallel-for bodies, so some worker time is hidden behind rendering. Expect **0.5–1.5 s of new join wait** once the pump is gone.

### Timing model [M]

One free parameter (frames per 10 s) is fitted so vanilla gives 78 s. It then implies about 19 ms CPU plus 7 ms vsync wait per frame. It under-predicts the pump share (50% against 60% observed), so trust the ordering more than the exact seconds.

| Configuration | Modelled |
|---|---:|
| Vanilla | 78 s (fitted) |
| `vsync=no` | 63 s |
| `refreshCap=30` | 42 s |
| Both settings | 37 s |
| Phase 1 gate hook only | 47 s (44–50) |
| `ticks_per_turn` 10 / 30 / 100 | 28 / 23 / 21 s |
| Same, plus `vsync=no` and coalesced event polling | 24 / 19 / 18 s |
| N=30 as above, sim cut to 13.1 / 10.3 / 7.5 s | 15 / 12 / 10 s |

---

## 3. What the listed offsets are

| Offset | Identity |
|---|---|
| `+0x287ceb8` | **GUI widget** tree walk `+0x287ce34`, not a 3D scene graph. Follows a linked list of siblings (`+0x70` next, `+0x78` first child). Most of the time is cache misses on widgets that are then skipped. |
| `+0x279a148`, `+0x279a2a0` | Worker "get job" `+0x279a100`: contended atomic idle counters. |
| `+0x134464c`, `+0x1344794` | Ship modifier lookup `+0x1344638`: two scalar linear scans over modifier ids plus an FNV-1a hash probe. |
| `+0xe34000`, `+0xe34bb0` | Trigger evaluate, and the scope-type check run before every trigger. |
| `+0x12d822c` | Loop branch of an **inlined Newton integer square root** in the ship-move kernel `+0x12d79b8`. |
| `+0x28775a8` | GUI update: scans a pointer list for active widgets. |
| `+0x8470c0` | Insert-range on an array of 64-byte combat-target records, just after its `memmove`. |
| `+0xe95d30` | Linear id scan in the construction-queue cache update. |
| `+0x2338f78` | `COrTrigger` virtual that returns 0. Pure call overhead. |
| `+0x2744db0` | MurmurHash3 body, mostly called from a daily fleet job. |
| `+0x5274fc` | Epilogue of a `CEventScope` function. |
| `+0x31133c` | Hyperlane A* `+0x310fe0`. |
| `+0x8930ac` | Parallel `CCountry::MonthlyUpdateStrategy`. |
| `+0x11b6d60` | Parallel ship movement. |
| `+0x106e8d8` | Parallel AI update functor. |
| `+0x879408` | `DailyUpdate` lambda 123, per country. |
| `+0x87c658` | `DailyUpdate` lambda 127, per country, calling `+0x261990`. |

---

## 4. Ranked attacks

"Saved" is seconds per benchmark year. **Rows are not additive**: 2, 4, 5 and 6 overlap in the parallel phases.

| # | Attack | Saved from 78 s | Share of 17.3 s sim | Tier |
|---|---|---:|---:|---|
| 1 | Warp governor on `ticks_per_turn` | **55–59 s** (25–30 s beyond Phase 1) | – | Quick Win |
| 2 | Worker pool: spin-then-park and QoS | 1.4–2.6 s | 8–15% | Quick Win / Medium |
| 3 | Prefetch for serial entity loops | 1.5–2.2 s | 9–13% | Medium |
| 4 | `GetOpinion` tick-epoch memo | 0.9–1.4 s | 5–8% | Medium |
| 5 | Bit-exact math and scan kernels | 0.6–1.2 s | 3–7% | Quick Win |
| 6 | Path-length rows instead of repeated A* | 0.7–0.9 s | 4–5% | Medium |
| 7 | Trigger scope-check cache, then trigger tapes | 0.4–0.8 s | 2–5% | Medium / Mad Scientist |
| 8 | Batch ship removal | about 0.6 s | 3–4% | Medium |
| 9 | Hidden-widget culling | About 0 in warp; up to 9.5 s of vanilla | – | Medium, normal play only |

### Rule for every hook: stay out of Blood on hot leaves [B]

| Operation | Cost |
|---|---:|
| Blood export using a `std.hot` handle (`bs_should_render_midtick`) | **58 ns** |
| `clock_gettime_nsec_np` | 10 ns |
| Raw `cntvct_el0` read | 0.3 ns |

A 39 ns leaf cannot be improved by a 58 ns call. **Blood should own work of about 1 µs or more per crossing.** Smaller kernels belong in the C/asm shim. I also found no prefetch intrinsic in Blood's `std.sig`.

---

### Attack 1: warp governor

**Evidence [D]**
- `CInGameIdler::UpdateTurnTick` (`+0x970ed0`, called at `+0x9701a8`) posts `max(ticks_per_turn, min(NUM_COMMANDS_PER_TURN, 10))` tick commands.
- When `ticks_per_turn >= 2` it runs each tick inside that loop, without going back through the outer frame.
- The pump needs byte `+0x35b5d00 != 0` (console command `smooth`) **and** int `+0x35b5cfc == 1`.
- Paradox uses this pair itself: the `overnight` command sets 300 ticks per turn and turns smoothing off.

**Test it with no code.** Set `vsync=no` in `settings.txt`, then in the console:

```
ticks_per_turn 30
one_year
```

**Design**
- Hook the call at `+0x9701a8`. It runs on the main thread, between ticks.
- Blood picks N from moving averages of tick time and frame time; the shim writes the int. No render code is patched.

```
// sketch, not compiled
pub fn Warp.batch(w: Warp, target_fps: u32) -> u32 {
    let budget = 1_000_000_000 / target_fps.to_u64()
    let room: u64 = if budget > w.frame_ns { budget - w.frame_ns } else { 0 }
    (room / w.tick_ns).clamp(2, 100).to_u32()
}
```

- Use N=1 unless speed is maximum (`[idler+0x580] == 4`), the game is unpaused (`[idler+0x584] == 0`) and it is single-player (the game's own check is `+0x7acaf0`).
- The inner loop polls OS events once per tick (`+0x971154`). Limit that call to once per 16 ms. Of all event-poll and render samples, 65 are just `-[NSCursor set]` talking to the window server.
- Replace the Phase 1 gate body with a `cntvct_el0` deadline compare. The current hook costs about 120 of 4,443 Phase 1 samples (2.7%). Another 444 are in the AI wait loop, where the main thread would be spinning anyway.

**Risk:** low. No game state is touched. Screen updates get coarse: N=30 is roughly 6 fps, N=10 roughly 15 fps.

---

### Attack 2: worker pool wake-up

**Evidence**
- [P] Main thread: 89 samples waiting or waking. That includes 57 in `sched_yield` and 18 in `__psynch_cvbroad`.
- [D] `+0x279a100` parks after one failed attempt, with no spinning.
- [D] Each wake locks a mutex, sets a flag and broadcasts, one worker at a time, all on the main thread.
- [D] Worker slots are `0x78` (120) bytes, so neighbours share a 128-byte M1 cache line.
- [D] The per-thread setup hook `+0x279c6b4` is a bare `ret` on macOS, and the binary imports no QoS functions. Nothing tells macOS to keep these workers on P-cores.

**Design (C shim)**

```c
/* slot+0x70: 0 = running, 1 = parked, 2 = signalled */
static void hk_park(uint8_t *slot) {              /* entry hook, +0x2795a94 */
    uint64_t end = cntvct() + SPIN_TICKS;         /* 24 MHz; start near 50 us */
    while (__atomic_load_n(slot + 0x70, __ATOMIC_ACQUIRE) != 2 && cntvct() < end)
        __asm__ volatile("yield");
    orig_park(slot);                              /* sees 2 and returns at once */
}
```

This fits the existing protocol. The waker broadcasts only if the old flag was `1`, so waking a spinning worker costs no system call.

- Patch the `bl` at `+0x27978a8` to call `pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0)`. The target is only 4 bytes long, so patch the call, not the function. Apply it to `Task_N` only.
- Spin only while a tick is running, to limit heat.

**Risks**
- "Wake one" falls back to "wake all" when no worker is parked. That is correct but noisier.
- More simultaneous workers could expose races that already exist in the game.

**Tier:** Quick Win for the spin and QoS changes, Medium for tuning chunk sizes.

---

### Attack 3: prefetch for serial entity loops

**Evidence [P]:** about 160 serial main-thread samples (3.7 s) are loops that follow a pointer to each ship, fleet, planet or country and touch a few cold cache lines.

| Loop | Samples |
|---|---:|
| Per-ship weapon update, every tick (`+0x7c8784` → `+0x12d8ce8`) | 55 |
| Daily ships (`+0x12ce9a0`, `+0x12cbea0`) | 35 |
| Daily countries (`+0x265480`) | 19 |
| Daily fleets (`+0x1147520`) | 19 |
| Fleet pointer list, rebuilt every tick (`+0x7c865c`) | 16 |
| Daily planets (`+0x12b2914`) | 15 |

**Design:** at `+0x7c8784`, `x8` is the ship pointer array, `x22` the byte offset and `x20` the end. A call-site thunk can fetch 8 ships ahead:

```asm
    add  x9, x22, #64
    cmp  x9, x20
    b.hs 1f
    ldr  x9, [x8, x9]
    prfm pldl1keep, [x9]
    prfm pldl1keep, [x9, #0x558]
    prfm pldl1keep, [x9, #0xaa0]
    prfm pldl1keep, [x9, #0xb40]
1:  b    original            // +0x12d8ce8
```

**Risk:** very low. Prefetch cannot fault or change results; only the bounds check matters. The 40–60% gain is an **estimate**, so test this first loop before doing the others.

Running the weapon loop in parallel would save more, but it calls `+0xd97fb0` and `+0x7c4100`, which I have not shown to be thread-safe.

---

### Attack 4: `GetOpinion` memo

**Evidence**
- [D] `CCountry::GetOpinion(this, other, breakdown)` is `+0x27f374`, with 56 call sites. It has no cache. Each call builds two `CEventScope` objects and loops over **every** opinion modifier. The game files define 519, of which 127 have triggers.
- [P] 48 main-thread samples (6.5% of sim) and 159 worker samples. It is the largest single trigger consumer.
- [P][D] 31 of the 48 come from one place: the daily **focus card** check (`+0x34bb10`), through `any_relation = { opinion_level ... }`. This looks like the `has_good_relationships` scripted trigger.

**Design:** one shared table of atomic 64-bit entries, no locks, in the shim:

```
entry = epoch:20 | country_a:12 | country_b:12 | opinion:20 (signed)
epoch = day * 10 + tick
```

- Use it only when `breakdown == NULL`, since tooltips need the text.
- Skip it when an id does not fit in 12 bits.
- Let Blood run the offline checker, hit-rate statistics and epoch policy.

**Risk: medium.** Opinion can change within a tick, so AI choices may differ slightly from vanilla. Saves stay valid, but runs are not bit-identical.

**Do first:** a probe build that counts repeats of (a, b) per tick. **The hit rate is unknown**, and the estimate assumes about 80%.

---

### Attack 5: bit-exact kernels

These are the safest simulation changes, because the results can be proven identical.

| Kernel | Evidence | Replacement | Speed-up [B] |
|---|---|---|---:|
| Sine core `+0x272efa4` | 90 self samples; about 110 with its sin/cos wrappers | Drop overflow guards that cannot trigger in the reduced range | **3.6x** (39.3 → 11.0 ns) |
| Inlined integer square root, 60 sites | 47 baseline samples | `fsqrt` plus one correction step | **4.7–10.6x** |
| Modifier id scan in `+0x1344638` | 95 self samples | NEON, 8 ids per step | 2.3–5.1x |

**What I checked**
- **Sine:** I ran the game's own instruction bytes against the replacement for every input in the reduced range (157,082 values), with **0 mismatches**.
- **Square root:** 0 mismatches against a copy of the game's loop, over 0–40,000,000, values around perfect squares up to 2^63, and 20 million random inputs.
- **Scan:** 0 mismatches on synthetic arrays. Real array lengths are unknown, so the in-game gain is too.

Sine, valid for `0 <= x <= 157081`:

```c
uint64_t x2 = x*x/100000, x3 = x2*x/100000, x4 = x3*x/100000, x5 = x4*x/100000;
return x - x3/6 + x5/120;
```

Square root. It needs 7 instructions and the loop at `+0x12d8210` occupies 9, so it can be **patched in place with no trampoline**:

```asm
    scvtf  d16, x9
    fsqrt  d16, d16
    fcvtzs x8, d16
    mul    x10, x8, x8
    cmp    x10, x9
    cset   x10, gt
    sub    x8, x8, x10
```

**Risks**
- **Registers differ by site. [D]** The code above fits the loops at `+0x12d8210` and `+0x12d85e4` (input `x9`, result `x8`). The loop at `+0x12d7bf0` has them swapped (input `x8`, result `x9`).
- At these three sites `x10` is already overwritten by the original loop, and the kernel never uses `d16`, so both are free. Check this separately for each of the other 57.
- `+0x272efa4` has 7 callers. Confirm none passes a value outside the reduced range, or keep a guarded fallback.
- `+0x1344638` has a `b.lt` in its first 16 bytes, so the hook must relocate it.

**Blood's role:** hold the reference implementations and the exhaustive tests. The kernels themselves run in the shim.

---

### Attack 6: path-length rows

**Evidence**
- [D] The monthly AI strategy (`+0xf34f64`) asks for the path length from **one fixed source** to every candidate system, at `+0xf3604c`. The source is set once, at `+0xf355cc`.
- [D] Each cache miss runs a full A*.
- [P] 21 main and 143 worker samples. This parallel region costs the main thread 44 samples, 20 of them waiting for stragglers.
- [P] A second A* (`+0x30e6fc`, used by AI diplomacy) takes the path cache's spinlock *inside* the search. 25 of its 46 worker samples are that lock.

**Design**
- Hook `+0x2c53e8` and `+0x2c5120`. On the first miss for (country, source), run one single-source search and fill the whole row.
- `Galaxy.shortest` in `blood-core/src/hyperlane.blood` stops at one target, so add an `all_from(src)` variant with `u16` hop counts.
- One Blood call per row is well above the 1 µs rule. Use one graph handle per thread, because handles are exclusive.

**Risks**
- The game returns the hop count of its *cheapest* path. Ties can break differently and change AI scores.
- The current Blood graph links all gateways to each other and uses a flat relay discount. The real rules are per country (`SCountryBypassValidator`), so edges must come from the game.
- Ship it in compare mode first, logging mismatches against the original.

---

### Attack 7: triggers

**Evidence [P]:** 112 main (15% of sim) and 378 worker samples. Opinion accounts for much of it, leaving about 64 on the main thread after Attack 4. Roughly a quarter of all trigger time is dispatch and scope checking, not game logic.

- **Step A, Medium:** the check at `+0xe34b90` asks whether a scope type is allowed for this trigger. Cache the answer per (trigger, scope type).
- **Step B, Mad Scientist:** compile hot triggers (`CScriptedTrigger`, `COrTrigger`, `CContextTrigger`) into flat tapes run by a Blood interpreter, one crossing per root trigger. The interpreter must call back into the game for any opcode it does not know.
- **Native JIT:** feasible, since the binary is ad-hoc signed without Hardened Runtime. Blood's `std.os` listing shows no executable-memory API, so code pages would be the shim's job. I would not start here: 0.8 s is the ceiling.

**Risk:** Step A low. Step B high, because any semantic difference silently changes the game.

---

### Attack 8: batch ship removal

**Evidence [P]:** `CDisbandShipsCommand` takes 33 serial samples in the baseline and 61 in Phase 1. Removing a ship goes through `+0x1152c24` → `+0x11466d0` → `+0x12cbea0`, which recalculates ship stats for the fleet.

**Likely cause [I]:** the benchmark script creates 10 fleets of 30 corvettes per empire, and the AI then disbands them. Recalculating the fleet after each removal would be quadratic.

**Design:** mark the fleet dirty during the command and recalculate once at the end.

**Risk: medium.** Scripts fired by `on_ship_disbanded` may read stats mid-command. Much of this gain may be specific to this save.

---

### Attack 9: hidden-widget culling

**Evidence [P]:** 407 baseline samples (12.2% of the main thread, 9.5 s) walk GUI siblings, most of which are skipped.

**Design:** keep a compact list of visible children per parent and rebuild it when visibility changes. First log which parents have huge child lists, because hiding them properly may be a simple interface mod.

**Value:** nearly zero once Attack 1 cuts frame count. Worth doing only for smoother normal-speed play.

---

## 5. Ideas the evidence rules out

| Idea | Why not |
|---|---|
| Slab or arena allocator | malloc and free are 8 of 740 main-sim samples and 34 of 1,542 worker job samples. Ceiling about 0.2 s. |
| Pop, job or workforce rewrite in SoA | Job weights are 23 worker samples. All monthly colony work is 40 main samples, about 0.9 s if it became free. Large save-corruption risk. |
| Shadow DAG for modifiers | The game already has a parallel dirty-node graph (`CModifierNodeManager`). It costs 7 main samples. |
| Replacing the OpenGL-to-Metal renderer | Attack 1 removes about 95% of frames for far less work. |
| Separate render thread | Rendering reads live game state, so it needs a full snapshot first. |
| Hiding work on idle workers | They are already idle. The limit is serial code. |

---

## 6. Order of work

| Step | Do | Expected total |
|---|---|---:|
| 0 | Fix the benchmark (section 7) and repeat vanilla and Phase 1 | – |
| 1 | `vsync=no` and `ticks_per_turn 30`, no code | 19–23 s |
| 2 | Attack 1 governor, event throttle, cheap gate | 19–21 s |
| 3 | Attack 5 kernels, Attack 2 spin and QoS | 17–19 s |
| 4 | **Take a new profile.** Hidden join waits become visible here | – |
| 5 | Attack 3, first loop only, then the rest if it pays | 16–18 s |
| 6 | Attack 4 after its probe, then Attack 6 in compare mode | 14–16 s |
| 7 | Attack 7 step A, Attack 8 | 13–16 s |
| 8 | Attack 7 step B, or parallelising serial Daily and Monthly work | 11–12 s stretch |

Step 1 also decides the rest. If it does not land near 23 s, the model is wrong and later estimates need redoing.

## 7. Benchmark protocol

1. Turn autosave off. Close other heavy processes, including analysis agents.
2. Load the same save each time and run `one_year` at least 3 times. Report the median.
3. Record `vsync`, `refreshCap` and `ticks_per_turn` with every result.
4. Sample the whole run, or at least 30 s, so several monthly ticks are covered.
5. For Attacks 5 and 6, compare end-of-year saves with vanilla. First check whether two vanilla runs match each other; if they do not, compare kernel outputs instead.

## 8. Still unknown

- Real speed-up from any hook in this document.
- Autosave cost inside the timed year.
- Repeat rate of `GetOpinion` calls within a tick.
- Whether macOS currently runs `Task_N` workers on E-cores.
- Typical length of ship modifier lists.
- Which GUI parents hold the hidden widgets.
