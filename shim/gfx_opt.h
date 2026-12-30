/*
 * Phase 10B: 3D graphics update optimizations for Stellaris v4.6.2 arm64
 * (docs/research/opus_phase10_battle_cpu.md, 4.3-4.6). Every function is verified by
 * FNV-1a before it is patched.
 *
 * Env (each on only when "1"):
 *   BS_GFX_SCAN_TICK      U1: scan the galaxy's ships once per tick, or 100 ms
 *   BS_LOCATOR_MEMO       U2: memo for locator name lookups
 *   BS_LOCATOR_MEMO_SHADOW  check every memo hit against the game (implies U2)
 *   BS_ENTITY_ENSURE_TICK U3: re-check ship entities once per tick, or 250 ms
 *   BS_SHIP_HALF_RATE     U4: small distant ships every other frame (visual)
 */
#ifndef BS_GFX_OPT_H
#define BS_GFX_OPT_H

#include <stdint.h>

typedef void (*bs_gfx_log_fn)(const char *line);

/* Where lines go (default stderr). Call before init. */
void bs_gfx_opt_set_log(bs_gfx_log_fn log);
/* Read the environment and install. Call once, single-threaded. */
void bs_gfx_opt_init(const uint8_t *base);
void bs_gfx_opt_counts(unsigned *requested, unsigned *installed);
void bs_gfx_opt_print_stats(const char *tag);

/* Provided by the host: number of sim ticks started. */
uint64_t bs_perf_sim_ticks(void);

/* ---- internals, exposed for the unit tests ------------------------------- */

typedef uint32_t (*bs_locator_fn)(uint8_t *mesh, const char *name, int32_t *bone,
                                  int32_t *locator);
typedef uint64_t (*bs_ensure_fn)(uint8_t *gfx, void *ship, void *fleet, uint32_t w3);
typedef uint64_t (*bs_scene_fn)(void *scene, float s0, float s1);
typedef uint32_t (*bs_ship_fn)(uint8_t *gfx, void *list, void *system, float a, float b);
extern bs_locator_fn bs_gfx_locator_orig;   /* +0x2563544 */
extern bs_ensure_fn bs_gfx_ensure_orig;     /* +0x1b3aec4 */
extern bs_scene_fn bs_gfx_scene_orig;       /* +0x17f74f8 */
extern bs_ship_fn bs_gfx_ship_orig;         /* +0x1b3cbbc */

void bs_gfx_scan_thunk(void);   /* gfx_thunks.S; BL from +0x1b42014 only */
int32_t bs_gfx_scan_count(const void *system, const uint8_t *game_state);
uint32_t bs_gfx_locator(uint8_t *mesh, const char *name, int32_t *bone, int32_t *locator);
uint64_t bs_gfx_ensure(uint8_t *gfx, void *ship, void *fleet, uint32_t w3);
uint64_t bs_gfx_scene(void *scene, float s0, float s1);
uint32_t bs_gfx_ship(uint8_t *gfx, void *list, void *system, float a, float b);

typedef struct {
    uint64_t scan_calls, scan_skips, ensure_calls, ensure_skips, half_calls, half_skips,
        half_inelig, memo_calls, memo_hits, memo_misses, shadow_ok, shadow_mismatches;
} bs_gfx_stats;
void bs_gfx_get_stats(bs_gfx_stats *out);
/* Forget every cache and counter; `base` is where the camera global is read. */
void bs_gfx_test_reset(const uint8_t *base, int shadow);

#endif
