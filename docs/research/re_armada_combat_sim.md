# Armada and small-ship scaling: reverse engineering blueprint

Binary: Stellaris Corona Borealis 4.6.2 (9281), arm64, UUID `7187791D-5227-3B7C-A4D1-E39760ED1DA2`. Offsets are from `__TEXT` = `0x100000000`.
Machine: M1 Pro, 10 cores (8P + 2E), no SMT.

Labels: **[D]** read in disassembly or RTTI, **[P]** counted in `profiles/`, **[E]** estimate from my own arithmetic, **[?]** not verified.
Nothing was hooked, patched or run. **None of the profiles contains a large battle**, so every 3,000-ship number is [E].

## 0. Summary

| Rank | Target | Offset | Scaling | Change | Expected at 3,000 ships [E] | Risk |
|---|---|---|---|---|---|---|
| 1 | Per-ship deep copy of fleet targeting data | `+0x844c14` | O(S × E) bytes per tick | 5-instruction patch | Removes ~0.6 GB of copying and ~21,000 `new[]`/`delete[]` per tick | Low |
| 2 | Per-weapon linear target scan | `+0xd9be84` | O(S × W × E) per volley | Conservative range prefilter (C shim) | Scan 1x (all in range) to 3–5x faster (mostly out of range) | Medium |
| 3 | Combat collision avoidance | `+0x12d6280` | O(Σ fleet_size²) | Measure, then toggle or cache | 0 to tens of ms per tick | Medium to high |
| 4 | Job system size and wake path | `threads=` option, `+0x2795c70` | per job group | Launch option first | 0–10% of sim [?] | Very low (option) |

S = ships, E = enemy ships in the fight, W = weapons per ship.

Corrections to earlier notes:
- `+0x8470c0` is **not** a sorted insert. It is inside an append inside a copy constructor.
- `+0x12d8960` takes a **ship**, not a fleet (`phase1_profile_analysis.md` says fleet). It reads the fleet id at `ship+0xaa0`.
- `+0x7c6e98` is a return address in the tick function `+0x7c6a5c`, just after `bl MicroUpdate (+0x7c7de0)`. It is not a projectile loop.
- The 18 `Task_*` threads do **not** oversubscribe the machine (section 3).

---

## 1. `+0x8470c0`: per-ship copy of the fleet's potential targets

### Identity [D]

| Offset | What it is |
|---|---|
| `+0x846fd4` | `CPdxArray<T,int>::insert(index, src, count)` for 64-byte T. The sampled PC `+0x8470c0` is inside it |
| `+0x8465d4` | Copy constructor of a 0xB0-byte per-fleet targeting struct |
| `+0x844a80` | `(ctx, begin, end)`: the `CShipUpdateParallelFunc` body, one iteration per ship |
| `+0xd988b4` (via `+0x119c988`) | Builds that struct for one fleet in combat |
| `+0x855ff4` | Stores it in a robin-hood hash map at `+0x362a6b8`, keyed by fleet id |

Struct layout (element types from RTTI where noted):

| Offset | Field |
|---|---|
| `+0x00, +0x18, +0x30, +0x48, +0x60` | five `CPdxArray<int,int>`: candidate index lists, one chosen per weapon by target preference |
| `+0x78` | `CPdxArray<SSinglePotentialShipData,int>`, 64-byte elements |
| `+0x90` | `CPdxArray<SSinglePotentialTargetData,int>`, 64-byte elements |
| `+0xA8` | `u16` flags |

`CPdxArray` is `{vtable +0, data +8, i32 capacity +0x10, i32 size +0x14}`. Map entries are 0xC0 bytes: probe byte `+4` (`0xFF` = end), key `+8`, struct `+0x10`.

### Why it calls `memmove` [D]

For every ship, `+0x844a80` hashes the ship's fleet id, **deep-copies the whole struct to the stack**, passes it to `+0x12d34b4(ship, rng, &copy)`, then destroys it. The `memmove` is the array copy itself. The rotate code after it (three reversal loops) never runs here, because the destination is empty and the insert is at index 0.

### Complexity

- One insert is O(n). There is no O(N²) sort.
- The system is **O(S × E)** per tick: every ship copies a list that grows with the number of enemies. In a symmetric battle that is O(N²).
- Size [E]: about 140 B per candidate (two 64-byte records plus indices). 3,000 ships × 1,500 enemies ≈ **630 MB copied per tick**, plus up to 7 allocations and frees per ship.

