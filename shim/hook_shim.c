/*
 * libstellaris_hook.dylib - injected with DYLD_INSERT_LIBRARIES.
 *
 * Env:
 *   BS_MODE          off | probe (default) | active
 *   BS_SIM_RENDER_HZ mid-tick render rate in active mode (default 15, min 4)
 *   BS_OUTER_RENDER_HZ  main-loop render rate while the sim runs (default 0 =
 *                    leave it alone, min 4); adds the Render hook
 *   BS_HOOK_OFFSET   comma list of OFFSET[:gate|:render|:entry|:call][@id]
 *                    (hex, relative to the image base or a 0x1000xxxxx vmaddr);
 *                    replaces the built-in table below
 *   BS_HOOK_RETVAL   x0 returned by a skipped call (default 0)
 *   BS_BLOOD_LIB     path to libblood_stellaris.dylib (default: sibling)
 *   BS_LOG_PATH      default /tmp/blood_stellaris.log
 *   BS_DRY_RUN       1 = install hooks, report, _exit before main()
 *   BS_SKIP_UUID_CHECK  1 = allow any binary (tests only)
 *   BS_AUTO_CMD      console command(s), ';'-separated, run once on the main
 *                    thread after the save has rendered (default unset = off);
 *                    adds the Render hook. SIGTERM then logs stats and _exits
 *   BS_AUTO_CMD_FRAMES    in-game frames before firing (default 120)
 *   BS_AUTO_CMD_DELAY_MS  and at least this long after the first (default 5000)
 *   BS_FPS, BS_TARGET_FPS, BS_COALESCE_EVENTS, BS_NO_VSYNC, ...
 *                    FPS meter and 60 FPS governor, see play.h
 *   BS_WORKER_OPT, BS_FAST_MATH, BS_PREFETCH, BS_OPINION_CACHE
 *                    opt-in performance patches, see perf.h
 *   BS_GL_ORPHAN, BS_CURSOR_DEDUP, BS_ADAPTIVE_LOD, BS_PARTICLE_CAP, ...
 *                    opt-in render patches, see gl_opt.h
 *   BS_MTL_PROFILE, BS_TEX_ROTATE, BS_GLYPH_PBO, BS_BACKBUFFER_MSAA
 *                    GPU profiler and the GL -> Metal fixes, see gl_opt.h
 *   BS_MESH_SORT, BS_MESH_LOD, BS_MESH_CENSUS, ...
 *                    opaque mesh queue, see mesh_opt.h
 *   BS_GUI_BATCH     GUI draw batcher, see gui_batch.h
 *   BS_GFX_SCAN_TICK, BS_LOCATOR_MEMO, BS_ENTITY_ENSURE_TICK, BS_SHIP_HALF_RATE
 *                    3D graphics update, see gfx_opt.h
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "arm64_hook.h"
#include "gfx_opt.h"
#include "gl_opt.h"
#include "gui_batch.h"
#include "mesh_opt.h"
#include "perf.h"
#include "play.h"

/* ------------------------------------------------------------------------
 * HOOK TABLE - offsets from docs/research/re_hotspots.md. BS_HOOK_OFFSET replaces it.
 *   KIND_GATE         bool gate(void *idler, double slack): ask the game
 *                     first, then let Blood veto a "yes". Between Blood's
 *                     deadlines it answers "no" without asking anyone
 *   KIND_RENDER       void render(void *idler, bool run_sim): main-loop frames
 *                     (run_sim != 0) may be skipped while the sim is running;
 *                     also drives BS_AUTO_CMD
 *   BS_HOOK_CALLSITE  patch one BL; a vetoed call returns BS_HOOK_RETVAL
 *   BS_HOOK_ENTRY     patch a prologue (all callers); same veto behaviour
 * ------------------------------------------------------------------------ */
#define KIND_AUTO (-1)      /* BL -> call site, anything else -> entry */
#define KIND_GATE 2
#define KIND_RENDER 3

typedef struct {
    const char *name;
    uint64_t offset;        /* from image base: vmaddr - 0x100000000 */
    int kind;               /* bs_hook_kind, KIND_GATE, KIND_RENDER or KIND_AUTO */
    uint32_t call_site_id;
    const uint8_t *expect;  /* optional prologue bytes to verify */
    size_t expect_len;
} hook_spec;

static const uint8_t GATE_PROLOGUE[24] = {
    0xe9, 0x23, 0xbd, 0x6d, 0xf4, 0x4f, 0x01, 0xa9, 0xfd, 0x7b, 0x02, 0xa9,
    0xfd, 0x83, 0x00, 0x91, 0x08, 0x40, 0x60, 0x1e, 0xf3, 0x03, 0x00, 0xaa,
};

static const uint8_t RENDER_PROLOGUE[24] = {
    0xff, 0x83, 0x04, 0xd1, 0xe9, 0x23, 0x0b, 0x6d, 0xfc, 0x6f, 0x0c, 0xa9,
    0xfa, 0x67, 0x0d, 0xa9, 0xf8, 0x5f, 0x0e, 0xa9, 0xf6, 0x57, 0x0f, 0xa9,
};

