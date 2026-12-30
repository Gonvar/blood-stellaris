/*
 * Phase 2C: rendered-FPS meter, 60 FPS warp governor, event-poll coalescing and
 * the vsync override. Offsets are for Stellaris v4.6.2 arm64; every patch
 * verifies the game bytes first. Everything here is main-thread only.
 *
 * Env:
 *   BS_FPS              0 = no FPS meter (default: on with the built-in hooks)
 *   BS_TARGET_FPS       1-60, unset/0 = off: Blood writes ticks_per_turn
 *   BS_WARP_MIN_N/MAX_N batch limits (default 1 and 16; max 100 below 30 FPS)
 *   BS_FORCE_PRESENT    0 = leave the game's fps cap alone while batching
 *   BS_COALESCE_EVENTS  poll OS events at most every 16 ms between batched ticks
 *                       (default: 1 with BS_TARGET_FPS)
 *   BS_NO_VSYNC         1 = force the GL swap interval to 0
 *   BS_NO_IDLE_SLEEP    1 = skip Idle's frame-limiter sleep in an unpaused,
 *                       frontmost, fastest-speed game; time (never skip) the
 *                       save task's completion poll
 *   BS_DEADLINE_CUT     1 = ticks_per_turn = MAX_N while warping, and end the
 *                       batch before the tick that would miss the frame
 *   BS_PREFER           fps (default: 1/BS_TARGET_FPS budget) | speed (4/3 of it)
 *   BS_SIM_SHARE_MIN    0 (off) .. 0.9: in ticks too heavy for one frame, let
 *                       the mid-tick pump draw, giving the sim at least this share
 *   BS_STUTTER_GUARD_MS with BS_DEADLINE_CUT: a tick that leaves the screen
 *                       this long without a frame gets one from the mid-tick
 *                       pump, sooner if it is known to be heavy (default 14,
 *                       0 = off)
 *   BS_SMOOTH_AUTOSAVE  1 = draw at the target rate while the save task runs
 *                       (default: BS_DEADLINE_CUT)
 *   BS_TICK_TYPE_EMA    with BS_DEADLINE_CUT, predict micro, daily and monthly
 *                       ticks separately (default 1)
 *   BS_VBLANK_PACE      1 = with BS_DEADLINE_CUT, put frame deadlines on the
 *                       display's refresh grid (default 0)
 *   BS_BATTLE_FPS       with BS_VBLANK_PACE, the cadence to hold while a frame
 *                       needs more than 17.5 ms (e.g. 40; default off)
 */
#ifndef BS_PLAY_H
#define BS_PLAY_H

#include <stdbool.h>
#include <stdint.h>

#include "arm64_hook.h"

typedef void (*bs_play_log_fn)(const char *line);
typedef void (*bs_render_fn)(void *idler, uint64_t run_sim);

/* Read the environment. Call before bs_play_setup and bs_play_wants_render. */
void bs_play_config(void);
uint32_t bs_play_target_fps(void);
/* The governor needs the in-game Render hook. */
bool bs_play_wants_render(void);
/* `blood` is the dlopen handle (NULL = no governor); `builtin_hooks` = no
 * BS_HOOK_OFFSET override. `frame_cb` runs after every swapped frame. */
void bs_play_setup(const bs_image_info *img, void *blood, bool builtin_hooks,
                   bs_play_log_fn log, void (*frame_cb)(void));
void bs_play_counts(unsigned *requested, unsigned *installed);
/* Wraps every in-game Render call. */
void bs_play_render(bs_render_fn orig, void *idler, uint64_t run_sim);
void bs_play_reset_fps(void);
void bs_play_log_stats(const char *why);
void bs_play_shutdown(void);

/* ---- sim share and stutter guard ----------------------------------------- */

/* True inside a tick whose mid-tick pump the governor opened (main thread). */
extern bool bs_share_active;
/* The redraw gate's answer while bs_share_active; at most one yes per frame
 * budget, and none sooner than the share interval after a present (stutter
 * guard: the guard time, for both). */
bool bs_play_share_gate(void);
/* Ticks the guard armed, frames drawn inside them, ticks that drew at least one. */
void bs_play_guard_counts(uint64_t *armed, uint64_t *mid_renders, uint64_t *saved);

/* ---- deadline governor, exposed for the unit tests ----------------------- */

/* Is tick `index` the frame's last? Times in cntvct units; `tail` is what
 * follows the batch up to the present. */
bool bs_deadline_last(uint32_t index, uint32_t max_n, uint64_t elapsed, uint64_t tick_ema,
                      uint64_t tail, uint64_t budget);
