# Physical ceiling ideas (Fable)

Target: Stellaris 4.6.2 (9281), arm64, M1 Pro (8P + 2E, 16 GB), built-in 120 Hz Liquid Retina XDR. Offsets are from `__TEXT` = `0x100000000`.

Scope: smoothness first (`p1_low_fps`, `p99_ms`), then throughput. Nothing here duplicates Phase 7A–7D. **Nothing here has run in the game.** Every saving is an estimate until measured.

| Label | Meaning |
|---|---|
| **[D]** | Read in the binary, its imports or its strings |
| **[P]** | Counted in a `sample` profile in `profiles/` |
| **[L]** | From `/tmp/blood_stellaris.log` |
| **[C]** | Read in the shim source or the user's config files |
| **[R]** | Reported in an earlier doc in `docs/` |
| **[W]** | Apple documentation or forum, see Sources |
| **[E]** | Estimate |
| **[H]** | Hypothesis, not checked |

---

## 0. Verdict

1. **The 1%-low is a list of about 18 frames a year, and we can name most of them.** Phase 6B drew about 1,822 frames in the year (37.96 s × 48.0 FPS). The worst 1% is 18 frames averaging 145 ms (6.9 FPS), 2.6 s in total [E]. A year holds 12 monthly ticks and 2 autosaves. If both autosaves ran, they are about 1.4 s of that 2.6 s. **Average-case work cannot move this number.**
2. **The autosave stall has four independent fixes**, from a one-hook change to a `fork()` snapshot (section 2). New evidence: the serializer and zlib 1.2.8 `deflate` each burn a full core for the whole wait [P].
3. **Our FPS meter cannot see the stutter the player sees.** It times present calls. The panel shows frames on an 8.33 ms grid, and the game runs unsynchronised, borderless and composited [C]. A steady "60 FPS" can reach the glass as a mix of 8, 17 and 25 ms holds (section 3).
4. **The frame is serial: tick, then render.** Seven P-cores idle during render, and the GL thread idles during the tick. Overlapping the two is the largest structural win left (section 6).
5. **Game Mode and Adaptive-Sync cannot engage today.** The window is `borderless=yes`, and `Info.plist` has no game category [C].

---

## 1. Measure first: the hitch ledger

Every idea in sections 2–5 is ranked by guesswork until each bad frame has a cause. Build this before any of them.

**Record one line for every frame over 1.5× budget:**

| Field | Source |
|---|---|
| Game date and tick kind (daily, monthly, yearly) | game date in the idler; day == 1 |
| Tick time, render time, tail time | already in `play.c` |
| Autosave wait in this frame | `save_wait_detour` already counts it [C] |
| Page faults and involuntary context switches | `task_info(TASK_EVENTS_INFO)` delta |
| First-use GL events: new program, new texture, first draw of a (program, vertex layout, blend) tuple | existing GL hooks |
| `malloc` and `free` call counts on the main thread | `DYLD_INTERPOSE`; the game imports both [D] |
| File opens on the main thread | interpose `fopen`, `open` |
| Vblank index the frame landed on | section 3 |

**Report:** a table of the worst 30 frames with their cause, plus a `photon_p99_ms` beside the existing `p99_ms`.

**Cost:** two counters and one `task_info` call per frame. **Risk: none.**

---

## 2. Autosave: four levels

### 2.1 What the stall is

- The main thread waits in a 1 ms `sleep_for` loop at `+0xc1f37c` [D]. The last 190 s run spent 2,039.5 ms there over 1,804 sleeps [L].
- **Two threads work during the wait, both flat out [P]** (`phase3_orphan_all_min2.sample.txt`, 308 main-thread wait samples):

| Thread | Samples | What |
|---|---:|---|
| `Task_N` | 306 | Recursive writer `+0x27dfe34` under `+0xc1e694`. No wait frames; leaves are `memmove` and `__sfvwrite` |
| `Task_BN` | 300 | `+0xc2043c` → `+0x2a7a9c0` → `+0x2601ea0`. Tight loops at `+0x2603780`–`+0x2603f70`; the binary carries `deflate 1.2.8` [D] |

