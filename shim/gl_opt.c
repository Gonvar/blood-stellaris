/*
 * Phase 3: see gl_opt.h and docs/re_60fps_render.md. Offsets are from the image
 * base of Stellaris v4.6.2 arm64.
 */
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gl_opt.h"

#define VBUP_OFFSET 0x29e98c4ull
#define VBUP_LEN 0xfc
#define VBUP_HASH 0x21703248067104f8ull
#define TRAIL_READ_HASH 0x8a9572abf2ef7862ull
#define PARTICLE_READ_HASH 0xb2884d98a286c614ull
#define TRAIL_VB_OFFSET 0x35f90d8ull
#define PARTICLE_VB_OFFSET 0x36005f0ull
#define GL_DELETE_OFFSET 0x3604728ull
#define GL_BIND_OFFSET 0x3604710ull
#define GL_DATA_OFFSET 0x3604718ull
#define GL_GEN_OFFSET 0x3604730ull
#define GL_ARRAY_BUFFER 0x8892u
#define GL_STREAM_DRAW 0x88E0u
#define SMALL_VB_BYTES (512 * 1024)     /* orphan the whole store up to here */
#define ANY_VB_BYTES (256 * 1024)       /* BS_GL_ORPHAN_ALL limit */
#define RING 16
#define RING_MAX_BYTES (4 * 1024 * 1024)

#define DRAW_TRAILS_OFFSET 0x35c5920ull
#define DRAW_PARTICLES_OFFSET 0x35c6853ull
#define CURSOR_WINDOW_MS 1000     /* BS_CURSOR_WINDOW_MS */

#define ADD(c) atomic_fetch_add_explicit(&(c), 1, memory_order_relaxed)
#define LOAD(c) ((uint64_t)atomic_load_explicit(&(c), memory_order_relaxed))

typedef void (*gl_bind_fn)(uint32_t target, uint32_t name);
typedef void (*gl_data_fn)(uint32_t target, intptr_t size, const void *data, uint32_t usage);
typedef void (*gl_names_fn)(int32_t n, uint32_t *names);

static const uint8_t VBUP_PROLOGUE[24] = {
    0xfa, 0x67, 0xbb, 0xa9, 0xf8, 0x5f, 0x01, 0xa9, 0xf6, 0x57, 0x02, 0xa9,
    0xf4, 0x4f, 0x03, 0xa9, 0xfd, 0x7b, 0x04, 0xa9, 0xfd, 0x03, 0x01, 0x91,
};

typedef struct {
    const bs_vb *vb;
    int32_t stride, capacity;
    uint32_t names[RING], last;
    bool sized[RING];
    unsigned next;
} vb_ring;

static struct {
    bs_gl_log_fn log;
    const uint8_t *base;
    bool orphan, orphan_all, ring, cursor, lod, single, mt, mt_done;
    bool vbup_live, lod_live;
    unsigned requested, installed;
} S;

static struct {
    _Atomic uint64_t orphan, trail, particle, other, ring, trail_cap, particle_cap, single;
} C;
static vb_ring g_rings[2];          /* trail, particle */

bs_vbup_fn bs_gl_vbup_orig;

__attribute__((format(printf, 1, 2)))
static void say(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (S.log) S.log(buf);
}

/* ---- vertex buffer orphaning --------------------------------------------- */

static void *global_at(uint64_t offset) {
    void *p;
    memcpy(&p, S.base + offset, sizeof p);
    return p;
}

/* Point vb->name at the next of 16 buffers. The draw that follows reads
 * vb->name from the struct (+0x29e7cf0), so it binds the fresh one. */
