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
 * start at vertex 0, so the old contents are never needed.
 *
 * No single-buffer particle ring: offline on M1 Pro (GL 2.1 Metal - 91.7),
 * glBufferSubData at fresh offsets still commits twice per batch (~8 ms per 120
 * batches against ~0.22 ms for one glBufferData each), and
 * GL_ARB_map_buffer_range is absent. APPLE_flush_buffer_range unsynchronized
 * maps are faster (1.0 against 1.8 ms at 1355 batches) but need the draw to
 * read at an offset, which this upload hook cannot do. */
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

/* ---- particle cap, trail thinning, half-rate particle simulation --------- */

/* +0x2569d14 builds each emitter's 0x60-byte records on its stack, flushes the
 * buckets (+0x25696e4) when they would overflow and at the end of each effect,
 * then appends (+0x2569ba4). The append only copies into the bucket and matrix
 * arrays, so leaving it out leaves nothing allocated or half-written. */
#define APPEND_OFFSET 0x2569ba4ull
#define APPEND_LEN 0x170
#define APPEND_HASH 0x9088d835c5615c96ull
#define FLUSH_OFFSET 0x25696e4ull
#define FLUSH_LEN 0x3bc
#define FLUSH_HASH 0x725972902c1fd7e5ull
#define BUCKETS_OFFSET 0x35c6c20ull         /* pointer; stride 0x18, bytes +8 */
#define BUCKET_COUNT_OFFSET 0x35c6c2cull
#define MAX_BUCKETS 4096
/* One call per trail; it already returns early for short or stale ones. */
#define TRAIL_OFFSET 0x1b4d468ull
#define TRAIL_LEN 0x3e0
#define TRAIL_HASH 0xcf504aa0883945cdull
#define TRAILS_ON 100                       /* thin when a frame had more... */
#define TRAILS_OFF 80                       /* ...until one has no more */
/* The BL under the Update.Particles test (+0x2484150). */
#define UPDATE_SITE 0x248416cull
#define UPDATE_SITE_START 0x2484148ull
#define UPDATE_SITE_LEN 0x30
#define UPDATE_SITE_HASH 0x52d3c47559349fc8ull
#define UPDATE_OFFSET 0x29365a4ull
#define UPDATE_LEN 0x40
#define UPDATE_HASH 0x0b84baf49b410577ull
#define HEAVY_ON_MS 16.0
#define HEAVY_OFF_MS 15.0
#define SYSTEMS 4

bs_append_fn bs_gl_append_orig;
bs_flush_fn bs_gl_flush_orig;
bs_trail_fn bs_gl_trail_orig;
bs_update_fn bs_gl_update_orig;

/* Main thread only (the render and particle update paths). */
static struct {
    const uint8_t *base;
    uint32_t cap, trail_k;
    bool half, half_live, seen_frame, thinning, heavy;
    uint32_t batches, trails;       /* this frame */
    double frame_ema;
    uint64_t last_present;
    struct { void *system; double carry; bool skip; } sys[SYSTEMS];
    unsigned next_sys;
    bs_fx_stats st;
} FX;

void bs_fx_config(const uint8_t *base, uint32_t cap, uint32_t trail_k, bool half_rate) {
    memset(&FX, 0, sizeof FX);
    FX.base = base;
    FX.cap = cap;
    FX.trail_k = trail_k > 1 ? trail_k : 0;
    FX.half = half_rate;
}

void bs_fx_get_stats(bs_fx_stats *out) { *out = FX.st; }

void bs_fx_frame(double ms) {
    FX.seen_frame = true;
    FX.batches = 0;
    if (FX.trails) {                /* a frame without the pass says nothing */
        FX.thinning = FX.trails > (FX.thinning ? TRAILS_OFF : TRAILS_ON);
        FX.trails = 0;
    }
    if (ms > 0 && ms < 1000) {      /* not a loading gap */
        FX.frame_ema = FX.frame_ema > 0 ? (FX.frame_ema * 7 + ms) / 8 : ms;
        FX.heavy = FX.frame_ema > (FX.heavy ? HEAVY_OFF_MS : HEAVY_ON_MS);
    }
}

