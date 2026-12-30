/* Phase 2C: see play.h. Offsets are from the image base (RE: UpdateTurnTick
 * +0x970ed0, InGameIdler::Render +0x973748, SDL Cocoa GL +0x26c5760). */
#include <CoreVideo/CVBase.h>
#include <CoreVideo/CVReturn.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fps_meter.h"
#include "gl_opt.h"
#include "perf.h"
#include "play.h"

/* CInGameIdler fields. */
#define IDLER_GFX 0xd8              /* graphics object pointer */
#define IDLER_MULTIPLAYER 0x170     /* what +0x7acaf0 returns */
#define IDLER_SPEED 0x580           /* int, 4 = fastest (delay 0) */
#define IDLER_PAUSED 0x584
/* Graphics object fields. */
#define GFX_LAST_PRESENT 0xd0       /* double seconds, read by the fps cap */
#define GFX_CAN_PRESENT 0x90        /* byte tested before the swap */
#define TICKS_PER_TURN_OFFSET 0x35b5cfcull
#define SPEED_FASTEST 4
#define EVENT_POLL_MS 16u
#define SLEEP_STATE_MS 1000u      /* an idler state older than this is ignored */
#define MAX_SAMPLE_S 10u
#define IDLER_IN_PUMP 0x5b8         /* set around a pump's nested Idle (+0x7b3ce4) */
/* CGameState, the global behind AccessCurrentGameState. */
#define GAMESTATE_GLOBAL 0x35f81f8ull
#define GS_SUBTICK 0x8              /* +1 per tick, 0 again on the daily one */
#define GS_DATE 0xb8                /* hours; 360-day years of 30-day months */
#define DATE_EPOCH 43800000
#define VBLANK_MARGIN_NS 500000ull
#define HOLD_BINS 64
#define BATTLE_ENTER_NS 17500000ull
#define BATTLE_LEAVE_NS 15500000ull

typedef struct { uint64_t offset; size_t len; uint64_t hash; } site;

/* FNV-1a of the game bytes, so no game code has to be stored here. */
static const site PRESENT_SITES[] = {
    { 0x973c2c, 0x30, 0x06c1c6594519b65cull },     /* Render's call of present */
    { 0x2531e94, 0x140, 0xd1868822993a9d54ull },   /* present itself */
};
static const site WARP_SITES[] = {
    { 0x970ed0, 0x100, 0xf070ce07ef98fe7full },    /* UpdateTurnTick entry */
    { 0x971054, 0x30, 0xf04aac80aaaeae93ull },     /* reads ticks_per_turn */
    { 0x9701a0, 0x14, 0x34132aeb78207c6cull },     /* its call site */
    { 0x7acaf0, 0x8, 0xd27736fb2bc3275full },      /* multiplayer getter */
    { 0x9737f4, 0x10, 0x9d5863ab06f371f4ull },     /* fps cap reads gfx+0xd0 */
};
static const site EVENT_SITES[] = { { 0x971140, 0x1c, 0xfd6dd55c911fff3full } };
/* The cut also rewrites the loop limit: verify the whole loop and its setup. */
static const site DEADLINE_SITES[] = {
    { 0x9710e4, 0x78, 0x77286506a0eb84edull },     /* tick loop body */
    { 0x971054, 0x30, 0xf04aac80aaaeae93ull },     /* sets w20's limit, w21 */
    { 0x971140, 0x1c, 0xfd6dd55c911fff3full },
};
/* A gate call site: after a "yes" it still tests idler+0x5b8, this byte,
 * ticks_per_turn == 1 and gamestate+0x98 (all 107 sites read the byte). */
static const site PUMP_FLAG_SITES[] = { { 0x7b3ba8, 0x2c, 0x1925ff316d29620dull } };
#define PUMP_FLAG_OFFSET 0x35b5d00ull
static const site VSYNC_SITES[] = { { 0x26c5760, 0x80, 0x15f95e71dfb019a7ull } };
/* CGameIdler::Idle's frame limiter, and the save task's 1 ms completion poll. */
static const site LIMITER_SITES[] = { { 0x7ac178, 0x54, 0x26bf0fbeee98139bull } };
static const site SAVE_WAIT_SITES[] = { { 0xc1f340, 0x48, 0x6e1a40cce2a1e269ull } };
/* CGameIdler::Idle empties the six views' draw queues, runs the sim turn
 * (+0x7ac11c) and only then culls into them (+0x7ac280). A pump inside the turn
 * is a whole Idle that leaves its own cull queued, so the outer cull appends to
 * it: every mesh and emitter twice, plus the ones the sim has since freed. */
#define DRAW_QUEUES 6u
#define QUEUE_CLEARS 3u
static const uint64_t QUEUE_CLEAR_OFFSETS[QUEUE_CLEARS] = { 0x255dfdc, 0x256a750, 0x24f74c8 };
static const site QUEUE_SITES[] = {
    { 0x7abaec, 0x94, 0x1265bb3d9856c6a2ull },     /* Idle's clears */
    { 0x7ac10c, 0x14, 0x2e92f2eb59977a18ull },     /* its sim turn */
    { 0x7ac244, 0x44, 0x7053f40dea91902aull },     /* its cull */
    { 0x255dfdc, 0x38, 0x9d6d114b286cca50ull },    /* clear: meshes */
    { 0x256a750, 0x94, 0x7fed4b6cc8c70c15ull },    /* clear: emitters */
    { 0x24f74c8, 0x80, 0x3c8e4af84b825303ull },    /* clear: the third queue */
    { 0x2483fd0, 0x40, 0x355c273587318b5bull },    /* cull */
};
/* What the tick-type prediction reads: the counter, the daily reset and date
 * advance, the month test and its date function, and the global itself. */
static const site TICK_TYPE_SITES[] = {
    { 0x7c6b68, 0x10, 0x06404d62e34175dcull },
    { 0x7c6bf0, 0x24, 0xb848045870f5c72dull },
    { 0x7c6d28, 0x1c, 0xfdf1cfb081014494ull },
    { 0x7c71bc, 0x28, 0x10d9da97ddce0f93ull },
    { 0xd7eb00, 0xc8, 0x60d8422e5c629b43ull },
    { 0x7b3e1c, 0x20, 0x6ea1cea5ef69f181ull },
};
#define COUNT_OF(a) (sizeof (a) / sizeof *(a))