- A save is 39–64 MB of text, zipped to 2.5–3.8 MB [C]. That is about 60–90 MB/s, in line with zlib at its default level.
- **Consequence:** making only one of the two faster gains nothing. They are rate-matched.
- The writer's children all return into `+0x7b8b8c`–`+0x7b99f0`, one function, in a few large sections (88, 62, 49, 45, 20, 10 samples) [P].

### 2.2 Level 0: render through the wait

**Today:** the loop already calls `+0x7b3eb8`, which can run a mid-tick frame [D]. The pump only draws while `ticks_per_turn == 1` [C], and `--play60` holds it at `max_n`.

**Change:** in `save_wait_detour`, lend `ticks_per_turn = 1` and open the share gate at frame cadence for the length of the wait. Same mechanism as the stutter guard, different site.

- Result: 0.7 s freeze becomes 0.7 s of paused simulation with the camera, cursor and GUI at full frame rate.
- **Safe because** render and the serializer both only read, and vanilla runs this same path at normal speed.
- **Check first:** that the pump flag is set at this site. If `+0x7b3eb8` refuses, call the render thunk directly.
- **Risk: low. Confidence: high.**

### 2.3 Level 1: save when nobody is looking

Defer the game's own autosave trigger until the stall is invisible:

- the player pauses,
- an auto-pausing event popup opens,
- the app loses focus.

Fall back to Level 0 after a deadline (for example 2 game months). The file takes the later date in its name. **Risk: low.** A crash inside the deferral window loses up to that much extra progress; make the deadline a flag.

### 2.4 Level 2: make the save itself 3× shorter

Both halves must move together.

| Half | Change | Expected |
|---|---|---|
| Compress | Wrap `deflateInit2_` and pass level 1 | About 3× faster deflate; file about 20% larger [E] |
| Serialize | Run the 4–6 large sections of the function at `+0x7b8b8c` on separate workers, each into its own buffer, then concatenate in order | 306 → about 90 samples (the largest section) [E] |

- Sections only read the game state, so they are safe to run side by side **if** the writer object carries no shared state (indent depth, id counters). Not yet read.
- **Verification is cheap and total:** write the same state both ways and compare the bytes.
- Wall time: about 710 ms → 200–250 ms [E]. **Risk: medium.**

### 2.5 Level 3: `fork()` snapshot

The only way to let the simulation keep ticking while a consistent state is written. A copy-on-write copy in the same process cannot work: the state is full of absolute pointers.

**Design:**

1. Hook the blocking call `+0xc1f0b0(task, block = 1)` on the main thread. Workers are parked there, between ticks.
2. Create a pipe, then `fork()`. The game already imports `_fork` [D].
3. **Child:** run the serialize stage inline, write the text to the pipe, `_exit(0)`. It never touches the scheduler, Objective-C, CoreFoundation, GL or a file path.
4. **Parent:** return at once and keep ticking. A helper thread reads the pipe and hands the buffer to the game's own ZIP stage.
5. Watchdog: kill the child after 10 s and use Level 0 for that save.

**Costs to measure before building [B]:**

| Cost | Guess |
|---|---|
| `fork()` of a multi-GB process with 16 KB pages | 20–60 ms, once, on the main thread |
| Copy-on-write faults in the parent while the child lives | 2–4 µs per first-touched page; about +2 ms/tick for 0.7 s |
| Extra memory | Only pages written in that window; fine on 16 GB |

**Hazards:**

- A lock held by a thread that does not exist in the child. `malloc` is fork-safe; the game's pool allocator (`+0x278d8bc`) and its logger are not known to be.
- The serializer must be single-threaded. The profile says it is [P].
- `fork()` without `exec` is unsupported by Apple once frameworks are loaded. The child must stay on plain C and POSIX.

**Risk: high. Reward: the stall becomes one 20–60 ms frame.** Build only after Levels 0–2, and only if the ledger still shows autosave in the worst 18.

---

## 3. Frame pacing on a 120 Hz panel

### 3.1 The problem

- `vsync` is off under `--play60`, the window is borderless at 2056×1329 on a 3456×2234 panel, and macOS composites it [C].
- The governor anchors each frame to `last_present + budget` [C] (`bs_tick_is_last`). It never sleeps: it fills the frame with ticks, so present times wander between about 12 and 20 ms.
- The compositor latches whatever is newest at each 8.33 ms vblank. A frame is therefore held for 1, 2 or 3 vblanks depending on phase [H].
- `p50_fps = 62.1` and "63.2% of frames at 60 FPS or better" say nothing about this.

