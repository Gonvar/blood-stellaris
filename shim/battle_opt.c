/*
 * Phase 4B battle-sim kernels (docs/research/opus_60fps_armada_plan.md section 5, A1-A4),
 * the per-weapon range prefilter (docs/research/re_armada_combat_sim.md section 2.2) and
 * the hyperlane hop rows (docs/research/re_hyperlane_wire.md).
 * Hook bodies only; perf_kernels.c verifies the game bytes and installs them.
 */
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "perf.h"

typedef _Atomic uint64_t a64;
#define LOAD(c) atomic_load_explicit(&(c), memory_order_relaxed)
#define SET(c, v) atomic_store_explicit(&(c), (v), memory_order_relaxed)
#define COUNT(c) atomic_fetch_add_explicit(&(c), 1, memory_order_relaxed)
#define BUMP(c) SET(c, LOAD(c) + 1)     /* single-writer (per-thread) counter */

/* 0 = no tick is running, so nothing may be memoised. */
static inline uint64_t tick_now(void) {
    if (atomic_load_explicit(&bs_tick_depth, memory_order_acquire) <= 0) return 0;
    return atomic_load_explicit(&bs_sim_tick, memory_order_acquire);
}

static inline uint64_t mix(uint64_t x) { return x * 0x9E3779B97F4A7C15ull; }

/* ---- per-thread state: counters and the damage cache --------------------- */

enum { T_HIT, T_MISS, T_OK, T_BAD, D_HIT, D_MISS, D_BAD,
       R_CALLS, R_PASSED, R_IN, R_KEPT, R_BAD, N_COUNTERS };

#define DMG_WAYS 128
#define DMG_IO 7                /* quadwords +0x12deb2c rewrites at x1 */
#define DMG_IO_FRAME 14         /* the caller's whole 0x70-byte buffer */
#define DMG_KEY (5 + DMG_IO + 11 + 6 + 4)

typedef struct { uint64_t key[DMG_KEY], out[DMG_IO]; } dmg_entry;

typedef struct thread_state {
    struct thread_state *next;
    a64 n[N_COUNTERS];
    dmg_entry dmg[DMG_WAYS];
} thread_state;

static _Atomic(thread_state *) g_threads;
static __thread thread_state *g_self;

/* Allocated once per thread and never freed: game threads outlive us. */
static thread_state *self(void) {
    thread_state *s = g_self;
    if (__builtin_expect(s != NULL, 1)) return s;
    s = calloc(1, sizeof *s);
    if (!s) abort();
    s->next = atomic_load(&g_threads);
    while (!atomic_compare_exchange_weak(&g_threads, &s->next, s)) { }
    return g_self = s;
}

static uint64_t total(int which) {
    uint64_t sum = 0;
    for (thread_state *s = atomic_load(&g_threads); s; s = s->next) sum += LOAD(s->n[which]);
    return sum;
}

/* ---- A1: ship-update chunk size ------------------------------------------ */

bs_sched_fn bs_sched_orig;
int32_t bs_ship_chunk = 16;
static a64 g_chunk_calls, g_chunk_clamped;

/* out: +0x14 max jobs, +0x18 chunk size. */
void *bs_ship_sched(void *out, uint64_t begin, uint64_t end, uint64_t mode,
                    uint64_t max_jobs, const void *pool) {
    void *r = bs_sched_orig(out, begin, end, mode, max_jobs, pool);
    int32_t *chunk = (int32_t *)((uint8_t *)out + 0x18);
    COUNT(g_chunk_calls);
    if (bs_ship_chunk >= 1 && *chunk > bs_ship_chunk) {
        *chunk = bs_ship_chunk;
        COUNT(g_chunk_clamped);
    }
    return r;
}

void bs_chunk_counts(uint64_t *calls, uint64_t *clamped) {
    *calls = LOAD(g_chunk_calls);
    *clamped = LOAD(g_chunk_clamped);
}

/* ---- A2: per-tick target-data memo (+0xd9cc48) --------------------------- */

bs_fill_fn bs_fill_orig;
bs_index_fn bs_fill_index;
bs_target_mode bs_target_memo_mode;

#define TGT_BITS 14
#define REC 64
typedef struct { _Alignas(64) a64 seq; a64 key, w[2 * REC / 8]; } tgt_slot;
static tgt_slot g_tgt[1u << TGT_BITS];
static _Atomic int64_t g_first_diff = -1;

/* Seqlock: workers of one fill may collide on a slot. */
static bool tgt_load(tgt_slot *s, uint64_t key, uint64_t out[16]) {
    const uint64_t seq = atomic_load_explicit(&s->seq, memory_order_acquire);
    if (seq & 1 || LOAD(s->key) != key) return false;
    for (int i = 0; i < 16; i++) out[i] = LOAD(s->w[i]);
    atomic_thread_fence(memory_order_acquire);
    return LOAD(s->seq) == seq;
}