static struct {
    /* configuration */
    uint32_t target_fps, min_n, max_n;
    bool coalesce, no_vsync, fps_on, force_present, no_idle_sleep;
    /* installation */
    const bs_image_info *img;
    bs_play_log_fn log;
    void (*frame_cb)(void);
    unsigned requested, installed;
    bool meter_live, events_live, vsync_live;
    /* governor */
    bs_warp_api api;
    uint64_t handle;
    int32_t *ticks_per_turn;
    uint64_t cnt_hz, budget;        /* cntvct per second and per frame */
    uint32_t current_n;
    bool gov_live, foreign_seen;
    uint64_t prev_now, prev_ticks, prev_tick_time, prev_nested, prev_outer;
    uint64_t nested_render, outer_render, render_ema;
    uint64_t presents, last_present, forced;
    bool game_paused;
    /* why the governor did not measure */
    uint64_t idle_paused, idle_speed, idle_mp, no_tick;
    /* event coalescing and vsync */
    uint64_t last_poll, polls, polls_skipped;
    /* idle sleep */
    bool limiter_live, save_wait_live, running_fastest;
    uint64_t state_time, sleep_skipped, sleep_passed, save_waits, save_wait_ticks;
    bool (*app_active)(void);
    /* deadline cut and sim share */
    bool deadline, deadline_live, speed_first, warping;
    double share_min;
    uint64_t cut_budget, turn_start, tick_ema, tick_nested, share_interval;
    uint64_t turn_end, tail_ema;    /* last tick batch end; batch end -> present */
    uint64_t share_next, share_yes, share_blocked;
    const uint8_t *pump_flag;
    int32_t share_saved;
    uint64_t deadline_cuts, warp_frames, warp_ticks, n1_frames, share_frames;
    /* stutter guard; guard and guard_ms are 0 when off */
    uint32_t guard_ms;
    bool guard_active;              /* inside a tick the guard armed */
    uint64_t guard, pump_start;     /* guard_ms in cntvct; last gate "yes" */
    uint64_t guard_armed, guard_mid, guard_saved, guard_tick_mid, guard_yes, guard_blocked;
    uint64_t guard_thresh, guard_claim; /* this tick's: age of a present, re-ask time */
    /* smooth autosave */
    bool smooth_save, in_save_wait, save_prev_share, tick_saved;
    int32_t save_prev_tpt;
    uint64_t save_yes, save_renders;
    /* tick types: 0 micro, 1 daily, 2 monthly */
    const uint8_t *const *gs_slot;
    bool type_ema, in_tick;
    uint32_t tick_type;
    uint64_t type_cost[3];
    /* passes that ran ticks and drew nothing */
    bool pass_pending, turn_cut;
    uint64_t pass_present, empty_passes;
    /* the frame being built, for the hitch ledger */
    uint64_t render_t0, frame_tick_base;
    bool pend_daily, pend_monthly, pend_save;
    uint32_t mid_run;
    /* draw queues a pump left filled */
    bool queue_reset, queue_live, queue_stale;
    void (*queue_clear[QUEUE_CLEARS])(uint32_t);
    const uint8_t *queue_base;      /* NULL in tests: nothing to count */
    uint64_t pump_renders, queue_resets, stale_emitters;
    /* vblank */
    bool vblank_pace, vblank_tried;
    uint32_t battle_fps, pace_n, prev_holds;
    uint64_t last_photon_ns, judder, held;
    uint64_t holds[HOLD_BINS];
} V;

bool bs_share_active;

static bs_fps g_fps;

static inline uint64_t cntvct(void) { return __builtin_arm_rsr64("cntvct_el0"); }

__attribute__((format(printf, 1, 2)))
static void say(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (V.log) V.log(buf);
}

static long env_long(const char *name, long fallback) {
    const char *v = getenv(name);
    return v && *v ? strtol(v, NULL, 10) : fallback;
}

void bs_play_config(void) {
    const long fps = env_long("BS_TARGET_FPS", 0);
    V.target_fps = fps <= 0 ? 0 : fps > 60 ? 60 : (uint32_t)fps;
    const long min_n = env_long("BS_WARP_MIN_N", 1);
    V.min_n = min_n < 1 ? 1 : min_n > 100 ? 100 : (uint32_t)min_n;
    const long max_n = env_long("BS_WARP_MAX_N", V.target_fps >= 30 ? 16 : 100);
    V.max_n = max_n < (long)V.min_n ? V.min_n : max_n > 300 ? 300 : (uint32_t)max_n;
    V.coalesce = env_long("BS_COALESCE_EVENTS", V.target_fps > 0) == 1;
    V.no_vsync = env_long("BS_NO_VSYNC", 0) == 1;
    V.queue_reset = env_long("BS_QUEUE_RESET", 1) != 0;
    V.fps_on = env_long("BS_FPS", 1) != 0;
    V.force_present = env_long("BS_FORCE_PRESENT", 1) != 0;
    V.no_idle_sleep = env_long("BS_NO_IDLE_SLEEP", 0) == 1;
    V.deadline = V.target_fps && env_long("BS_DEADLINE_CUT", 0) == 1;
    const char *share = getenv("BS_SIM_SHARE_MIN");
    const double s = V.target_fps && share && *share ? strtod(share, NULL) : 0;
    V.share_min = !(s > 0) ? 0 : s > 0.9 ? 0.9 : s;
    const char *prefer = getenv("BS_PREFER");
    V.speed_first = prefer && strcmp(prefer, "speed") == 0;
    const long guard = env_long("BS_STUTTER_GUARD_MS", 14);
    V.guard_ms = V.deadline && guard > 0 ? (guard > 1000 ? 1000u : (uint32_t)guard) : 0;
    V.smooth_save = V.target_fps && env_long("BS_SMOOTH_AUTOSAVE", V.deadline) == 1;
    V.type_ema = V.deadline && env_long("BS_TICK_TYPE_EMA", 1) == 1;
    V.vblank_pace = V.deadline && env_long("BS_VBLANK_PACE", 0) == 1;
    const long battle = env_long("BS_BATTLE_FPS", 0);
    V.battle_fps = battle <= 0 ? 0 : battle > 60 ? 60 : (uint32_t)battle;
}

uint32_t bs_play_target_fps(void) { return V.target_fps; }
bool bs_play_wants_render(void) {
    return V.target_fps > 0 || V.no_idle_sleep || bs_gl_wants_render();
}

/* ---- vblank -------------------------------------------------------------- */

/* CoreVideo is loaded at run time, so nothing links against it. */
typedef CVReturn (*vblank_output_fn)(void *link, const CVTimeStamp *now,
                                     const CVTimeStamp *out, CVOptionFlags in,
                                     CVOptionFlags *flags, void *ctx);
static struct {
    CVReturn (*create)(void **link);
    CVReturn (*set_callback)(void *link, vblank_output_fn fn, void *ctx);
    CVReturn (*start)(void *link);
    CVReturn (*stop)(void *link);
    void (*release)(void *link);
    void *link;
} CVL;
static _Atomic uint64_t g_last_vblank_ns, g_vblank_period_ns;

static uint64_t to_ns(uint64_t ticks);

static CVReturn vblank_cb(void *link, const CVTimeStamp *now, const CVTimeStamp *out,
                          CVOptionFlags in, CVOptionFlags *flags, void *ctx) {
    (void)link; (void)out; (void)in; (void)flags; (void)ctx;
    if (now->videoTimeScale <= 0 || now->videoRefreshPeriod <= 0) return kCVReturnSuccess;
    /* hostTime is mach time, which sleep separates from cntvct. */
    const uint64_t host = now->hostTime + (cntvct() - mach_absolute_time());
    atomic_store_explicit(&g_vblank_period_ns,
        (uint64_t)now->videoRefreshPeriod * 1000000000ull / (uint64_t)now->videoTimeScale,
        memory_order_relaxed);
    atomic_store_explicit(&g_last_vblank_ns, to_ns(host), memory_order_release);
    return kCVReturnSuccess;
}

static bool vblank_now(uint64_t *last_ns, uint64_t *period_ns) {
    *last_ns = atomic_load_explicit(&g_last_vblank_ns, memory_order_acquire);
    *period_ns = atomic_load_explicit(&g_vblank_period_ns, memory_order_relaxed);
    return *last_ns && *period_ns;
}

bool bs_play_vblank(uint64_t *last_ns, uint64_t *period_ns) {
    return vblank_now(last_ns, period_ns);
}