### It is already expensive in peacetime [P]

In `opus_tpt30`, the per-ship job has 312 samples. The copy constructor (return address `+0x844c20`) has 184 of them, and `+0x12d34b4`, the real work (return `+0x844c90`), has 58. Most of the rest is the destructor. So **roughly two thirds of the per-ship update is copying and destroying empty arrays**.

The 58 top-of-stack samples at `+0x8470c0` sit on the zero-count path. I cannot explain that concentration from the instructions [?]. The patch skips the path either way.

### The copy is read-only [D]

`+0x12d34b4` reads `u16 +0xA8` and passes the pointer to `+0xc4472c` → `+0x2055d0` → `+0xd9ba04`, which only reads. `+0xd9be84`, `+0xd9c2a8`, `+0x140b54`, `+0x1410fc` and `+0x111a78` store nothing into the records. `+0x12deb2c` receives a field loaded from the record, not the pointer. Verify this in-game before shipping (below).

### Patch: pass the map entry by pointer

No trampoline and no new memory. `x8` = map entry, `x22` = ship, `x23` = per-ship random value.

| Offset | Original word | Original | New word | New |
|---|---|---|---|---|
| `+0x844c14` | `0x91004101` | `add x1, x8, #0x10` | `0x91004102` | `add x2, x8, #0x10` |
| `+0x844c18` | `0x910123E0` | `add x0, sp, #0x48` | `0xAA1603E0` | `mov x0, x22` |
| `+0x844c1c` | `0x9400066E` | `bl +0x8465d4` | `0xAA1703E1` | `mov x1, x23` |
| `+0x844c20` | `0x14000018` | `b +0x844c80` | `0x1400001B` | `b +0x844c8c` (the existing `bl +0x12d34b4`) |
| `+0x844c90` | `0xF00157C8` | `adrp x8, …` | `0x17FFFFAB` | `b +0x844b3c` (next ship) |

New encodings were checked with `clang`.

