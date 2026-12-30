# Phase 8+: where the frame drops come from, and where the ceiling is

Target: Stellaris 4.6.2 (9281), arm64, UUID `7187791D-5227-3B7C-A4D1-E39760ED1DA2`, M1 Pro (8P + 2E). Offsets are from `__TEXT` = `0x100000000`.

| Label | Meaning |
|---|---|
| **[D]** | Read in the disassembly, `__DATA`, or our own `shim/` source |
| **[P]** | Counted in a profile in `profiles/` |
| **[L]** | From `/tmp/blood_stellaris.log`, real runs |
| **[M]** | Output of my replay model of the frame governor (section 7) |
| **[E]** | Estimate |

Nothing was launched, hooked or patched. I did not read the Astra or Fable ceiling docs, so this is an independent opinion.

---

## 0. Verdict

1. **Phase 7C's stutter guard cannot fix the two worst hitches of the year.** They are autosaves, they happen outside a tick, and **we cause the freeze ourselves**. The game draws frames while saving, but only when `ticks_per_turn == 1`; we leave it at 16. The fix is about two lines.
2. **Only one stretch over 20 ms has no pump: the monthly country-AI job**, about 40 ms, joined at `+0x7dc31c`. DailyUpdate, MicroUpdate and the rest of MonthlyUpdate are pumped well enough. Phase 7D is the fix for this stretch, and that matters more than its seconds.
3. **The largest `one_year` gain left is in our governor, not the game.** 27% of main-loop passes run ticks and then draw nothing [L]. The cause is that one 20 ms daily tick inflates the average tick cost. Predicting by tick type is worth about **5–6 s** [M].
4. **Our spin-then-park patch has a side effect.** It pushes the game's "wake one worker" into a fallback that locks all of them. That path went from 0.1–0.7% to 3.3–4.9% of tick time [P].
5. **Ceiling, peacetime at Fastest:** `one_year` about **28 s** realistic, **about 20 s** practical floor at 60 FPS. 1% low about **35–40 FPS** realistic, about 47 at the floor. All [M].
6. **Ceiling, 3,200-ship battle, full view, lossless:** about **28–32 FPS** [E]. 60 is not reachable there.

**Warning:** in the model, Phase 7 alone leaves `one_year` at about 38 s. The guard spends about as much time drawing extra frames as the sim work saves.

---

## 1. What makes up the 1% low

`p1_low_fps` is the mean of the slowest 1% of frames. In a year that is only 18–20 frames. From three un-sampled `one_year` runs [L]:

| Run (pid) | Slowest frames | Their total | Time in autosave wait | 1% low | Without the wait |
|---|---:|---:|---:|---:|---:|
| 67996 (Phase 6B) | 19 | 2,754 ms | 709.6 ms (26%) | 6.9 | 9.3 |
| 56725 | 20 | 2,564 ms | 707.5 ms (28%) | 7.8 | 10.8 |
| 50047 | 18 | 2,571 ms | 710.9 ms (28%) | 7.0 | 9.7 |

Peacetime frames fall into three groups:

| Group | Per year | Size | Shows up as |
|---|---:|---:|---|
| Autosave wait | 2 | 389 ms and 320 ms, on top of that frame's monthly tick | 1% low |
| Monthly tick | 12 | about 117–124 ms per frame | 1% low |
| Daily tick | 360 | about 20 ms plus the rest of the frame | p95 (40 ms), and most of p99 |

- The monthly size comes from how the slowest-1% total grows between log lines. It also sets the profile scale used below: **1 sample is about 1.25 ms** in peacetime.
- The daily tick hits about 9 times a second, so it is the stutter you feel. The other two decide the 1% low.

**Battle runs are different.** In the 30 s runs most of the slowest frames fall in the first 5–15 s, with single frames of 580–720 ms [L]. The log cannot say what they are. Do not tune against battle 1% low until task 8.0 exists.

---

## 2. Pump audit

### 2.1 Where the pumps are [D]