bool bs_play_vblank_start(void) {
    V.vblank_tried = true;
    if (CVL.link) return true;
    if (!V.cnt_hz) return false;
    void *lib = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo",
                       RTLD_LAZY);
    if (!lib) return false;
    *(void **)&CVL.create = dlsym(lib, "CVDisplayLinkCreateWithActiveCGDisplays");
    *(void **)&CVL.set_callback = dlsym(lib, "CVDisplayLinkSetOutputCallback");
    *(void **)&CVL.start = dlsym(lib, "CVDisplayLinkStart");
    *(void **)&CVL.stop = dlsym(lib, "CVDisplayLinkStop");
    *(void **)&CVL.release = dlsym(lib, "CVDisplayLinkRelease");
    if (!CVL.create || !CVL.set_callback || !CVL.start || !CVL.stop || !CVL.release ||
        CVL.create(&CVL.link) != kCVReturnSuccess || !CVL.link) {
        CVL.link = NULL;
        return false;
    }
    if (CVL.set_callback(CVL.link, vblank_cb, NULL) != kCVReturnSuccess ||
        CVL.start(CVL.link) != kCVReturnSuccess) {
        CVL.release(CVL.link);
        CVL.link = NULL;
        return false;
    }
    return true;
}

void bs_play_vblank_stop(void) {
    if (CVL.link) {
        CVL.stop(CVL.link);
        CVL.release(CVL.link);
        CVL.link = NULL;
    }
    atomic_store(&g_last_vblank_ns, 0);
    atomic_store(&g_vblank_period_ns, 0);
}

uint64_t bs_vblank_next(uint64_t t, uint64_t last, uint64_t period) {
    if (!period) return t;
    if (t >= last) return last + (t - last + period - 1) / period * period;
    return last - (last - t) / period * period;
}

uint32_t bs_vblank_divisor(uint64_t period, uint32_t fps) {
    if (!period || !fps) return 1;
    const uint64_t n = (1000000000ull / fps + period / 2) / period;
    return n ? (uint32_t)n : 1;
}

uint32_t bs_vblank_cadence(uint32_t current, uint32_t base, uint32_t battle,
                           uint64_t need_ns) {
    if (battle <= base) return base;
    if (need_ns > BATTLE_ENTER_NS) return battle;
    return current == battle && need_ns >= BATTLE_LEAVE_NS ? battle : base;
}

uint64_t bs_vblank_deadline(uint64_t last_photon, uint32_t n, uint64_t period,
                            uint64_t earliest) {
    const uint64_t deadline = last_photon + n * period;
    return deadline >= earliest ? deadline : bs_vblank_next(earliest, deadline, period);
}

void bs_play_test_vblank(bool pace, uint32_t battle_fps, uint64_t last_ns,
                         uint64_t period_ns, uint64_t last_photon_ns) {
    V.vblank_pace = pace;
    V.battle_fps = battle_fps;
    V.pace_n = 0;
    V.last_photon_ns = last_photon_ns;
    atomic_store(&g_vblank_period_ns, period_ns);
    atomic_store(&g_last_vblank_ns, last_ns);
}

/* ---- governor ------------------------------------------------------------ */

bool bs_gov_start(const bs_warp_api *api, uint32_t target_fps, uint32_t min_n,
                  uint32_t max_n, int32_t *ticks_per_turn, uint64_t cnt_hz) {
    V.api = *api;
    V.handle = api->init(target_fps, min_n, max_n);
    if (!V.handle) return false;
    V.ticks_per_turn = ticks_per_turn;
    V.cnt_hz = cnt_hz;
    V.budget = cnt_hz / (target_fps ? target_fps : 1);
    V.cut_budget = V.speed_first ? V.budget * 4 / 3 : V.budget;
    V.max_n = max_n;
    V.warping = V.deadline_live = bs_share_active = false;
    V.tick_ema = V.tail_ema = V.turn_end = V.share_next = 0;
    V.current_n = 1;
    V.prev_now = V.render_ema = V.nested_render = V.outer_render = 0;
    V.idle_paused = V.idle_speed = V.idle_mp = V.no_tick = 0;
    V.guard = cnt_hz * V.guard_ms / 1000u;
    V.guard_active = false;
    V.pump_start = V.guard_armed = V.guard_mid = V.guard_saved = 0;
    V.guard_yes = V.guard_blocked = 0;
    V.in_save_wait = V.in_tick = V.pass_pending = V.turn_cut = false;
    V.save_yes = V.save_renders = V.empty_passes = 0;
    memset(V.type_cost, 0, sizeof V.type_cost);
    V.pace_n = 0;
    V.gov_live = true;
    return true;
}

static uint64_t to_ns(uint64_t ticks) {
    return (uint64_t)((double)ticks * (1e9 / (double)V.cnt_hz));
}

static void snapshot(uint64_t now, uint64_t ticks, uint64_t tick_time) {
    V.prev_now = now;
    V.prev_ticks = ticks;
    V.prev_tick_time = tick_time;
    V.prev_nested = V.nested_render;
    V.prev_outer = V.outer_render;
}

/*
 * One sample covers everything since the previous one, including main-loop
 * iterations in which no tick ran: their work is real non-tick cost, and
 * dropping it made ema_frame read far below the true frame time.
 * tick_ns: mean cost of a sim tick, without the renders the mid-tick pump nests
 * in it (they stop once ticks_per_turn >= 2). frame_ns: everything else,
 * counting exactly one render. Time spent not warping is never in a sample.
 */
void bs_gov_before_turn(const uint8_t *idler, uint64_t now) {
    if (!V.gov_live) return;
    int32_t speed;
    memcpy(&speed, idler + IDLER_SPEED, sizeof speed);
    const bool paused = idler[IDLER_PAUSED] != 0, multi = idler[IDLER_MULTIPLAYER] != 0;
    const uint64_t ticks = atomic_load_explicit(&bs_sim_tick, memory_order_relaxed);
    const uint64_t tick_time = atomic_load_explicit(&bs_tick_time, memory_order_relaxed);

    uint32_t n;
    if (speed != SPEED_FASTEST || paused || multi) {
        if (paused) V.idle_paused++;
        else if (multi) V.idle_mp++;
        else V.idle_speed++;
        V.prev_now = 0;             /* the next sample starts afresh */
        V.warping = false;
        n = V.api.update(V.handle, 0, 0, speed == SPEED_FASTEST, paused, !multi);
    } else {
        const uint64_t interval = now - V.prev_now;
        if (!V.prev_now || interval > MAX_SAMPLE_S * V.cnt_hz) {
            snapshot(now, ticks, tick_time);    /* first, or a loading stall */
            return;
        }
        const uint64_t n_ticks = ticks - V.prev_ticks;
        if (!n_ticks) {
            V.no_tick++;            /* keep the batch and keep accumulating */
            return;
        }
        const uint64_t in_ticks = tick_time - V.prev_tick_time;
        const uint64_t nested = V.nested_render - V.prev_nested;
        const uint64_t outer = V.outer_render - V.prev_outer;
        const uint64_t pure = in_ticks > nested ? in_ticks - nested : 0;
        const uint64_t rest = interval > in_ticks + outer ? interval - in_ticks - outer : 0;
        snapshot(now, ticks, tick_time);
        n = V.api.update(V.handle, to_ns(pure / n_ticks), to_ns(rest + V.render_ema),
                         1, 0, 1);
    }
    if (!n || (V.api.trap_code && V.api.trap_code() != 0)) {
        say("warp: Blood trapped, restoring ticks_per_turn 1");
        V.gov_live = V.warping = false;
        V.current_n = 1;
        *V.ticks_per_turn = 1;
        return;
    }
    if (*V.ticks_per_turn != (int32_t)V.current_n && !V.foreign_seen) {
        V.foreign_seen = true;
        say("warp: ticks_per_turn was %d (console?), the governor overrides it",
            *V.ticks_per_turn);
    }
    V.warping = speed == SPEED_FASTEST && !paused && !multi;
    /* Deadline batching: the loop limit is high and the cut ends the batch.
     * Below 2 the game's loop neither calls the cut nor runs ticks inline. */
    if (V.warping && V.deadline_live) n = V.max_n < 2 ? 2 : V.max_n;
    V.current_n = n;
    *V.ticks_per_turn = (int32_t)n;
}

