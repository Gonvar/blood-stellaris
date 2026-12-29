/*
 * libstellaris_hook.dylib - injected with DYLD_INSERT_LIBRARIES.
 *
 * Env:
 *   BS_MODE          off | probe (default) | active
 *   BS_SIM_RENDER_HZ mid-tick render rate in active mode (default 15, min 4)
 *   BS_HOOK_OFFSET   comma list of OFFSET[:gate|:entry|:call][@call_site_id]
 *                    (hex, relative to the image base or a 0x1000xxxxx vmaddr);
 *                    replaces the built-in table below
 *   BS_HOOK_RETVAL   x0 returned by a skipped call (default 0)
 *   BS_BLOOD_LIB     path to libblood_stellaris.dylib (default: sibling)
 *   BS_LOG_PATH      default /tmp/blood_stellaris.log
 *   BS_DRY_RUN       1 = install hooks, report, _exit before main()
 *   BS_SKIP_UUID_CHECK  1 = allow any binary (tests only)
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "arm64_hook.h"

/* ------------------------------------------------------------------------
 * HOOK TABLE - offsets from docs/re_hotspots.md. BS_HOOK_OFFSET replaces it.
 *   KIND_GATE         bool gate(void *idler, double slack): ask the game
 *                     first, then let Blood veto a "yes"
 *   BS_HOOK_CALLSITE  patch one BL; a vetoed call returns BS_HOOK_RETVAL
 *   BS_HOOK_ENTRY     patch a prologue (all callers); same veto behaviour
 * ------------------------------------------------------------------------ */
#define KIND_AUTO (-1)      /* BL -> call site, anything else -> entry */
#define KIND_GATE 2

typedef struct {
    const char *name;
    uint64_t offset;        /* from image base: vmaddr - 0x100000000 */
    int kind;               /* bs_hook_kind, KIND_GATE or KIND_AUTO */
    uint32_t call_site_id;
    const uint8_t *expect;  /* optional prologue bytes to verify */
    size_t expect_len;
} hook_spec;

static const uint8_t GATE_PROLOGUE[24] = {
    0xe9, 0x23, 0xbd, 0x6d, 0xf4, 0x4f, 0x01, 0xa9, 0xfd, 0x7b, 0x02, 0xa9,
    0xfd, 0x83, 0x00, 0x91, 0x08, 0x40, 0x60, 0x1e, 0xf3, 0x03, 0x00, 0xaa,
};

static const hook_spec DEFAULT_HOOKS[] = {
    /* in-simulation redraw gate (re_hotspots.md 2.1) */
    { "redraw_gate", 0x973d5c, KIND_GATE, 1, GATE_PROLOGUE, sizeof GATE_PROLOGUE },
};

static const uint8_t STELLARIS_UUID[16] = {   /* v4.6.2 (9281) arm64 */
    0x71, 0x87, 0x79, 0x1D, 0x52, 0x27, 0x3B, 0x7C,
    0xA4, 0xD1, 0xE3, 0x97, 0x60, 0xED, 0x1D, 0xA2,
};

#define TEXT_VMADDR 0x100000000ull
#define MAX_HOOKS 8                 /* must match THUNK count in thunk.S */
#define STATS_PERIOD_NS 5000000000ull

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
    uint64_t retval;
    int log_fd;
    bool armed;                 /* at least one hook installed */
    _Atomic bool stopping;
    uint64_t next_stats_ns;
    uint64_t blood_handle;
    bs_shutdown_fn blood_shutdown;
    bs_should_fn blood_should;
    bs_stats_fn blood_stats;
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

static const char *trap_message(void) {
    const char *m = G.blood_trap_msg ? G.blood_trap_msg() : NULL;
    return m && *m ? m : "no trap record";
}

static hook_slot *gate_slot;   /* at most one KIND_GATE hook */

static void log_stats(const char *why) {
    static const char *const modes[] = { "off", "probe", "active" };
    for (unsigned i = 0; i < G.nslots; i++) {
        hook_slot *s = &G.slots[i];
        if (!s->hook.installed) continue;
        logf_("stats(%s) mode=%s hook=%s@0x%llx id=%u total=%llu passed=%llu "
              "skipped=%llu off_main=%llu", why, modes[G.mode], s->spec.name,
              (unsigned long long)s->spec.offset, s->spec.call_site_id,
              (unsigned long long)atomic_load(&s->total),
              (unsigned long long)atomic_load(&s->passed),
              (unsigned long long)atomic_load(&s->skipped),
              (unsigned long long)atomic_load(&s->off_main));
    }
    BsStats st = { 0 };
    if (G.blood_stats && G.blood_handle && pthread_main_np() &&
        G.blood_stats(G.blood_handle, &st))
        logf_("stats(%s) blood total=%llu allowed=%llu skipped=%llu max_gap_ms=%.2f",
              why, (unsigned long long)st.total_calls,
              (unsigned long long)st.allowed_calls,
              (unsigned long long)st.skipped_calls, st.max_gap_ns / 1e6);
}

/* Main thread only: should this redraw happen? Fails open. */
static bool blood_allows(const hook_slot *s, uint64_t now) {
    if (!G.blood_should || !G.blood_handle || atomic_load(&G.stopping)) return true;
    if (G.blood_should(G.blood_handle, now, s->spec.call_site_id) != 0) return true;

    /* A trapped Blood export returns 0, which must not read as "skip": that
     * would freeze rendering. */
    if (G.blood_trap_code && G.blood_trap_code() != 0) {
        if (!G.trap_logged) {
            G.trap_logged = true;
            logf_("Blood trapped, passing calls through: %s", trap_message());
        }
        return true;
    }
    return G.mode != MODE_ACTIVE;       /* probe never skips */
}

