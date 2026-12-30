# Wiring `bs_graph_all_from` into Stellaris pathfinding

Target: Stellaris 4.6.2 (9281), arm64, UUID `7187791D-5227-3B7C-A4D1-E39760ED1DA2`. Offsets are from `__TEXT` = `0x100000000`.
Method: `lldb -b` disassembly plus a static xref scan of `__text`. **Nothing was hooked, run or launched.**
Labels: **[D]** read in the disassembly or game files, **[I]** inferred, **[P]** profile counts taken from earlier docs.

## 0. Verdict

**Feasible for the hop-count lookup `+0x2c53e8` only, with no Blood change. Not feasible for the distance lookup `+0x2c5120` with the current solver.** Expected gain is small (section 8). Instrument before building.

| Lookup | Cache shard | Search | Edge cost | Wire Blood? |
|---|---|---|---|---|
| `+0x2c5120` | 0 | `+0x30e6fc` | travel time, `int64` | **No** (section 6) |
| `+0x2c53e8` | 1 | `+0x310fe0` | constant `100000`, heuristic `0` | **Yes** |
| `+0x2c56b0` | 1 (same shard!) | `+0x3121c4` | constant, relays excluded | No |
| `+0x2c5978` | 2 | `+0x313be0` filter | not analysed | No |

Corrections to earlier notes, all **[D]**:
- `+0x310fe0` is not an A* with a geometric heuristic. The heuristic at `+0x3024788` is `0` and the step at `+0x3024860` is `100000`, so it is a plain BFS. Hop counts are unique, so **tie-breaking cannot change the result**.
- Neither search checks closed borders per lane. Hyperlanes are always allowed. Country rules only decide which bypass IDs are in the country's usable set.
- The spinlock is not held during the search. `+0x30ef1c` takes it once **per inserted pair**, and inserts all O(L²) sub-pairs of each found path.
- The monthly caller `+0xf3604c` does not call `+0x2c53e8` directly. It calls `+0x5bc110(table, country, src, dst, w4=0)`.

## 1. Call chain [D]

```
+0xf34f64 monthly AI strategy (only caller of it: +0xf335a0)
  +0xf355b8..cc  src = vcall+0x88 on [x+0x1108] object    (fixed for the loop)
  +0xf3604c      +0x5bc110(tbl=+0x35afea0, country, src, dst, w4=0)
       src==dst -> 0
       w4==0 -> +0x2c53cc -> +0x2c53e8(w3=1) ; w4!=0 -> +0x2c5694 -> +0x2c56b0(w3=1)
       result 0xffff -> static u16 matrix: tbl+0x50, row offsets +0x68, max id +0x74

+0x5bbf0c (distance, ~35 call sites) -> +0x2c5118(w3=0) -> +0x2c5120 -> +0x30e6fc
       sentinel -> static int64 matrix: tbl+0x20, row offsets +0x38, max id +0x44
```

`+0x5bc110` has 18 direct call sites. Its `w4` argument was not traced for the other 17.

Static matrix index, `a=min(id)`, `b=max(id)`: `b - a - 1 + rowoff[a]`.

### Signatures

```c
typedef struct { int64_t dist; uint64_t hops; } path_r;   /* x0, x1; hops = low 16 bits */
path_r lookup_2c53e8(void *country, void *from_sys, void *to_sys, int shard);  /* also 2c5120, 2c56b0 */
path_r search_310fe0(void *from, void *to, void *path_out, void **country_ref, void *shard, uint32_t *lock);
```

Unreachable is `{-100000, 0xffff}` (`+0x3024868`). If `country+0x3884 == 0`, the lookup returns that at once.

## 2. Game structures [D]

### Object databases

```c
struct db    { char _0[0x18]; struct slot *slots; /*+0x20*/ uint32_t size; /*+0x24*/ int32_t max_id; };
struct slot  { uint64_t _0; void *obj; };          /* stride 0x10 */
/* get(id): s = id & 0xffffff; s < size && slots[s].obj && *(u32*)(obj+8) == id */
```

| Global (holds a pointer) | Meaning |
|---|---|
| `+0x35aa848` | galactic object (system) db |
| `+0x35aa760` | null system |
| `+0x35aafc0` / `+0x35aafc8` | bypass db / null bypass |
| `+0x35aafd0` | bypass type db **[I]**; `+0x70` = `relay_bypass` type |
| `+0x35f81f8` | game state; bypass ID array `+0x558`, count `+0x564` |

Node count is `N = max_id + 1`. IDs are `0..N-1`. The search uses `(int16_t)id` as the array index and rejects targets with bit 15 set.