/* ---- tick types ---------------------------------------------------------- */

/* The type of the `ahead`-th tick from now (1 = the next to run). */
static uint32_t tick_type_at(uint32_t ahead) {
    const uint8_t *gs = V.gs_slot ? *V.gs_slot : NULL;
    if (!gs) return 0;
    int32_t sub, date;
    memcpy(&sub, gs + GS_SUBTICK, sizeof sub);
    if (sub < 0 || sub > 1000000 || ((uint32_t)sub + ahead) % 10) return 0;
    memcpy(&date, gs + GS_DATE, sizeof date);
    const int64_t hours = (int64_t)date - DATE_EPOCH + 24 * (int64_t)(((uint32_t)sub + ahead) / 10);
    return hours >= 0 && hours / 24 % 30 == 0 ? 2 : 1;
}

/* What a tick of this type is expected to cost, in cntvct. */
static uint64_t type_cost(uint32_t type) {
    if (!V.type_ema) return V.tick_ema;
    if (V.type_cost[type]) return V.type_cost[type];
    if (type == 2 && V.type_cost[1]) return V.type_cost[1];
    return V.type_cost[0] ? V.type_cost[0] : V.tick_ema;
}

void bs_play_tick_costs(uint64_t out[3]) { memcpy(out, V.type_cost, sizeof V.type_cost); }

/* ---- smooth autosave ----------------------------------------------------- */

/* The save wait calls the pump every millisecond, and the pump draws only while
 * ticks_per_turn is 1. Lend it that, and pace the redraw gate ourselves. */
static void save_begin(void) {
    if (!V.smooth_save || !V.gov_live) return;
    if (!V.in_save_wait) {
        V.in_save_wait = true;
        V.save_prev_share = bs_share_active;
        V.save_prev_tpt = *V.ticks_per_turn;
        V.share_next = 0;
    }
    *V.ticks_per_turn = 1;
    bs_share_active = true;
}

static void save_end(void) {
    if (!V.in_save_wait) return;
    V.in_save_wait = false;
    *V.ticks_per_turn = V.save_prev_tpt;
    bs_share_active = V.save_prev_share;
    V.share_next = 0;
}

/* ---- the turn ------------------------------------------------------------ */

typedef uint64_t (*turn_fn)(void *idler, float dt);
static turn_fn turn_orig;

static uint64_t turn_detour(void *idler, float dt) {
    /* A pump's nested Idle runs no ticks: it is no turn of ours. */
    if (!pthread_main_np() || ((const uint8_t *)idler)[IDLER_IN_PUMP])
        return turn_orig(idler, dt);
    save_end();
    if (V.pass_pending && V.last_present == V.pass_present) V.empty_passes++;
    V.pass_pending = V.turn_cut = false;
    const uint64_t present = V.last_present;
    V.turn_start = cntvct();
    bs_gov_before_turn(idler, V.turn_start);
    const uint64_t before = atomic_load_explicit(&bs_sim_tick, memory_order_relaxed);
    const uint64_t r = turn_orig(idler, dt);
    const uint64_t ran = atomic_load_explicit(&bs_sim_tick, memory_order_relaxed) - before;
    if (V.warping && ran) {
        V.warp_frames++;
        V.warp_ticks += ran;
        V.n1_frames += ran == 1;
        V.turn_end = cntvct();
        V.pass_pending = true;
        V.pass_present = present;
    }
    return r;
}

uint64_t bs_play_turn(void *idler, float dt) { return turn_detour(idler, dt); }
void bs_play_test_turn_orig(uint64_t (*orig)(void *, float)) { turn_orig = orig; }
uint64_t bs_play_empty_passes(void) { return V.empty_passes; }

/* ---- deadline cut, sim share and stutter guard --------------------------- */

static bool deadline_last(uint32_t index, uint32_t max_n, uint64_t elapsed, uint64_t cost,
                          uint64_t next, uint64_t tail, uint64_t budget) {
    /* This tick, the one after with 15% headroom, and everything between the
     * batch and the present must still fit the frame. */
    return index + 1 >= max_n || elapsed + cost + next * 23 / 20 + tail > budget;
}

bool bs_deadline_last(uint32_t index, uint32_t max_n, uint64_t elapsed, uint64_t tick_ema,
                      uint64_t tail, uint64_t budget) {
    return deadline_last(index, max_n, elapsed, tick_ema, tick_ema, tail, budget);
}

static uint64_t to_cnt(uint64_t ns) {
    return (uint64_t)((double)ns * ((double)V.cnt_hz / 1e9));
}

/* Called by bs_poll_cut_thunk before each inline tick. */
uint32_t bs_tick_is_last(uint32_t index) {
    if (!V.deadline_live || !V.warping) return 0;
    const uint64_t now = cntvct();
    /* The frame began at the last present; without a recent one (hidden
     * window, loading), at the start of this turn. */
    const bool recent = V.last_present && now - V.last_present < 8 * V.budget;
    const uint64_t start = recent ? V.last_present : V.turn_start;
    /* The tail is Render plus the Idle work between the ticks and it; `elapsed`
     * already covers the work before the ticks. */
    const uint64_t tail = V.tail_ema > V.render_ema ? V.tail_ema : V.render_ema;
    const uint64_t cost = type_cost(tick_type_at(1)), next = type_cost(tick_type_at(2));
    bool last;
    uint64_t period, vblank;
    if (V.vblank_pace && recent && V.last_photon_ns && vblank_now(&vblank, &period)) {
        /* Deadlines sit on the display's grid, so a late frame shifts nothing. */
        const uint64_t need = V.type_ema && V.type_cost[0] ? V.type_cost[0] : V.tick_ema;
        V.pace_n = bs_vblank_cadence(V.pace_n, bs_vblank_divisor(period, V.target_fps),
                                     V.battle_fps ? bs_vblank_divisor(period, V.battle_fps) : 0,
                                     to_ns(need + tail));
        const uint64_t now_ns = to_ns(now);
        const uint64_t deadline = bs_vblank_deadline(V.last_photon_ns, V.pace_n, period,
                                                     now_ns + to_ns(cost + tail));
        last = index + 1 >= V.current_n ||
               now_ns + to_ns(cost + next * 23 / 20 + tail) + VBLANK_MARGIN_NS > deadline;
    } else {
        last = deadline_last(index, V.current_n, now - start, cost, next, tail, V.cut_budget);
    }
    if (!last) return 0;
    /* A heavier tick is next, but a batch ended now would be too young to
     * present: take it into this frame instead of wasting the pass. */
    if (index + 1 < V.current_n && recent && next > cost && now - start + cost < V.budget / 2)
        return 0;
    if (index + 1 < V.current_n) V.deadline_cuts++;
    V.turn_cut = true;
    return 1;
}

uint64_t bs_share_interval(uint64_t budget, uint64_t render_ema, double share) {
    const uint64_t rest = budget > render_ema ? budget - render_ema : 0;
    const uint64_t min = (uint64_t)((double)render_ema * share / (1 - share));
    return rest > min ? rest : min;
}

/* The pump only draws while ticks_per_turn is 1. The tick loop reads it only
 * between ticks, so lend it that value for the length of one tick: a heavy one
 * under sim share, any warped one under the stutter guard (the gate then stays
 * shut until a present is guard_ms old, which a normal tick never reaches). */
