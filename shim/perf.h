/*
 * Phase 2B opt-in performance kernels for Stellaris v4.6.2 arm64.
 * Every patch verifies the exact game bytes first and is skipped otherwise.
 *
 * Env (each "1" enables; all default off unless noted):
 *   BS_WORKER_OPT     spin-then-park + user-interactive QoS on Task_N workers
 *   BS_WORKER_SPIN_US spin budget before parking (default 50, 0-1000)
 *   BS_WAKE_ONE_OPT   wake a spinning worker without locks (1 with BS_WORKER_OPT)
 *   BS_HYPERLANE_PROBE  count and time hop-count lookup misses (+0x2c53e8)
 *   BS_BLOOD_HYPERLANE_SHADOW  also solve misses with Blood and compare (wins)
 *   BS_BLOOD_HYPERLANE  answer misses from Blood's full row
 *   BS_FAST_MATH      sine core, inlined integer sqrt, modifier id scan
 *                     (BS_FAST_SIN=0 / BS_FAST_SQRT=0 / BS_FAST_MODSCAN=0 drop one)
 *   BS_PREFETCH       8-ahead prefetch in the per-ship weapon loop
 *   BS_OPINION_CACHE  per-tick CCountry::GetOpinion memo
 *   BS_NO_TARGET_COPY no per-ship deep copy of the fleet's targeting data
 *   BS_NO_TARGET_COPY2  nor the per-fleet one before the missile update
 *                     (defaults to BS_NO_TARGET_COPY)
 *   BS_PREFETCH_ALL   prefetch in the daily country and planet loops
 *                     (defaults to BS_PREFETCH)
 *   BS_PREFETCH_HANDLES  also in the ship, fleet and ship-list loops, which
 *                     walk id arrays rather than pointer arrays
 *   BS_RANGE_PREFILTER  drop far-off weapon targets before the game scans them
 *   BS_RANGE_PREFILTER_SHADOW  only compare it with the original (wins)
 *   BS_CHUNK_OPT      ship-update chunk size BS_SHIP_CHUNK (default 16)
 *   BS_TARGET_MEMO    per-tick target-data memo, fill forced serial
 *   BS_TARGET_MEMO_SHADOW  the memo only compared with the original (wins)
 *   BS_COUNTRY_PAIR_MEMO   per-tick country-pair flags memo
 *   BS_DAMAGE_MEMO    per-thread damage memo in weapon scoring
 *   BS_DAMAGE_MEMO_SHADOW  the memo only compared with the original (wins)
 */
#ifndef BS_PERF_H
#define BS_PERF_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "arm64_hook.h"

typedef void (*bs_perf_log_fn)(const char *line);

/* Install whatever the environment asks for. Call once, single-threaded. */
void bs_perf_setup(const bs_image_info *img, bs_perf_log_fn log);
void bs_perf_counts(unsigned *requested, unsigned *installed);
void bs_perf_log_stats(const char *why);
/* True once the sim tick hook is in (also installed for BS_TARGET_FPS). */
bool bs_perf_has_tick(void);

/* ---- kernels and hook bodies (non-static for the unit tests) ------------ */

/* perf_kernels.c */
typedef uint64_t (*bs_sin_fn)(const int64_t *x);
extern bs_sin_fn bs_sin_orig;               /* used for x outside 0..157081 */
uint64_t bs_fast_sin(const int64_t *x);

#define BS_SQRT_WORDS 9
/* The 9 words that replace a Newton loop computing Xrd = isqrt(Xrn). */
void bs_sqrt_words(unsigned rn, unsigned rd, uint32_t out[BS_SQRT_WORDS]);

typedef void (*bs_park_fn)(uint8_t *slot);
extern bs_park_fn bs_park_orig;
extern uint64_t bs_spin_ticks;              /* cntvct ticks; 0 = no spin */
extern bool bs_spin_only_in_tick;
void bs_worker_park(uint8_t *slot);
void bs_worker_counts(uint64_t *spin_hits, uint64_t *spin_parks);

/* +0x2795c70: mode 0 wakes one worker of the pool, 1 wakes all. */
typedef void (*bs_wake_fn)(uint8_t *pool, uint32_t mode);
extern bs_wake_fn bs_wake_orig;
extern bool bs_wake_one_opt;                /* spinners publish themselves */
extern _Atomic uint64_t bs_spinning_workers; /* bit per published spinner */
void bs_wake_one(uint8_t *pool, uint32_t mode);
typedef struct { uint64_t calls, spin_wakes, lock_wakes, fallbacks; } bs_wake_stats;
void bs_wake_counts(bs_wake_stats *out);