A pump site calls the gate `+0x973d5c`, checks `smooth` (`+0x35b5d00`) and `ticks_per_turn == 1` (`+0x35b5cfc`), then calls `+0x7b3ce4`.

| Function | Inline gates | Blocking joins (`+0x2796b70`) | Pumping joins (`+0x2796970`) |
|---|---:|---:|---:|
| Tick `+0x7c6a5c` | 6 | 0 | 0 |
| MicroUpdate `+0x7c7de0` | 4 | 1 | 0 |
| DailyUpdate `+0x7c9140` | 68 | 26 | 8 |
| **MonthlyUpdate `+0x7db430`** | 10 | **5** | **0** |
| `save_game_task` `+0xc1f0b0` | 1, via `+0x7b3eb8` | – | – |

### 2.2 Longest stretch without a pump [P]

Main-thread samples between consecutive gates. Monthly numbers are for one monthly tick; daily and micro are averages per tick.

| Stretch | Samples | About | Over 20 ms? |
|---|---:|---:|---|
| **Monthly `+0x7dbfb0` → `+0x7dc37c`** | 32, 34, 35 in three profiles | **40–44 ms** | **Yes, the only one** |
| Monthly `+0x7dcc30` → `+0x7dcdc0` (`+0x1111f04`) | 18–20 | 23–25 ms total | No: it pumps inside (`+0x11135ac` fired in two profiles) |
| Monthly `+0x7dcb14` loop (`+0x26c688` per country) | 8–22 | 10–27 ms total | No: gate every third country |
| Monthly `+0x7db6c4` → `+0x7db768` (`+0x1df6718`) | 8–9 | 10–11 ms | No |
| Daily `+0x7d08e8` → `+0x7d0be0` (country loop) | 3.9 per day | 4.9 ms | No: gate every second country |
| Every other daily stretch | under 1.8 per day | under 2.3 ms | No |
| Micro, peacetime | 0.85 | 1.1 ms | No |
| Micro, battle (pre-Phase 4 profile) | 4.4 | 5–7 ms | No |

**The 40 ms stretch.** It is the join of the `MonthlyUpdateStrategy` job (`+0x892f84`). Nearly all of the main thread's own work there is hyperlane search: `+0xf34f64` → `+0x5bc110` → `+0x2c53e8` → `+0x310fe0`. The rest is waiting for the slowest country.

```
+7dc318 add  x0, x19, #0x18
+7dc31c bl   +0x2796b70        ; blocking join, no pump
+7dc37c bl   +0x973d5c         ; next gate
```

**Do not inject a pump there.** The game has a pumping join and uses it for eight daily jobs, but for none of the five monthly ones. I read that as "drawing is not safe here" [E]. Shorten the job instead.

### 2.3 The autosave freeze is ours [D][P][L]

```
+c1f340 ldr  x8, [x0, #0x10]      ; save task finished?
+c1f364 mov  w1, #1               ; "even outside a tick"
+c1f370 bl   +0x7b3eb8            ; draw a frame if due
+c1f37c bl   sleep_for(1 ms)      ; loop

+7b3f30 ldr  w8, [ticks_per_turn]
+7b3f34 cmp  w8, #1
+7b3f38 b.ne return               ; we keep it at max_n = 16
```

- `phase3_orphan_all_min2` (`ticks_per_turn` = 2): 308 samples in the sleep, **0 pump frames**.
- `baseline_one_year` (`ticks_per_turn` = 1): the sibling wait loop at `+0x96fe38` passes the same arguments, and it did draw (151 samples).
- 7C does not help: it lends the value 1 only between `tick_enter` and `tick_exit`. The save wait runs from `Idle` (`+0x7aba3c`), after the ticks.
- No profile shows vanilla drawing during an autosave. That part is [D] only.

### 2.4 Two gaps in the current guard [D, `shim/play.c`]