```c
struct system {                     /* CGalacticObject */
    /* +0x008 */ uint32_t id;
    /* +0x648 */ struct lane *lanes;    /* stride 0x20 */
    /* +0x654 */ int32_t lane_count;
    /* +0x668 */ uint32_t *bypass_ids;
    /* +0x674 */ int32_t bypass_count;
};
struct lane { uint8_t _0[8]; uint32_t to_id; uint8_t _c[4]; int64_t length /*1e5 fixed*/; uint8_t _18[8]; };

struct bypass {
    /* +0x08 */ uint32_t id;
    /* +0x40 */ uint32_t *links;        /* sorted exit bypass IDs */
    /* +0x4c */ int32_t link_count;
    /* +0x50 */ struct bypass_type *type;   /* index at type+0x10, windup +0x558, winddown +0x55c */
    /* +0x78 */ uint32_t system_id;
};                                       /* vtable+0x10 = IsValid */

struct country {
    /* +0x008  */ void *vtable2;            /* same in every country: never a key */
    /* +0x020  */ uint32_t id;
    /* +0x1d0  */ uint8_t *usable_mask;  /* by bypass slot; size at +0x1dc */
    /* +0x3878 */ uint32_t *usable;      /* sorted bypass IDs */
    /* +0x3884 */ int32_t usable_count;
    /* +0x38e8 */ uint32_t lock[3];      /* one per shard */
    /* +0x38f8 */ struct shard cache[3]; /* stride 0x18 */
};
```

## 3. The edge rule [D]

Filter `+0x3117e4` (`+0x30f350` is identical; return `0` = allow, `1` = block):

```
edge u -> v exists iff
    v != u  AND
    (  v is in u.lanes
    OR exists e in u.bypass_ids, x in e.links:
           x.system_id == v  AND  e in country.usable  AND  x in country.usable )
```

`usable` is rebuilt by `+0x26217c` as: every ID in the gamestate list whose bypass is valid and whose `usable_mask` byte is set.

| Case | How it appears |
|---|---|
| Gateways | each links to the other active gateways; a clique of bypass edges |
| Wormholes | `one_to_one` link |
| L-gates, shroud tunnels, scripted wormholes | `scripted_connection` links |
| Hyper relays | bypass type `relay_bypass`; a hop counts as 1, not a discount |
| Closed borders, hostility, unexplored | only through `usable_mask`, per bypass, not per lane |
| Quantum catapult | `is_pathfind = no` **[I: never enters the mask, needs the shadow check]** |

`SCountryBypassValidator` is a template parameter in RTTI (`CAStarHyperlaneWithBypassConfigPolicy<SCountryBypassValidator, ...>`). Its logic is inlined into the three filters. The code that writes `usable_mask` was not located.

`+0x3129c8` (the filter of `+0x3121c4`) adds: skip if the exit or entrance type index equals the relay type's.

**Do not use** the `gateways` or `relays` arguments of `bs_graph_new`. Pass every edge as a `BsLane` with `cost = 1`, both arrays empty, `relay_percent = 100`.

## 4. Path cache [D]

```c
struct shard { struct entry *e; uint32_t size; uint32_t mask; uint8_t max_probe; float max_load; };
struct entry {                 /* 32 bytes, Robin Hood */
    uint32_t hash;             /* +0x00 */
    uint8_t  probe;            /* +0x04: 0 empty, 1.. = distance+1, 0xff end */
    uint64_t key;              /* +0x08: (min_id << 32) | max_id */
    int64_t  dist;             /* +0x10 */
    uint16_t hops;             /* +0x18 */
};
```

Hash is 32-bit FNV-1a (`0x811c9dc5`, `0x01000193`) over the 8 key bytes, little-endian. The key is **unordered**.

Lookup:
```
i = hash & mask; p = 1
while e[i].probe >= p: if e[i].key == key -> hit; p++, i++
else miss
```

Lock word: bit 0 = writer, readers add 2. Use the game's functions on `country + 0x38e8 + 4*shard`:

| Offset | Function |
|---|---|
| `+0x279542c` / `+0x2795470` | shared lock / unlock |
| `+0x279549c` / `+0x27954d4` | exclusive lock / unlock |

Insert: `+0x310490(shard, hash, &key, &(struct{int64_t dist; uint16_t hops;}))` returns `{entry*, bool inserted}` in `x0`, `x1`. If `(x1 & 0xff) == 0` the key existed, and the caller writes `entry+0x10` and `+0x18`.

`+0x2be27c(country)` empties all three shards. Callers: `+0x26217c` (usable set changed), `+0x28b240`, `+0x28d4a0`, `+0x7e7db8` (recalc cached data).

## 5. Hook design for `+0x2c53e8`