static bool ring_rotate(vb_ring *r, bs_vb *vb, intptr_t cap, gl_bind_fn bind,
                        gl_data_fn data) {
    const gl_names_fn gen = (gl_names_fn)global_at(GL_GEN_OFFSET);
    if (!gen || cap > RING_MAX_BYTES) return false;
    if (r->vb != vb || r->last != vb->name || r->stride != vb->stride ||
        r->capacity != vb->capacity) {
        /* New or re-created VB. The engine only ever deletes vb->name (our
         * `last`), so the other names are still ours to free. */
        const gl_names_fn del = (gl_names_fn)global_at(GL_DELETE_OFFSET);
        if (r->vb && del)
            for (unsigned i = 0; i < RING; i++)
                if (r->names[i] != r->last && r->names[i] != vb->name)
                    del(1, &r->names[i]);
        *r = (vb_ring){ .vb = vb, .stride = vb->stride, .capacity = vb->capacity };
        r->names[0] = vb->name;
        r->sized[0] = true;
        gen(RING - 1, &r->names[1]);
    }
    r->next = (r->next + 1) % RING;
    if (!r->names[r->next]) return false;
    vb->name = r->last = r->names[r->next];
    if (!r->sized[r->next]) {
        bind(GL_ARRAY_BUFFER, vb->name);
        data(GL_ARRAY_BUFFER, cap, NULL, GL_STREAM_DRAW);
        r->sized[r->next] = true;
    }
    ADD(C.ring);
    return true;
}

static void first_sight(_Atomic uint64_t *slot, const char *which, const bs_vb *vb,
                        intptr_t cap) {
    if (atomic_exchange_explicit(slot, (uint64_t)cap, memory_order_relaxed) != (uint64_t)cap)
        say("gl_opt %s VB: stride=%d capacity=%d cap_bytes=%ld name=%u", which,
            vb->stride, vb->capacity, (long)cap, vb->name);
}

/* The original uploads all chunks contiguously from offset 0 and the draws
 * start at vertex 0, so the old contents are never needed. */
void bs_gl_vbup(void *dev, bs_vb *vb, const void **datas, const int32_t *counts, int n) {
    int chunks = n;             /* what the original still has to upload */
    if (vb && vb->name && counts && n > 0 && vb->stride > 0 && vb->capacity > 0) {
        const bool trail = vb == global_at(TRAIL_VB_OFFSET);
        const bool particle = !trail && vb == global_at(PARTICLE_VB_OFFSET);
        const intptr_t cap = (intptr_t)vb->stride * vb->capacity;
        if (trail) {
            ADD(C.trail);
            first_sight(&C.trail_cap, "trail", vb, cap);
        } else if (particle) {
            ADD(C.particle);
            first_sight(&C.particle_cap, "particle", vb, cap);
        } else {
            ADD(C.other);
        }
        const gl_bind_fn bind = (gl_bind_fn)global_at(GL_BIND_OFFSET);
        const gl_data_fn data = (gl_data_fn)global_at(GL_DATA_OFFSET);
        const bool tracked = trail || particle;
        if (bind && data &&
            !(S.ring && tracked &&
              ring_rotate(&g_rings[particle], vb, cap, bind, data)) &&
            S.orphan && (tracked || (S.orphan_all && cap <= ANY_VB_BYTES))) {
            intptr_t total = 0;
            for (int i = 0; i < n; i++) total += counts[i] > 0 ? counts[i] : 0;
            const intptr_t bytes = total * vb->stride;
            const intptr_t size = cap <= SMALL_VB_BYTES && bytes <= cap ? cap : bytes;
            if (S.single && !S.ring && n == 1 && datas && datas[0] && counts[0] > 0 &&
                counts[0] <= vb->capacity && size == bytes) {
                /* One data-bearing store replacement instead of orphan +
                 * SubData. With n = 0 the original skips its upload loop
                 * (+0x29e990c, `cmp w22, #1; b.lt`) without reading datas or
                 * counts, and still runs its state epilogue. */
                bind(GL_ARRAY_BUFFER, vb->name);
                data(GL_ARRAY_BUFFER, bytes, datas[0], GL_STREAM_DRAW);
                ADD(C.single);
                chunks = 0;
            } else if (size > 0) {
                bind(GL_ARRAY_BUFFER, vb->name);
                data(GL_ARRAY_BUFFER, size, NULL, GL_STREAM_DRAW);
                ADD(C.orphan);
            }
        }
    }
    bs_gl_vbup_orig(dev, vb, datas, counts, chunks);
}