static const hook_spec DEFAULT_HOOKS[] = {
    /* in-simulation redraw gate (re_hotspots.md 2.1) */
    { "redraw_gate", 0x973d5c, KIND_GATE, 1, GATE_PROLOGUE, sizeof GATE_PROLOGUE },
    /* CInGameIdler::Render (2.5); only with BS_OUTER_RENDER_HZ or BS_AUTO_CMD */
    { "ingame_render", 0x973748, KIND_RENDER, 2, RENDER_PROLOGUE, sizeof RENDER_PROLOGUE },
};

static const uint8_t STELLARIS_UUID[16] = {   /* v4.6.2 (9281) arm64 */
    0x71, 0x87, 0x79, 0x1D, 0x52, 0x27, 0x3B, 0x7C,
    0xA4, 0xD1, 0xE3, 0x97, 0x60, 0xED, 0x1D, 0xA2,
};

#define TEXT_VMADDR 0x100000000ull
#define MAX_HOOKS 8                 /* must match THUNK count in thunk.S */
#define STATS_PERIOD_NS 5000000000ull
/* Never coast longer than this on one decision: the pump polls macOS events. */
#define MAX_COOLDOWN_NS 250000000ull
/* Re-check interval after the game itself says "not due yet". */
#define GATE_RETRY_NS 1000000ull

enum { MODE_OFF = 0, MODE_PROBE = 1, MODE_ACTIVE = 2 };

/* bs_init modes, from blood-core/src/pacer.blood */
#define BLOOD_MODE_PROBE 0u
#define BLOOD_MODE_THROTTLE 1u

typedef struct {
    uint64_t total_calls, allowed_calls, skipped_calls, last_render_ns, max_gap_ns;
} BsStats;

typedef uint64_t (*bs_init_fn)(uint32_t, uint32_t);
typedef uint32_t (*bs_shutdown_fn)(uint64_t);
typedef uint32_t (*bs_should_fn)(uint64_t, uint64_t, uint32_t);
typedef uint32_t (*bs_stats_fn)(uint64_t, BsStats *);
typedef uint32_t (*bs_deadline_fn)(uint64_t, uint64_t, uint32_t, uint64_t *);
typedef uint32_t (*bs_set_outer_fn)(uint64_t, uint32_t);
typedef uint32_t (*bs_outer_fn)(uint64_t, uint64_t, uint64_t);
/* Blood embedding runtime (optional in stand-in libraries). */
typedef int32_t (*thread_enter_fn)(void);
typedef void (*thread_leave_fn)(void);
typedef int32_t (*trap_code_fn)(void);
typedef const char *(*trap_msg_fn)(void);

extern void bs_thunk_0(void), bs_thunk_1(void), bs_thunk_2(void), bs_thunk_3(void);
extern void bs_thunk_4(void), bs_thunk_5(void), bs_thunk_6(void), bs_thunk_7(void);
static void (*const THUNKS[MAX_HOOKS])(void) = {
    bs_thunk_0, bs_thunk_1, bs_thunk_2, bs_thunk_3,
    bs_thunk_4, bs_thunk_5, bs_thunk_6, bs_thunk_7,
};

typedef struct {
    hook_spec spec;
    bs_hook hook;
    void *original;
    _Atomic uint64_t total, passed, skipped, off_main;
} hook_slot;

static struct {
    hook_slot slots[MAX_HOOKS];
    unsigned nslots;
    int mode;
    uint32_t hz;
    uint32_t outer_hz;
    uint64_t retval;
    int log_fd;
    bool armed;                 /* at least one hook installed */
    _Atomic bool stopping;
    uint64_t next_stats_ns;
    uint64_t blood_handle;
    void *blood_lib;
    bs_shutdown_fn blood_shutdown;
    bs_should_fn blood_should;
    bs_stats_fn blood_stats;
    bs_deadline_fn blood_deadline;
    bs_set_outer_fn blood_set_outer;
    bs_outer_fn blood_outer;
    bs_stats_fn blood_outer_stats;
    thread_leave_fn blood_leave;
    trap_code_fn blood_trap_code;
    trap_msg_fn blood_trap_msg;
    bool trap_logged;
} G = { .log_fd = -1 };

__attribute__((format(printf, 1, 2)))
static void logf_(const char *fmt, ...) {
    char buf[768];
    int n = snprintf(buf, sizeof buf, "[blood-stellaris %d] ", getpid());
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof buf - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
    if (G.log_fd >= 0) (void)!write(G.log_fd, buf, (size_t)n);
    (void)!write(STDERR_FILENO, buf, (size_t)n);
}

static const char *env_or(const char *name, const char *fallback) {
    const char *v = getenv(name);
    return v && *v ? v : fallback;
}