static void tick_enter(void) {
    if (!pthread_main_np()) return;
    V.tick_nested = V.nested_render;
    V.pump_start = 0;
    V.in_tick = true;
    V.tick_saved = false;
    V.tick_type = tick_type_at(1);
    V.pend_daily |= V.tick_type >= 1;
    V.pend_monthly |= V.tick_type == 2;
    if (!V.gov_live || !V.warping || *V.ticks_per_turn < 2) return;
    const bool heavy = type_cost(V.tick_type) + V.render_ema > V.cut_budget;
    if (V.share_min > 0 && heavy) {
        V.share_interval = bs_share_interval(V.cut_budget, V.render_ema, V.share_min);
        if (V.guard && V.share_interval > V.guard) V.share_interval = V.guard;
    } else {
        if (!V.guard || !V.deadline_live) return;
        V.guard_active = true;
        V.guard_armed++;
        V.guard_tick_mid = V.guard_mid;
        V.guard_thresh = V.guard_claim = V.guard;
        /* Look ahead: a tick known to be long asks early enough that its
         * pump frame lands on the budget. */
        if (heavy) {
            const uint64_t half = V.cut_budget / 2;
            uint64_t early = V.cut_budget > V.render_ema ? V.cut_budget - V.render_ema : 0;
            if (early < half) early = half;
            if (early < V.guard) {
                V.guard_thresh = early;
                V.guard_claim = V.budget;
            }
        }
    }
    V.share_saved = *V.ticks_per_turn;
    *V.ticks_per_turn = 1;
    bs_share_active = true;
}

static void tick_exit(uint64_t elapsed) {
    if (!pthread_main_np()) return;
    save_end();                     /* a save inside the tick, before our lend */
    V.in_tick = false;
    if (bs_share_active) {
        *V.ticks_per_turn = V.share_saved;
        bs_share_active = false;
    }
    if (V.guard_active) {
        V.guard_saved += V.guard_mid != V.guard_tick_mid;
        V.guard_active = false;
    }
    V.pump_start = 0;
    if (V.tick_saved) return;       /* a save's wait is no tick cost */
    const uint64_t nested = V.nested_render - V.tick_nested;
    const uint64_t cost = elapsed > nested ? elapsed - nested : 0;
    V.tick_ema = V.tick_ema ? (V.tick_ema * 3 + cost) / 4 : cost;
    uint64_t *ema = &V.type_cost[V.tick_type];
    *ema = *ema ? (*ema * 3 + cost) / 4 : cost;
}

/*
 * A "yes" does not guarantee a frame: the call site has conditions of its own,
 * and a rejected yes leaves last_present where it was. So a yes is also claimed
 * here, for one frame budget (the guard: one guard window), or every following
 * call would be a yes too.
 */
bool bs_play_share_gate(void) {
    const uint64_t now = cntvct();
    const bool save = V.in_save_wait, guard = !save && V.guard_active;
    const uint64_t age = save ? V.budget : guard ? V.guard_thresh : V.share_interval;
    if (now < V.share_next || now - V.last_present < age) return false;
    if (V.pump_flag && !*V.pump_flag) {
        if (guard) V.guard_blocked++;
        else V.share_blocked++;
        return false;
    }
    V.share_next = now + (guard ? V.guard_claim : V.budget);
    V.pump_start = now;
    if (save) V.save_yes++;
    else if (guard) V.guard_yes++;
    else V.share_yes++;
    return true;
}

void bs_play_guard_counts(uint64_t *armed, uint64_t *mid_renders, uint64_t *saved) {
    *armed = V.guard_armed;
    *mid_renders = V.guard_mid;
    *saved = V.guard_saved;
}

void bs_play_test_deadline(uint32_t max_n, double share, uint64_t tick_ema,
                           uint64_t render_ema) {
    V.deadline = V.deadline_live = true;
    V.max_n = max_n;
    V.share_min = share;
    V.tick_ema = tick_ema;
    V.render_ema = render_ema;
    V.last_present = V.tail_ema = V.turn_end = V.share_next = 0;
    V.turn_start = cntvct();
    V.type_ema = true;
    V.vblank_pace = V.in_save_wait = V.turn_cut = false;
    V.gs_slot = NULL;
    V.last_photon_ns = 0;
    V.type_cost[0] = V.type_cost[1] = V.type_cost[2] = tick_ema;
    bs_tick_enter_hook = tick_enter;
    bs_tick_exit_hook = tick_exit;
}

void bs_play_test_gamestate(const uint8_t *const *slot) { V.gs_slot = slot; }

void bs_play_test_tick_costs(uint64_t micro, uint64_t daily, uint64_t monthly) {
    V.type_cost[0] = micro;
    V.type_cost[1] = daily;
    V.type_cost[2] = monthly;
}

/* ---- idle sleep ---------------------------------------------------------- */

