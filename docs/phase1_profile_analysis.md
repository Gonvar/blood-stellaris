# Phase 1 post-hook profile analysis

Input: `profiles/phase1_one_year.sample.txt` (10 s, 4443 samples per thread, redraw gate throttled to 4 Hz, `one_year` = 51.454 s).
Binary: Stellaris 4.6.2 arm64, UUID `7187791D-…`. All offsets are from `__TEXT` = `0x100000000`. Machine: M1 Pro, 8P + 2E.
Method: call-tree attribution with `LC_FUNCTION_STARTS`, `otool -tv` disassembly, RTTI and string refs. Names without RTTI or strings are marked "(inferred)". **Nothing was hooked or run for this analysis.**

## 0. Read this first

1. **The #1 leaf `+0x279a2b4` is the job system's idle spin, not work.** Fixing it frees CPU, not wall time.
2. **Most of the other top "hot leaves" are probably not hot.** Seven of the nine `Task_N` threads each have one single instruction holding 184–209 samples (one of those is the spinner). The work leaves (`255d4c`, `2801a4`, `42e6c`, `4410dc`, `523918`, `c270b8`) put all or nearly all their samples on one PC, which a real loop or function does not do, and none of `255d4c`, `2801a4`, `42e6c`, `4410dc`, `523918` appears in the baseline top-of-stack list. It looks like one ~190-sample stretch where the workers did not advance (a sampler artifact or a process-wide stall; the cause is unknown). **Take 2–3 more samples before optimizing anything based on those offsets.**
3. **The window contains no `MonthlyUpdate` tick** (0 samples in `+0x7db430`, `+0x892f84`). The budget below covers daily, micro and AI only.
4. Seconds are `main-thread share × 51.454 s`. That is an extrapolation from a 10 s window; treat them as rough.

## 1. The `+0x279a2b4` hotspot

### What it is

| Function | Role (inferred from disassembly) |
|---|---|
| `+0x279c660` → `+0x2797888` | worker thread main loop |
| `+0x279a100`–`+0x279a39c` | `bool try_get_job(Worker *x0, Job **x1)`: local deque, then pool queue, else park |
| `+0x2799dbc` | `run_job(Worker *x0, Job *x1)`; returns at once when `x1 == NULL` |
| `+0x2795a94` | park: `std::mutex` + `condition_variable::wait` |

The loop is `do { run_job(w, job); } while (try_get_job(w, &job));`.

Per pool, `[pool+0x80]` counts executing jobs (incremented in `run_job` at `+0x2799e08`) and `[pool+0xc0]` counts searching workers. In `try_get_job`, the **last searcher** does not park while any job is executing:

```
279a2a8 ldaddal w9, w8, [x8]     ; searchers--
279a2ac cmp  w8, #0x1
279a2b0 b.ne 279a2d8             ; not the last searcher -> park
279a2b4 ldr  w8, [x19, #0x80]    ; jobs executing?
279a2bc b.gt 279a24c             ; yes -> return true with job == NULL -> loop again
```

So it is a deliberate busy-wait that keeps one thief hot. Samples land on `+0x279a2b4` because it follows the contended `ldaddal`.

Cost: 1485 samples in the whole function across `Task_N` (1232 on `+0x279a2b4`), about **0.33 of one core**. Only `Task_N` threads show it.

`__psynch_mutexwait` (172) and `swtch_pri` (131) are separate things:
- 156 of the mutex waits are in `+0x278d8bc`, a mutex-protected pool deallocator reached when finished jobs are freed (`+0x2799f74`, `+0x2799dbc`).
- `swtch_pri` comes from `cthread_yield` in the group-wait helper `+0x2796b70` and from `+0x27919b4` under `+0x492050`.
- Thread-pool wakeups are minor (`__psynch_cvbroad` 51).

### Can a hook fix it?

Yes, safely, but expect **about 0 s wall gain**: there are 10 cores and about 1 busy worker core on average.

Hook `+0x279a100` (entry). Call the original; if it returns true and `*x1 == NULL`, bump a thread-local counter and back off (`wfe`/`yield`, then `sched_yield` after N empty rounds). Reset the counter on a real job. Return value and `*x1` stay unchanged, so game semantics do not change. Sleeping too long would add job latency.

Prologue: `f6 57 bd a9 f4 4f 01 a9 fd 7b 02 a9 fd 83 00 91 f4 03 00 aa 08 00 40 f9` (not PC-relative).

## 2. Main thread budget

| Main thread | Samples | % of 4443 |
|---|---|---|
| Pure simulation under `+0x24e5b28`, pump excluded | 2526 | 56.9 |
| Pump `+0x7b3ce4` (mid-tick redraws) | 1227 | 27.6 |
| Outer frame / render / other | 690 | 15.5 |