static const char *trap_message(void) {
    const char *m = G.blood_trap_msg ? G.blood_trap_msg() : NULL;
    return m && *m ? m : "no trap record";
}

static hook_slot *gate_slot;   /* at most one KIND_GATE hook */
static hook_slot *render_slot; /* at most one KIND_RENDER hook */

/* Gate fast-path state: written by the main thread only, so plain. */
static pthread_t g_main_thread;
static uint64_t g_gate_next_ticks;  /* cntvct deadline; 0 = no cooldown */
static uint64_t g_gate_calls;       /* main-thread gate calls */
static uint64_t g_gate_fast_skips;  /* ...of which answered on the fast path */
static uint64_t g_cnt_hz;

/* The ARM virtual counter: one register read, cheap enough for every call. */
static inline uint64_t ticks_now(void) { return __builtin_arm_rsr64("cntvct_el0"); }

static void cool_down(uint64_t ns) {
    if (ns > MAX_COOLDOWN_NS) ns = MAX_COOLDOWN_NS;
    g_gate_next_ticks = ticks_now() + ns * g_cnt_hz / 1000000000ull;
}

static void perf_log(const char *line) { logf_("%s", line); }

/* gfx_opt.h; stays 0 unless a perf patch installed the tick hook. */
uint64_t bs_perf_sim_ticks(void) {
    return atomic_load_explicit(&bs_sim_tick, memory_order_relaxed);
}

static void log_stats(const char *why) {
    static const char *const modes[] = { "off", "probe", "active" };
    bs_perf_log_stats(why);
    bs_play_log_stats(why);
    bs_gl_log_stats(why);
    bs_mesh_log_stats(why);
    bs_gui_batch_print_stats(why);
    bs_gfx_opt_print_stats(why);
    for (unsigned i = 0; i < G.nslots; i++) {
        hook_slot *s = &G.slots[i];
        if (!s->hook.installed) continue;
        logf_("stats(%s) mode=%s hook=%s@0x%llx id=%u total=%llu passed=%llu "
              "skipped=%llu off_main=%llu", why, modes[G.mode], s->spec.name,
              (unsigned long long)s->spec.offset, s->spec.call_site_id,
              (unsigned long long)(atomic_load(&s->total) +
                                   (s == gate_slot ? g_gate_calls : 0)),
              (unsigned long long)atomic_load(&s->passed),
              (unsigned long long)atomic_load(&s->skipped),
              (unsigned long long)atomic_load(&s->off_main));
    }
    if (gate_slot)
        logf_("stats(%s) gate fast_skips=%llu", why, (unsigned long long)g_gate_fast_skips);
    if (!G.blood_handle || !pthread_main_np()) return;
    BsStats st = { 0 };
    if (G.blood_stats && G.blood_stats(G.blood_handle, &st))
        logf_("stats(%s) blood total=%llu allowed=%llu skipped=%llu max_gap_ms=%.2f",
              why, (unsigned long long)st.total_calls,
              (unsigned long long)st.allowed_calls,
              (unsigned long long)st.skipped_calls, st.max_gap_ns / 1e6);
    if (render_slot && G.blood_outer_stats && G.blood_outer_stats(G.blood_handle, &st))
        logf_("stats(%s) outer total=%llu allowed=%llu skipped=%llu max_gap_ms=%.2f",
              why, (unsigned long long)st.total_calls,
              (unsigned long long)st.allowed_calls,
              (unsigned long long)st.skipped_calls, st.max_gap_ns / 1e6);
}

/* ---- BS_AUTO_CMD: run console commands in process ------------------------
 * The game's own console submit path (v4.6.2 arm64): split the typed line on
 * ' ' into a string vector, then hand it to the console command manager.
 * ------------------------------------------------------------------------ */
#define CONSOLE_EXEC_OFFSET  0x271fef4ull   /* CConsoleCmdManager execute */
#define CONSOLE_SPLIT_OFFSET 0x1e1814ull    /* string split by delimiter */
#define CONSOLE_MGR_OFFSET   0x3600738ull   /* manager singleton pointer */
#define STRVEC_VTABLE_OFFSET 0x329a360ull   /* vtable of the string vector */

static const uint8_t EXEC_PROLOGUE[24] = {
    0xff, 0x43, 0x03, 0xd1, 0xfc, 0x6f, 0x07, 0xa9, 0xfa, 0x67, 0x08, 0xa9,
    0xf8, 0x5f, 0x09, 0xa9, 0xf6, 0x57, 0x0a, 0xa9, 0xf4, 0x4f, 0x0b, 0xa9,
};
static const uint8_t SPLIT_PROLOGUE[24] = {
    0xff, 0xc3, 0x01, 0xd1, 0xf8, 0x5f, 0x03, 0xa9, 0xf6, 0x57, 0x04, 0xa9,
    0xf4, 0x4f, 0x05, 0xa9, 0xfd, 0x7b, 0x06, 0xa9, 0xfd, 0x83, 0x01, 0x91,
};