uint64_t bs_share_interval(uint64_t budget, uint64_t render_ema, double share);
/* After bs_gov_start: switch both features on with fixed estimates. */
void bs_play_test_deadline(uint32_t max_n, double share, uint64_t tick_ema,
                           uint64_t render_ema);
uint32_t bs_tick_is_last(uint32_t index);
void bs_play_test_turn_end(uint64_t now);       /* a warp batch just ended */
void bs_play_test_present(uint64_t now);        /* a frame was swapped */
void bs_play_test_pump_flag(const uint8_t *flag);
/* CGameIdler::Idle's cull call. After a pump's render it empties the six views'
 * draw queues first (`clear` per queue), or the outer frame draws both culls. */
uintptr_t bs_play_cull(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e,
                       uintptr_t f, double g, double h);
void bs_play_test_queues(void (*const clear[3])(uint32_t), void *orig);

/* The type of each EMA: micro, daily, monthly (cntvct units). */
void bs_play_tick_costs(uint64_t out[3]);
/* `slot` points at the CGameState pointer (NULL = every tick is micro). */
void bs_play_test_gamestate(const uint8_t *const *slot);
void bs_play_test_tick_costs(uint64_t micro, uint64_t daily, uint64_t monthly);

/* ---- turn and save wait, exposed for the unit tests ---------------------- */

uint64_t bs_play_turn(void *idler, float dt);
void bs_play_test_turn_orig(uint64_t (*orig)(void *, float));
uint64_t bs_play_empty_passes(void);    /* turns that ran ticks and drew nothing */
void bs_play_save_sleep(const int64_t *ns);
void bs_play_test_save_orig(void (*orig)(const int64_t *));
uint64_t bs_play_save_renders(void);

/* ---- vblank; times are ns on the cntvct clock ----------------------------- */

bool bs_play_vblank_start(void);        /* false without a display link */
void bs_play_vblank_stop(void);
bool bs_play_vblank(uint64_t *last_ns, uint64_t *period_ns);
/* The first refresh at or after `t`. */
uint64_t bs_vblank_next(uint64_t t, uint64_t last, uint64_t period);
/* Refreshes per frame at `fps`, at least 1. */
uint32_t bs_vblank_divisor(uint64_t period, uint32_t fps);
/* `battle` (0 = none) above 17.5 ms of need, `base` again below 15.5 ms. */
uint32_t bs_vblank_cadence(uint32_t current, uint32_t base, uint32_t battle,
                           uint64_t need_ns);
/* `n` refreshes after the last shown frame, or the first refresh on that grid
 * that is not before `earliest`. */
uint64_t bs_vblank_deadline(uint64_t last_photon, uint32_t n, uint64_t period,
                            uint64_t earliest);
void bs_play_test_vblank(bool pace, uint32_t battle_fps, uint64_t last_ns,
                         uint64_t period_ns, uint64_t last_photon_ns);

/* ---- idle sleep, exposed for the unit tests ------------------------------ */

void bs_play_test_sleep(uint64_t cnt_hz, bool (*active)(void), void (*orig)(const int64_t *));
void bs_play_note_idler(const void *idler);
void bs_play_limiter_sleep(const int64_t *ns);
void bs_play_sleep_counts(uint64_t *skipped, uint64_t *passed);

/* ---- governor core, exposed for the unit tests --------------------------- */

typedef struct {
    uint64_t updates, warp_updates, idle_updates, current_n, ema_tick_ns,
        ema_frame_ns, sum_n;
} bs_warp_stats;

typedef struct {
    uint64_t (*init)(uint32_t target_fps, uint32_t min_n, uint32_t max_n);
    uint32_t (*update)(uint64_t h, uint64_t tick_ns, uint64_t frame_ns,
                       uint32_t is_max_speed, uint32_t is_paused,
                       uint32_t is_singleplayer);
    uint32_t (*stats)(uint64_t h, bs_warp_stats *out);
    uint32_t (*free)(uint64_t h);
    int32_t (*trap_code)(void);     /* may be NULL */
} bs_warp_api;

/* Start the governor writing `ticks_per_turn`. */
bool bs_gov_start(const bs_warp_api *api, uint32_t target_fps, uint32_t min_n,
                  uint32_t max_n, int32_t *ticks_per_turn, uint64_t cnt_hz);
/* Called before every UpdateTurnTick; `now` in cntvct units. */
void bs_gov_before_turn(const uint8_t *idler, uint64_t now);

#endif