Pure sim is about 29 s of 51.45 s. The pump share is probably inflated, because the gate is wall-clock based and `sample` suspends the process.

### By phase

| Phase | Samples | % of pure sim | ~s | Real work | Waiting on workers | Gate-hook code |
|---|---|---|---|---|---|---|
| DailyUpdate `+0x7c9140` | 1049 | 41.5 | 12.2 | 827 | 66 | 156 |
| MicroUpdate `+0x7c7de0` | 721 | 28.5 | 8.3 | 666 | 41 | 14 |
| AI `+0x7c8f1c` → `+0x106c270` | 622 | 24.6 | 7.2 | 163 | 72 | 387 |
| Session update outside the tick | 127 | 5.0 | 1.5 | 106 | 21 | 0 |
| Tick, other | 7 | 0.3 | 0.1 | 7 | 0 | 0 |

The "gate-hook code" column is **inside spin-wait loops**, so it is also waiting. Every site checked (`+0x106da38`, `+0x12b2e1c`, `+0x7d581c`, `+0x7cf30c`, `+0x7ded48`) has this shape:

```
while (!group_done()) { if (!help_one_job()) yield; if (gate()) pump(); }
```

AI is therefore ~74% waiting. The stall in §0 falls in this phase, so the AI share is probably overstated by up to ~190 samples.

### Every subsystem ≥10 samples (% of pure sim)

"job" = a parallel-for body the main thread runs itself while waiting. "serial" = main-thread only code.

**DailyUpdate**

| % | Samples | Offset | What |
|---|---|---|---|
| 6.2 | 156 | gate hook | wait loops |
| 4.9 | 124 | `+0x87c5d8` | `DailyUpdate::$_127` → `+0x261990` (country diplomacy/access, inferred from `ACCESS_EXPELLED` in `+0x291688`) |
| 4.0 | 102 | `+0x879290` | `$_123` → `+0x25f364` per-country empire size / navy |
| 2.9 | 72 | `+0x87ace0` | `$_125` → `+0x2614ac` |
| 2.6 | 66 | | wait/yield |
| 2.3 | 58 | `+0x34bb10` | trigger evaluation |
| 1.7 | 43 | `+0x885d3c` | ship `DailyUpdateSelfDontReadOthers` |
| 1.5 | 38 | `+0x12b2914` | `CPlanetManager::DailyUpdate` serial part |
| 1.5 | 37 | `+0x88346c` | `$_137` |
| 1.2 | 30 | `+0x87a064` | `$_124` |
| 1.0 | 26 | `+0x887840` | `$_141` |
| 1.0 | 25 | `+0x1114584` | colony daily update |
| 1.0 | 24 | `+0x1147520` | fleet (`fleet.cpp`) |
| 0.9 | 23 | `+0x265480` | country edicts |
| 0.9 | 22 | `+0x12cbea0` | ship design autogeneration |
| 0.8 | 19 | `+0x12ce9a0` | unidentified |
| 0.6 | 16 | `+0x877710` | `$_122` |
| 0.6 | 15 | `+0x87ded0` | `$_129` |
| 0.5 | 13 | `+0x12b68f4` | planets non-blocking `$_3` |
| 0.4 | 10 | `+0xc48f1c` | unidentified |

**MicroUpdate**

| % | Samples | Offset | What |
|---|---|---|---|
| 7.7 | 194 | `+0x11b6c80` | `SShipMoveUpdateFunc`: per-fleet movement |
| 3.6 | 90 | `+0x8463ac` | `CShipUpdateParallelFunc` |
| 2.9 | 74 | `+0x12d8ce8` | unidentified serial |
| 1.6 | 41 | | wait/yield |
| 1.5 | 38 | `+0xd9d874` | `CTargeting` build potential targets |
| 1.2 | 31 | `+0x1143a88` | unidentified serial |
| 1.1 | 27 | `+0x854d9c` | `MicroUpdate::$_28` |
| 1.0 | 24 | `+0x11b7d34` | `SShipMoveFinalizeFunc` |
| 0.8 | 20 | `+0x11b4a6c` | fleet movement stage |
| 0.8 | 19 | `+0x1306fc4` | fleet/ship auras (`ship_aura.cpp`) |
| 0.8 | 19 | `+0x1309e50` | `SFleetAuraUpdater` |
| 0.8 | 19 | `+0x11b5ae0` | `CFleetMoveUpdateFunc` |
| 0.6 | 16 | `+0x11aa858` | fleet movement driver, self |
| 0.6 | 14 | gate hook | |
| 0.5 | 12 | `+0xd988b4` | unidentified (targeting, inferred) |
| 0.4 | 10 | `+0x855ff4` | unidentified |
| 0.4 | 10 | `+0x7de540` | ship update driver, self |