static void tgt_store(tgt_slot *s, uint64_t key, const uint8_t *ship, const uint8_t *tgt) {
    uint64_t seq = LOAD(s->seq), w[16];
    if (seq & 1 || !atomic_compare_exchange_strong_explicit(
                       &s->seq, &seq, seq + 1, memory_order_acquire, memory_order_relaxed))
        return;
    atomic_thread_fence(memory_order_release);
    memcpy(w, ship, REC);
    memcpy(w + 8, tgt, REC);
    SET(s->key, key);
    for (int i = 0; i < 16; i++) SET(s->w[i], w[i]);
    atomic_store_explicit(&s->seq, seq + 2, memory_order_release);
}

/* Write exactly the bytes the original writes. The attacker only matters for
 * the Manhattan distance at ship +0x30; target +0x38 is kept and the flags at
 * +0x3c are OR-ed into what is there. */
static void tgt_apply(uint8_t *ship, uint8_t *tgt, const uint64_t c[16], const int64_t *pos) {
    const uint8_t *cs = (const uint8_t *)c, *ct = cs + REC;
    uint64_t x, y;
    memcpy(&x, cs + 0x10, 8);
    memcpy(&y, cs + 0x18, 8);
    uint64_t dx = (uint64_t)pos[0] - x, dy = (uint64_t)pos[1] - y;
    if ((int64_t)dx < 0) dx = 0 - dx;
    if ((int64_t)dy < 0) dy = 0 - dy;
    const uint64_t dist = dx + dy;
    memcpy(ship, cs, 0x08);
    memcpy(ship + 0x10, cs + 0x10, 0x2e - 0x10);
    memcpy(ship + 0x30, &dist, 8);
    memcpy(ship + 0x38, cs + 0x38, 4);
    memcpy(tgt, ct, 0x38);
    uint16_t have, add;
    memcpy(&have, tgt + 0x3c, 2);
    memcpy(&add, ct + 0x3c, 2);
    have |= add;
    memcpy(tgt + 0x3c, &have, 2);
}

/* Run the original for one index with empty flags, so that what it leaves is
 * the ship's own flags; then merge the earlier ones back. */
static void tgt_miss(const void *closure, int32_t i, tgt_slot *s, uint64_t key,
                     const uint8_t *ship, uint8_t *tgt) {
    uint16_t saved, flags;
    const uint16_t none = 0;
    memcpy(&saved, tgt + 0x3c, 2);
    memcpy(tgt + 0x3c, &none, 2);
    bs_fill_orig(closure, i, i + 1);
    tgt_store(s, key, ship, tgt);
    memcpy(&flags, tgt + 0x3c, 2);
    flags |= saved;
    memcpy(tgt + 0x3c, &flags, 2);
}

/* closure: [1] target struct (+0x80 ship records, +0x98 target records),
 * [2] attacker position, two int64. */
void bs_target_fill(const void *closure, int32_t begin, int32_t end) {
    const uint64_t tick = tick_now();
    if (!tick || !bs_target_memo_mode || begin >= end) {
        bs_fill_orig(closure, begin, end);
        return;
    }
    const uint8_t *target;
    const int64_t *pos;
    uint8_t *ships, *tgts;
    memcpy(&target, (const uint8_t *)closure + 8, 8);
    memcpy(&pos, (const uint8_t *)closure + 0x10, 8);
    memcpy(&ships, target + 0x80, 8);
    memcpy(&tgts, target + 0x98, 8);
    thread_state *me = self();
    const bool shadow = bs_target_memo_mode == BS_TARGET_SHADOW;

    for (int32_t i = begin; i < end; i++) {
        uint8_t *ship = ships + (size_t)i * REC, *tgt = tgts + (size_t)i * REC;
        uint32_t id;
        memcpy(&id, ship + 0x38, 4);
        const uint64_t key = tick << 32 | id;
        tgt_slot *s = &g_tgt[mix(id) >> (64 - TGT_BITS)];
        uint64_t c[16];
        if (!tgt_load(s, key, c)) {
            BUMP(me->n[T_MISS]);
            tgt_miss(closure, i, s, key, ship, tgt);
            continue;
        }
        BUMP(me->n[T_HIT]);
        if (!shadow) {
            if (bs_fill_index) bs_fill_index((uint64_t)(int64_t)i);
            tgt_apply(ship, tgt, c, pos);
            continue;
        }
        uint8_t want[2 * REC];
        memcpy(want, ship, REC);
        memcpy(want + REC, tgt, REC);
        tgt_apply(want, want + REC, c, pos);
        bs_fill_orig(closure, i, i + 1);
        int off = 0;
        while (off < 2 * REC && want[off] == (off < REC ? ship[off] : tgt[off - REC])) off++;
        if (off == 2 * REC) {
            BUMP(me->n[T_OK]);
        } else {
            BUMP(me->n[T_BAD]);
            int64_t none = -1;
            atomic_compare_exchange_strong(&g_first_diff, &none, off);
        }
    }
}

/* The call at +0xd99408. Serial only with the live memo: without it, one thread
 * would redo the whole fill. */
void *bs_fill_sched(void *out, uint64_t begin, uint64_t end, uint64_t mode,
                    uint64_t max_jobs, const void *pool) {
    void *r = bs_sched_orig(out, begin, end, mode, max_jobs, pool);
    if (bs_target_memo_mode == BS_TARGET_LIVE && tick_now())
        *(int32_t *)((uint8_t *)out + 0x14) = 1;
    return r;
}

