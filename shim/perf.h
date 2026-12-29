/*
 * Phase 2B opt-in performance kernels for Stellaris v4.6.2 arm64.
 * Every patch verifies the exact game bytes first and is skipped otherwise.
 *
 * Env (each "1" enables; all default off):
 *   BS_WORKER_OPT     spin-then-park + user-interactive QoS on Task_N workers
 *   BS_WORKER_SPIN_US spin budget before parking (default 50, 0-1000)
 *   BS_FAST_MATH      sine core, inlined integer sqrt, modifier id scan
 *                     (BS_FAST_SIN=0 / BS_FAST_SQRT=0 / BS_FAST_MODSCAN=0 drop one)
 *   BS_PREFETCH       8-ahead prefetch in the per-ship weapon loop
 *   BS_OPINION_CACHE  per-tick CCountry::GetOpinion memo
 *   BS_NO_TARGET_COPY no per-ship deep copy of the fleet's targeting data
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

/* perf_thunks.S */
extern const uint64_t *bs_modscan_defs_slot;    /* the game's definition-table global */
int64_t bs_fast_modscan(const void *obj, const void *table, uint32_t id);
extern void *bs_weapon_orig;
extern uint64_t bs_prefetch_calls;
void bs_weapon_prefetch_thunk(void);            /* BL-site only: reads x8, x20, x22 */

#endif