/* libc++ std::string (long form when the top bit of byte 0x17 is set) plus a
 * 16-byte allocator, which is zero for the default heap. 0x28 bytes. */
typedef union {
    struct { const char *data; uint64_t size, cap; } l;
    char s[24];
    uint8_t raw[0x28];
} game_string;
typedef struct { const void *vtable; void *data; int32_t capacity, size; } game_strvec;
typedef struct { uint8_t ok; uint8_t pad[7]; game_string msg; } console_result;

typedef void (*split_fn)(const game_string *, game_strvec *, int);
typedef console_result (*exec_fn)(void *manager, const game_strvec *);

static struct {
    const char *cmds;           /* NULL = off */
    uint8_t *base;
    uint64_t frames, min_frames, delay_ns, first_ns;
    bool fired;
} A;
static volatile sig_atomic_t g_term_requested;

static void on_sigterm(int sig) {
    (void)sig;
    g_term_requested = 1;
    /* No frame may come (main menu, hang): don't swallow the signal for good. */
    signal(SIGALRM, SIG_DFL);
    alarm(4);
}

static void handle_sigterm(void) {
    struct sigaction sa = { .sa_handler = on_sigterm };
    sigaction(SIGTERM, &sa, NULL);
}

static const char *string_text(const game_string *s) {
    return (s->raw[0x17] & 0x80) ? s->l.data : s->s;
}

/* The result and the token vector are leaked on purpose: one shot per run. */
static void run_console_command(const char *line) {
    void *manager = *(void **)(A.base + CONSOLE_MGR_OFFSET);
    if (!manager) {
        logf_("auto_cmd '%s' NOT run: console manager is not initialised", line);
        return;
    }
    const size_t len = strlen(line);
    game_string in = { 0 };
    if (len <= 22) {
        memcpy(in.s, line, len);
        in.raw[0x17] = (uint8_t)len;
    } else {
        in.l.data = line;
        in.l.size = len;
        in.l.cap = (len + 1) | (1ull << 63);
    }
    game_strvec args = { A.base + STRVEC_VTABLE_OFFSET, NULL, 0, 0 };
    ((split_fn)(void *)(A.base + CONSOLE_SPLIT_OFFSET))(&in, &args, ' ');
    console_result r = ((exec_fn)(void *)(A.base + CONSOLE_EXEC_OFFSET))(manager, &args);
    logf_("auto_cmd '%s' -> ok=%u msg=%s", line, r.ok, string_text(&r.msg));
}

/* Main thread, after a main-loop frame of the in-game idler. */
static void auto_cmd_frame(void) {
    if (A.fired) return;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!A.first_ns) A.first_ns = now;
    if (++A.frames < A.min_frames || now - A.first_ns < A.delay_ns) return;
    A.fired = true;             /* first: commands may render nested frames */

    handle_sigterm();
    logf_("auto_cmd firing after %llu frames", (unsigned long long)A.frames);
    log_stats("auto_cmd");

    static char copy[512];
    snprintf(copy, sizeof copy, "%s", A.cmds);
    char *save = NULL;
    for (char *c = strtok_r(copy, ";", &save); c; c = strtok_r(NULL, ";", &save)) {
        while (*c == ' ') c++;
        if (*c) run_console_command(c);
    }
    bs_play_reset_fps();        /* loading and script frames are not the benchmark */
    logf_("auto_cmd done");
}

/* A deliberate stop: flush the final counters, skip the game's teardown. */
static void maybe_terminate(void) {
    if (__builtin_expect(!g_term_requested, 1)) return;
    log_stats("exit");
    bs_gl_restore();
    _exit(0);
}

static void setup_auto_cmd(const bs_image_info *img) {
    const char *cmds = getenv("BS_AUTO_CMD");
    if (!cmds || !*cmds) return;
    uint8_t *base = (uint8_t *)img->base;
    const uintptr_t exec = (uintptr_t)base + CONSOLE_EXEC_OFFSET;
    const uintptr_t split = (uintptr_t)base + CONSOLE_SPLIT_OFFSET;
    if (exec < img->text_start || exec + sizeof EXEC_PROLOGUE > img->text_end ||
        split < img->text_start || split + sizeof SPLIT_PROLOGUE > img->text_end ||
        memcmp((const void *)exec, EXEC_PROLOGUE, sizeof EXEC_PROLOGUE) ||
        memcmp((const void *)split, SPLIT_PROLOGUE, sizeof SPLIT_PROLOGUE)) {
        logf_("BS_AUTO_CMD ignored: console functions differ from the RE notes");
        return;
    }
    long frames = strtol(env_or("BS_AUTO_CMD_FRAMES", "120"), NULL, 10);
    long delay = strtol(env_or("BS_AUTO_CMD_DELAY_MS", "5000"), NULL, 10);
    A.min_frames = frames > 0 ? (uint64_t)frames : 1;
    A.delay_ns = delay > 0 ? (uint64_t)delay * 1000000ull : 0;
    A.base = base;
    A.cmds = cmds;
    logf_("auto_cmd armed: '%s'", cmds);
}