void bs_target_counts(bs_memo_counts *o) {
    *o = (bs_memo_counts){ total(T_HIT), total(T_MISS), total(T_OK), total(T_BAD),
                           atomic_load(&g_first_diff) };
}

/* ---- A3: country-pair flags (+0x13fd20) ---------------------------------- */

bs_pair_fn bs_pair_orig;
#define PAIR_BITS 14
/* {a>>3 : 44 | tick low : 20,  b>>3 : 44 | tick high : 4 | flags : 16},
 * single-copy atomic as LDP/STP (FEAT_LSE2), like the opinion cache. */
typedef struct { _Alignas(16) uint64_t lo, hi; } pair_slot;
static pair_slot g_pairs[1u << PAIR_BITS];
static a64 g_pair_hits, g_pair_misses, g_pair_bypass;

static bool heap_pointer(const void *p) {
    const uint64_t v = (uint64_t)p;
    return v && !(v & 7) && !(v >> 47);
}

uint64_t bs_country_flags(void *a, void *b) {
    const uint64_t tick = tick_now();
    if (!tick || !heap_pointer(a) || !heap_pointer(b)) {
        COUNT(g_pair_bypass);
        return bs_pair_orig(a, b);
    }
    const uint64_t lo = (uint64_t)a >> 3 | (tick & 0xfffff) << 44;
    const uint64_t hi = (uint64_t)b >> 3 | (tick >> 20 & 0xf) << 44;
    pair_slot *s = &g_pairs[(mix((uint64_t)a) ^ mix(mix((uint64_t)b))) >> (64 - PAIR_BITS)];
    uint64_t got_lo, got_hi;
    __asm__ volatile("ldp %0, %1, [%2]" : "=&r"(got_lo), "=&r"(got_hi) : "r"(s) : "memory");
    if (got_lo == lo && (got_hi & 0xffffffffffffull) == hi) {
        COUNT(g_pair_hits);
        return got_hi >> 48;
    }
    const uint64_t r = bs_pair_orig(a, b);
    __asm__ volatile("stp %0, %1, [%2]" :: "r"(lo), "r"(hi | (r & 0xffff) << 48), "r"(s)
                     : "memory");
    COUNT(g_pair_misses);
    return r;
}

void bs_pair_counts(uint64_t *hits, uint64_t *misses, uint64_t *bypasses) {
    *hits = LOAD(g_pair_hits);
    *misses = LOAD(g_pair_misses);
    *bypasses = LOAD(g_pair_bypass);
}

/* ---- A4: damage in weapon scoring (+0x12deb2c) --------------------------- */

bs_damage_fn bs_damage_orig;
bool bs_damage_shadow;

/*
 * +0x12deb2c scales the seven values at io in place, so they are inputs too.
 * Besides ship and weapon modifiers it reads context +0x00..+0x40, and, chosen
 * by the flag bits of the packed key, words of the two tables at +0x58/+0x60.
 * All of that is in the key: a rebuilt context at a reused address cannot hit.
 */
static void damage_key(uint64_t k[DMG_KEY], uint64_t tick, const void *ship,
                       const uint64_t *io, const uint64_t *ctx, uint64_t key,
                       const void *weapon) {
    static const uint8_t bit_a[6] = { 0, 1, 9, 2, 7, 8 }, bit_b[4] = { 4, 3, 5, 6 };
    unsigned n = 0;
    k[n++] = tick;
    k[n++] = (uint64_t)ship;
    k[n++] = (uint64_t)ctx;
    k[n++] = key;
    k[n++] = (uint64_t)weapon;
    memcpy(&k[n], io, DMG_IO * 8);
    n += DMG_IO;
    memcpy(&k[n], ctx, 9 * 8);
    n += 9;
    k[n++] = ctx[0x58 / 8];
    k[n++] = ctx[0x60 / 8];
    const uint64_t *a = (const uint64_t *)ctx[0x58 / 8], *b = (const uint64_t *)ctx[0x60 / 8];
    const unsigned flags = (unsigned)(key >> 32) & 0xffff;
    for (int i = 0; i < 6; i++) k[n++] = a && flags >> bit_a[i] & 1 ? a[i] : 0;
    for (int i = 0; i < 4; i++) k[n++] = b && flags >> bit_b[i] & 1 ? b[i] : 0;
}

void bs_damage(void *ship, uint64_t *io, const uint64_t *ctx, uint64_t key, void *weapon) {
    const uint64_t tick = tick_now();
    if (!tick) {
        bs_damage_orig(ship, io, ctx, key, weapon);
        return;
    }
    uint64_t k[DMG_KEY];
    damage_key(k, tick, ship, io, ctx, key, weapon);
    thread_state *me = self();
    const uint64_t h = mix((uint64_t)ship ^ mix(key ^ mix((uint64_t)weapon)));
    dmg_entry *e = &me->dmg[h >> (64 - 7)];
    _Static_assert(DMG_WAYS == 1 << 7, "index width");
    const bool hit = !memcmp(e->key, k, sizeof k);
    BUMP(me->n[hit ? D_HIT : D_MISS]);
    if (hit && !bs_damage_shadow) {
        memcpy(io, e->out, sizeof e->out);
        return;
    }
    uint64_t rest[DMG_IO_FRAME - DMG_IO];
    if (bs_damage_shadow) memcpy(rest, io + DMG_IO, sizeof rest);
    bs_damage_orig(ship, io, ctx, key, weapon);
    /* Shadow also checks that the other half of the 0x70 bytes is untouched. */
    if (bs_damage_shadow && (memcmp(rest, io + DMG_IO, sizeof rest) ||
                             (hit && memcmp(e->out, io, sizeof e->out))))
        BUMP(me->n[D_BAD]);
    memcpy(e->key, k, sizeof k);
    memcpy(e->out, io, sizeof e->out);
}