1. **`--play60-max` has no guard.** `guard_ms` is forced to 0 when `BS_SIM_SHARE_MIN > 0`. The sim-share path returns early when the *average* tick fits the frame. So a monthly tick after light ticks gets no pump at all.
2. **An 18 ms guard gives frames of about 26–30 ms.** It decides at 18 ms, then a pump frame still costs about 7.6 ms [M]. That keeps p99 near 31 ms after 7C.

---

## 3. The governor throws away 27% of main-loop passes

**Evidence [L], run 67996:** 2,543 passes ran ticks, but only 1,857 frames were presented. That leaves **686 passes with no frame**. The other two un-sampled runs show the same pattern.

**Cause [D]:**
- `tick_exit` keeps one average: `ema = (3*ema + cost) / 4`.
- `bs_deadline_last` ends the batch when `elapsed + 2.15*ema + tail > 16.67 ms`.
- One 21 ms daily tick lifts the average from 1.8 to 6.6 ms. The next 3–6 batches then stop after a single 1.5 ms tick.
- Those passes finish less than 8.3 ms after the last present, so `bs_play_render` does not force a frame and the game's own cap rejects it. Events, GUI and graphics updates were still paid for.

360 daily ticks at about 2 lost passes each gives roughly 700, which matches 686.

**The phase is known in advance [D]:**

```
+7c6b68 ldr w8, [gamestate, #8]
+7c6b6c add w8, w8, #1            ; tick of the day, reset to 0 at +0x7c6d28
+7c6b70 str w8, [gamestate, #8]
+7c6c0c msub ...                  ; phase = value % 10: 0 = daily, 4 = AI
```

Monthly runs when the month from date `[gamestate+0xb8]` changes (`+0x7c71c0`); months have 30 days (`+0xd7ebc8`).

---

## 4. Ranked Phase 8+ list

Rules of thumb from the model, at 60 FPS: **1 ms less per frame saves about 3 s of `one_year`; 1 s less sim saves about 1.8 s.** Rows are not additive. Section 5 has the running total.

| # | Work | Peacetime gain | Battle gain | Risk |
|---|---|---|---|---|
| **8.0** | Worst-frame recorder | Makes every row below provable | Same | None |
| **8.1** | Draw during autosave | 1% low 14 → 29 FPS after Phase 7 [M] | Same freeze removed (480–550 ms each [L]) | Low |
| **8.2** | Tick-type-aware governor | **`one_year` −5 to −6 s** [M] | About 0: always one tick per frame | Low |
| **8.3** | Real "wake one" for spinning workers | About −0.6 s of sim, −1 s `one_year` | About −0.3 to −0.5 ms/tick [E] | Medium |
| **8.4** | Guard: cover `--play60-max`, look ahead, 14 ms | p99 32 → 25 ms, 1% low 28 → 39, costs about 1.5 s [M] | Protects monthly ticks in the max preset | Low |
| **8.5** | Judge 7D by the 40 ms stretch, not by seconds | Longest frame 65 → about 45–55 ms [M] | Same | As 7D |
| **8.6** | Fill the opinion cache in parallel | −0.5 to −0.7 s of sim; halves the 4.9 ms daily stretch | Small | Medium |
| **8.7** | Lock presents to the 120 Hz display | Even motion; no FPS gain | **40 FPS lock looks better than a loose 43** | Low |
| **8.8** | Smaller chunks for the fleet-movement joins | −0.2 to −0.35 s of sim | About −0.1 ms/tick | Low |
| **8.9** | Draw all trails from one buffer | Up to −0.8 ms/frame, about −2 s | Up to −0.5 ms/frame | Medium |
| **8.10** | Redraw the GUI at 30 Hz into a texture | −0.5 ms/frame, about −1.5 s | About −2.3 ms/frame | Medium to high |
| **8.11** | Ship graphics update `+0x17f74f8`: skip off-screen ships | −0.3 ms/frame | −1 to −2 ms/frame | Medium, probe first |