static bool blood_live(void) {
    return G.blood_handle && !atomic_load(&G.stopping);
}

/* What a "0" from Blood means. A trapped export also returns 0, which must not
 * read as "skip": that would freeze rendering. */
static bool allow_after_veto(void) {
    if (G.blood_trap_code && G.blood_trap_code() != 0) {
        if (!G.trap_logged) {
            G.trap_logged = true;
            logf_("Blood trapped, passing calls through: %s", trap_message());
        }
        return true;
    }
    return G.mode != MODE_ACTIVE;       /* probe never skips */
}

/* Main thread only: should this redraw happen? Fails open. */
static bool blood_allows(const hook_slot *s, uint64_t now) {
    if (!G.blood_should || !blood_live()) return true;
    return G.blood_should(G.blood_handle, now, s->spec.call_site_id) != 0 ||
           allow_after_veto();
}

static void count(_Atomic uint64_t *c) {
    atomic_fetch_add_explicit(c, 1, memory_order_relaxed);
}

static void maybe_log_stats(uint64_t now) {
    if (now < G.next_stats_ns) return;
    G.next_stats_ns = now + STATS_PERIOD_NS;
    log_stats("periodic");
}

/* After every swapped in-game frame: periodic stats, and SIGTERM still yields a
 * summary when no BS_AUTO_CMD armed it. */