/* One draw per non-empty bucket. */
static uint32_t pending_batches(void) {
    int32_t n;
    memcpy(&n, FX.base + BUCKET_COUNT_OFFSET, sizeof n);
    const uint8_t *buckets;
    memcpy(&buckets, FX.base + BUCKETS_OFFSET, sizeof buckets);
    if (!buckets || n < 1 || n > MAX_BUCKETS) return 0;
    uint32_t used = 0;
    for (int32_t i = 0; i < n; i++) {
        int32_t bytes;
        memcpy(&bytes, buckets + (size_t)i * 0x18 + 8, sizeof bytes);
        used += bytes != 0;
    }
    return used;
}

void bs_particle_flush(void *ctx, void *a, void *b) {
    if (FX.cap) {
        const uint32_t n = pending_batches();
        FX.batches += n;
        FX.st.batches_drawn += n;
    }
    bs_gl_flush_orig(ctx, a, b);
}

/* Without a present to reset the count the cap would stick, hence seen_frame. */
void bs_particle_append(const void *records, int count) {
    if (FX.cap && FX.seen_frame && FX.batches >= FX.cap) {
        FX.st.emitters_dropped++;
        return;
    }
    FX.st.emitters_kept++;
    bs_gl_append_orig(records, count);
}

/* The choice depends on the trail's address only, so it does not flicker. */
void bs_trail_draw(void *trail, void *camera) {
    FX.trails++;
    if (FX.thinning && FX.trail_k &&
        ((((uint64_t)(uintptr_t)trail >> 4) * 0x9E3779B97F4A7C15ull) >> 32) % FX.trail_k) {
        FX.st.trails_thinned++;
        return;
    }
    FX.st.trails_drawn++;
    bs_gl_trail_orig(trail, camera);
}

/* The game's Update.Particles toggle would drop the skipped frame's time step
 * and run effects at half speed; carry it into the next call instead. The
 * callee sub-steps large steps. */
void bs_particle_update(void *system, const void *eye, const void *dir, double dt) {
    if (!pthread_main_np() || dt == 0) {
        bs_gl_update_orig(system, eye, dir, dt);
        return;
    }
    unsigned i = 0;
    while (i < SYSTEMS && FX.sys[i].system != system) i++;
    if (i == SYSTEMS) {
        i = FX.next_sys++ % SYSTEMS;
        FX.sys[i].system = system;
        FX.sys[i].carry = 0;
        FX.sys[i].skip = false;
    }
    if (FX.heavy && FX.sys[i].skip) {
        FX.sys[i].skip = false;
        FX.sys[i].carry += dt;
        FX.st.updates_skipped++;
        return;
    }
    FX.sys[i].skip = true;
    const double step = dt + FX.sys[i].carry;
    FX.sys[i].carry = 0;
    FX.st.updates_run++;
    bs_gl_update_orig(system, eye, dir, step);
}

/* ---- particle draw queue guard -------------------------------------------- */

/* +0x2569d14(ctx, camera, queue) builds the vertices of every emitter queued
 * for this view. Crash stellaris_20261230_001915: a queued emitter whose
 * instance pointer (+0x70) read 0x293874 faulted in +0x29386e4. Who left it
 * there is unknown, so the queue is checked before every draw. */
#define EMIT_DRAW_OFFSET 0x2569d14ull
#define EMIT_DRAW_LEN 0x100
#define EMIT_DRAW_HASH 0xd4f324c15c66b9a0ull
#define EMIT_VTABLE_OFFSET 0x356aa68ull
#define EMIT_TYPES_OFFSET 0x35c6ac8ull      /* per queue: +8 entries, stride 0x20 */
#define EMIT_USED_OFFSET 0x35c6b70ull       /* per queue: +8 int16 index, +0x14 count */
#define EMIT_QUEUES 6
#define EMIT_INSTANCE 0x70

static struct { bool live; uint64_t frames, dropped; const uint8_t *base; } E;

static bool heap_pointer(uintptr_t p) {
    return p >= 0x100000000ull && p < 0x800000000000ull && !(p & 7);
}