### 3.2 Fix A: anchor the deadline to the vblank grid

- Take vblank timestamps from a shim-owned `CVDisplayLink` (the process already runs one [P]).
- Replace `start = last_present` with an absolute grid: `deadline = vblank[k] − render_ema − margin`.
- A late frame then lands on the next vblank, 8.3 ms later, and **the grid does not drift**. Today a late frame shifts every following deadline.
- Log the vblank index of every present. `photon_p99_ms` is the difference in indices × 8.33.

**Risk: low.** Pure governor change; the PLL belongs in `pacer.blood`.

### 3.3 Fix B: choose a cadence and hold it

On a 120 Hz grid the even cadences are 2, 3 or 4 vblanks: 60, 40 or 30 FPS.

- Battles measured 27.8–43.4 FPS p50. Free-running, that mixes 17, 25 and 33 ms holds. **A locked 40 FPS looks smoother than an unlocked 43.**
- Pick the cadence from the 1 s p90 of `tick + render`. Step down at once, step up only after 3 s of headroom.
- Spend the slack inside a locked frame on extra ticks, not on waiting.

**Risk: low.** Costs a few percent of average FPS in exchange for even holds. Make it `BS_CADENCE=lock|free`.

### 3.4 Fix C: real variable refresh (bold)

Apple's rule for Adaptive-Sync on macOS: the display's variable rate is selected **and the app is full screen** [W]. Apple's advice is then to present at the highest rate the app can hold evenly, not at a divisor [W]. I found no statement about OpenGL contexts.

| Step | Work | Outcome |
|---|---|---|
| 1 | Set `fullScreen=yes`, log the actual period from `CVDisplayLinkGetActualOutputVideoRefreshPeriod` while running at 43 FPS | Tells us if the GL path gets variable refresh for free |
| 2 | If not: present through our own `CAMetalLayer`. Share the game's back buffer as an IOSurface (zero copy on unified memory) and call `presentDrawable:afterMinimumDuration:` | A 43 FPS battle is shown at 43 Hz with no judder |

- Developers report that `afterMinimumDuration` misbehaves in full screen on some macOS versions [W]. Step 2 may not deliver.
- **Risk: step 1 none; step 2 high.** Reward: the whole 25–45 FPS battle range stops juddering, which no CPU optimisation can do.

### 3.5 Game Mode

- Game Mode needs a games `LSApplicationCategoryType` and a full-screen window [W]. The game's `Info.plist` has neither that key nor a bundle identifier [C].
- It gives the game top CPU and GPU priority and throttles background work, which is exactly a `p99` effect.
- We do not edit game files. A wrapper app with the right keys may not pass Game Mode to the child process [W].
- **Cheap experiment:** launch from a wrapper bundle in native full screen and look for the Game Mode menu icon. Unknown outcome.

### 3.6 Launcher preflight (free)

Warn before launch about: Low Power Mode, battery power, a display not at 120 Hz, Spotlight or Time Machine activity, and the Steam overlay library (it hooks the swap).

---

## 4. Heavy ticks: monthly and yearly

### 4.1 A governor that knows the calendar (high confidence)

**Fault in today's governor [C]:** one scalar `tick_ema = (3·ema + cost) / 4`.

- A monthly tick is not predicted, so it can start as the second tick of a frame.
- After it, the average stays inflated for about four ticks, so those frames are cut to one tick for no reason.

**Change:**

- Keep a learned cost table by day of year (360 bins). Stellaris work is periodic, so the table converges in one game year.
- Ask the table for the *next* tick's cost in `bs_tick_is_last`.
- **Pre-position:** present just before a heavy tick, and start it first in its frame.
- Keep heavy ticks out of the ordinary average.

This also tells the stutter guard exactly when to arm. **Risk: very low.** Ideal Blood work: a table, a clock and a predictor.

### 4.2 Add our own pump points (medium)

The 7C guard can only draw where Paradox placed a pump call. Unknown today: how those calls are spread inside a monthly tick.