`+0x11aa858` (`fleet_movement.cpp` `MicroUpdate`) is 299 samples inclusive on main, about 3.5 s: the largest single real-work block.

**AI**: gate hook 15.3% (387), job `+0x106e798` 3.2% (81), `+0x106c270` self/helpers 3.0% (76), wait/yield 2.9% (72).

**Session update**: unattributed serial 3.4% (85), wait 0.8% (20), graph job `+0x279459c` 0.6% (14).

## 3. Worker jobs

Total real worker work (spin and the §0 stall removed) is ~3160 samples over 4443: **about 0.7 of a core across nine `Task_N` threads**. The simulation is overwhelmingly serial.

| Sample offset | Job start | Identity | Inclusive, all threads: raw / stall removed |
|---|---|---|---|
| `+0x106e8d8` | `+0x106e798` | `SParallelForRenderFrameIfNeeded<CUpdateAIFunctor>` (the whole AI update; 1242 is inclusive, not self) | ~1350 / 774 |
| (nested) | `+0x1069558` | `MakeAIDiplomaticAction::$_3` | 1196 / 396 |
| `+0x879408` | `+0x879290` | `DailyUpdate::$_123`: empire size / navy | 422 |
| `+0x87c658` | `+0x87c5d8` | `DailyUpdate::$_127` | 381 |
| `+0x11b6d60` | `+0x11b6c80` | `SShipMoveUpdateFunc` → `+0x12d8960(fleet)` | 411 |
| `+0x846514` | `+0x8463ac` | `CShipUpdateParallelFunc` → `+0x844a80` | 411 |
| `+0x12b5064` | `+0x12b4fd4` | planet manager non-blocking `$_1` → `.triggered_planet_modifiers` | 183 |

Inside the AI functor: `CAISpaceMonstersMinister` `+0x1037e24` (463), `CAIMilitaryMinister` `+0xffc620`, `CAIForeignMinister` `+0xf97964`, `CCountryAI` `+0xf32ab4`/`+0xf33010`, `CAIInteriorMinister` `+0xfabc9c`.

### Top leaf list

| Leaf | Samples | Function | Note |
|---|---|---|---|
| `+0xe34000` | 223 | `CRootTrigger` evaluate wrapper | real; ~825 inclusive after removing the stall |
| `+0x255d4c` | 209 | `+0x255d24`, one virtual call then tail call (diplomacy trigger path) | stall |
| `+0x2801a4` | 209 | `+0x27f430`, opinion modifiers | stall |
| `+0xc270b8` | 204 | trigger scope check | 191 of it stall |
| `+0x42e6c` | 201 | `+0x42d8c`, destructor under `CGameRules::AIShouldRestrictSystem` | stall |
| `+0x4410dc` | 191 | `+0x441060`, linear search (`CExclusiveDiplomacyModule`) | stall |
| `+0x523918` | 188 | scope handle → object resolve | stall |
| `+0x15eac58` | 137 | two-instruction getter in the GUI tree walk `+0x287ce34` | **render, not sim** |
| `+0x273b5f0` | 98 | deallocate thunk → `operator delete`, from planet modifiers | suspect (one tail-jump PC) |
| `+0x2cd414` | 88 | `mov w0,#1; ret` stub, under `+0x43b380` | suspect |
| `+0x527770` | 67 | `+0x527660`, planet triggered modifiers | real |
| `+0x131da2c` | 63 | ship design handle lookup, via empire size | real |
| `+0x30eb10` | 63 | `+0x30e6fc`, **hyperlane Dijkstra** | real, see below |
| `+0x1344658` | 58 | `+0x1344638`, small lookup with many callers | real |

### `+0x30eb10`: yes, it is hyperlane pathfinding

It is not the A* at `+0x310fe0` (0 samples here). It is a second search, a Dijkstra at `+0x30e6fc`–`+0x30ef1c`, just below it:

```
+0x1037e3c (CAISpaceMonstersMinister) -> +0x1038e3c  loop over candidate systems
  -> +0x5bbf0c  distance(table, owner, from, to): static matrix, unless owner has restrictions
    -> +0x2c5120  per-owner pair cache (mutex, hash on unordered pair); miss -> search
      -> +0x30e6fc  Dijkstra with early exit at `to`; binary heap, stack arrays sized by system count
           +0x30f350 edge filter (closed borders)   +0x31011c edge cost
      -> +0x30ef1c  inserts the found path into the cache
```

All 463 samples are on one worker. Of the 462 in `+0x30e6fc`: 227 self, 83 in the thread-local accessor `+0x1056e8`, 73 in `bzero`, 71 in the cache insert.

The game **already caches** results, including unreachable pairs. The waste left is one search, plus array setup, for every new target from the same source.

## 4. Phase 2 recommendations