typedef uint64_t (*bs_tick_fn)(void *state, void *cmd);
extern bs_tick_fn bs_tick_orig;
extern _Atomic uint64_t bs_sim_tick;        /* number of ticks started */
extern _Atomic int bs_tick_depth;           /* > 0 while a tick runs */
extern _Atomic uint64_t bs_tick_time;       /* cntvct spent in outermost ticks */
uint64_t bs_tick(void *state, void *cmd);

typedef uint64_t (*bs_opinion_fn)(void *self, void *other, void *breakdown);
extern bs_opinion_fn bs_opinion_orig;
uint64_t bs_get_opinion(void *self, void *other, void *breakdown);
void bs_opinion_counts(uint64_t *hits, uint64_t *misses, uint64_t *bypasses);
typedef enum {
    BS_BYPASS_BREAKDOWN, BS_BYPASS_NOTICK, BS_BYPASS_ID, BS_BYPASS_VAL,
    BS_OPINION_BYPASS_KINDS
} bs_opinion_bypass;
void bs_opinion_bypass_counts(uint64_t out[BS_OPINION_BYPASS_KINDS]);

/* In-place 5-word patch; `site` = game +0x844c14. E_STATE: bytes differ. */
bs_hook_status bs_no_target_copy(uint32_t *site, uintptr_t code_start,
                                 uintptr_t code_end);

/* In-place 14-word patch; `site` = game +0x7c89cc. E_STATE: bytes differ. */
bs_hook_status bs_no_target_copy2(uint32_t *site, uintptr_t code_start,
                                  uintptr_t code_end);

/* The deadline governor sets these (play.c); used by perf_thunks.S. */
extern uint32_t (*bs_deadline_is_last)(uint32_t index);
extern void *bs_deadline_next;                  /* the hooked event poll */
/* Called around every outermost tick. */
extern void (*bs_tick_enter_hook)(void);
extern void (*bs_tick_exit_hook)(uint64_t elapsed);     /* cntvct units */

/* ---- battle_opt.c -------------------------------------------------------- */

typedef void *(*bs_sched_fn)(void *out, uint64_t begin, uint64_t end, uint64_t mode,
                             uint64_t max_jobs, const void *pool);
extern bs_sched_fn bs_sched_orig;           /* +0x2795748 */
extern int32_t bs_ship_chunk;
void *bs_ship_sched(void *out, uint64_t begin, uint64_t end, uint64_t mode,
                    uint64_t max_jobs, const void *pool);
void *bs_fill_sched(void *out, uint64_t begin, uint64_t end, uint64_t mode,
                    uint64_t max_jobs, const void *pool);
void bs_chunk_counts(uint64_t *calls, uint64_t *clamped);

typedef void (*bs_fill_fn)(const void *closure, int32_t begin, int32_t end);
typedef void (*bs_index_fn)(uint64_t index);
typedef enum { BS_TARGET_OFF, BS_TARGET_LIVE, BS_TARGET_SHADOW } bs_target_mode;
extern bs_fill_fn bs_fill_orig;             /* +0xd9cc48 */
extern bs_index_fn bs_fill_index;           /* +0x2745dd8, per-thread job index */
extern bs_target_mode bs_target_memo_mode;
void bs_target_fill(const void *closure, int32_t begin, int32_t end);
typedef struct {
    uint64_t hits, misses, shadow_ok, shadow_mismatches;
    int64_t first_diff_off;                 /* -1: none; 64.. = target record */
} bs_memo_counts;
void bs_target_counts(bs_memo_counts *out);

typedef uint64_t (*bs_pair_fn)(void *a, void *b);
extern bs_pair_fn bs_pair_orig;             /* +0x13fd20 */
uint64_t bs_country_flags(void *a, void *b);
void bs_pair_counts(uint64_t *hits, uint64_t *misses, uint64_t *bypasses);

typedef void (*bs_damage_fn)(void *ship, uint64_t *io, const uint64_t *ctx,
                             uint64_t key, void *weapon);
extern bs_damage_fn bs_damage_orig;         /* +0x12deb2c */
extern bool bs_damage_shadow;
void bs_damage(void *ship, uint64_t *io, const uint64_t *ctx, uint64_t key, void *weapon);
void bs_damage_counts(uint64_t *hits, uint64_t *misses, uint64_t *mismatches);

/* ---- per-weapon range prefilter (+0xd9be84), battle_opt.c ---------------- */