- Log the longest gap between pump opportunities per heavy tick.
- Where the gap is a serial loop over countries or planets, patch the loop's back edge to call `bs_maybe_pump()`.
- **Not inside a parallel job:** workers would be writing while render reads.

**Risk: medium.** A frame drawn between two countries may show a half-updated month. Vanilla's own mid-tick frames have the same property.

### 4.3 Spread the country AI over the month (opt-in, not bit-identical)

- `CCountry::MonthlyUpdateStrategy` (`+0x8930ac`) was 187 of 317 monthly samples [R], about 59% of the monthly tick.
- Run each country's strategy on day `country_id % 30` instead of all on day 1. Every country still gets one update a month.
- `--play60` is already not bit-identical (opinion cache), so this fits that preset. Keep it out of any lossless mode and out of multiplayer.
- **Risk: medium.** Some shared strategic data may be rebuilt once on day 1 and assumed fresh by all countries. Read `+0x892f84` first.
- **Reward:** the largest single piece of the monthly spike becomes 30 small pieces.

### 4.4 Use the idle cores before the spike

Days 20–30 have slack on seven P-cores. Fill it with work the monthly tick will ask for, keyed and validated like the A2 memo:

- hyperlane rows for the sources the AI used last month (7D builds the solver; this decides *when* it runs),
- country-pair flags for all pairs,
- opinion cache entries.

A stale entry is a miss, never a wrong answer. **Risk: low to medium.**

---

## 5. Other stutter sources

Ranked by my prior. The ledger decides.

### 5.1 Lazy pipeline, shader and texture work (classic translation-layer hitch)

- Apple's GL-on-Metal layer builds a Metal pipeline at the first draw of each new combination of program, vertex layout and blend state [H]. The first big battle, first explosion and first event picture each pay it.
- **Journal:** record every combination seen, per game build, in a file. On the loading screen, replay each one with a zero-area draw into an offscreen target.
- **Textures:** on a low-priority thread at launch, read the `gfx/` files the journal lists so first use is a memory copy, not a disk read.
- **Evidence needed:** first-use events lining up with ledger hitches. **Risk: low.** Worst case is a longer load.

### 5.2 Mass death (500 corvettes explode)

| Cause [H] | Fix |
|---|---|
| Thousands of frees in one tick | Interpose `free` and `operator delete` [D]: during a tick, push pointers to a ring and free them on a helper thread |
| Job-pool deallocator behind a mutex (`+0x278d8bc`, 156 mutex waits in the Phase 1 profile [R]; no patch in the shim [C]) | Per-thread free lists in front of it |
| Hundreds of identical sound events | Cap identical events per frame to about 4 |
| Explosion emitters all spawned in one frame | Spread spawns over 3–4 frames (extends the smart particle cap) |
| Outliner rebuilt once per destroyed fleet | Section 5.3 |

Average `malloc` cost is about 1% [R], so this is purely a tail fix. **Do not build before the ledger shows it.**

### 5.3 A chore arbiter for deferrable main-thread work

Outliner rebuilds (`COutlinerGroupFleet` and friends [D]), map-icon refresh, tooltip rebuilds, texture uploads and the autosave trigger all fire whenever they like, often on the same frame as a heavy tick.

- One Blood scheduler, one rule: **at most one chore per frame, and none on a frame the calendar marks heavy.**
- Each chore needs its dirty flag or call site found. Start with the outliner: coalesce to 5 Hz.

**Risk: medium per chore**, low for the scheduler.

### 5.4 Skip GUI drawing when nothing changed

GUI draw was 4.7 ms per frame in battle [R]. Hash the GUI's vertex and state stream each frame. If it matches the last frame, blit a cached texture instead of issuing the draws. Unlike a fixed 30 Hz GUI, this is lossless and adds no input lag. **Risk: medium** (finding the GUI pass boundaries).

### 5.5 Motion at Fastest speed

- The speed table gives Fastest an interval of 0.0 [D]. If ship interpolation divides elapsed time by that interval, ships jump once per tick [H].
- Ticks per frame also vary, so even perfectly paced frames show uneven motion.
- **Fix:** feed the interpolator a smoothed simulation clock that advances at the measured tick rate.
- Needs the `smooth` byte (`+0x35b5d00`) and its readers traced. **Risk: medium. Visual only.**