Neither target is a sure multi-second win. The serial main-thread cost is spread over many large functions, and the two below are the best found.

### #1: hyperlane cache-miss path (`+0x30e6fc`, batched per `+0x1038e3c` loop)

| Offset | Arguments (from disassembly) | First 24 bytes |
|---|---|---|
| `+0x30e6fc` | `x0` from-system, `x1` to-system, `x2` callback object, `x3` owner**, `x4` cache shard, `x5` mutex; returns `x0` distance (1e5 fixed point), `x1` low 16 bits (`0xffff` = none) | `fc 6f ba a9 fa 67 01 a9 f8 5f 02 a9 f6 57 03 a9 f4 4f 04 a9 fd 7b 05 a9` |
| `+0x2c5120` | `x0` owner, `x1` from, `x2` to, `w3` mode | `ff 83 02 d1 fa 67 05 a9 f8 5f 06 a9 f6 57 07 a9 f4 4f 08 a9 fd 7b 09 a9` |
| `+0x5bbf0c` | `x0` distance table, `x1` owner, `x2` from, `x3` to; returns `x0` | `f8 5f bc a9 f6 57 01 a9 f4 4f 02 a9 fd 7b 03 a9 fd c3 00 91 08 2c 40 b9` |
| `+0x1038e3c` | `x0` minister data (candidate list `+0x38`, count `+0x44`), `x1` byte mask, `x2` owner, `x3` source system | `ff 03 02 d1 fc 6f 02 a9 fa 67 03 a9 f8 5f 04 a9 f6 57 05 a9 f4 4f 06 a9` |

None of these prologues is PC-relative.

Plan:
1. **Instrument first**: count and time `+0x30e6fc`, and count misses per `+0x1038e3c` call.
2. If misses per loop are well above 1, write a Blood multi-target Dijkstra: one search per (owner, source), reused heap and distance buffers, calling the game's `+0x30f350` and `+0x31011c` for edges so filters stay identical. `hyperlane.blood`'s prebuilt CSR weights cannot express the per-owner filter.
3. Compare every result with the original in a shadow mode before switching. Distances and the `x1` hop must match exactly, or saves and multiplayer diverge. Check whether `+0x30f350` depends on the target, and what its return code 2 does, before sharing one search.

Estimated saving: **~1–3 s; upper bound 5.4 s** (463 samples), and **0 if this worker is not the AI critical path**. The overlap with the main thread's ~459-sample AI wait suggests it may be, but that is not proven, and the §0 stall overlaps the same wait. The miss count per loop is unknown.

### #2: fleet movement (`+0x11aa858` → `+0x11b6c80` → `+0x12d8960`)

| Offset | Arguments | First 24 bytes |
|---|---|---|
| `+0x11aa858` | `x0` object, `x1 = x0+0x30` | `fc 6f ba a9 fa 67 01 a9 f8 5f 02 a9 f6 57 03 a9 f4 4f 04 a9 fd 7b 05 a9` |
| `+0x11b6c80` | `x0` `std::function` impl (parallel job) | `ff c3 01 d1 fc 6f 01 a9 fa 67 02 a9 f8 5f 03 a9 f6 57 04 a9 f4 4f 05 a9` |
| `+0x12d8960` | `x0` fleet | `ff 43 02 d1 fc 6f 03 a9 fa 67 04 a9 f8 5f 05 a9 f6 57 06 a9 f4 4f 07 a9` |

299 main-thread samples (~3.5 s). The per-fleet job runs almost entirely on just two threads (main 167, one worker 167, the rest ≤7). Do **not** port it to Blood: `+0x12d79b8`, `+0x12d4aa8` and `+0x12d6280` are 4–6 KB each and write game state. Instrument fleet count and chunking first. Estimated saving from better work distribution: **0–1.5 s**, unverified.

### Cheap fix to do anyway (Phase 1.5)

`gate_detour` calls the original gate and then Blood on every spin-loop iteration: 46 M calls and 16.8 M vetoes in the logged run (`/tmp/blood_stellaris.log`), 560 main-thread samples here. On the main thread, compare the clock with the last allowed redraw **before** calling either, and return false early (the gate has no side effects). Wall gain is small (**~0–1 s**) because nearly all of it is inside wait loops.

### Not recommended now

- **Spinner backoff** (§1): saves CPU and heat, not time.
- **Triggers** (`+0xe34000`): the largest sim cost across threads, but a large virtual class hierarchy, mostly on workers. Too big to port.
- **Diplomatic action / opinion leaves**: re-sample first (§0).

### Next measurement

Take three samples at different points of the year, including a month boundary, and time `+0x106c270`, `+0x11aa858` and `+0x30e6fc` with pass-through hooks. That settles the AI critical path, the stall question, and whether #1 is worth building.