static bool app_is_active(void) {
    Class cls = objc_getClass("NSApplication");
    if (!cls) return false;
    id app = ((id (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("sharedApplication"));
    return app && ((BOOL (*)(id, SEL))objc_msgSend)(app, sel_registerName("isActive"));
}

static void note_idler(const uint8_t *idler) {
    int32_t speed;
    memcpy(&speed, idler + IDLER_SPEED, sizeof speed);
    V.running_fastest = speed == SPEED_FASTEST && !idler[IDLER_PAUSED];
    V.state_time = cntvct();
}

typedef void (*sleep_fn)(const int64_t *ns);
static sleep_fn limiter_orig, save_wait_orig;

/* Skip only in an unpaused fastest-speed game that was just rendered and is in
 * front; paused games, menus and a backgrounded app keep sleeping. */
void bs_play_limiter_sleep(const int64_t *ns) {
    if (pthread_main_np() && V.running_fastest &&
        cntvct() - V.state_time < V.cnt_hz * SLEEP_STATE_MS / 1000u &&
        V.app_active && V.app_active()) {
        V.sleep_skipped++;
        return;
    }
    V.sleep_passed++;
    if (limiter_orig) limiter_orig(ns);
}

/* Never skipped: the main thread is waiting for the save task to finish. */
void bs_play_save_sleep(const int64_t *ns) {
    const bool main = pthread_main_np();
    if (main) {
        save_begin();
        V.pend_save = V.tick_saved = true;
    }
    const uint64_t t0 = cntvct();
    save_wait_orig(ns);
    if (!main) return;
    V.save_waits++;
    V.save_wait_ticks += cntvct() - t0;
}

void bs_play_test_save_orig(void (*orig)(const int64_t *)) { save_wait_orig = orig; }
uint64_t bs_play_save_renders(void) { return V.save_renders; }

void bs_play_test_sleep(uint64_t cnt_hz, bool (*active)(void), void (*orig)(const int64_t *)) {
    V.cnt_hz = cnt_hz;
    V.app_active = active;
    limiter_orig = orig;
    V.sleep_skipped = V.sleep_passed = V.state_time = 0;
    V.running_fastest = false;
}

void bs_play_sleep_counts(uint64_t *skipped, uint64_t *passed) {
    *skipped = V.sleep_skipped;
    *passed = V.sleep_passed;
}

void bs_play_note_idler(const void *idler) { note_idler(idler); }

/* ---- draw queues --------------------------------------------------------- */

/* The cull's arguments: six integer registers and two doubles. */
typedef uintptr_t (*cull_fn)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                             double, double);
static cull_fn cull_orig;

static uintptr_t cull_detour(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e,
                             uintptr_t f, double g, double h) {
    if (V.queue_stale && pthread_main_np()) {
        V.queue_stale = false;
        V.queue_resets++;
        for (uint32_t q = 0; q < DRAW_QUEUES; q++) {
            if (V.queue_base) V.stale_emitters += bs_emitter_listed(V.queue_base, q);
            for (uint32_t i = 0; i < QUEUE_CLEARS; i++) V.queue_clear[i](q);
        }
    }
    return cull_orig(a, b, c, d, e, f, g, h);
}

uintptr_t bs_play_cull(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e,
                       uintptr_t f, double g, double h) {
    return cull_detour(a, b, c, d, e, f, g, h);
}

void bs_play_test_queues(void (*const clear[3])(uint32_t), void *orig) {
    memcpy(V.queue_clear, clear, sizeof V.queue_clear);
    *(void **)&cull_orig = orig;
    V.queue_base = NULL;
    V.queue_stale = false;
}

/* ---- rendering ----------------------------------------------------------- */

void bs_play_render(bs_render_fn orig, void *idler, uint64_t run_sim) {
    if (bs_gl_wants_render())
        V.game_paused = ((const uint8_t *)idler)[IDLER_PAUSED] != 0;
    if (V.no_idle_sleep) note_idler(idler);
    /* A pump's Idle has culled: its queues are for this frame only. */
    if (((const uint8_t *)idler)[IDLER_IN_PUMP]) {
        V.queue_stale = true;
        V.pump_renders++;
    }
    if (!V.gov_live) {
        orig(idler, run_sim);
        return;
    }
    /* A main-loop frame means the save wait is over. */
    if ((uint32_t)run_sim && !((const uint8_t *)idler)[IDLER_IN_PUMP]) save_end();
    const uint64_t t0 = cntvct();
    V.render_t0 = t0;
    V.held = 0;
    /* A batch iteration is most of a frame: without this, the game's own fps cap
     * can reject it by a hair and show only every second batch. */
    if (V.force_present && (bs_share_active ||
        ((uint32_t)run_sim && V.current_n >= 2 &&
         (V.turn_cut || t0 - V.last_present >= V.budget / 2)))) {
        uint8_t *gfx;
        memcpy(&gfx, (const uint8_t *)idler + IDLER_GFX, sizeof gfx);
        if (gfx) {
            const double long_ago = 0.0;
            memcpy(gfx + GFX_LAST_PRESENT, &long_ago, sizeof long_ago);
            V.forced++;
        }
    }
    const uint64_t before = V.presents;
    const bool nested = atomic_load_explicit(&bs_tick_depth, memory_order_relaxed) > 0;
    /* A pump frame is a whole nested Idle (events, GUI update, then Render):
     * charge it from the gate's "yes", or the tick cost absorbs the rest. */
    const uint64_t start = nested && V.pump_start ? V.pump_start : t0;
    V.pump_start = 0;
    orig(idler, run_sim);
    const uint64_t end = cntvct();
    const uint64_t cost = end - t0 > V.held ? end - t0 - V.held : 0;
    V.held = 0;
    if ((uint32_t)run_sim && !nested) V.turn_cut = false;
    if (nested) {
        V.nested_render += end - start;
        V.pump_start = 0;       /* a yes from inside the frame is rejected */
    } else {
        V.outer_render += cost;
        if (V.presents != before)
            V.render_ema = V.render_ema ? (V.render_ema * 7 + cost) / 8 : cost;
    }
}

/* A swapped frame. The first one outside a tick after a batch times the tail. */
static void note_present(uint64_t now) {
    if (V.in_save_wait) {
        V.save_renders++;
        V.turn_end = 0;
    }
    if (V.turn_end && atomic_load_explicit(&bs_tick_depth, memory_order_relaxed) == 0) {
        const uint64_t tail = now - V.turn_end - V.held;    /* not our own wait */
        if (tail < 8 * V.budget)
            V.tail_ema = V.tail_ema ? (V.tail_ema * 7 + tail) / 8 : tail;
        V.turn_end = 0;
    }
    V.last_present = now;
    if (V.guard_active) V.guard_mid++;
    else if (!V.in_save_wait) V.share_frames += bs_share_active;
}

void bs_play_test_turn_end(uint64_t now) { V.turn_end = now; }
void bs_play_test_present(uint64_t now) { note_present(now); }
void bs_play_test_pump_flag(const uint8_t *flag) { V.pump_flag = flag; }

typedef void (*present_fn)(void *gfx);
static present_fn present_orig;

/* Vblank pacing: a frame done more than a refresh early would be shown early.
 * Hold it until the refresh before its own has passed. */
static void vblank_hold(void) {
    uint64_t period, vblank;
    if (!V.vblank_pace || !V.warping || V.in_save_wait || !V.pace_n || !V.last_photon_ns ||
        atomic_load_explicit(&bs_tick_depth, memory_order_relaxed) > 0 ||
        cntvct() - V.turn_start > 8 * V.budget ||      /* no game running */
        !vblank_now(&vblank, &period))
        return;
    const uint64_t t0 = cntvct(), now_ns = to_ns(t0);
    const uint64_t until = bs_vblank_deadline(V.last_photon_ns, V.pace_n, period, now_ns) -
                           period + VBLANK_MARGIN_NS / 2;
    if (until <= now_ns || until - now_ns > V.pace_n * period) return;
    const uint64_t end = t0 + to_cnt(until - now_ns);
    if (until - now_ns > 1500000) {
        const struct timespec ts = { 0, (long)(until - now_ns - 1000000) };
        nanosleep(&ts, NULL);
    }
    while (cntvct() < end) {}
    V.held = cntvct() - t0;
}

/* When this present reaches the glass: the first refresh after it. */
static uint32_t note_photon(uint64_t now) {
    uint64_t period, vblank;
    if (!vblank_now(&vblank, &period)) return 0;
    const uint64_t photon = bs_vblank_next(to_ns(now), vblank, period);
    uint64_t holds = 0;
    if (V.last_photon_ns && photon > V.last_photon_ns &&
        photon - V.last_photon_ns < 30000000000ull)
        holds = (photon - V.last_photon_ns + period / 2) / period;
    if (holds) {
        V.holds[holds < HOLD_BINS ? holds : HOLD_BINS - 1]++;
        V.judder += V.prev_holds && holds != V.prev_holds;
        V.prev_holds = (uint32_t)holds;
    }
    V.last_photon_ns = photon;
    return (uint32_t)holds;
}

static void frame_context(uint64_t now, bs_hitch *h) {
    const uint64_t ticks = atomic_load_explicit(&bs_sim_tick, memory_order_relaxed);
    const bool pump = V.in_tick || V.in_save_wait;
    /* A pump frame counts itself; a main-loop one reports those before it. */
    const uint32_t mids = pump ? ++V.mid_run : V.mid_run;
    if (!pump) V.mid_run = 0;
    *h = (bs_hitch){
        .render_ms = V.render_t0 && now > V.render_t0 + V.held
                         ? (double)(now - V.render_t0 - V.held) * 1e3 / (double)V.cnt_hz : 0,
        .sim_tick = ticks,
        .ticks_run = (uint32_t)(ticks - V.frame_tick_base),
        .mid_renders = mids,
        .had_daily = V.pend_daily || (V.in_tick && V.tick_type >= 1),
        .had_monthly = V.pend_monthly || (V.in_tick && V.tick_type == 2),
        .had_autosave = V.pend_save || V.in_save_wait,
    };
    if (!h->ticks_run && V.in_tick) h->ticks_run = 1;
    V.frame_tick_base = ticks;
    V.pend_daily = V.pend_monthly = V.pend_save = false;
}

static void present_detour(void *gfx) {
    const bool swaps = ((const uint8_t *)gfx)[GFX_CAN_PRESENT] != 0;
    const bool main = pthread_main_np();
    if (main && swaps) {
        if (!V.vblank_tried) bs_play_vblank_start();
        vblank_hold();
    }
    const bool timed = bs_gl_times_present();
    const uint64_t swap_start = timed ? cntvct() : 0;
    present_orig(gfx);
    const uint64_t swap_end = timed ? cntvct() : 0;
    if (!main) return;
    if (swaps) {
        const uint64_t now = cntvct();
        V.presents++;
        bs_hitch h;
        frame_context(now, &h);
        bs_emitter_frame_end(V.in_tick || V.in_save_wait);
        h.vblank_holds = note_photon(now);
        note_present(now);
        bs_fps_frame_ctx(&g_fps, now, &h);
        if (timed) bs_gl_present_sample(to_ns(swap_end - swap_start), h.ticks_run != 0);
        bs_gl_frame(&g_fps, now, V.game_paused);
    }
    if (V.frame_cb) V.frame_cb();
}

/* ---- OS events and vsync ------------------------------------------------- */

typedef uint64_t (*poll_fn)(void *app, void *idler);
static poll_fn poll_orig;

/* Only the call between batched ticks; its result is unused there. */
static uint64_t poll_detour(void *app, void *idler) {
    const uint64_t now = cntvct();
    if (V.coalesce && now - V.last_poll < V.cnt_hz * EVENT_POLL_MS / 1000u) {
        V.polls_skipped++;
        return 0;
    }
    V.last_poll = now;
    V.polls++;
    return poll_orig(app, idler);
}

typedef int (*swap_interval_fn)(void *device, int interval);
static swap_interval_fn swap_interval_orig;

/* Cocoa_GL_SetSwapInterval: SDL waits on a CVDisplayLink when non-zero. */
static int swap_interval_detour(void *device, int interval) {
    say("vsync: game asked for swap interval %d, forcing 0", interval);
    return swap_interval_orig(device, 0);
}

/* ---- installation -------------------------------------------------------- */

static bool verified(const site *sites, size_t n) {
    for (size_t i = 0; i < n; i++) {
        const uintptr_t a = (uintptr_t)V.img->base + sites[i].offset;
        if (a < V.img->text_start || a + sites[i].len > V.img->text_end) return false;
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t k = 0; k < sites[i].len; k++)
            h = (h ^ ((const uint8_t *)a)[k]) * 0x100000001b3ull;
        if (h != sites[i].hash) return false;
    }
    return true;
}