static void frame_tick(void) {
    static bool armed;
    if (!armed) {
        armed = true;
        handle_sigterm();
    }
    maybe_terminate();
    maybe_log_stats(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

/* Called from thunk.S. next == NULL means "skip and return retval". */
typedef struct { void *next; uint64_t retval; } hook_decision;

__attribute__((used, visibility("hidden")))
hook_decision bs_hook_decide(uint32_t index) {
    hook_slot *s = &G.slots[index];
    hook_decision d = { s->original, G.retval };
    count(&s->total);

    /* Blood is only ever touched from the main thread; others pass through. */
    if (!pthread_main_np()) {
        count(&s->off_main);
        count(&s->passed);
        return d;
    }

    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (blood_allows(s, now)) {
        count(&s->passed);
    } else {
        count(&s->skipped);
        d.next = NULL;
    }
    maybe_log_stats(now);
    return d;
}

/*
 * passed  = "redraw now" answers returned to the game
 * skipped = redraws the game wanted and Blood vetoed
 * The rest of `total` were not due according to the game itself.
 */
typedef bool (*redraw_gate_fn)(void *idler, double slack_sec);

/*
 * The deadline expired (or none is set). The game's gate only reads (clock,
 * two settings, the last-present timestamp; re_hotspots.md 2.1), so not calling
 * it on the fast path changes no game state.
 */
__attribute__((noinline))
static bool gate_slow(void *idler, double slack_sec) {
    hook_slot *s = gate_slot;
    const bool active = G.mode == MODE_ACTIVE;
    g_gate_next_ticks = 0;
    maybe_terminate();
    if (!((redraw_gate_fn)s->original)(idler, slack_sec)) {
        /* Right after a present the game says "no" for up to 1/fps. */
        if (active) cool_down(GATE_RETRY_NS);
        return false;
    }

    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    bool allow = true;
    if (G.blood_deadline && blood_live()) {
        uint64_t next_ns = 0;
        allow = G.blood_deadline(G.blood_handle, now, s->spec.call_site_id,
                                 &next_ns) != 0 || allow_after_veto();
        if (active && next_ns > now) cool_down(next_ns - now);
    }
    count(allow ? &s->passed : &s->skipped);
    maybe_log_stats(now);
    return allow;
}

/*
 * passed     = "redraw now" answers returned to the game
 * skipped    = redraws the game wanted and Blood vetoed
 * fast_skips = "no" answers given while Blood's deadline had not arrived
 */
static bool gate_detour(void *idler, double slack_sec) {
    if (__builtin_expect(pthread_self() != g_main_thread, 0)) {
        hook_slot *s = gate_slot;
        const bool due = ((redraw_gate_fn)s->original)(idler, slack_sec);
        count(&s->total);
        count(&s->off_main);
        if (due) count(&s->passed);
        return due;
    }
    g_gate_calls++;
    if (__builtin_expect(bs_share_active, 0)) {
        /* A heavy tick under sim share: the governor paces the pump, not Blood. */
        maybe_terminate();
        if (!bs_play_share_gate()) {
            g_gate_fast_skips++;
            return false;
        }
        count(&gate_slot->passed);
        return true;
    }
    if (__builtin_expect(ticks_now() < g_gate_next_ticks, 1)) {
        g_gate_fast_skips++;
        return false;
    }
    return gate_slow(idler, slack_sec);
}

/* x1 is forwarded whole: the game tests all of w1. */
typedef void (*render_fn)(void *idler, uint64_t run_sim);

/*
 * run_sim != 0 is the normal main loop. Skipping it matches the early return
 * Render takes itself when its fps cap says "not yet". Mid-tick pump frames
 * (run_sim == 0) are already paced by the gate and always run.
 */
static void render_detour(void *idler, uint64_t run_sim) {
    hook_slot *s = render_slot;
    count(&s->total);
    const bool on_main = pthread_self() == g_main_thread;
    if (on_main) maybe_terminate();
    if (!on_main) {
        count(&s->off_main);
    } else if ((uint32_t)run_sim && G.outer_hz && G.blood_outer && blood_live()) {
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const bool allow = G.blood_outer(G.blood_handle, now, g_gate_calls) != 0 ||
                           allow_after_veto();
        maybe_log_stats(now);
        if (!allow) {
            count(&s->skipped);
            if (A.cmds) auto_cmd_frame();
            return;
        }
    }
    count(&s->passed);
    if (on_main) bs_play_render((render_fn)s->original, idler, run_sim);
    else ((render_fn)s->original)(idler, run_sim);
    if (A.cmds && on_main && (uint32_t)run_sim) auto_cmd_frame();
}

/* ---- configuration ------------------------------------------------------ */

static bool env_flag(const char *name) { return strcmp(env_or(name, "0"), "1") == 0; }

/* OFFSET[:gate|:render|:entry|:call][@id],... ; returns false on any malformed item. */
static bool parse_offsets(const char *list) {
    char copy[512];
    if (strlen(list) >= sizeof copy) return false;
    strcpy(copy, list);
    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        if (G.nslots == MAX_HOOKS) return false;
        char *end = NULL;
        uint64_t off = strtoull(tok, &end, 16);
        if (end == tok || !off) return false;
        if (off >= TEXT_VMADDR) off -= TEXT_VMADDR;
        int kind = KIND_AUTO;
        if (strncmp(end, ":gate", 5) == 0) { kind = KIND_GATE; end += 5; }
        else if (strncmp(end, ":render", 7) == 0) { kind = KIND_RENDER; end += 7; }
        else if (strncmp(end, ":entry", 6) == 0) { kind = BS_HOOK_ENTRY; end += 6; }
        else if (strncmp(end, ":call", 5) == 0) { kind = BS_HOOK_CALLSITE; end += 5; }
        uint32_t id = G.nslots + 1;
        if (*end == '@') id = (uint32_t)strtoul(end + 1, &end, 10);
        if (*end) return false;
        G.slots[G.nslots++].spec = (hook_spec){ "env", off, kind, id, NULL, 0 };
    }
    return G.nslots > 0;
}

static void load_blood(void) {
    char path[PATH_MAX];
    const char *override = getenv("BS_BLOOD_LIB");
    if (override && *override) {
        snprintf(path, sizeof path, "%s", override);
    } else {
        Dl_info info;
        if (!dladdr((const void *)load_blood, &info) || !info.dli_fname) return;
        const char *slash = strrchr(info.dli_fname, '/');
        int dirlen = slash ? (int)(slash - info.dli_fname) : 1;
        snprintf(path, sizeof path, "%.*s/libblood_stellaris.dylib", dirlen,
                 slash ? info.dli_fname : ".");
    }

    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    G.blood_lib = lib;
    if (!lib) {
        logf_("Blood library not loaded (%s): every call passes through", dlerror());
        return;
    }
    bs_init_fn init = (bs_init_fn)dlsym(lib, "bs_init");
    G.blood_shutdown = (bs_shutdown_fn)dlsym(lib, "bs_shutdown");
    G.blood_should = (bs_should_fn)dlsym(lib, "bs_should_render_midtick");
    G.blood_stats = (bs_stats_fn)dlsym(lib, "bs_get_stats");
    G.blood_deadline = (bs_deadline_fn)dlsym(lib, "bs_next_render_deadline");
    G.blood_set_outer = (bs_set_outer_fn)dlsym(lib, "bs_set_outer_render_hz");
    G.blood_outer = (bs_outer_fn)dlsym(lib, "bs_should_render_outer");
    G.blood_outer_stats = (bs_stats_fn)dlsym(lib, "bs_get_outer_stats");
    if (!init || !G.blood_shutdown || !G.blood_should || !G.blood_stats ||
        !G.blood_deadline || !G.blood_set_outer || !G.blood_outer ||
        !G.blood_outer_stats) {
        logf_("Blood library %s is missing bs_* symbols: passing through", path);
        G.blood_should = NULL;
        G.blood_stats = NULL;
        G.blood_shutdown = NULL;
        G.blood_deadline = NULL;
        G.blood_outer = NULL;
        return;
    }
    G.blood_trap_code = (trap_code_fn)dlsym(lib, "blood_last_trap_code");
    G.blood_trap_msg = (trap_msg_fn)dlsym(lib, "blood_last_trap_msg");
    thread_enter_fn enter = (thread_enter_fn)dlsym(lib, "blood_thread_enter");
    if (enter && enter() != 0) {
        logf_("blood_thread_enter failed: every call passes through");
        G.blood_lib = NULL;
        return;
    }
    if (enter) G.blood_leave = (thread_leave_fn)dlsym(lib, "blood_thread_leave");

    const uint32_t blood_mode =
        G.mode == MODE_ACTIVE ? BLOOD_MODE_THROTTLE : BLOOD_MODE_PROBE;
    G.blood_handle = init(G.hz, blood_mode);
    if (!G.blood_handle) logf_("bs_init failed (%s): every call passes through",
                               trap_message());
    else {
        if (G.outer_hz) G.blood_set_outer(G.blood_handle, G.outer_hz);
        logf_("Blood loaded from %s (hz=%u outer_hz=%u blood_mode=%u)", path, G.hz,
              G.outer_hz, blood_mode);
    }
}

static bool install_hook(unsigned index, const bs_image_info *img) {
    hook_slot *s = &G.slots[index];
    const uintptr_t addr = (uintptr_t)img->base + s->spec.offset;
    const unsigned long long off = s->spec.offset;
    if ((addr & 3) || addr < img->text_start || addr + 16 > img->text_end) {
        logf_("hook %s@0x%llx refused: outside __text or misaligned", s->spec.name, off);
        return false;
    }
    if (s->spec.expect && memcmp((const void *)addr, s->spec.expect, s->spec.expect_len)) {
        logf_("hook %s@0x%llx refused: prologue bytes differ from the RE notes",
              s->spec.name, off);
        return false;
    }
    int kind = s->spec.kind;
    if (kind == KIND_AUTO)
        kind = (*(const uint32_t *)addr & 0xFC000000u) == 0x94000000u
                   ? BS_HOOK_CALLSITE : BS_HOOK_ENTRY;

    bs_hook_status rc;
    if (kind == KIND_GATE) {
        if (gate_slot) {
            logf_("hook %s@0x%llx refused: only one gate hook", s->spec.name, off);
            return false;
        }
        gate_slot = s;
        rc = bs_hook_install_entry(&s->hook, (void *)addr, (void *)gate_detour,
                                   &s->original, img->text_end);
        if (rc != BS_HOOK_OK) gate_slot = NULL;
    } else if (kind == KIND_RENDER) {
        if (render_slot) {
            logf_("hook %s@0x%llx refused: only one render hook", s->spec.name, off);
            return false;
        }
        render_slot = s;
        rc = bs_hook_install_entry(&s->hook, (void *)addr, (void *)render_detour,
                                   &s->original, img->text_end);
        if (rc != BS_HOOK_OK) render_slot = NULL;
    } else if (kind == BS_HOOK_CALLSITE) {
        rc = bs_hook_install_call(&s->hook, (void *)addr, (void *)THUNKS[index],
                                  &s->original);
    } else {
        rc = bs_hook_install_entry(&s->hook, (void *)addr, (void *)THUNKS[index],
                                   &s->original, img->text_end);
    }
    if (rc != BS_HOOK_OK) {
        logf_("hook %s@0x%llx NOT installed: %s", s->spec.name, off, bs_hook_strerror(rc));
        return false;
    }
    logf_("hook %s@0x%llx installed (%s, id=%u)", s->spec.name, off,
          kind == KIND_GATE ? "gate" : kind == KIND_RENDER ? "render" : kind == BS_HOOK_CALLSITE ? "call site" : "entry",
          s->spec.call_site_id);
    return true;
}

static void setup(void) {
    bs_image_info img;
    const bool have_image = bs_hook_main_image(&img);
    const bool uuid_ok = env_flag("BS_SKIP_UUID_CHECK") ||
        (have_image && img.has_uuid && memcmp(img.uuid, STELLARIS_UUID, 16) == 0);

    G.log_fd = open(env_or("BS_LOG_PATH", "/tmp/blood_stellaris.log"),
                    O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);

    if (!have_image || !uuid_ok) {
        logf_(have_image ? "main image is not Stellaris v4.6.2 (UUID mismatch): staying inert"
                         : "cannot locate the main executable image: staying inert");
        return;
    }
    /* Don't inject into the game's helper processes (some are x86_64-only). */
    unsetenv("DYLD_INSERT_LIBRARIES");

    const char *mode = env_or("BS_MODE", "probe");
    if (strcmp(mode, "off") == 0) G.mode = MODE_OFF;
    else if (strcmp(mode, "active") == 0) G.mode = MODE_ACTIVE;
    else {
        G.mode = MODE_PROBE;
        if (strcmp(mode, "probe") != 0) logf_("unknown BS_MODE '%s', using probe", mode);
    }
    long hz = strtol(env_or("BS_SIM_RENDER_HZ", "15"), NULL, 10);
    if (hz < 1 || hz > 1000) hz = 15;
    /* The mid-tick pump also polls macOS events: a gap over 250 ms beachballs. */
    if (hz < 4) {
        logf_("BS_SIM_RENDER_HZ=%ld is too low to stay responsive, using 4", hz);
        hz = 4;
    }
    G.hz = (uint32_t)hz;
    long outer = strtol(env_or("BS_OUTER_RENDER_HZ", "0"), NULL, 10);
    if (outer < 0 || outer > 1000) outer = 0;
    /* A slower outer render would look frozen. */
    if (outer > 0 && outer < 4) outer = 4;
    G.outer_hz = (uint32_t)outer;
    g_main_thread = pthread_self();     /* constructors run on the main thread */
    g_cnt_hz = __builtin_arm_rsr64("cntfrq_el0");
    G.retval = strtoull(env_or("BS_HOOK_RETVAL", "0"), NULL, 0);

    logf_("loaded: base=%p slide=0x%lx mode=%s hz=%u outer_hz=%u", (const void *)img.base,
          (unsigned long)img.slide, mode, G.hz, G.outer_hz);
    if (G.mode == MODE_OFF) return;

    setup_auto_cmd(&img);
    bs_play_config();

    /* The patches keep a pointer to the image info. */
    static bs_image_info perf_img;
    perf_img = img;
    bs_perf_setup(&perf_img, perf_log);
    unsigned requested, installed;
    bs_perf_counts(&requested, &installed);
    G.armed |= installed > 0;
    bs_gl_setup(&perf_img, perf_log);
    bs_gl_counts(&requested, &installed);
    G.armed |= installed > 0;
    bs_mesh_setup(&perf_img, perf_log);
    bs_mesh_counts(&requested, &installed);
    G.armed |= installed > 0;
    if (bs_gui_batch_init((uintptr_t)perf_img.base) > 0)
        G.armed = true;
    bs_gfx_opt_set_log(perf_log);
    bs_gfx_opt_init(perf_img.base);
    bs_gfx_opt_counts(&requested, &installed);
    G.armed |= installed > 0;

    const char *offsets = getenv("BS_HOOK_OFFSET");
    if (offsets && *offsets) {
        if (!parse_offsets(offsets)) {
            logf_("malformed BS_HOOK_OFFSET '%s': no hooks installed", offsets);
            return;
        }
    } else {
        for (size_t i = 0; i < sizeof DEFAULT_HOOKS / sizeof *DEFAULT_HOOKS; i++)
            if (DEFAULT_HOOKS[i].kind != KIND_RENDER || G.outer_hz || A.cmds ||
                bs_play_wants_render())
                G.slots[G.nslots++].spec = DEFAULT_HOOKS[i];
    }
    const bool builtin = !(offsets && *offsets);
    if (!G.nslots) {
        logf_("no hook offsets configured (set BS_HOOK_OFFSET): nothing patched");
        return;
    }

    load_blood();
    bs_play_setup(&perf_img, G.blood_lib, builtin, perf_log, frame_tick);
    bs_play_counts(&requested, &installed);
    G.armed |= installed > 0;
    for (unsigned i = 0; i < G.nslots; i++) G.armed |= install_hook(i, &img);
    G.next_stats_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + STATS_PERIOD_NS;
}

__attribute__((constructor))
static void shim_init(void) {
    setup();
    /* A dry run must never reach main(), whatever setup() decided. */
    if (env_flag("BS_DRY_RUN")) {
        unsigned ok = 0, requested, installed;
        for (unsigned i = 0; i < G.nslots; i++) ok += G.slots[i].hook.installed;
        bs_perf_counts(&requested, &installed);
        unsigned play_requested, play_installed, gl_requested, gl_installed;
        bs_play_counts(&play_requested, &play_installed);
        bs_gl_counts(&gl_requested, &gl_installed);
        unsigned mesh_requested, mesh_installed;
        bs_mesh_counts(&mesh_requested, &mesh_installed);
        unsigned gfx_requested, gfx_installed;
        bs_gfx_opt_counts(&gfx_requested, &gfx_installed);
        logf_("dry run: %u/%u hooks installed, %u/%u perf patches, %u/%u play patches, "
              "%u/%u gl patches, %u/%u mesh patches, %u/%u gfx patches; exiting before main()", ok,
              G.nslots, installed, requested, play_installed, play_requested,
              gl_installed, gl_requested, mesh_installed, mesh_requested, gfx_installed,
              gfx_requested);
        _exit(G.nslots && ok == G.nslots && installed == requested &&
              play_installed == play_requested && gl_installed == gl_requested &&
              mesh_installed == mesh_requested && gfx_installed == gfx_requested ? 0 : 3);
    }
}

__attribute__((destructor))
static void shim_fini(void) {
    if (!G.armed) return;
    log_stats("exit");
    bs_gl_restore();
    atomic_store(&G.stopping, true);
    if (pthread_main_np()) bs_play_shutdown();
    /* Hooks stay in place: other threads may still be running game code. */
    if (G.blood_shutdown && G.blood_handle && pthread_main_np()) {
        G.blood_shutdown(G.blood_handle);
        G.blood_handle = 0;
        if (G.blood_leave) G.blood_leave();
    }
}