- The default path (ship's fleet not in the map, `+0x844c24`) still builds an empty struct on the stack. Skipping its destructor is safe: all its data pointers are null.
- `+0x844c90`–`+0x844d58` (the destructor) becomes dead code. No branch in the function targets it from outside.
- The map is already read concurrently by all workers and is not written during this phase.
- The exception landing pad at `+0x844d5c` would destroy an unbuilt stack struct if `+0x12d34b4` threw. That is a fatal path anyway, but note it.
- Apply all five before the game starts its threads. Check the five original words and the UUID, and apply all or none.

Function prologue (`+0x844a80`): `ff 83 05 d1 fc 6f 10 a9 fa 67 11 a9 f8 5f 12 a9 f6 57 13 a9 f4 4f 14 a9`.

**Verify first:** a probe hook on `bl +0x12d34b4` that checksums the seven arrays before and after. Then compare two saves, patched and vanilla, from the same seed.

`+0x7c89dc` makes the same copy once per fleet on the main thread. It is O(F × E), and its consumer `+0x1168758` was not checked for writes. Leave it.

**Blood or shim:** shim. There is nothing to compute.

---

## 2. Combat, targeting and movement

### 2.1 Target selection [D]

Call chain, per ship per tick while its fleet is in combat:

```
+0x12d34b4   three modifier lookups (+0x13fc6c, +0x13ff84, +0x1402a0)
 └ +0xc4472c   for each section (ship+0xab8, count +0xac4), each weapon (+0x50, count +0x5c)
    └ +0x2055d0   weapon update: cooldown at +0xa0; when ready ↓
       └ +0xd9ba04   pick candidate list by target preference
          └ +0xd9bc14   strike craft (+0xd9b434) / point defence (+0xd9bd70) first, else
             └ +0xd9be84   LINEAR SCAN of every candidate
                  +0x2063fc   can this weapon target that size?
                  +0x20454c   range (min <= d <= max) and firing arc
                  +0xd9c2a8   full score (modifiers, several 64-bit divides)
                  keep the strict maximum
```

So **yes, each firing weapon scans every enemy candidate**. It happens when the weapon is ready, not unconditionally each tick. Whether a ready weapon with nothing in range rescans on the next tick is [?]; measure this first, because it would make the approach phase the worst case.

[E] 3,000 ships × 3 weapons × 1,500 candidates ≈ 13.5 million candidate visits per volley.

The candidate struct itself is built once per fleet per tick by `+0xd988b4`: a serial filter over every fleet and ship in the fight, then a parallel fill (`+0xd9cc48`). That is **O(F × S)**, partly on the main thread. Many small fleets are worse than a few large ones. Sharing builds between fleets is possible only where relation and owner flags match; not recommended yet.

### 2.2 Hook for 2.1: range prefilter at `+0xd9be84`

Prologue: `ff 43 02 d1 fc 6f 03 a9 fa 67 04 a9 f8 5f 05 a9 f6 57 06 a9 f4 4f 07 a9 fd 7b 08 a9`.

Arguments: `x1` weapon, `x2` context (`+0x68` = own ship), `x3` ranges, `x8` result buffer.

```c
struct ranges {
    const int32_t *idx_begin, *idx_end;     /* candidate indices */
    const uint8_t *ship_begin, *ship_end;   /* 64 B: +0x00 size ptr, +0x08 position,
                                               +0x28 i32, +0x38 ship id */
    const uint8_t *tgt_begin,  *tgt_end;    /* 64 B score inputs */
};
```

Design:
1. Get `{min,max}` with the game's `+0x204548(x8=out, ship, weapon)`.
2. Copy into a thread-local buffer only the indices with `|dx| <= max + margin && |dy| <= max + margin`, **in the original order**.
3. Call the original with `idx_begin`/`idx_end` pointing at the buffer.

Why the result is unchanged: the box only drops candidates that the range test would reject, the tests before scoring have no stores, and order is kept, so ties resolve the same way.

Conditions to check before shipping:
- `+0x111a78` uses truncating fixed point (scale 1e5) and has an overflow flag that substitutes a constant distance. Keep a margin of a few units and never reject when coordinates are near the overflow bound.
- The result comes back through `x8`, so the hook needs an asm thunk, not a plain C signature.
- Shadow mode: run both and compare the 16-byte result.

The position load is sparse (one field per 64-byte record). A per-tick SoA copy of x/y with NEON is the next step, and is the point where Blood pays off (one call per scan of 1,000+). Below about 100 candidates, pass through.

### 2.3 Movement and separation [D]

| Offset | Role | Scaling |
|---|---|---|
| `+0x11b6c80` | parallel-for over **ships**, atomic chunk grab (`[x0+0x20]`) | O(S) |
| `+0x12d8960` | per ship: save previous position, choose branch | O(1) |
| `+0x12d79b8` | non-combat movement kernel | O(1): no neighbour loop |
| `+0x12d4aa8` | combat movement | O(1) apart from the call below and small weapon loops |
| `+0x12d6280` | **collision avoidance** | **O(fleet_size) per ship** |

The loops in `+0x12d79b8` are wraparound, square-root and division code, not neighbours.

`+0x12d6280` collects every ship of the same fleet with four virtual calls each (`+0x12d6394`–`+0x12d658c`), then runs a neighbour loop over them with an integer Newton square root (`+0x12d66d4`–`+0x12d7388`). It has no spatial partition.

It runs when **all** of these hold (`+0x12d4ea4`–`+0x12d4ee4`): byte `+0x35b93d8` is set (config key `Combat.Collision`, static default 1; `Combat.AllowCollisionStrafe` is the next byte), an object field `+0xb8` is positive, and a local value is negative. I did not identify the last two [?], so **how many ships pass the gate is unknown**.

[E] 15 fleets of 200 corvettes, all passing: 600,000 pair visits and 2.4 million virtual calls per tick, i.e. tens of ms of CPU.

Prologue (`+0x12d6280`): `fc 6f ba a9 fa 67 01 a9 f8 5f 02 a9 f6 57 03 a9 f4 4f 04 a9 fd 7b 05 a9`.

Plan:
1. Count calls and time it with a pass-through hook.
2. A/B by writing 0 to `+0x35b93d8`. This **changes behaviour** (ships overlap; desyncs multiplayer). Offer it only as an opt-in.
3. An exact speed-up is harder than it looks. Movement runs in parallel over ships, so check whether neighbour positions are a stable snapshot before caching them per fleet. Run the same fleet twice in vanilla and compare.

### 2.4 Other loops you listed

| Offset | What | Scaling | Action |
|---|---|---|---|
| `+0x12d8ce8` | per-ship serial weapon/component update from `+0x7c8784` | O(S × components) | Prefetch (roadmap attack 3) |
| `+0x12ce9a0` → `+0x12cbea0` | daily ship design autogeneration and stat recalculation | O(S) | Not armada-critical |
| `+0x1147520` | daily fleet update | O(fleet size) per fleet | No action |
| `+0x11466d0` → `+0x12cbea0` | stat recalculation on ship removal | per removal | Mass death may spike; see roadmap attack 8 |
| `+0x1306fc4`, `+0x1308580` | ship and fleet auras | at least O(S × components); cross-fleet term [?] | Sample in a real battle |
| `+0xd9d958` | recent-target memory (`NUMBER_OF_TARGETS_TO_REMEMBER = 10`) | small, bounded | None |

**Projectiles and missiles:** I did not find a separate per-projectile simulation loop. Strike craft go through the weapon path (weapon template byte `+0x11d0 == 2` → `+0xd9b434`). Treat projectile cost as unknown.

---

## 3. Job system

### Thread count [D][P]

- `+0x279c5e0` returns `max(4, max(hw_threads/2, core count from +0x2775f6c))`, which is 10 here [D, value inferred from the thread count].
- `+0x279601c(n)` creates the pool: `n == -1` → that value minus 1 = **9**; `n <= 3` → 4; larger values are clamped to it.
- `n` is the global `+0x35b6d48` (default -1), set from the **`threads=N` launch option** (parsed in `+0xa1e7ac`, used at `+0xa21308`).
- The pool creates two groups of `n`: 9 `Task_N` and 9 `Task_BN`.

**18 threads are not fighting over 10 cores.** `Task_BN` is parked in over 99% of samples in all four profiles. Runnable threads are at most 9 workers plus the main thread.

### Where the samples come from

| Symptom [P] | Cause [D] |
|---|---|
| `+0x279a148` (~118 samples), `+0x279a2a8` | Contended `ldaddal` on the searcher counter when all workers wake together |
| `__psynch_mutexwait` under `+0x2795d68`/`+0x2795da0` | Wake-one (`+0x2795c70`, mode 0) finds no parked worker and **falls back to locking every worker** (`+0x2795d28`) |
| `__psynch_cvbroad` under `+0x279a24c` | Normal wake: the last searcher to find a job wakes another |
| Main-thread `swtch_pri` (299 samples in `opus_tpt30`, 93 from AI) | Group wait (`+0x2796b70` → `+0x19bd8`) calls `sched_yield` while stragglers finish. This is waiting, not atomic thrashing |

The idle loops already back off: `yield` with exponential growth, then `sched_yield`. The queue spin at `+0x279a284` uses `yield`. Adding `wfe` would not remove the wait.

### What to do

1. **No code:** A/B `threads=7` (8 P-cores minus the main thread) against `threads=9` and `threads=8`. Fewer workers means less wake traffic and no chunks on E-cores, but also less parallel throughput. The sign of the result is unknown.
2. Run it again **after** patch 1. Removing thousands of allocations changes contention.
3. Only if wake cost remains: in a C reimplementation of the fallback at `+0x2795d28`, skip workers whose state byte (`slot+0x70`, stride `0x78`) is already 2, without locking. This needs a sequentially consistent fence after publishing the job, or a wake can be lost. Medium risk, small gain.
4. Chunk size: do not change it globally. Per-ship jobs become very uneven in battle, which argues for smaller chunks, not larger.

---

## 4. Order of work

| Step | Do | Proves |
|---|---|---|
| 1 | Build a battle benchmark (`scripts/cetana_clash.txt` or `cetana_5m_armada.txt`) and sample **during the fight** | Real weights of everything above |
| 2 | Patch 1, with the checksum probe first | Gain and safety |
| 3 | `threads=` A/B | Scheduler |
| 4 | Counters on `+0xd9be84` (candidates, in-range share, calls per tick) and `+0x12d6280` (calls, fleet size) | Whether targets 2 and 3 are worth building |
| 5 | Range prefilter in shadow mode | Exactness |

## 5. 60 FPS

A 60 FPS frame is 16.7 ms. Nothing here shows a 3,000-ship battle can reach that: the baseline battle tick time has not been measured. These changes shorten simulation ticks. Frame rate also depends on ticks per frame (roadmap attack 1) and on rendering (`re_60fps_render.md`).