static bool done(const char *name, uint64_t offset, bs_hook_status rc) {
    if (rc != BS_HOOK_OK) {
        say("play %s@0x%llx NOT installed: %s", name, (unsigned long long)offset,
            bs_hook_strerror(rc));
        return false;
    }
    V.installed++;
    say("play %s@0x%llx verified and installed", name, (unsigned long long)offset);
    return true;
}

static bool call_patch(const char *name, uint64_t offset, const site *sites,
                       size_t n, void *replacement, void *orig) {
    static bs_hook hooks[6];
    static unsigned used;
    V.requested++;
    if (used == COUNT_OF(hooks) || !verified(sites, n)) {
        say("play %s@0x%llx refused: game bytes differ from the verified build",
            name, (unsigned long long)offset);
        return false;
    }
    void *at = (void *)((uintptr_t)V.img->base + offset);
    return done(name, offset,
                bs_hook_install_call(&hooks[used++], at, replacement, orig));
}

static bool load_warp(void *blood, bs_warp_api *api) {
    *(void **)&api->init = dlsym(blood, "bs_warp_init");
    *(void **)&api->update = dlsym(blood, "bs_warp_update");
    *(void **)&api->stats = dlsym(blood, "bs_warp_get_stats");
    *(void **)&api->free = dlsym(blood, "bs_warp_free");
    *(void **)&api->trap_code = dlsym(blood, "blood_last_trap_code");
    return api->init && api->update && api->stats && api->free;
}

static void setup_governor(void *blood) {
    bs_warp_api api = { 0 };
    V.requested++;              /* counts as the governor's hook */
    const char *why = NULL;
    if (!blood || !load_warp(blood, &api)) why = "no bs_warp_* in the Blood library";
    else if (!bs_perf_has_tick()) why = "needs the sim_tick hook";
    else if (!V.meter_live) why = "needs the present hook";
    else if (!verified(WARP_SITES, COUNT_OF(WARP_SITES)))
        why = "game bytes differ from the verified build";
    int32_t *ticks = NULL;
    if (!why) {
        ticks = (int32_t *)((uintptr_t)V.img->base + TICKS_PER_TURN_OFFSET);
        if (*ticks < 1 || *ticks > 100000) why = "ticks_per_turn looks wrong";
    }
    if (!why && !bs_gov_start(&api, V.target_fps, V.min_n, V.max_n, ticks,
                              __builtin_arm_rsr64("cntfrq_el0")))
        why = "bs_warp_init failed";
    V.requested--;
    if (why) {
        V.requested++;
        say("play warp governor refused: %s", why);
        return;
    }
    if (call_patch("warp_turn", 0x9701a8, WARP_SITES, COUNT_OF(WARP_SITES),
                   (void *)turn_detour, &turn_orig))
        say("warp: target_fps=%u min_n=%u max_n=%u force_present=%d", V.target_fps,
            V.min_n, V.max_n, V.force_present);
    else
        V.gov_live = false;
}

void bs_play_setup(const bs_image_info *img, void *blood, bool builtin_hooks,
                   bs_play_log_fn log, void (*frame_cb)(void)) {
    V.img = img;
    V.log = log;
    V.frame_cb = frame_cb;
    V.cnt_hz = __builtin_arm_rsr64("cntfrq_el0");
    bs_fps_init(&g_fps, V.cnt_hz);

    if ((V.fps_on && (builtin_hooks || V.target_fps)) || bs_gl_wants_present())
        V.meter_live = call_patch("fps_present", 0x973c58, PRESENT_SITES,
                                  COUNT_OF(PRESENT_SITES), (void *)present_detour,
                                  &present_orig);
    if (V.target_fps) setup_governor(blood);
    if (V.deadline && V.gov_live) {
        /* One hook at +0x971154 does both: the thunk ends in the coalescer. */
        bs_deadline_is_last = bs_tick_is_last;
        bs_deadline_next = (void *)poll_detour;
        V.deadline_live = call_patch("deadline_cut", 0x971154, DEADLINE_SITES,
                                     COUNT_OF(DEADLINE_SITES), (void *)bs_poll_cut_thunk,
                                     &poll_orig);
        V.events_live = V.deadline_live && V.coalesce;
    } else if (V.coalesce)
        V.events_live = call_patch("event_coalesce", 0x971154, EVENT_SITES,
                                   COUNT_OF(EVENT_SITES), (void *)poll_detour,
                                   &poll_orig);
    if (V.gov_live && (V.share_min > 0 || (V.guard && V.deadline_live) || V.smooth_save) &&
        verified(PUMP_FLAG_SITES, COUNT_OF(PUMP_FLAG_SITES)))
        V.pump_flag = (const uint8_t *)img->base + PUMP_FLAG_OFFSET;
    if ((V.gov_live || V.meter_live) && bs_perf_has_tick()) {
        if (verified(TICK_TYPE_SITES, COUNT_OF(TICK_TYPE_SITES)))
            V.gs_slot = (const uint8_t *const *)((uintptr_t)img->base + GAMESTATE_GLOBAL);
        else
            say("tick types refused: game bytes differ from the verified build");
    }
    V.type_ema = V.type_ema && V.gs_slot;
    if ((V.gov_live && (V.deadline_live || V.share_min > 0)) ||
        (V.meter_live && bs_perf_has_tick())) {
        bs_tick_enter_hook = tick_enter;
        bs_tick_exit_hook = tick_exit;
    }
    if (V.gov_live && (V.deadline_live || V.share_min > 0)) {
        say("governor: deadline_cut=%d sim_share_min=%.2f prefer=%s budget_ms=%.2f "
            "stutter_guard_ms=%u", V.deadline_live, V.share_min,
            V.speed_first ? "speed" : "fps",
            (double)V.cut_budget * 1e3 / (double)V.cnt_hz,
            V.deadline_live ? V.guard_ms : 0);
        say("pacing: smooth_autosave=%d tick_type_ema=%d vblank_pace=%d battle_fps=%u",
            V.smooth_save, V.type_ema, V.vblank_pace, V.battle_fps);
    }
    if (V.gov_live && V.queue_reset) {
        V.queue_base = (const uint8_t *)img->base;
        for (uint32_t i = 0; i < QUEUE_CLEARS; i++)
            *(uintptr_t *)&V.queue_clear[i] = (uintptr_t)img->base + QUEUE_CLEAR_OFFSETS[i];
        V.queue_live = call_patch("queue_reset", 0x7ac280, QUEUE_SITES, COUNT_OF(QUEUE_SITES),
                                  (void *)cull_detour, &cull_orig);
    }
    if (V.no_idle_sleep) {
        V.app_active = app_is_active;
        V.limiter_live = call_patch("idle_limiter", 0x7ac1c8, LIMITER_SITES,
                                    COUNT_OF(LIMITER_SITES),
                                    (void *)bs_play_limiter_sleep, &limiter_orig);
    }
    if (V.no_idle_sleep || (V.smooth_save && V.gov_live))
        V.save_wait_live = call_patch("save_wait_meter", 0xc1f37c, SAVE_WAIT_SITES,
                                      COUNT_OF(SAVE_WAIT_SITES),
                                      (void *)bs_play_save_sleep, &save_wait_orig);
    if (V.no_vsync) {
        static bs_hook hook;
        V.requested++;
        if (!verified(VSYNC_SITES, COUNT_OF(VSYNC_SITES)))
            say("play no_vsync@0x26c5760 refused: game bytes differ from the verified build");
        else
            V.vsync_live = done("no_vsync", 0x26c5760,
                bs_hook_install_entry(&hook, (void *)((uintptr_t)img->base + 0x26c5760),
                                      (void *)swap_interval_detour,
                                      (void **)&swap_interval_orig, img->text_end));
    }
}