### 5.6 Reprojection during stalls (bold)

Virtual-reality runtimes re-show the last frame under the newest head pose when the app is late. The galaxy map is nearly flat, so the same trick fits.

- A watchdog thread notices no present for more than 1.5 frames.
- It shifts and scales the last frame (kept as an IOSurface) by the camera motion it predicts from the mouse and keys, on a Core Animation layer. The window server applies that transform out of process, so a blocked main thread does not matter.
- Needs the GUI on its own layer and a margin of overscan.

**Risk: very high.** Reward: any stall of 30–150 ms disappears while panning. Last resort.

---

## 6. Throughput: break the serial frame

### 6.1 Pipelined frame: record GL calls, replay on a second thread (bold, largest win)

**Today:** `frame = tick + render`. **Pipelined:** `frame = max(tick + record, replay)`.

| Battle, `--play60-max` [E] | Tick | Render | Frame | FPS |
|---|---:|---:|---:|---:|
| Today | 13 | 17–25 | 30–38 | 26–33 |
| Pipelined, record cost 5 ms | 13 + 5 | 17–25 on thread 2 | 18–25 | **40–55** |

**Why the `kCGLCEMPEngine` result does not rule this out:**

- It was measured on a synthetic frame [R]. If that frame had no simulation work to overlap, there was nothing to gain [H].
- Apple's queue is bounded and blocks. Ours holds a whole frame.
- The game imports `glGetError` directly [D]. Under Apple's engine each call forces a full sync [H]. Ours can answer from a shadow state.

**Design:**

- The game reaches most of GL through a backend function table; only 44 `gl*` symbols are direct imports [D]. Wrap the table.
- Each entry appends an opcode and its arguments to a per-frame buffer. Pointer arguments are copied.
- Calls that return a value need a rule each: `glGetError` → `GL_NO_ERROR`; `glGen*` → from a pool the replay thread refills; `glGetUniformLocation` → cached; `glReadPixels` → sync (screenshots only).
- Swap hands the buffer to the replay thread and waits only if the previous frame is still replaying.
- Precedent: Mesa's `glthread` does exactly this for CPU-bound games.

**Cost:** one frame of extra input latency; memory for copies. **Risk: high.** Any missed sync point is a rendering bug.

**Stage 0, no risk:** count sync-forcing calls per frame, and bench the record cost for a real frame's call stream [B]. If recording costs more than about 8 ms, stop.

### 6.2 Overlap next-tick preparation with render (medium)

While the main thread renders, the game state does not change and nine workers are parked. Any pure function of that state the next tick will need can run then:

- `BuildPotentialTargetsData` for every fleet (4.85 ms/tick serial before A2 [R]),
- country-pair flags for all pairs,
- per-weapon range prefilters (7B builds the filter; this moves it out of the tick).

Each result carries the tick number and is checked as the A2 memo is. Player commands apply at tick start, after which stale entries are dropped.

**Reward:** 2–4 ms per battle tick [E]. **Risk: medium**; shadow mode first, as with A2.

### 6.3 Skip ships that cannot change (bold)

The ship job visits about 13,560 ships per tick; about 3,200 are fighting [R].

- **Predictor:** a ship is dormant when it is docked or idle, out of combat, at full health and has no pending order.
- **Shadow mode:** run the update anyway and compare the ship's bytes before and after. Promote a condition only after zero differences over a long run.
- Wake on order change, combat start, modifier change and every monthly tick.

**Risk: high** if a wake condition is missed; the shadow run is the whole safety case. **Reward:** up to 1–2 ms/tick [E].

### 6.4 Automatic mesh LOD without touching assets (only if the GPU is the limit)

- The ship `.gfx` files define no LODs, and a Cetana Harrier hull is 8,114 triangles [R].
- At load, simplify each mesh's **index buffer only** (quadric simplification, same vertex buffer) to 50%, 25% and 10%.
- Vertices are untouched, so skin weights still work: **this covers the skinned Harriers that instancing skips.**
- B3 already owns the instanced draw, so LOD is a different index range per distance bucket. 100% of hulls stay visible.

**Gate:** GPU time is still unmeasured. Run once at half resolution; if FPS does not move, the GPU is not the limit and this is not worth building. **Risk: low to medium (visual).**