static uintptr_t word_at(uintptr_t a) {
    uintptr_t p;
    memcpy(&p, (const void *)a, sizeof p);
    return p;
}

static bool live_emitter(uintptr_t e, uintptr_t vtable) {
    if (!heap_pointer(e) || word_at(e) != vtable) return false;
    const uintptr_t inst = word_at(e + EMIT_INSTANCE);
    return !inst || (heap_pointer(inst) && heap_pointer(word_at(inst)));
}

uint32_t bs_emitter_sanitize(const uint8_t *base, uint32_t queue) {
    if (queue >= EMIT_QUEUES) return 0;
    const uint8_t *used = base + EMIT_USED_OFFSET + queue * 0x18;
    const uint8_t *types = base + EMIT_TYPES_OFFSET + queue * 0x18;
    const uintptr_t index = word_at((uintptr_t)used + 8);
    const uintptr_t entries = word_at((uintptr_t)types + 8);
    int32_t n_used;
    memcpy(&n_used, used + 0x14, sizeof n_used);
    if (!index || !entries || n_used < 0 || n_used > 32767) return 0;
    uint32_t dropped = 0;
    for (int32_t i = 0; i < n_used; i++) {
        int16_t t;
        memcpy(&t, (const void *)(index + 2u * (unsigned)i), sizeof t);
        if (t < 0) continue;
        uint8_t *entry = (uint8_t *)(entries + 0x20u * (unsigned)t);
        uintptr_t *list = (uintptr_t *)word_at((uintptr_t)entry + 0x10);
        int32_t n;
        memcpy(&n, entry + 0x1c, sizeof n);
        if (!list || n <= 0 || n > 1 << 20) continue;
        int32_t kept = 0;
        for (int32_t k = 0; k < n; k++)
            if (live_emitter(list[k], (uintptr_t)base + EMIT_VTABLE_OFFSET))
                list[kept++] = list[k];
        if (kept != n) {
            memcpy(entry + 0x1c, &kept, sizeof kept);
            dropped += (uint32_t)(n - kept);
        }
    }
    return dropped;
}

typedef void (*emit_draw_fn)(void *ctx, void *camera, uint64_t queue);
static emit_draw_fn emit_draw_orig;