void bs_play_counts(unsigned *requested, unsigned *installed) {
    *requested = V.requested;
    *installed = V.installed;
}

void bs_play_reset_fps(void) {
    if (!V.meter_live) return;
    bs_fps_reset(&g_fps);
    bs_gl_reset_stats();
    memset(V.holds, 0, sizeof V.holds);
    V.judder = V.prev_holds = 0;
}

static void log_vblank(const char *why) {
    uint64_t last, period, frames = 0, seen = 0;
    if (!vblank_now(&last, &period)) return;
    for (int i = 1; i < HOLD_BINS; i++) frames += V.holds[i];
    int p99 = 0;
    while (p99 < HOLD_BINS - 1 && seen < (frames * 99 + 99) / 100) seen += V.holds[++p99];
    char pace[16] = "off";
    if (V.vblank_pace) snprintf(pace, sizeof pace, "%u", V.pace_n);
    say("vblank(%s) hz=%.1f pace=%s photon_p99_ms=%.2f judder_frames=%llu frames=%llu",
        why, 1e9 / (double)period, pace, (double)p99 * (double)period / 1e6,
        (unsigned long long)V.judder, (unsigned long long)frames);
}

void bs_play_log_stats(const char *why) {
    bs_fps_summary s;
    if (V.meter_live) {
        char buf[384];
        if (bs_fps_summarize(&g_fps, &s)) {
            bs_fps_format(&s, why, buf, sizeof buf);
            say("%s", buf);
        } else {
            say("fps(%s) frames=0", why);
        }
        bs_fps_format_hitches(&g_fps, why, buf, sizeof buf);
        say("%s", buf);
        if (strcmp(why, "exit") == 0) {
            bs_fps_format_hitch_detail(&g_fps, why, buf, sizeof buf);
            say("%s", buf);
        }
        log_vblank(why);
    }
    bs_warp_stats w = { 0 };
    if (V.handle && pthread_main_np() && V.api.stats(V.handle, &w))
        say("warp(%s) updates=%llu warp=%llu idle=%llu n=%llu mean_n=%.2f "
            "ema_tick_ms=%.3f ema_frame_ms=%.3f forced_presents=%llu", why,
            (unsigned long long)w.updates, (unsigned long long)w.warp_updates,
            (unsigned long long)w.idle_updates, (unsigned long long)w.current_n,
            w.warp_updates ? (double)w.sum_n / (double)w.warp_updates : 0.0,
            w.ema_tick_ns / 1e6, w.ema_frame_ns / 1e6, (unsigned long long)V.forced);
    if (V.handle)
        say("warp(%s) idle_paused=%llu idle_speed=%llu idle_mp=%llu no_tick=%llu", why,
            (unsigned long long)V.idle_paused, (unsigned long long)V.idle_speed,
            (unsigned long long)V.idle_mp, (unsigned long long)V.no_tick);
    if (V.handle)
        say("governor(%s) deadline_cuts=%llu ticks_per_frame_avg=%.2f true_n1_frames=%llu "
            "sim_share_frames=%llu share_gate_yes=%llu share_gate_blocked=%llu "
            "tail_ms=%.2f", why, (unsigned long long)V.deadline_cuts,
            V.warp_frames ? (double)V.warp_ticks / (double)V.warp_frames : 0.0,
            (unsigned long long)V.n1_frames, (unsigned long long)V.share_frames,
            (unsigned long long)V.share_yes, (unsigned long long)V.share_blocked,
            (double)V.tail_ema * 1e3 / (double)V.cnt_hz);
    if (V.handle && V.deadline_live) {
        const double ms = 1e3 / (double)V.cnt_hz;
        say("tick_ema(%s) micro_ms=%.2f daily_ms=%.2f monthly_ms=%.2f empty_passes=%llu", why,
            (double)V.type_cost[0] * ms, (double)V.type_cost[1] * ms,
            (double)V.type_cost[2] * ms, (unsigned long long)V.empty_passes);
    }
    if (V.handle && V.guard && V.deadline_live)
        say("stutter_guard(%s) armed_ticks=%llu mid_renders=%llu saved_hitches=%llu "
            "gate_yes=%llu gate_blocked=%llu guard_ms=%u", why,
            (unsigned long long)V.guard_armed, (unsigned long long)V.guard_mid,
            (unsigned long long)V.guard_saved, (unsigned long long)V.guard_yes,
            (unsigned long long)V.guard_blocked, V.guard_ms);
    if (V.queue_live)
        say("queue_reset(%s) pump_renders=%llu resets=%llu stale_emitters=%llu", why,
            (unsigned long long)V.pump_renders, (unsigned long long)V.queue_resets,
            (unsigned long long)V.stale_emitters);
    if (V.limiter_live || V.save_wait_live)
        say("idle_sleep(%s) skipped=%llu passed=%llu save_wait_sleeps=%llu "
            "save_wait_ms=%.1f save_wait_renders=%llu save_wait_gate_yes=%llu", why, (unsigned long long)V.sleep_skipped,
            (unsigned long long)V.sleep_passed, (unsigned long long)V.save_waits,
            (double)V.save_wait_ticks * 1e3 / (double)V.cnt_hz,
            (unsigned long long)V.save_renders, (unsigned long long)V.save_yes);
    if (V.events_live)
        say("stats(%s) events polled=%llu coalesced=%llu", why,
            (unsigned long long)V.polls, (unsigned long long)V.polls_skipped);
}

void bs_play_shutdown(void) {
    save_end();
    bs_play_vblank_stop();
    V.gov_live = V.warping = bs_share_active = V.guard_active = false;
    if (V.handle) V.api.free(V.handle);
    V.handle = 0;
}