### 6.5 Flatten script triggers (bold)

Trigger trees are evaluated by a virtual call per node [H]. Compile each hot tree once into a flat tape: opcodes for the 30 most common trigger types, short-circuit jumps, a fallback opcode that calls the original node. No machine code is generated, so nothing needs to be executable.

**Gate:** the share of daily and monthly tick time inside trigger evaluation, which no profile here has totalled. **Risk: high.** Do not start without that number.

### 6.6 Small, safe leftovers

| Idea | Saves [E] |
|---|---|
| Write B3 instance data straight into an IOSurface-backed rectangle texture; pack it on workers | 0.2–0.5 ms/frame |
| Keep freed blocks over 128 KB on a per-size list instead of returning them to the kernel (only if the ledger shows page-fault bursts) | tail only |
| Lower worker spin when `thermalState` rises, to protect long sessions | long-run `p99` drift |

---

## 7. Dead ends: nothing to get

| Idea | Why not |
|---|---|
| AMX or SME | The M1 Pro has no SME, and its AMX unit is reachable only through Accelerate. The simulation is pointer chasing, not dense matrices |
| Huge pages | Not available to user processes on arm64 macOS |
| Pinning threads to P-cores | No affinity API on Apple Silicon. QoS is already set |
| Excluding the two E-cores from jobs | With chunk 16, a slow core delays a join by one small chunk at most |
| A general slab allocator for speed | `malloc` and `free` are about 1% of simulation samples [R]. Only the tail matters (section 5.2) |
| Relocating hot code for cache locality | The hot set is small against a 192 KB L1 instruction cache |
| `kCGLCEMPEngine` as shipped | Blocks on its own queue [R]. Section 6.1 replaces it |
| MetalFX upscaling of the whole frame | Blurs the GUI text |
| Skipping the autosave wait | Corrupts saves. Section 2 keeps the snapshot consistent |

---

## 8. Order of work

| # | Task | Moves | Risk |
|---|---|---|---|
| 1 | Hitch ledger with vblank index (section 1) | Ranks everything below | None |
| 2 | Autosave Level 0 render-through, Level 1 deferral | `p1_low`: removes about half of the worst-frame time [E] | Low |
| 3 | Calendar-aware governor (4.1) | `p99`, and makes the guard precise | Very low |
| 4 | Vblank-anchored deadline and cadence lock (3.2, 3.3) | What the eye sees; new `photon_p99` | Low |
| 5 | Full-screen experiments: Adaptive-Sync step 1, Game Mode (3.4, 3.5) | Possibly free judder removal | None |
| 6 | Autosave Level 2: deflate level 1 and sectioned writer | Stall 710 → about 220 ms | Medium |
| 7 | Whatever the ledger blames next: pipeline journal (5.1), chore arbiter (5.3), mass death (5.2) | `p99` | Low to medium |
| 8 | Render-overlap precompute (6.2) | 2–4 ms per battle tick | Medium |
| 9 | Pipelined GL, stage 0 first (6.1) | Battle FPS 26–33 → 40–55 [E] | High |
| 10 | `fork()` snapshot, Metal present, AI dithering, reprojection | Last of the tail | High |

## 9. Still unknown

- Whether the Phase 6B year included its two autosaves.
- Whether the pump flag is set inside the save wait.
- Whether the save writer has shared state that blocks sectioning.
- Whether an OpenGL window gets Adaptive-Sync in native full screen.
- GPU time per frame.
- How many GL calls per frame force a sync.
- Whether ship interpolation runs at Fastest speed.

## Sources

- [Optimize for variable refresh rate displays, WWDC21](https://developer.apple.com/wwdc21/10147)
- [`present(afterMinimumDuration:)`](https://developer.apple.com/documentation/metal/mtldrawable/present(afterminimumduration:))
- [MTKView fullscreen stutter, Apple Developer Forums](https://developer.apple.com/forums/thread/733033)
- [Use Game Mode on Mac, Apple Support](https://support.apple.com/HT213658)
- [What triggers Game Mode?, Apple Developer Forums](https://developer.apple.com/forums/thread/764575)
- [Game Mode for games run by game launcher apps, Apple Developer Forums](https://developer.apple.com/forums/thread/830674)