### 8.0 Worst-frame recorder
Keep the 32 slowest frames. For each: milliseconds in tick, pump, save wait, GUI/update, render and present; the tick phase; and the return address of the gate that started the longest gap. All the timestamps already pass through `play.c`. **Also take a new profile:** every file in `profiles/` predates Phase 4, so today's per-frame costs are not measured anywhere.

### 8.1 Draw during autosave
In `save_wait_detour`, before calling the original sleep:

```c
if (V.gov_live && pthread_main_np()) { V.current_n = 1; *V.ticks_per_turn = 1; }
```

- `bs_gov_before_turn` already rewrites the value before the next tick, so nothing needs restoring. Setting `current_n` too avoids the false "console?" warning.
- Never skip the wait: that would corrupt saves.
- The save runs on a worker, so frames drawn meanwhile are nearly free.
- **Check:** load an autosave made while drawing, and compare its size and contents with one from vanilla.

### 8.2 Tick-type-aware governor
Keep four averages (micro, AI, daily, monthly). In `bs_tick_is_last`, look up the types of the next two ticks from `([gamestate+8] + 1) % 10` and the date, and use those instead of `ema` and `1.15*ema`.

- `bs_tick` already receives the gamestate pointer as its first argument.
- **Check:** passes without a frame should fall from 686 to under 150 per year. If they do not, this diagnosis is wrong.

### 8.3 Real "wake one"
**[D]** `+0x2795c70(pool, w1 = 0)` looks for a slot whose flag at `+0x70` is 1 (parked). If it finds none, it loops over **every** slot: lock mutex, set flag to 2, unlock (`+0x2795d58`–`+0x2795d88`). Our spinning workers have flag 0, so they are never found.

| Main thread, share of tick samples in that fallback [P] | |
|---|---|
| Four profiles without the spin patch | 0.7, 0.1, 0.6, 0.6% |
| Four profiles with it | 4.9, 4.4, 4.7, 3.3% |

Setting every flag also wakes every spinner for each job: 1.35M wake-ups in 3,594 ticks, about 375 per tick [L].

**Design:** a shim-owned state per slot.
- Spinner: set `SPINNING`, spin, then CAS `SPINNING → NONE` before the real park. If that CAS fails it was signalled, so return.
- Waker (entry hook, `w1 == 0`): CAS one slot `SPINNING → SIGNALLED` and return. If there is none, call the original.
- **Do not** CAS the game's own flag. The game writes it with a plain store under the mutex, so a wake-up could be lost.

**Free test first:** `BS_WORKER_SPIN_US=200`. It changes how often workers park (272k per year today), not the fallback, so it shows how much the parking half costs.

### 8.4 Guard
1. In `tick_enter`, when the sim-share branch would return early, fall through to the guard.
2. Look ahead: remember the usual gap after each gate, keyed by return address. Say "yes" early if a long gap follows. The gate at `+0x7dbfb0` is the one that matters.
3. Lower the threshold to 14 ms for the FPS preset; keep 18 for speed. Going lower costs too much:

| Guard | `one_year` | p99 |
|---:|---:|---:|
| 18 ms | 34.6 s | 32.5 ms |
| **14 ms** | **35.8 s** | **28.5 ms** |
| 11 ms | 38.5 s | 26.6 ms |
| 9 ms | 44.0 s | 23.8 ms |

(Model, with 8.1, 8.2 and 7D in place, without look-ahead.)

### 8.5 Hyperlane rows (7D)
`re_hyperlane_wire.md` says to build it only if misses cost more than about 20 ms per monthly tick. **They do:** the stretch is 40–44 ms in every profile that contains a monthly tick, and search is most of the main thread's work in it. The cache is not the culprit: unreachable results are stored (`+0x2c55d0`) and it is cleared only when the usable set changes (`+0x262348`).

### 8.6 Fill the opinion cache in parallel
**[P]** The daily country loop calls `+0x34bb10` serially. 71 of its 74 samples are `GetOpinion`: 2.3 ms per day and **23% of all serial daily work**, even with the cache (48% hit rate, about 200 misses a day [L]).