void bs_damage_counts(uint64_t *hits, uint64_t *misses, uint64_t *mismatches) {
    *hits = total(D_HIT);
    *misses = total(D_MISS);
    *mismatches = total(D_BAD);
}

/* ---- per-weapon range prefilter (+0xd9be84) ------------------------------ */

bs_limits_fn bs_range_limits;
const uint8_t *const *bs_range_ship_table;
const uint8_t *const *bs_range_null_ship;
void *bs_range_orig;
bool bs_range_shadow;

#define ADD(c, v) SET(c, LOAD(c) + (v))

typedef uint64_t (*getter_fn)(const void *obj);
static uint64_t vget(const void *obj, size_t slot) {
    return (*(const getter_fn *const *)obj)[slot / 8](obj);
}

/* The position +0x20454c measures from: that of the ship the weapon names. */
static const uint8_t *own_position(const uint8_t *weapon) {
    const uint8_t *mount, *table = *bs_range_ship_table, *obj = NULL;
    uint32_t id, count, have = 0;
    memcpy(&mount, weapon + 0x60, 8);
    memcpy(&id, mount + 0x78, 4);
    if (table) {
        memcpy(&count, table + 0x20, 4);
        if ((id & 0xffffff) < count) {
            const uint8_t *entries;
            memcpy(&entries, table + 0x18, 8);
            memcpy(&obj, entries + (size_t)(id & 0xffffff) * 16 + 8, 8);
        }
    }
    if (obj) memcpy(&have, obj + 0x18, 4);
    if (!obj || have != id) obj = *bs_range_null_ship;
    return (const uint8_t *)vget(obj, 0x90);
}

/*
 * The game's distance (+0x111a78) is dx*dx/1e5 + dy*dy/1e5, truncated, and is
 * rejected when above max2; when both |dx| and |dy| are under 10000 it counts
 * as 0 instead. Beyond the radius returned here on either axis the distance is
 * therefore above max2. -1: don't filter.
 */
static int64_t box_radius(int64_t max2) {
    if (max2 < 0 || max2 >= (int64_t)1 << 45) return -1;
    const int64_t r = (int64_t)__builtin_sqrt((double)((uint64_t)(max2 + 1) * 100000)) + 16;
    return r < 10000 ? 10000 : r;
}

static inline uint64_t gap(uint64_t a, uint64_t b) {
    const uint64_t d = a - b;               /* wraps like the game's */
    return (int64_t)d < 0 ? 0 - d : d;
}

/* The candidates that can pass the range test, in their original order.
 * SIZE_MAX: leave the call alone. */
static size_t range_select(const uint8_t *weapon, const uint8_t *ctx, const bs_ranges *r,
                           int32_t *out) {
    const size_t n = (size_t)(r->idx_end - r->idx);
    if (n <= BS_RANGE_MIN_CANDS || n > BS_RANGE_MAX_CANDS) return SIZE_MAX;
    const uint8_t *ship;
    memcpy(&ship, ctx + 0x68, 8);
    /* The two checks the game makes before it looks at ranges at all. */
    if (!(uint32_t)vget(ship, 0x20) || !(vget(weapon, 0x40) & 1)) return SIZE_MAX;
    int64_t limits[2];
    bs_range_limits(limits, ship, weapon);
    const int64_t radius = box_radius(limits[1]);
    if (radius < 0) return SIZE_MAX;
    const uint8_t *pos = own_position(weapon);
    uint64_t ox, oy;
    memcpy(&ox, pos + 0x08, 8);
    memcpy(&oy, pos + 0x10, 8);
    size_t kept = 0;
    for (size_t i = 0; i < n; i++) {
        const int32_t index = r->idx[i];
        const uint8_t *rec = r->ship + (ptrdiff_t)index * 64;
        uint64_t x, y;
        memcpy(&x, rec + 0x10, 8);
        memcpy(&y, rec + 0x18, 8);
        const uint64_t dx = gap(x, ox), dy = gap(y, oy);
        /* Never reject near the range where the game's arithmetic changes. */
        const bool far = (dx > (uint64_t)radius || dy > (uint64_t)radius) &&
                         (dx | dy) < (uint64_t)1 << 31;
        out[kept] = index;
        kept += !far;
    }
    return kept;
}