**Do not prefill the game's shard with the whole row.** Shard 1 is shared with the relay-free `+0x2c56b0`, so prefilled relay paths would answer relay-free queries that vanilla would have computed without relays. Keep the row in a private per-thread cache and insert only the requested pair.

```
hk(country, from, to, shard):
  if shard != 1 or country->usable_count == 0: return orig(...)
  lookup game shard under shared lock; hit -> return it
  row = tls_row(country->id, from->id, epoch)
  if !row:
      h = tls_graph(country->id, epoch)        # build: section 3 rule, then bs_graph_new
      if !h: return orig(...)                  # bad id, asymmetric edges, limits
      bs_graph_all_from(h, from->id, row.hops, NULL, N)
  hops = row.hops[to->id]
  r = hops == 0xffff ? {-100000, 0xffff} : {hops * 100000, hops}
  insert r under exclusive lock (section 4)
  return r
```

- **Out of range:** if `from` or `to` id is `>= N`, call `orig`.
- **Symmetry:** `BsLane` is undirected. When building, collect directed edges and require every `u->v` to have `v->u`; otherwise fall back for that country. Lanes and links are expected to be symmetric **[I]**.
- **Self edges:** drop `u->u`; `Galaxy.build` rejects the whole graph otherwise.
- **Epoch:** bump it in a `+0x2be27c` hook and at every `DailyUpdate` (`+0x7c9140`). Link changes that leave `usable` unchanged may not clear the game cache **[I]**, so do not keep rows longer.
- **Threads:** the caller is parallel. One graph handle and one row cache per thread.

### Known divergence from vanilla
Vanilla also inserts every sub-pair of the found path; this hook does not. With-relay queries are unaffected (same number either way). A later **relay-free** query could hit a relay-inclusive sub-pair in vanilla and compute a relay-free one here. Vanilla's own answer already depends on which worker filled shard 1 first. For single player this is minor; for multiplayer, keep the hook off unless every peer runs it.

## 6. Why not `+0x2c5120`

- Cost per lane [D]: `length * 100000 / HYPERDRIVE_INTERSTELLAR_TRAVEL_SPEED + HYPERLANE_WINDUP + 100000`, with defines at `+0x35f6c58` and `+0x35f6c38`. Bypass edge: `(type.windup + type.winddown) * 100000 + 100000`. Code: `+0x31011c`.
- These exceed Blood's `MAX_COST = 1,048,576`. Scaling down would not be bit-exact.
- It also returns the hop count of the chosen path, so equal-cost ties must break as the game's heap does.
- The `+0x30e6fc` lock cost is in the sub-pair inserts, which a row solver does not have to reproduce, but the same shard-content caveat applies.

Wiring it needs a `u64`-cost graph in `blood-core` and a tie-break proof. Not recommended now.

## 7. Shadow-compare mode

Return `orig` in all cases and write nothing extra.

1. **Per miss.** Look up the game shard first. On a true miss, call `orig`, then compare `{dist, hops}` with the Blood value. Hits are not comparable: they may come from `+0x2c56b0`.
2. **Full row, sampled** (for example 1 row in 64). Run a reference BFS in C that uses the game's own code, so it shares nothing with our extraction:
   ```
   for each popped system s:
       if s->bypass_count: call +0x1057bc(s)
       tls = +0x1056e8()                      /* data +0x8, count +0x14 */
       for i in 0 .. lane_count + tls->count:
           v = i < lane_count ? lane[i].to_id : bypass(tls->data[i-lane_count])->system_id
           if +0x3117e4(&node{s}, sys(v), i, &country) == 0: visit v at dist+1
   ```
   `node{s}` only needs `+0x0 = s`. Compare all `N` hop counts with Blood's row.
3. Log `country, src, dst, vanilla, blood` for the first 100 mismatches, plus counters: rows, pairs compared, mismatches, hits, misses, fallbacks, build µs, solve µs.
4. **Gate to live:** at least one in-game year on a late save with gateways, relays, wormholes and open L-gates; 0 mismatches and 0 asymmetry fallbacks.

## 8. Expected gain

- **[P]** (`opus_perf_roadmap.md`, Attack 6, baseline, 1 sample = 23.4 ms/year): 21 main and 143 worker samples in the search. The parallel region costs the main thread 44 samples, 20 of them straggler waits.
- **Ceiling about 1.0 s per year** (44 samples), if the whole region vanished, which it will not.
- **Realistic 0.2–0.6 s per year**, a guess with no measurement behind it. It could be about 0.
- **MonthlyUpdate spike:** unknown. The 10 s window holds only one or two monthly ticks, so at most on the order of 0.1 s per monthly tick **[I]**. `phase1_profile_analysis.md` saw no samples in `+0x310fe0` (its window had no MonthlyUpdate).
- The game cache survives across months until cleared, so misses may be rare. A country with no usable bypass never searches.
- Each row costs graph build plus about 30 µs. Rows pay off only if one `(country, src)` has several misses.
- `+0x30e6fc` gains nothing from this plan.