static void count(_Atomic uint64_t *c) {
    atomic_fetch_add_explicit(c, 1, memory_order_relaxed);
}

static void maybe_log_stats(uint64_t now) {
    if (now < G.next_stats_ns) return;
    G.next_stats_ns = now + STATS_PERIOD_NS;
    log_stats("periodic");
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

static bool gate_detour(void *idler, double slack_sec) {
    hook_slot *s = gate_slot;
    const bool due = ((redraw_gate_fn)s->original)(idler, slack_sec);
    count(&s->total);
    if (!pthread_main_np()) {
        count(&s->off_main);
        if (due) count(&s->passed);
        return due;
    }
    if (!due) return false;

    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const bool allow = blood_allows(s, now);
    count(allow ? &s->passed : &s->skipped);
    maybe_log_stats(now);
    return allow;
}

/* ---- configuration ------------------------------------------------------ */

static const char *env_or(const char *name, const char *fallback) {
    const char *v = getenv(name);
    return v && *v ? v : fallback;
}

static bool env_flag(const char *name) { return strcmp(env_or(name, "0"), "1") == 0; }

/* OFFSET[:entry|:call][@id],... ; returns false on any malformed item. */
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
    if (!lib) {
        logf_("Blood library not loaded (%s): every call passes through", dlerror());
        return;
    }
    bs_init_fn init = (bs_init_fn)dlsym(lib, "bs_init");
    G.blood_shutdown = (bs_shutdown_fn)dlsym(lib, "bs_shutdown");
    G.blood_should = (bs_should_fn)dlsym(lib, "bs_should_render_midtick");
    G.blood_stats = (bs_stats_fn)dlsym(lib, "bs_get_stats");
    if (!init || !G.blood_shutdown || !G.blood_should || !G.blood_stats) {
        logf_("Blood library %s is missing bs_* symbols: passing through", path);
        G.blood_should = NULL;
        G.blood_stats = NULL;
        G.blood_shutdown = NULL;
        return;
    }
    G.blood_trap_code = (trap_code_fn)dlsym(lib, "blood_last_trap_code");
    G.blood_trap_msg = (trap_msg_fn)dlsym(lib, "blood_last_trap_msg");
    thread_enter_fn enter = (thread_enter_fn)dlsym(lib, "blood_thread_enter");
    if (enter && enter() != 0) {
        logf_("blood_thread_enter failed: every call passes through");
        return;
    }
    if (enter) G.blood_leave = (thread_leave_fn)dlsym(lib, "blood_thread_leave");

    const uint32_t blood_mode =
        G.mode == MODE_ACTIVE ? BLOOD_MODE_THROTTLE : BLOOD_MODE_PROBE;
    G.blood_handle = init(G.hz, blood_mode);
    if (!G.blood_handle) logf_("bs_init failed (%s): every call passes through",
                               trap_message());
    else logf_("Blood loaded from %s (hz=%u blood_mode=%u)", path, G.hz, blood_mode);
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
          kind == KIND_GATE ? "gate" : kind == BS_HOOK_CALLSITE ? "call site" : "entry",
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
    G.retval = strtoull(env_or("BS_HOOK_RETVAL", "0"), NULL, 0);

    logf_("loaded: base=%p slide=0x%lx mode=%s hz=%u", (const void *)img.base,
          (unsigned long)img.slide, mode, G.hz);
    if (G.mode == MODE_OFF) return;

    const char *offsets = getenv("BS_HOOK_OFFSET");
    if (offsets && *offsets) {
        if (!parse_offsets(offsets)) {
            logf_("malformed BS_HOOK_OFFSET '%s': no hooks installed", offsets);
            return;
        }
    } else {
        for (size_t i = 0; i < sizeof DEFAULT_HOOKS / sizeof *DEFAULT_HOOKS; i++)
            if (DEFAULT_HOOKS[i].offset) G.slots[G.nslots++].spec = DEFAULT_HOOKS[i];
    }
    if (!G.nslots) {
        logf_("no hook offsets configured (set BS_HOOK_OFFSET): nothing patched");
        return;
    }

    load_blood();
    for (unsigned i = 0; i < G.nslots; i++) G.armed |= install_hook(i, &img);
    G.next_stats_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + STATS_PERIOD_NS;
}

__attribute__((constructor))
static void shim_init(void) {
    setup();
    /* A dry run must never reach main(), whatever setup() decided. */
    if (env_flag("BS_DRY_RUN")) {
        unsigned ok = 0;
        for (unsigned i = 0; i < G.nslots; i++) ok += G.slots[i].hook.installed;
        logf_("dry run: %u/%u hooks installed; exiting before main()", ok, G.nslots);
        _exit(G.nslots && ok == G.nslots ? 0 : 3);
    }
}

__attribute__((destructor))
static void shim_fini(void) {
    if (!G.armed) return;
    log_stats("exit");
    atomic_store(&G.stopping, true);
    /* Hooks stay in place: other threads may still be running game code. */
    if (G.blood_shutdown && G.blood_handle && pthread_main_np()) {
        G.blood_shutdown(G.blood_handle);
        G.blood_handle = 0;
        if (G.blood_leave) G.blood_leave();
    }
}