void bs_range_filter(void *self_, void *weapon, void *ctx, const bs_ranges *r, void *out) {
    static __thread int32_t kept_idx[BS_RANGE_MAX_CANDS];
    thread_state *me = self();
    const size_t kept = range_select(weapon, ctx, r, kept_idx);
    if (kept == SIZE_MAX) {
        BUMP(me->n[R_PASSED]);
        bs_range_call(self_, weapon, ctx, r, out);
        return;
    }
    BUMP(me->n[R_CALLS]);
    ADD(me->n[R_IN], (uint64_t)(r->idx_end - r->idx));
    ADD(me->n[R_KEPT], kept);
    bs_ranges f = *r;
    f.idx = kept_idx;
    f.idx_end = kept_idx + kept;
    if (!bs_range_shadow) {
        bs_range_call(self_, weapon, ctx, &f, out);
        return;
    }
    uint64_t filtered[2] = { 0, 0 };
    bs_range_call(self_, weapon, ctx, &f, filtered);
    bs_range_call(self_, weapon, ctx, r, out);      /* the game gets the original */
    if (memcmp(filtered, out, sizeof filtered)) BUMP(me->n[R_BAD]);
}

void bs_range_counts(bs_range_stats *o) {
    *o = (bs_range_stats){ total(R_CALLS), total(R_PASSED), total(R_IN), total(R_KEPT),
                           total(R_BAD) };
}

/* ---- hyperlane hop rows (+0x2c53e8) -------------------------------------- */

/*
 * A miss in the game's cache is answered from a row Blood computed for this
 * (country, source) in this tick. The row stays in the thread: only the pair
 * asked for goes into the game's shard, which +0x2c56b0 shares. Anything that
 * does not look as expected leaves the call to the game.
 */
#define HOP_NONE 0xffffu
#define HOP_STEP 100000             /* +0x3024860; the heuristic is 0 */
#define HOP_UNREACHABLE_DIST (-100000)
#define HYPER_MAX_NODES 32768u      /* the game indexes with int16 */
#define HYPER_GRAPHS 4
#define HYPER_ROWS 8
#define HYPER_LOG_MAX 5

#define SYS_LANES 0x648
#define SYS_LANE_COUNT 0x654
#define SYS_BYPASS_IDS 0x668
#define SYS_BYPASS_COUNT 0x674
#define LANE_STRIDE 0x20
#define LANE_TO 0x08
#define BYP_LINKS 0x40
#define BYP_LINK_COUNT 0x4c
#define BYP_SYSTEM 0x78
/* Not +0x08: that is CCountry's second vtable pointer, equal in every country. */
#define COUNTRY_ID 0x20
#define COUNTRY_USABLE 0x3878
#define COUNTRY_USABLE_COUNT 0x3884
#define COUNTRY_LOCK 0x38e8
#define COUNTRY_SHARD 0x38f8

typedef struct { uint32_t a, b, cost; } hyper_lane;   /* BsLane */

static struct {
    uint64_t (*graph_new)(uint32_t, const hyper_lane *, size_t, const uint32_t *, size_t,
                          const uint32_t *, size_t, uint32_t, uint32_t);
    uint32_t (*all_from)(uint64_t, uint32_t, uint16_t *, uint64_t *, size_t);
    uint32_t (*graph_free)(uint64_t);
    int32_t (*thread_enter)(void);
    int32_t (*trap_code)(void);
} g_blood;

bs_hyper_game_t bs_hyper_game;
bs_lookup_fn bs_hyper_orig;
bs_clear_fn bs_hyper_clear_orig;
bs_perf_log_fn bs_hyper_log;
static bs_hyper_mode g_hyper_mode;
static a64 g_clear_epoch;
static _Atomic bool g_blood_dead;       /* after any trap */
static _Atomic uint32_t g_hyper_logged;
static struct {
    a64 calls, misses, rows, blood_hits, fallbacks, miss_ticks, ok, bad, asym, traps;
} H;

void bs_hyper_mode_set(bs_hyper_mode mode) { g_hyper_mode = mode; }

bool bs_hyper_load_blood(void) {
    char path[PATH_MAX];
    const char *env = getenv("BS_BLOOD_LIB");
    if (env && *env) {
        snprintf(path, sizeof path, "%s", env);
    } else {
        Dl_info info;
        if (!dladdr((const void *)bs_hyper_load_blood, &info) || !info.dli_fname)
            return false;
        const char *slash = strrchr(info.dli_fname, '/');
        snprintf(path, sizeof path, "%.*s/libblood_stellaris.dylib",
                 slash ? (int)(slash - info.dli_fname) : 1,
                 slash ? info.dli_fname : ".");
    }
    /* hook_shim.c loads it RTLD_LOCAL: only a handle of our own finds it. */
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) return false;
    *(void **)&g_blood.graph_new = dlsym(lib, "bs_graph_new");
    *(void **)&g_blood.all_from = dlsym(lib, "bs_graph_all_from");
    *(void **)&g_blood.graph_free = dlsym(lib, "bs_graph_free");
    *(void **)&g_blood.thread_enter = dlsym(lib, "blood_thread_enter");
    *(void **)&g_blood.trap_code = dlsym(lib, "blood_last_trap_code");
    return g_blood.graph_new && g_blood.all_from && g_blood.graph_free &&
           g_blood.thread_enter && g_blood.trap_code;
}