#define BS_RANGE_MIN_CANDS 64               /* at or below: untouched */
#define BS_RANGE_MAX_CANDS 16384            /* above: untouched */
typedef struct {
    const int32_t *idx, *idx_end;           /* candidate indices, in order */
    const uint8_t *ship, *ship_end;         /* 64 B: +0x10 x, +0x18 y */
    const uint8_t *tgt, *tgt_end;
} bs_ranges;
/* +0x204548: {min^2, max^2} in 1e5 fixed point. */
typedef void (*bs_limits_fn)(int64_t out[2], const void *ship, const void *weapon);
extern bs_limits_fn bs_range_limits;
extern const uint8_t *const *bs_range_ship_table;   /* the game's globals */
extern const uint8_t *const *bs_range_null_ship;
extern void *bs_range_orig;                 /* +0xd9be84 */
extern bool bs_range_shadow;
void bs_range_filter(void *self, void *weapon, void *ctx, const bs_ranges *r, void *out);
typedef struct {
    uint64_t calls, passed, cands_in, cands_kept, shadow_mismatches;
} bs_range_stats;
void bs_range_counts(bs_range_stats *out);

/* ---- hop-count lookup (+0x2c53e8), battle_opt.c -------------------------- */

typedef struct { int64_t dist; uint64_t hops; } bs_path_r;  /* x0, x1; low 16 bits */
typedef bs_path_r (*bs_lookup_fn)(void *country, void *from, void *to, int shard);
typedef void (*bs_lock_fn)(uint32_t *lock);
typedef struct { uint8_t *entry; uint64_t inserted; } bs_inserted;
typedef bs_inserted (*bs_insert_fn)(void *shard, uint32_t hash, const uint64_t *key,
                                    const void *value);
typedef uint64_t (*bs_clear_fn)(void *a, void *b, void *c, void *d);
typedef enum { BS_HYPER_OFF, BS_HYPER_PROBE, BS_HYPER_SHADOW, BS_HYPER_LIVE } bs_hyper_mode;
typedef struct {
    const uint8_t *const *systems, *const *bypasses;    /* the game's db globals */
    bs_lock_fn lock_shared, unlock_shared, lock, unlock;
    bs_insert_fn insert;
} bs_hyper_game_t;
extern bs_hyper_game_t bs_hyper_game;
extern bs_lookup_fn bs_hyper_orig;          /* +0x2c53e8 */
extern bs_clear_fn bs_hyper_clear_orig;     /* +0x2be27c */
extern bs_perf_log_fn bs_hyper_log;
void bs_hyper_mode_set(bs_hyper_mode mode);
/* dlopen BS_BLOOD_LIB, else the library beside this one. False: unusable. */
bool bs_hyper_load_blood(void);
bs_path_r bs_hyper_lookup(void *country, void *from, void *to, int shard);
uint64_t bs_hyper_clear(void *a, void *b, void *c, void *d);
/* This thread's hop row from system `src` (index < *n, 0xFFFF unreachable), or
 * NULL when the lookup must be left to the game. */
const uint16_t *bs_hyper_row(const uint8_t *country, uint32_t src, uint32_t *n);
typedef struct {
    uint64_t calls, misses, rows, blood_hits, fallbacks, miss_ticks, shadow_ok,
        shadow_mismatches, asymmetric, traps;
} bs_hyper_stats;
void bs_hyper_counts(bs_hyper_stats *out);

/* perf_thunks.S */
extern const uint64_t *bs_modscan_defs_slot;    /* the game's definition-table global */
int64_t bs_fast_modscan(const void *obj, const void *table, uint32_t id);
extern void *bs_weapon_orig;
extern uint64_t bs_prefetch_calls;
void bs_weapon_prefetch_thunk(void);            /* BL-site only: reads x8, x20, x22 */
void bs_poll_cut_thunk(void);                   /* BL +0x971154: w20, may set w21 */

/* BL-site only, like the weapon thunk; see each one for the registers it reads. */
typedef enum {
    BS_PF_SHIPS, BS_PF_COUNTRIES, BS_PF_FLEETS, BS_PF_REBUILD, BS_PF_PLANETS, BS_PF_KINDS
} bs_pf_kind;
typedef enum {
    BS_PF_NEXT_COUNTRIES, BS_PF_NEXT_PLANET_A, BS_PF_NEXT_PLANET_B, BS_PF_NEXT_PLANET_C,
    BS_PF_NEXT_SHIPS, BS_PF_NEXT_FLEETS, BS_PF_NEXT_REBUILD, BS_PF_NEXTS
} bs_pf_next;
extern uint64_t bs_prefetch_all_calls[BS_PF_KINDS];
extern void *bs_prefetch_next[BS_PF_NEXTS];
void bs_pf_countries_thunk(void);
void bs_pf_planet_a_thunk(void);
void bs_pf_planet_b_thunk(void);
void bs_pf_planet_c_thunk(void);
void bs_pf_ships_thunk(void);
void bs_pf_fleets_thunk(void);
void bs_pf_rebuild_thunk(void);
void bs_range_filter_thunk(void);               /* replaces +0xd9be84 (x8 result) */
void bs_range_call(void *self, void *weapon, void *ctx, const bs_ranges *r, void *out);

#endif