void bs_gl_vbup_config(const uint8_t *base, bool orphan, bool orphan_all, bool ring) {
    S.base = base;
    S.orphan = orphan;
    S.orphan_all = orphan_all;
    S.ring = ring;
}

void bs_gl_single_data_config(bool single) { S.single = single; }

void bs_gl_get_stats(bs_gl_stats *o) {
    *o = (bs_gl_stats){ LOAD(C.orphan), LOAD(C.trail), LOAD(C.particle), LOAD(C.other),
                        LOAD(C.ring), LOAD(C.trail_cap), LOAD(C.particle_cap),
                        LOAD(C.single) };
}

/* ---- kCGLCEMPEngine experiment ------------------------------------------- */

#define CGL_MP_ENGINE 313

/* Once, on the context the main thread presents with. Resolved at run time so
 * the shim does not link OpenGL. */
static void gl_mt_init(void) {
    void *(*current)(void);
    int (*is_enabled)(void *, int, int32_t *);
    int (*enable)(void *, int);
    *(void **)&current = dlsym(RTLD_DEFAULT, "CGLGetCurrentContext");
    *(void **)&is_enabled = dlsym(RTLD_DEFAULT, "CGLIsEnabled");
    *(void **)&enable = dlsym(RTLD_DEFAULT, "CGLEnable");
    if (!current || !is_enabled || !enable) {
        S.mt_done = true;
        say("gl_mt(init) refused: CGL symbols not found");
        return;
    }
    void *ctx = current();
    if (!ctx) return;               /* try again at the next present */
    S.mt_done = true;
    int32_t was = 0, now = 0;
    int err = is_enabled(ctx, CGL_MP_ENGINE, &was);
    if (!err && !was) err = enable(ctx, CGL_MP_ENGINE);
    const int err2 = is_enabled(ctx, CGL_MP_ENGINE, &now);
    say("gl_mt(init) ctx=%p was=%d err=%d now=%d", ctx, (int)was, err ? err : err2, (int)now);
}

/* ---- -[NSCursor set] dedup ----------------------------------------------- */

typedef void (*set_fn)(id self, SEL cmd);
static set_fn cursor_orig;
static id cursor_last;
static uint64_t cursor_last_ns, cursor_window_ns;
static _Atomic uint64_t cursor_passed, cursor_deduped;

static void cursor_set(id self, SEL cmd) {
    if (pthread_main_np()) {
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (self == cursor_last && now - cursor_last_ns < cursor_window_ns) {
            ADD(cursor_deduped);
            return;
        }
        cursor_last = self;
        cursor_last_ns = now;
    } else {
        cursor_last = nil;      /* never hide another thread's change */
    }
    ADD(cursor_passed);
    cursor_orig(self, cmd);
}

static Method cursor_method(void) {
    Class cls = objc_getClass("NSCursor");
    return cls ? class_getInstanceMethod(cls, sel_registerName("set")) : NULL;
}

bool bs_cursor_install(void) {
    if (cursor_orig) return true;
    Method m = cursor_method();
    if (!m) return false;
    const char *v = getenv("BS_CURSOR_WINDOW_MS");
    long ms = v && *v ? strtol(v, NULL, 10) : CURSOR_WINDOW_MS;
    if (ms < 0 || ms > 60000) ms = CURSOR_WINDOW_MS;
    cursor_window_ns = (uint64_t)ms * 1000000u;
    /* Set before the swap: another thread may call in right after it. */
    cursor_orig = (set_fn)method_getImplementation(m);
    method_setImplementation(m, (IMP)cursor_set);
    return true;
}