**Design:** record the (country, other) pairs that missed yesterday. Compute them at the end of an existing per-country parallel job in the same tick (`+0x87c5d8`, joined at `+0x7d01a8`). The serial loop then hits.
- Use the game's worker threads, not our own: this code uses per-thread job indices.
- The accuracy limit is the one the cache already has: a value is reused within one tick.

### 8.7 Lock presents to the display
We force the swap interval to 0 and present at about 62 FPS on a 120 Hz panel.
- Even perfectly regular 62.1 FPS shows 6.8% of frames for one refresh instead of two. Regular 43.4 FPS mixes two and three refreshes, 24% to 76%.
- With real jitter, only about half of frames get exactly two refreshes [M].

**Design:** a CVDisplayLink in the shim publishes the refresh times. The governor's deadline becomes "the second refresh after the last present" (the third for battles, 40 FPS). Fill spare time with ticks, not sleep. Measure refreshes per frame, because FPS will not show this.

### 8.8–8.11, short notes
- **8.8:** joins `+0x11b4c74`, `+0x11b6ec8`, `+0x11b3b78` and `+0x11b5d88` wait 59 samples against 67 of own work [P]. Same idea as A1, but these functions get their chunk size from a caller I did not trace.
- **8.9:** trails cost about 1.0 ms/frame before Phase 4 [P], with 112 separate uploads and draws per frame today [L]. Check first that per-trail uniforms can move into the vertices.
- **8.10:** drawing sprites and text (`+0x287d1bc`) is about 1.0 ms/frame peacetime. The tree walk `+0x287ce34` is only about 0.1 ms, so **hidden-widget culling is dead**.
- **8.11:** the loop `+0x1b42248` calls `+0x1b3cbbc` for every ship on the main thread. I did not find a visibility test in it, but I did not read the callee.

---

## 5. Running total, peacetime [M]

| State | `one_year` | avg FPS | p99 | 1% low |
|---|---:|---:|---:|---:|
| Phase 6B, measured | 38.7 s | 48.0 | 58.3 ms | 6.9 |
| Phase 6B, model | 37.4 s | 49.9 | 56.0 ms | 7.2 |
| Phase 7 as designed (guard, 7D wired, sim −5%) | 38.0 s | 54 | 32 ms | 14 |
| + 8.1 autosave | 37.8 s | 55 | 31 ms | **29** |
| + 8.2 governor | **33.2 s** | 55 | 32 ms | 28 |
| + 8.3 wake-one | 32.0 s | 55 | 32 ms | 28 |
| + 8.4 guard | 33.5 s | 58 | **25 ms** | **39** |
| + 8.6, 8.8 | 31.9 s | 58 | 25 ms | 35 |
| + 8.9, 8.10 | **27.8 s** | 61 | 23 ms | 39 |
| Practical floor | about 20 s | 60+ | 19 ms | 47 |

Differences of about 4 FPS in 1% low between rows are model noise.

---

## 6. Where the ceiling is

### Peacetime
At a fixed frame rate, `one_year = S / (1 − FPS × R)`. `S` is pure sim time and `R` is CPU time per frame.

- **S is about 15 s.** On the main thread it is 44% serial code, 32% its own share of parallel jobs, and 24% waiting or waking [P].
- Remove **all** waiting and S is 11.5 s. Add a good result from prefetching and it is about 10–10.5 s. Below that, serial DailyUpdate must run in parallel, which changes update order and therefore game results.
- **R is about 9.6 ms** in the model. I can name reductions down to about 5.5 ms, not lower, without a new renderer.
- Those two limits give the 20 s floor.

**1% low** is limited by the longest stretch we cannot pump plus one pump frame: about 12 + 7.6 ms after 7D, or about 50 FPS. A true 60 FPS 1% low would need a pump roughly every 9 ms, which costs about 9 s of `one_year`.