**Do first:** a pass-through hook on `+0x2c53e8` counting calls, misses, distinct `(country, src)` per day and nanoseconds in misses. Build the solver path only if misses cost more than about 20 ms per monthly tick.

## 9. Hashes and prologues [D]

FNV-1a **64-bit**, as in `shim/play.c`. "Body" covers the function start up to the next function start.

| Offset | End | First 16 bytes | FNV of 16 | FNV of body |
|---|---|---|---|---|
| `0x2c53e8` | `0x2c5694` | `ff 83 02 d1 fa 67 05 a9 f8 5f 06 a9 f6 57 07 a9` | `cee65d9edb667060` | `392c10d3ab65d41a` |
| `0x2c5120` | `0x2c53cc` | same | `cee65d9edb667060` | `4c765757ab7ca081` |
| `0x2c56b0` | `0x2c595c` | same | `cee65d9edb667060` | `3e62d6f405c9144d` |
| `0x310fe0` | `0x3117e4` | `fc 6f ba a9 fa 67 01 a9 f8 5f 02 a9 f6 57 03 a9` | `c5f64bf892893f8b` | `99aa96f611a92e3b` |
| `0x30e6fc` | `0x30ef1c` | same | `c5f64bf892893f8b` | `e1ad97286d5d1417` |
| `0x3117e4` | `0x311a00` | `fa 67 bb a9 f8 5f 01 a9 f6 57 02 a9 f4 4f 03 a9` | `61e69029891f8fd2` | `0447033968427bd0` |
| `0x30f350` | `0x30f56c` | same | `61e69029891f8fd2` | `704ec3a4c609fca0` |
| `0x31011c` | `0x3102cc` | `f6 57 bd a9 f4 4f 01 a9 fd 7b 02 a9 fd 83 00 91` | `722c00ae7f6f0f55` | `0cbc55e8a4db2ab7` |
| `0x310490` | `0x3107ec` | `ff 03 02 d1 f8 5f 04 a9 f6 57 05 a9 f4 4f 06 a9` | `c7542bbe22620409` | `1f1af5c7cba92425` |
| `0x2be27c` | `0x2be3a0` | `f4 4f be a9 fd 7b 01 a9 fd 43 00 91 f3 03 00 aa` | `1d0cdfbdf17055c0` | `a4107b7b51cb82eb` |
| `0x26217c` | `0x26249c` | `ff 03 02 d1 fc 6f 02 a9 fa 67 03 a9 f8 5f 04 a9` | `07e4b593beaf36fb` | `bb3a7f869cbce053` |
| `0x5bc110` | `0x5bc268` | `f8 5f bc a9 f6 57 01 a9 f4 4f 02 a9 fd 7b 03 a9` | `e5a366133a3f9ede` | `c14f2c31682e6d9e` |
| `0x279542c` | `0x2795470` | `48 00 80 52 09 00 a8 b8 49 00 00 37 c0 03 5f d6` | `553417239fe5a89e` | `9d8e46f0203d02c8` |
| `0x2795470` | `0x279547c` | `28 00 80 12 08 00 68 b8 c0 03 5f d6 48 00 80 52` | `1f41fbc46ecd8cd9` | `6910987f043243fb` |
| `0x279549c` | `0x27954d4` | `28 00 80 52 09 30 a8 b8 89 00 00 36 3f 20 03 d5` | `e371ae3e5d7a5616` | `aeac17e6f6605903` |
| `0x27954d4` | `0x27954e0` | `28 00 80 52 08 10 68 b8 c0 03 5f d6 08 00 80 52` | `60fa2e5111f1a8e9` | `2d7c6f623c69666b` |
| `0x7c9140` | `0x7db430` | `e9 23 b9 6d fc 6f 01 a9 fa 67 02 a9 f8 5f 03 a9` | `154d75d9fe650b43` | `0bd1bcb355d6b237` |

The first 16 bytes of the hooked functions (`0x2c53e8`, `0x2be27c`, `0x7c9140`) are not PC-relative. The three lookups share a prologue, so **verify by body hash**, not the prologue. Also verify `+0x3117e4`, since the hook copies its rule.

## 10. Open items

- Who writes `usable_mask`, and whether every link or lane change calls `+0x2be27c`.
- Which callers of `+0x5bc110` pass `w4 != 0` (relay-free).
- `+0x35aafd0` identity (only needed for the relay-free variant).
- Lane and link symmetry, to be confirmed by the shadow counters.