void bs_cursor_counts(uint64_t *passed, uint64_t *deduped) {
    *passed = LOAD(cursor_passed);
    *deduped = LOAD(cursor_deduped);
}

/* ---- adaptive LOD --------------------------------------------------------- */

static struct {
    uint8_t *toggle[2];         /* Draw.Trails, Draw.Particles */
    uint8_t saved[2];
    int level;                  /* how many toggles we hold at 0 */
    unsigned good_s;
    uint64_t last_eval, steps_down, steps_up;
} L;

void bs_lod_start(uint8_t *trails, uint8_t *particles) {
    L.toggle[0] = trails;
    L.toggle[1] = particles;
    L.level = 0;
    L.good_s = 0;
    S.lod_live = true;
}

static void lod_up(void) {
    L.level--;
    *L.toggle[L.level] = L.saved[L.level];
    L.steps_up++;
}

int bs_lod_step(double p90_ms) {
    if (!S.lod_live) return 0;
    if (p90_ms > 18.0) {
        L.good_s = 0;
        if (L.level < 2) {
            L.saved[L.level] = *L.toggle[L.level];
            *L.toggle[L.level] = 0;
            L.level++;
            L.steps_down++;
        }
    } else if (p90_ms < 14.0) {
        if (++L.good_s >= 3 && L.level > 0) {
            lod_up();
            L.good_s = 0;
        }
    } else {
        L.good_s = 0;
    }
    return L.level;
}

void bs_gl_restore(void) {
    while (L.level > 0) lod_up();
    L.good_s = 0;
}

/* ---- per frame ------------------------------------------------------------ */

void bs_gl_frame(const bs_fps *fps, uint64_t now, bool paused) {
    static bool cursor_tried;
    if (S.mt && !S.mt_done && pthread_main_np()) gl_mt_init();
    if (S.cursor && !cursor_tried) {
        cursor_tried = true;
        say(bs_cursor_install() ? "gl_opt cursor_dedup installed on -[NSCursor set]"
                                : "gl_opt cursor_dedup refused: no NSCursor class");
    }
    if (!S.lod_live) return;
    if (paused) {
        bs_gl_restore();
        L.last_eval = now;
        return;
    }
    if (now - L.last_eval < fps->hz) return;
    L.last_eval = now;
    double p90;
    if (bs_fps_window_p90(fps, fps->hz, &p90)) {
        const int before = L.level;
        if (bs_lod_step(p90) != before)
            say("gl_opt adaptive_lod level %d -> %d (p90 %.1f ms)", before, L.level, p90);
    }
}

/* ---- installation --------------------------------------------------------- */

/* FNV-1a of the game bytes, so no game code has to be stored here. */
static bool text_matches(const bs_image_info *img, uint64_t offset, size_t len,
                         uint64_t want) {
    const uintptr_t a = (uintptr_t)img->base + offset;
    if (a < img->text_start || a + len > img->text_end) return false;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < len; i++) h = (h ^ ((const uint8_t *)a)[i]) * 0x100000001b3ull;
    return h == want;
}

static void install_vbup(const bs_image_info *img) {
    static bs_hook hook;
    S.requested++;
    const uintptr_t at = (uintptr_t)img->base + VBUP_OFFSET;
    if (!text_matches(img, VBUP_OFFSET, VBUP_LEN, VBUP_HASH) ||
        memcmp((const void *)at, VBUP_PROLOGUE, sizeof VBUP_PROLOGUE)) {
        say("gl_opt gl_orphan@0x%llx refused: game bytes differ from the verified build",
            VBUP_OFFSET);
        return;
    }
    const bs_hook_status rc = bs_hook_install_entry(&hook, (void *)at, (void *)bs_gl_vbup,
                                                    (void **)&bs_gl_vbup_orig,
                                                    img->text_end);
    if (rc != BS_HOOK_OK) {
        say("gl_opt gl_orphan@0x%llx NOT installed: %s", VBUP_OFFSET, bs_hook_strerror(rc));
        return;
    }
    S.installed++;
    S.vbup_live = true;
    say("gl_opt gl_orphan@0x%llx verified and installed (orphan=%d all=%d ring=%d "
        "single_data=%d)", VBUP_OFFSET, S.orphan, S.orphan_all, S.ring, S.single);
}