### Battle, full 14,851-mesh view, lossless [E]

| Step | Frame |
|---|---:|
| Today: tick 14.2 + everything else 33.2 [L] | 47–48 ms (20.8 FPS) |
| After 7A, 7B and the 7C particle work | about 40 ms (25 FPS) |
| + 8.3, 8.8, 8.9, 8.10, 8.11 | about 35 ms (28 FPS) |
| + sim share 25%, slower battle | about 31 ms (32 FPS) |

GPU time has never been measured, and could be the real limit above 30 FPS. Check once with `multi_sampling=0` before building 8.9–8.11. For smaller views, lock 40 FPS (8.7).

### Stop here

| Idea | Why it is not worth it |
|---|---|
| Hidden-widget culling | 0.1 ms/frame |
| More cursor work | 46 calls get through per year |
| Pump inside the monthly AI job | The game avoids it; 7D removes the need |
| Making worker jobs faster in general | Only 32% of main tick time is job work, shared with 9 mostly idle workers |
| Guard below 11 ms | Costs more sim speed than it returns |
| Parallel serial DailyUpdate | Changes game results |

**Diminishing returns start after 8.4.** Tasks 8.0–8.4 are small changes to our own shim and give most of the smoothness plus 5 s. Tasks 8.6–8.10 buy about 5–6 s more for much more risk. After those, I found nothing worth more than about 0.3 ms per frame or 0.3 s per year.

---

## 7. How far to trust this

- **The model** replays `play.c`'s governor with tick costs from `phase3_orphan_all_min2`. Three per-frame costs and the noise level were fitted to run 67996. It then gives 2,428 passes (2,543 measured), 1,863 frames (1,857) and p95 of 38 ms (40).
- The 8.2 saving was 5.4–7.4 s across five different splits of the frame cost, and 4.6 s on top of the guard. **The mechanism is solid; the seconds are not measured.**
- The model's largest frame cost, 4 ms between a present and the next tick, is not explained by any profile. Task 8.0 should find it.
- Monthly numbers come from one monthly tick per profile. Four profiles agree within 25%.
- 8.6, 8.8 and 8.11 are read from code and samples only.

### Order of work
1. 8.0 and 8.1 together, then one un-sampled `one_year`.
2. 8.2, then another run. Expect about 33 s with the guard on.
3. 8.4, then 8.3 behind its own flag.
4. New profile. Re-rank everything below 8.5 from it.

### Verified bytes
FNV-1a 64, same function as the shim; it reproduces the shim's hash for `+0xc1f340`.

| Site | Offset | Length | Hash |
|---|---|---:|---|
| Wake function | `+0x2795c70` | `0x180` | `0x644f11afc8bc31eb` |
| Park function | `+0x2795a94` | `0x80` | `0x21a37ddebfea3542` |
| Get-job function | `+0x279a100` | `0x29c` | `0x2c61dd0a72f4005f` |
| Pump-if-due | `+0x7b3eb8` | `0xac` | `0x236428b815f889ca` |
| Save wait and setup | `+0xc1f310` | `0x80` | `0xe882871864049f2e` |
| Tick phase calculation | `+0x7c6bf0` | `0x24` | `0xb848045870f5c72d` |
| Month comparison | `+0x7c71bc` | `0x28` | `0x10d9da97ddce0f93` |
| Monthly AI join | `+0x7dc2dc` | `0x44` | `0xbac1404aec37c42c` |
| Monthly AI job body | `+0x892f84` | `0x14c` | `0x4ba6a406abfb3ed` |
| Daily country loop calls | `+0x7d0b94` | `0x1c` | `0xb3a0360a44d3e3ec` |
| Focus card check | `+0x34bb10` | `0x174` | `0xd05c2fb1b743b6b8` |

First 16 bytes of `+0x2795c70`: `f8 5f bc a9 f6 57 01 a9 f4 4f 02 a9 fd 7b 03 a9` (not PC-relative).