static void emit_draw(void *ctx, void *camera, uint64_t queue) {
    const uint32_t dropped = bs_emitter_sanitize(E.base, (uint32_t)queue);
    E.frames++;
    if (dropped) {
        if (!E.dropped) say("emitter_guard: dropped %u dead queued emitter(s)", dropped);
        E.dropped += dropped;
    }
    emit_draw_orig(ctx, camera, queue);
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
    if (FX.cap || FX.trail_k || FX.half_live) {
        bs_fx_frame(FX.last_present
                        ? (double)(now - FX.last_present) * 1e3 / (double)fps->hz : 0);
        FX.last_present = now;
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

static bool entry_patch(const bs_image_info *img, bs_hook *h, const char *name,
                        uint64_t offset, size_t len, uint64_t hash, void *replacement,
                        void **orig) {
    S.requested++;
    if (!text_matches(img, offset, len, hash)) {
        say("gl_opt %s@0x%llx refused: game bytes differ from the verified build", name,
            (unsigned long long)offset);
        return false;
    }
    const bs_hook_status rc = bs_hook_install_entry(
        h, (void *)((uintptr_t)img->base + offset), replacement, orig, img->text_end);
    if (rc != BS_HOOK_OK) {
        say("gl_opt %s@0x%llx NOT installed: %s", name, (unsigned long long)offset,
            bs_hook_strerror(rc));
        return false;
    }
    S.installed++;
    say("gl_opt %s@0x%llx verified and installed", name, (unsigned long long)offset);
    return true;
}

static uint32_t env_count(const char *name, long max) {
    const char *v = getenv(name);
    const long n = v && *v ? strtol(v, NULL, 10) : 0;
    return n < 0 ? 0 : n > max ? (uint32_t)max : (uint32_t)n;
}

static void install_fx(const bs_image_info *img) {
    static bs_hook flush, append, trail, update;
    const uint32_t cap = env_count("BS_PARTICLE_CAP", 100000);
    const uint32_t k = env_count("BS_TRAIL_THIN", 1000);
    bs_fx_config(img->base, 0, 0, false);
    /* The cap needs both: the count and the thing it gates. */
    if (cap &&
        entry_patch(img, &flush, "particle_flush", FLUSH_OFFSET, FLUSH_LEN, FLUSH_HASH,
                    (void *)bs_particle_flush, (void **)&bs_gl_flush_orig) &&
        entry_patch(img, &append, "particle_cap", APPEND_OFFSET, APPEND_LEN, APPEND_HASH,
                    (void *)bs_particle_append, (void **)&bs_gl_append_orig))
        FX.cap = cap;
    if (k > 1 &&
        entry_patch(img, &trail, "trail_thin", TRAIL_OFFSET, TRAIL_LEN, TRAIL_HASH,
                    (void *)bs_trail_draw, (void **)&bs_gl_trail_orig))
        FX.trail_k = k;
    if (!on("BS_HALF_RATE_FX")) return;
    S.requested++;
    if (!text_matches(img, UPDATE_SITE_START, UPDATE_SITE_LEN, UPDATE_SITE_HASH) ||
        !text_matches(img, UPDATE_OFFSET, UPDATE_LEN, UPDATE_HASH)) {
        say("gl_opt half_rate_fx@0x%llx refused: game bytes differ from the verified build",
            UPDATE_SITE);
        return;
    }
    const bs_hook_status rc = bs_hook_install_call(
        &update, (void *)((uintptr_t)img->base + UPDATE_SITE), (void *)bs_particle_update,
        (void **)&bs_gl_update_orig);
    if (rc != BS_HOOK_OK) {
        say("gl_opt half_rate_fx@0x%llx NOT installed: %s", UPDATE_SITE, bs_hook_strerror(rc));
        return;
    }
    S.installed++;
    FX.half = FX.half_live = true;
    say("gl_opt half_rate_fx@0x%llx verified and installed", UPDATE_SITE);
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
    install_fx(img);
    if (on("BS_EMITTER_GUARD")) {
        static bs_hook guard;
        E.base = img->base;
        E.live = entry_patch(img, &guard, "emitter_guard", EMIT_DRAW_OFFSET,
                             EMIT_DRAW_LEN, EMIT_DRAW_HASH, (void *)emit_draw,
                             (void **)&emit_draw_orig);
    }
    /* UpdateIcons +0x1dc2940 is not throttled: besides moving icons it releases
     * those whose object died and first initialises the ones its caller just
     * added, so returning early draws stale or uninitialised icons. */
    if (env_count("BS_ICON_HZ", 1000))
        say("gl_opt icon_throttle@0x1dc2940 not installed: skipping UpdateIcons would "
            "keep dead icons and draw new ones unpositioned");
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

bool bs_gl_wants_present(void) {
    return S.cursor || S.lod_live || S.mt || FX.cap || FX.trail_k || FX.half_live;
}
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
    if (FX.cap)
        say("particle_cap(%s) cap=%u batches_drawn=%llu emitters_kept=%llu "
            "emitters_dropped=%llu", why, FX.cap,
            (unsigned long long)FX.st.batches_drawn,
            (unsigned long long)FX.st.emitters_kept,
            (unsigned long long)FX.st.emitters_dropped);
    if (FX.trail_k)
        say("trail_thin(%s) k=%u drawn=%llu thinned=%llu", why, FX.trail_k,
            (unsigned long long)FX.st.trails_drawn,
            (unsigned long long)FX.st.trails_thinned);
    if (E.live)
        say("emitter_guard(%s) draws=%llu dropped=%llu", why, (unsigned long long)E.frames,
            (unsigned long long)E.dropped);
    if (FX.half_live)
        say("half_rate_fx(%s) skipped_frames=%llu run_frames=%llu", why,
            (unsigned long long)FX.st.updates_skipped,
            (unsigned long long)FX.st.updates_run);
}