/* The toggle bytes are data: verify the code that reads them. */
static void install_lod(const bs_image_info *img) {
    S.requested++;
    uint8_t *trails = (uint8_t *)img->base + DRAW_TRAILS_OFFSET;
    uint8_t *particles = (uint8_t *)img->base + DRAW_PARTICLES_OFFSET;
    if (!text_matches(img, 0x1b4290c, 12, TRAIL_READ_HASH) ||
        !text_matches(img, 0x25318fc, 12, PARTICLE_READ_HASH) ||
        *trails > 1 || *particles > 1) {
        say("gl_opt adaptive_lod refused: game bytes differ from the verified build");
        return;
    }
    bs_lod_start(trails, particles);
    S.installed++;
    say("gl_opt adaptive_lod verified and installed (Draw.Trails@0x%llx "
        "Draw.Particles@0x%llx)", DRAW_TRAILS_OFFSET, DRAW_PARTICLES_OFFSET);
}

static bool on(const char *name) {
    const char *v = getenv(name);
    return v && strcmp(v, "1") == 0;
}

void bs_gl_setup(const bs_image_info *img, bs_gl_log_fn log) {
    S.log = log;
    bs_gl_vbup_config(img->base, on("BS_GL_ORPHAN"), on("BS_GL_ORPHAN_ALL"),
                      on("BS_GL_VBO_RING"));
    S.cursor = on("BS_CURSOR_DEDUP");
    S.lod = on("BS_ADAPTIVE_LOD");
    S.single = on("BS_GL_SINGLE_DATA");
    S.mt = on("BS_GL_MT");
    if (S.orphan || S.ring) install_vbup(img);
    if (S.lod) install_lod(img);
    if (S.cursor)
        say("gl_opt cursor_dedup armed: installs at the first present (NSCursor %s)",
            cursor_method() ? "found" : "not loaded yet");
    if (S.mt) say("gl_mt armed: CGLEnable(kCGLCEMPEngine) at the first present");
    if (S.requested) say("gl_opt: %u/%u patches installed", S.installed, S.requested);
}

void bs_gl_counts(unsigned *requested, unsigned *installed) {
    *requested = S.requested;
    *installed = S.installed;
}

bool bs_gl_wants_present(void) { return S.cursor || S.lod_live || S.mt; }
bool bs_gl_wants_render(void) { return S.lod_live; }

void bs_gl_log_stats(const char *why) {
    if (S.vbup_live) {
        bs_gl_stats s;
        bs_gl_get_stats(&s);
        say("gl_opt(%s) orphan_calls=%llu trail_calls=%llu particle_calls=%llu "
            "other_calls=%llu ring_uploads=%llu trail_cap_bytes=%llu "
            "particle_cap_bytes=%llu single_data_calls=%llu", why, (unsigned long long)s.orphan_calls,
            (unsigned long long)s.trail_calls, (unsigned long long)s.particle_calls,
            (unsigned long long)s.other_calls, (unsigned long long)s.ring_uploads,
            (unsigned long long)s.trail_cap_bytes,
            (unsigned long long)s.particle_cap_bytes,
            (unsigned long long)s.single_data_calls);
    }
    if (S.cursor) {
        uint64_t p, d;
        bs_cursor_counts(&p, &d);
        say("cursor(%s) passed=%llu deduped=%llu", why, (unsigned long long)p,
            (unsigned long long)d);
    }
    if (S.lod_live)
        say("gl_opt(%s) adaptive_lod level=%d steps_down=%llu steps_up=%llu", why,
            L.level, (unsigned long long)L.steps_down, (unsigned long long)L.steps_up);
}