static inline uint32_t u32_at(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static inline const uint8_t *ptr_of(const uint8_t *p) {
    const uint8_t *v;
    memcpy(&v, p, sizeof v);
    return v;
}

/* {+0x18 slots of 16 bytes with the object at +8, +0x20 size} */
static const uint8_t *db_get(const uint8_t *db, uint32_t id) {
    const uint32_t s = id & 0xffffff;
    if (!db || s >= u32_at(db + 0x20)) return NULL;
    const uint8_t *obj = ptr_of(ptr_of(db + 0x18) + (size_t)s * 16 + 8);
    return obj && u32_at(obj + 8) == id ? obj : NULL;
}

static int by_u32(const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static bool contains(const uint32_t *v, size_t n, uint32_t key) {
    size_t lo = 0;
    while (n) {
        const size_t half = n / 2;
        if (v[lo + half] < key) {
            lo += half + 1;
            n -= half + 1;
        } else if (v[lo + half] > key) {
            n = half;
        } else {
            return true;
        }
    }
    return false;
}

typedef struct { uint32_t *v; size_t n, cap; } edges;

/* A directed edge as u << 16 | v; self edges are not edges. */
static bool add_edge(edges *e, uint32_t u, uint32_t v) {
    if (u == v) return true;
    if (e->n == e->cap) {
        const size_t cap = e->cap ? e->cap * 2 : 8192;
        uint32_t *p = realloc(e->v, cap * sizeof *p);
        if (!p) return false;
        e->v = p;
        e->cap = cap;
    }
    e->v[e->n++] = u << 16 | v;
    return true;
}

/*
 * The edge u -> system `id`; the node is its index, which the row is addressed
 * by. Like +0x310fe0, a low half with bit 15 set or past the last node is no
 * edge. False: not understood.
 */
static bool add_hop(edges *e, const uint8_t *db, uint32_t u, uint32_t id, uint32_t n) {
    if ((id & 0x8000) || (id & 0xffff) >= n) return true;
    return id < n && db_get(db, id) && add_edge(e, u, id);
}

/* Every edge this country's search may take (the rule of +0x3117e4). */
static bool collect_edges(const uint8_t *country, const uint8_t *db, uint32_t n, edges *e) {
    const uint8_t *bdb = bs_hyper_game.bypasses ? *bs_hyper_game.bypasses : NULL;
    const uint32_t *usable = (const uint32_t *)(const void *)ptr_of(country + COUNTRY_USABLE);
    const uint32_t nusable = u32_at(country + COUNTRY_USABLE_COUNT);
    const uint32_t size = u32_at(db + 0x20);
    for (uint32_t s = 0; s < size; s++) {
        const uint8_t *sys = ptr_of(ptr_of(db + 0x18) + (size_t)s * 16 + 8);
        if (!sys) continue;
        const uint32_t u = u32_at(sys + 8);
        if (u != s || u >= n) return false;     /* a generation-tagged system id */
        const uint32_t lanes = u32_at(sys + SYS_LANE_COUNT);
        const uint32_t byps = u32_at(sys + SYS_BYPASS_COUNT);
        if (lanes > 4096 || byps > 4096) return false;
        const uint8_t *lane = ptr_of(sys + SYS_LANES);
        for (uint32_t i = 0; i < lanes; i++) {
            if (!add_hop(e, db, u, u32_at(lane + (size_t)i * LANE_STRIDE + LANE_TO), n))
                return false;
        }
        const uint8_t *ids = ptr_of(sys + SYS_BYPASS_IDS);
        for (uint32_t i = 0; i < byps; i++) {
            const uint32_t enter = u32_at(ids + (size_t)i * 4);
            const uint8_t *b = db_get(bdb, enter);
            if (!b || !contains(usable, nusable, enter)) continue;
            const uint32_t links = u32_at(b + BYP_LINK_COUNT);
            if (links > 4096) return false;
            const uint8_t *link = ptr_of(b + BYP_LINKS);
            for (uint32_t k = 0; k < links; k++) {
                const uint32_t exit = u32_at(link + (size_t)k * 4);
                const uint8_t *x = db_get(bdb, exit);
                if (!x || !contains(usable, nusable, exit)) continue;
                if (!add_hop(e, db, u, u32_at(x + BYP_SYSTEM), n)) return false;
            }
        }
    }
    return true;
}

/* Blood's graph is undirected, so every edge needs its reverse. 0: fall back. */
static uint64_t build_graph(const uint8_t *country, const uint8_t *db, uint32_t n) {
    edges e = { 0 };
    uint64_t handle = 0;
    hyper_lane *lanes = NULL;
    if (!collect_edges(country, db, n, &e)) goto out;
    if (e.n) qsort(e.v, e.n, sizeof *e.v, by_u32);
    lanes = malloc((e.n / 2 + 1) * sizeof *lanes);
    if (!lanes) goto out;
    size_t m = 0, back = 0;
    for (size_t i = 0; i < e.n; i++) {
        if (i && e.v[i] == e.v[i - 1]) continue;
        const uint32_t u = e.v[i] >> 16, v = e.v[i] & 0xffff;
        if (!contains(e.v, e.n, v << 16 | u)) {
            COUNT(H.asym);
            goto out;
        }
        /* Both directions passed: keep one lane for the pair. */
        if (u < v) lanes[m++] = (hyper_lane){ u, v, 1 };
        else back++;
    }
    if (back != m) goto out;
    static const uint32_t none[1];
    handle = g_blood.graph_new(n, lanes, m, none, 0, none, 0, 0, 100);
out:
    free(lanes);
    free(e.v);
    return handle;
}

typedef struct {
    struct { const uint8_t *country; uint32_t id, n; uint64_t epoch, handle; bool used; }
        graph[HYPER_GRAPHS];
    struct { const uint8_t *country; uint32_t id, src, n, cap; uint64_t epoch; uint16_t *hops; }
        row[HYPER_ROWS];
    unsigned next_graph, next_row;
    int entered;                    /* 0 untried, 1 yes, -1 refused */
} hyper_thread;
static __thread hyper_thread *t_hyper;

static void blood_trap(void) {
    if (!g_blood.trap_code()) return;
    COUNT(H.traps);
    atomic_store(&g_blood_dead, true);
}

const uint16_t *bs_hyper_row(const uint8_t *country, uint32_t src, uint32_t *n_out) {
    const uint64_t tick = tick_now();
    if (!tick || !g_blood.graph_new || atomic_load_explicit(&g_blood_dead, memory_order_relaxed))
        return NULL;
    /* A row lives one tick at most, and dies when a country's cache is cleared. */
    const uint64_t epoch = tick << 32 | (uint32_t)LOAD(g_clear_epoch);
    const uint32_t id = u32_at(country + COUNTRY_ID);
    hyper_thread *t = t_hyper;
    if (!t) {
        t = t_hyper = calloc(1, sizeof *t);
        if (!t) return NULL;
    }
    for (int i = 0; i < HYPER_ROWS; i++)
        if (t->row[i].epoch == epoch && t->row[i].country == country && t->row[i].id == id &&
            t->row[i].src == src) {
            *n_out = t->row[i].n;
            return t->row[i].hops;
        }
    if (!t->entered) t->entered = g_blood.thread_enter() == 0 ? 1 : -1;
    if (t->entered < 0) return NULL;

    int g = 0;
    while (g < HYPER_GRAPHS &&
           !(t->graph[g].used && t->graph[g].epoch == epoch && t->graph[g].country == country &&
             t->graph[g].id == id))
        g++;
    if (g == HYPER_GRAPHS) {
        g = (int)(t->next_graph++ % HYPER_GRAPHS);
        if (t->graph[g].handle) g_blood.graph_free(t->graph[g].handle);
        const uint8_t *db = bs_hyper_game.systems ? *bs_hyper_game.systems : NULL;
        const int32_t max_id = db ? (int32_t)u32_at(db + 0x24) : -1;
        const uint32_t n = max_id >= 0 && max_id < (int32_t)HYPER_MAX_NODES
                               ? (uint32_t)max_id + 1 : 0;
        const uint64_t handle = n ? build_graph(country, db, n) : 0;
        if (n && !handle) blood_trap();
        /* A failure is remembered too: don't rebuild it for every miss. */
        t->graph[g].used = true;
        t->graph[g].country = country;
        t->graph[g].id = id;
        t->graph[g].epoch = epoch;
        t->graph[g].n = n;
        t->graph[g].handle = handle;
    }
    const uint32_t n = t->graph[g].n;
    if (!t->graph[g].handle || src >= n) return NULL;

    const unsigned r = t->next_row++ % HYPER_ROWS;
    t->row[r].epoch = 0;
    if (t->row[r].cap < n) {
        uint16_t *p = realloc(t->row[r].hops, (size_t)n * sizeof *p);
        if (!p) return NULL;
        t->row[r].hops = p;
        t->row[r].cap = n;
    }
    if (g_blood.all_from(t->graph[g].handle, src, t->row[r].hops, NULL, n) != 1) {
        blood_trap();
        return NULL;
    }
    COUNT(H.rows);
    t->row[r].country = country;
    t->row[r].id = id;
    t->row[r].src = src;
    t->row[r].n = n;
    t->row[r].epoch = epoch;
    *n_out = n;
    return t->row[r].hops;
}

/* The game's cache key: (smaller id << 32) | larger id, and its FNV-1a. */
static uint32_t key_hash(uint64_t key) {
    uint32_t h = 0x811c9dc5u;
    for (int i = 0; i < 8; i++) h = (h ^ (uint8_t)(key >> 8 * i)) * 0x01000193u;
    return h;
}

/* The probe of +0x2c54bc..+0x2c5518, under the shard's shared lock. */
static bool shard_has(uint8_t *country, int shard, uint64_t key, uint32_t hash) {
    uint32_t *lock = (uint32_t *)(void *)(country + COUNTRY_LOCK + 4 * shard);
    const uint8_t *s = country + COUNTRY_SHARD + 0x18 * shard;
    bs_hyper_game.lock_shared(lock);
    const uint8_t *e = ptr_of(s) + (size_t)(hash & u32_at(s + 0xc)) * 32;
    bool found = false;
    for (unsigned p = 1; e[4] >= p && !found; p++) {
        uint64_t k;
        memcpy(&k, e + 8, 8);
        if (k == key) found = e[4] != 0xff;
        else e += 32;
    }
    bs_hyper_game.unlock_shared(lock);
    return found;
}

static void shard_put(uint8_t *country, int shard, uint64_t key, uint32_t hash, bs_path_r r) {
    uint32_t *lock = (uint32_t *)(void *)(country + COUNTRY_LOCK + 4 * shard);
    struct { int64_t dist; uint16_t hops, pad[3]; } v = { r.dist, (uint16_t)r.hops, { 0 } };
    bs_hyper_game.lock(lock);
    const bs_inserted in =
        bs_hyper_game.insert(country + COUNTRY_SHARD + 0x18 * shard, hash, &key, &v);
    if (!(in.inserted & 0xff)) {
        memcpy(in.entry + 0x10, &v.dist, 8);
        memcpy(in.entry + 0x18, &v.hops, 2);
    }
    bs_hyper_game.unlock(lock);
}

/* Blood's answer for one pair; false when the game has to give it. */
static bool blood_answer(const uint8_t *country, const uint8_t *from, const uint8_t *to,
                         bs_path_r *out) {
    const uint32_t src = u32_at(from + 8), dst = u32_at(to + 8);
    uint32_t n = 0;
    const uint16_t *row = bs_hyper_row(country, src, &n);
    if (!row || dst >= n) return false;
    const uint16_t hops = row[dst];
    *out = (bs_path_r){ hops == HOP_NONE ? HOP_UNREACHABLE_DIST : (int64_t)hops * HOP_STEP,
                        hops };
    return true;
}

bs_path_r bs_hyper_lookup(void *country_, void *from_, void *to_, int shard) {
    uint8_t *country = country_;
    const uint8_t *from = from_, *to = to_;
    if (g_hyper_mode == BS_HYPER_OFF || shard != 1 ||
        !u32_at(country + COUNTRY_USABLE_COUNT))
        return bs_hyper_orig(country_, from_, to_, shard);
    COUNT(H.calls);
    const uint32_t a = u32_at(from + 8), b = u32_at(to + 8);
    const uint64_t key = (uint64_t)(a < b ? a : b) << 32 | (a < b ? b : a);
    const uint32_t hash = key_hash(key);
    if (shard_has(country, shard, key, hash))
        return bs_hyper_orig(country_, from_, to_, shard);

    COUNT(H.misses);
    const uint64_t t0 = __builtin_arm_rsr64("cntvct_el0");
    bs_path_r r, blood;
    if (g_hyper_mode == BS_HYPER_LIVE) {
        if (blood_answer(country, from, to, &r)) {
            COUNT(H.blood_hits);
            shard_put(country, shard, key, hash, r);
        } else {
            COUNT(H.fallbacks);
            r = bs_hyper_orig(country_, from_, to_, shard);
        }
        atomic_fetch_add_explicit(&H.miss_ticks, __builtin_arm_rsr64("cntvct_el0") - t0,
                                  memory_order_relaxed);
        return r;
    }
    r = bs_hyper_orig(country_, from_, to_, shard);
    /* The game's own time only: Blood's is not part of it. */
    atomic_fetch_add_explicit(&H.miss_ticks, __builtin_arm_rsr64("cntvct_el0") - t0,
                              memory_order_relaxed);
    if (g_hyper_mode != BS_HYPER_SHADOW) return r;
    if (!blood_answer(country, from, to, &blood)) {
        COUNT(H.fallbacks);
    } else if ((uint16_t)r.hops == (uint16_t)blood.hops && r.dist == blood.dist) {
        COUNT(H.blood_hits);
        COUNT(H.ok);
    } else {
        COUNT(H.blood_hits);
        COUNT(H.bad);
        if (bs_hyper_log && atomic_fetch_add(&g_hyper_logged, 1) < HYPER_LOG_MAX) {
            char line[256];
            snprintf(line, sizeof line, "blood_hyperlane mismatch country=%u src=%u dst=%u "
                     "vanilla=%u/%lld blood=%u/%lld shard=%d usable=%u tick=%llu clears=%llu "
                     "country_ptr=%p",
                     u32_at(country + COUNTRY_ID), a, b,
                     (unsigned)(uint16_t)r.hops, (long long)r.dist,
                     (unsigned)(uint16_t)blood.hops, (long long)blood.dist, shard,
                     u32_at(country + COUNTRY_USABLE_COUNT), (unsigned long long)tick_now(),
                     (unsigned long long)LOAD(g_clear_epoch), (void *)country);
            bs_hyper_log(line);
        }
    }
    return r;
}

/* +0x2be27c empties a country's three shards: drop every row. */
uint64_t bs_hyper_clear(void *a, void *b, void *c, void *d) {
    const uint64_t r = bs_hyper_clear_orig(a, b, c, d);
    atomic_fetch_add(&g_clear_epoch, 1);
    return r;
}

void bs_hyper_counts(bs_hyper_stats *o) {
    *o = (bs_hyper_stats){ LOAD(H.calls), LOAD(H.misses), LOAD(H.rows), LOAD(H.blood_hits),
                           LOAD(H.fallbacks), LOAD(H.miss_ticks), LOAD(H.ok), LOAD(H.bad),
                           LOAD(H.asym), LOAD(H.traps) };
}
