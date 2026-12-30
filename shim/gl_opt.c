/*
 * Phase 3: see gl_opt.h and docs/research/re_60fps_render.md. Offsets are from the image
 * base of Stellaris v4.6.2 arm64.
 */
#include <mach/mach.h>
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
#include "gui_batch.h"
#include "mtl_prof.h"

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
    bool prof, tex_rotate, tex_live, glyph_pbo, glyph_live, msaa_live, gui_live;
    bool gui_batch, table_wrapped, table_refused;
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

/* ---- G1 (gui_batch.c) ---------------------------------------------------- */

/* Fallbacks for binaries built without gui_batch.c; its definitions win. */
#define WEAK __attribute__((weak))
WEAK int bs_gui_batch_on_vb_upload(void *vb, const void *data, uint32_t offset, uint32_t size,
                                   uint32_t stride) {
    (void)vb, (void)data, (void)offset, (void)size, (void)stride;
    return 0;
}
WEAK int bs_gui_batch_is_active(void) { return 0; }
WEAK void bs_gui_batch_begin(void *gui) { (void)gui; }
WEAK void bs_gui_batch_end(void) {}
WEAK void bs_gui_batch_set_log(void (*log)(const char *line)) { (void)log; }
WEAK void bs_gui_batch_set_draw_alias(void *fn) { (void)fn; }
WEAK uint64_t bs_gui_batch_recorded(void) { return 0; }

/* Show every chunk to the batcher; true if it will upload all of them later.
 * The chunks are contiguous from offset 0. */
static bool gui_takes_upload(bs_vb *vb, const void **datas, const int32_t *counts, int n) {
    uint32_t offset = 0;
    bool all = true, any = false;
    for (int i = 0; i < n; i++) {
        if (counts[i] <= 0) continue;
        const uint32_t size = (uint32_t)counts[i] * (uint32_t)vb->stride;
        if (!datas[i] ||
            !bs_gui_batch_on_vb_upload(vb, datas[i], offset, size, (uint32_t)vb->stride))
            all = false;
        any = true;
        offset += size;
    }
    return any && all;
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
    if (vb && vb->name && datas && counts && n > 0 && vb->stride > 0 &&
        gui_takes_upload(vb, datas, counts, n)) {
        /* With n = 0 the original only runs its state epilogue. */
        bs_gl_vbup_orig(dev, vb, datas, counts, 0);
        return;
    }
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
    bool by_type;                   /* the queue is thinned: no tail cutoff */
    uint8_t stride_log2[6][32768];  /* per queue and particle type */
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

/* Cutting the tail of a frame drops whatever is queued last, star lights
 * included, and they blink. So this is only the fallback for when the queue is
 * not thinned by type (emitter_guard off or refused). Without a present to reset
 * the count the cap would stick, hence seen_frame. */
void bs_particle_append(const void *records, int count) {
    if (!FX.by_type) {
        if (FX.cap && FX.seen_frame && FX.batches >= FX.cap) {
            FX.st.emitters_dropped++;
            return;
        }
        FX.st.emitters_kept++;
    }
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
_Static_assert(sizeof FX.stride_log2 / sizeof FX.stride_log2[0] == EMIT_QUEUES, "queues");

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

/* The first three distinct rejects, to check in the log that they are garbage
 * and not, say, an emitter subclass with its own vtable. */
static void log_reject(uintptr_t e, const uint8_t *base) {
    static uintptr_t seen[3];
    static unsigned n;
    if (n == 3) return;
    for (unsigned i = 0; i < n; i++)
        if (seen[i] == e) return;
    seen[n++] = e;
    uintptr_t word[2] = { 0, 0 };     /* vtable, instance: e may point anywhere */
    for (unsigned i = 0; i < 2; i++) {
        vm_size_t got = 0;
        vm_read_overwrite(mach_task_self(), e + i * EMIT_INSTANCE, sizeof word[i],
                          (vm_address_t)&word[i], &got);
    }
    say("emitter_guard: reject e=0x%llx vtable=0x%llx (image%+lld) inst=0x%llx",
        (unsigned long long)e, (unsigned long long)word[0],
        (long long)(word[0] - (uintptr_t)base), (unsigned long long)word[1]);
}

/* Under a cap, thin each particle type on its own: a type with few emitters
 * (coronas, star and planet lights) stays whole and a swarm keeps about `keep`.
 * An emitter is kept by its address hash against a power-of-two stride, so the
 * choice holds between frames and a larger stride keeps a subset of a smaller
 * one. The stride only moves when n leaves (keep*s/2, keep*s*3/2], so a count
 * hovering at a boundary does not blink. */
static int32_t thin_type(uintptr_t *list, int32_t n, uint8_t *stride_log2) {
    const uint32_t keep = FX.cap >= 120 ? 12 : FX.cap >= 40 ? FX.cap / 10 : 4;
    unsigned s = *stride_log2;
    while (s < 6 && 2u * (uint32_t)n > 3u * (keep << s)) s++;
    while (s > 0 && 2u * (uint32_t)n <= (keep << s)) s--;
    *stride_log2 = (uint8_t)s;
    if (!s) return n;
    int32_t kept = 0;
    for (int32_t k = 0; k < n; k++)
        if (!(((((uint64_t)list[k] >> 4) * 0x9E3779B97F4A7C15ull) >> 32) & ((1u << s) - 1)))
            list[kept++] = list[k];
    return kept ? kept : 1;           /* no type vanishes: list[0] is untouched */
}

/* Keeps the first of each pointer in a type's list: a repeat would add its glow
 * twice. Open addressing, emptied by bumping the generation. */
#define SEEN_BITS 16
static struct { uintptr_t e; uint64_t gen; } seen[1u << SEEN_BITS];
static uint64_t seen_gen, deduped;

static int32_t dedup_list(uintptr_t *list, int32_t n) {
    if (n < 2 || n > 1 << (SEEN_BITS - 1)) return n;
    seen_gen++;
    int32_t kept = 0;
    for (int32_t k = 0; k < n; k++) {
        const uintptr_t e = list[k];
        uint32_t i = (uint32_t)((((uint64_t)e >> 4) * 0x9E3779B97F4A7C15ull) >>
                                (64 - SEEN_BITS));
        while (seen[i].gen == seen_gen && seen[i].e != e)
            i = (i + 1) & ((1u << SEEN_BITS) - 1);
        if (seen[i].gen == seen_gen) continue;
        seen[i].e = e;
        seen[i].gen = seen_gen;
        list[kept++] = e;
    }
    return kept;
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
    if (FX.cap) FX.by_type = true;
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
            else
                log_reject(list[k], base);
        dropped += (uint32_t)(n - kept);
        const int32_t unique = dedup_list(list, kept);
        deduped += (uint64_t)(kept - unique);
        kept = unique;
        if (FX.cap && kept) {
            const int32_t live = kept;
            kept = thin_type(list, live, &FX.stride_log2[queue][t]);
            FX.st.emitters_kept += (uint64_t)kept;
            FX.st.emitters_dropped += (uint64_t)(live - kept);
        }
        if (kept != n) memcpy(entry + 0x1c, &kept, sizeof kept);
    }
    return dropped;
}

uint64_t bs_emitter_listed(const uint8_t *base, uint32_t queue) {
    if (queue >= EMIT_QUEUES) return 0;
    const uint8_t *used = base + EMIT_USED_OFFSET + queue * 0x18;
    const uintptr_t index = word_at((uintptr_t)used + 8);
    const uintptr_t entries = word_at((uintptr_t)base + EMIT_TYPES_OFFSET + queue * 0x18 + 8);
    int32_t n_used;
    memcpy(&n_used, used + 0x14, sizeof n_used);
    if (!index || !entries || n_used < 0 || n_used > 32767) return 0;
    uint64_t total = 0;
    for (int32_t i = 0; i < n_used; i++) {
        int16_t t;
        memcpy(&t, (const void *)(index + 2u * (unsigned)i), sizeof t);
        if (t < 0) continue;
        int32_t n;
        memcpy(&n, (const void *)(entries + 0x20u * (unsigned)t + 0x1c), sizeof n);
        if (n > 0 && n <= 1 << 20) total += (uint64_t)n;
    }
    return total;
}

/* A frame counts if its particle pass ran; [0] main-loop frames, [1] pump. */
static struct {
    bool drew;
    uint64_t queued, with, empty, frames[2], emitters[2];
} F;

/* What +0x2569d14 would draw: it skips an emitter without bit 0 of +0x68 or
 * without an instance. */
void bs_emitter_note(const uint8_t *base, uint32_t queue) {
    if (queue >= EMIT_QUEUES) return;
    F.drew = true;
    const uint8_t *used = base + EMIT_USED_OFFSET + queue * 0x18;
    const uintptr_t index = word_at((uintptr_t)used + 8);
    const uintptr_t entries = word_at((uintptr_t)base + EMIT_TYPES_OFFSET + queue * 0x18 + 8);
    int32_t n_used;
    memcpy(&n_used, used + 0x14, sizeof n_used);
    if (!index || !entries || n_used < 0 || n_used > 32767) return;
    for (int32_t i = 0; i < n_used; i++) {
        int16_t t;
        memcpy(&t, (const void *)(index + 2u * (unsigned)i), sizeof t);
        if (t < 0) continue;
        const uintptr_t entry = entries + 0x20u * (unsigned)t;
        const uintptr_t *list = (const uintptr_t *)word_at(entry + 0x10);
        int32_t n;
        memcpy(&n, (const void *)(entry + 0x1c), sizeof n);
        if (!list || n <= 0 || n > 1 << 20) continue;
        for (int32_t k = 0; k < n; k++)
            F.queued += (*(const uint8_t *)(list[k] + 0x68) & 1) &&
                        word_at(list[k] + EMIT_INSTANCE);
    }
}

void bs_emitter_frame_end(bool pump) {
    if (!F.drew) return;
    if (F.queued) F.with++;
    else F.empty++;
    F.frames[pump]++;
    F.emitters[pump] += F.queued;
    F.queued = 0;
    F.drew = false;
}

void bs_emitter_get_frames(bs_emitter_frames *out) {
    *out = (bs_emitter_frames){ F.with, F.empty, F.frames[1], F.emitters[1], F.frames[0],
                                F.emitters[0], deduped };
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
    bs_emitter_note(E.base, (uint32_t)queue);
    emit_draw_orig(ctx, camera, queue);
}

/* ---- light texture rotation (W1) ------------------------------------------
 * +0x29ea964 re-specifies the whole texture. The two light textures are still
 * in use by the previous frame's GPU work, so the driver waits for it
 * (docs/research/opus_gl_metal_deep_dive.md). Four names in turn remove the wait; the
 * engine binds by tex->name at every use. */
#define TEXUP_OFFSET 0x29ea964ull
#define TEXUP_LEN 0x90
#define TEXUP_HASH 0xb38689131879de84ull
#define GL_TEXTURE_2D_ 0x0DE1u
#define GL_TEXTURE_MAX_LEVEL_ 0x813Du
#define TEX_NAMES 4
#define TEX_SLOTS 8
#define TEX_STALE 600                       /* light updates without a use */

/* GLEW and GL entry points the patches call, from the process's OpenGL. */
static struct {
    void (*gen_textures)(int32_t, uint32_t *);
    void (*delete_textures)(int32_t, const uint32_t *);
    void (*bind_texture)(uint32_t, uint32_t);
    void (*tex_parameteri)(uint32_t, uint32_t, int32_t);
    void (*gen_buffers)(int32_t, uint32_t *);
    void (*bind_buffer)(uint32_t, uint32_t);
    void (*buffer_data)(uint32_t, intptr_t, const void *, uint32_t);
    void (*get_integerv)(uint32_t, int32_t *);
} GL;

static bool gl_resolve(void) {
    static bool ok;
    if (ok) return true;
#define SYM(field, name) *(void **)&GL.field = dlsym(RTLD_DEFAULT, name)
    SYM(gen_textures, "glGenTextures");
    SYM(delete_textures, "glDeleteTextures");
    SYM(bind_texture, "glBindTexture");
    SYM(tex_parameteri, "glTexParameteri");
    SYM(gen_buffers, "glGenBuffers");
    SYM(bind_buffer, "glBindBuffer");
    SYM(buffer_data, "glBufferData");
    SYM(get_integerv, "glGetIntegerv");
#undef SYM
    ok = GL.gen_textures && GL.delete_textures && GL.bind_texture && GL.tex_parameteri &&
         GL.gen_buffers && GL.bind_buffer && GL.buffer_data && GL.get_integerv;
    return ok;
}

typedef struct {
    const bs_tex_head *tex;
    uint32_t name[TEX_NAMES], cur, last;    /* last: the name we put in tex */
    uint64_t used;
} tex_ring;

static tex_ring g_tex[TEX_SLOTS];          /* main thread only */
static _Atomic uint64_t tex_light, tex_other, tex_rotated, tex_recreated;
bs_texup_fn bs_gl_texup_orig;

/* `last` belongs to the engine: it is bound to the texture, or already deleted
 * with it. The others are ours. */
static void tex_ring_free(tex_ring *r) {
    for (unsigned i = 0; i < TEX_NAMES; i++)
        if (r->name[i] && r->name[i] != r->last && r->name[i] != r->tex->name)
            GL.delete_textures(1, &r->name[i]);
    *r = (tex_ring){ 0 };
}

static bool tex_ring_init(tex_ring *r, const bs_tex_head *t) {
    *r = (tex_ring){ .tex = t, .last = t->name, .name = { t->name } };
    GL.gen_textures(TEX_NAMES - 1, &r->name[1]);
    for (unsigned i = 1; i < TEX_NAMES; i++) {
        if (!r->name[i]) {
            tex_ring_free(r);
            return false;
        }
        GL.bind_texture(GL_TEXTURE_2D_, r->name[i]);
        GL.tex_parameteri(GL_TEXTURE_2D_, GL_TEXTURE_MAX_LEVEL_, 0);
    }
    GL.bind_texture(GL_TEXTURE_2D_, 0);     /* as the original leaves it */
    return true;
}

static tex_ring *tex_ring_for(const bs_tex_head *t, uint64_t now) {
    tex_ring *victim = &g_tex[0];
    for (unsigned i = 0; i < TEX_SLOTS; i++) {
        tex_ring *r = &g_tex[i];
        if (r->tex == t) {
            r->used = now;
            for (unsigned k = 0; k < TEX_NAMES; k++)
                if (r->name[k] == t->name) return r;
            ADD(tex_recreated);             /* the engine made a new texture */
            tex_ring_free(r);
            if (!tex_ring_init(r, t)) return NULL;
            r->used = now;
            return r;
        }
        if (victim->tex && (!r->tex || r->used < victim->used)) victim = r;
    }
    /* Full: only a ring whose texture stopped updating (re-created scenes) goes. */
    if (victim->tex) {
        if (now - victim->used < TEX_STALE) return NULL;
        /* Its tex may be freed memory: do not read it. */
        for (unsigned i = 0; i < TEX_NAMES; i++)
            if (victim->name[i] != victim->last) GL.delete_textures(1, &victim->name[i]);
    }
    if (!tex_ring_init(victim, t)) return NULL;
    victim->used = now;
    return victim;
}

void bs_gl_tex_update(void *dev, const void *data, int w, int h, int bpp, bs_tex_head *t) {
    const bool light = (w == 64 && h == 64 && bpp == 4) || (w == 128 && h == 1 && bpp == 16);
    const bool main = pthread_main_np();
    if (light) ADD(tex_light);
    else ADD(tex_other);
    if (S.tex_rotate && main && light && t && t->name && gl_resolve()) {
        tex_ring *r = tex_ring_for(t, LOAD(tex_light));
        if (r) {
            r->cur = (r->cur + 1) % TEX_NAMES;
            t->name = r->last = r->name[r->cur];
            t->sampler_id = 0;              /* the engine re-applies filter and wrap */
            ADD(tex_rotated);
        }
    }
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    bs_gl_texup_orig(dev, data, w, h, bpp, t);
    if (main) bs_prof_tex(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
}

void bs_gl_tex_config(bool rotate) {
    memset(g_tex, 0, sizeof g_tex);
    S.tex_rotate = rotate;
}

void bs_gl_tex_get_stats(bs_tex_stats *o) {
    *o = (bs_tex_stats){ LOAD(tex_light), LOAD(tex_other), LOAD(tex_rotated),
                         LOAD(tex_recreated) };
}

/* ---- glyph atlas upload through a PBO (W3) --------------------------------
 * +0x29eaa34(dev, data, x0, x1, y1, y0, _, tex) is glTexSubImage2D of
 * (x0, y0, x1-x0, y1-y0) with unpack alignment 1; bytes per pixel at tex+0x34. */
#define GLYPH_OFFSET 0x29eaa34ull
#define GLYPH_LEN 0xa0
#define GLYPH_HASH 0xe4a730e62dde12eaull
#define TEX_BPP 0x34
#define GL_PIXEL_UNPACK_BUFFER_ 0x88ECu

static _Atomic uint64_t glyph_calls, glyph_used, glyph_fallbacks, glyph_bytes, glyph_ns;
static uint32_t glyph_buffer;
bs_glyph_fn bs_gl_glyph_orig;

static intptr_t glyph_size(const void *data, int x0, int x1, int y1, int y0, const void *tex) {
    if (!data || !tex) return 0;
    const int64_t w = (int64_t)x1 - x0, h = (int64_t)y1 - y0;
    uint32_t bpp;
    memcpy(&bpp, (const uint8_t *)tex + TEX_BPP, sizeof bpp);
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || !bpp || bpp > 16) return 0;
    return (intptr_t)(w * h * bpp);
}

/* The size above assumes tightly packed rows, which is what the engine passes. */
static bool unpack_is_default(void) {
    int32_t row = 0, rows = 0, pixels = 0;
    GL.get_integerv(0x0CF2, &row);          /* GL_UNPACK_ROW_LENGTH */
    GL.get_integerv(0x0CF3, &rows);         /* GL_UNPACK_SKIP_ROWS */
    GL.get_integerv(0x0CF4, &pixels);       /* GL_UNPACK_SKIP_PIXELS */
    return !row && !rows && !pixels;
}

void bs_gl_glyph_update(void *dev, const void *data, int x0, int x1, int y1, int y0,
                        int unused, void *tex) {
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    ADD(glyph_calls);
    bool bound = false;
    if (S.glyph_pbo) {
        const intptr_t bytes = glyph_size(data, x0, x1, y1, y0, tex);
        if (bytes && pthread_main_np() && gl_resolve() && unpack_is_default()) {
            if (!glyph_buffer) GL.gen_buffers(1, &glyph_buffer);
            if (glyph_buffer) {
                GL.bind_buffer(GL_PIXEL_UNPACK_BUFFER_, glyph_buffer);
                GL.buffer_data(GL_PIXEL_UNPACK_BUFFER_, bytes, data, GL_STREAM_DRAW);
                bound = true;
                ADD(glyph_used);
                atomic_fetch_add_explicit(&glyph_bytes, (uint64_t)bytes, memory_order_relaxed);
            }
        }
        if (!bound) ADD(glyph_fallbacks);
    }
    bs_gl_glyph_orig(dev, bound ? NULL : data, x0, x1, y1, y0, unused, tex);
    if (bound) GL.bind_buffer(GL_PIXEL_UNPACK_BUFFER_, 0);
    atomic_fetch_add_explicit(&glyph_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0,
                              memory_order_relaxed);
}

void bs_gl_glyph_config(bool pbo) { S.glyph_pbo = pbo; }

void bs_gl_glyph_get_stats(bs_glyph_stats *o) {
    *o = (bs_glyph_stats){ LOAD(glyph_calls), LOAD(glyph_used), LOAD(glyph_fallbacks),
                           LOAD(glyph_bytes) };
}

/* ---- window back buffer without MSAA (W4) ---------------------------------
 * +0x24834ec sets the SDL GL attributes; its two calls for attributes 13 and 14
 * (MULTISAMPLEBUFFERS, MULTISAMPLESAMPLES) get 0. The 3D scene has its own
 * multisampled target. */
#define ATTR_FN_OFFSET 0x24834ecull
#define ATTR_FN_LEN 0x2b0
#define ATTR_FN_HASH 0x173df0088a356887ull
#define ATTR_SITE_BUFFERS 0x2483608ull
#define ATTR_SITE_SAMPLES 0x2483614ull

static _Atomic uint64_t msaa_calls, msaa_zeroed;
bs_sdl_attr_fn bs_gl_sdl_attr_orig;

int bs_gl_sdl_attr(int attr, int value) {
    ADD(msaa_calls);
    if ((attr == 13 || attr == 14) && value) {
        value = 0;
        ADD(msaa_zeroed);
    }
    return bs_gl_sdl_attr_orig(attr, value);
}

/* ---- GUI list bracket and draw counter ------------------------------------
 * The call of +0x287d1bc at +0x287d560 draws one GUI list. It is hooked once,
 * for the G1 batcher (BS_GUI_BATCH) and the W5 counter (BS_MTL_PROFILE).
 * The engine draws through its device table: [+0x35d2a68] arrays and
 * [+0x35d2a70] elements. Counted while the GUI renderer +0x287d430 (called at
 * +0x2531b04) runs, and separately under +0x287d1bc. The table is wrapped at
 * the first list: renderer init +0x29cd1c8 fills it after the constructor. */
#define GUI_PASS_SITE 0x2531b04ull
#define GUI_PASS_CALLER 0x2531aecull
#define GUI_PASS_CALLER_LEN 0x84
#define GUI_PASS_CALLER_HASH 0x9dc0467943d141a7ull
#define GUI_PASS_OFFSET 0x287d430ull
#define GUI_PASS_LEN 0x178
#define GUI_PASS_HASH 0x7959fdb4f96e2509ull
#define GUI_LIST_SITE 0x287d560ull
#define GUI_LIST_OFFSET 0x287d1bcull
#define GUI_LIST_LEN 0x274
#define GUI_LIST_HASH 0xd562f35923020233ull
#define DRAW_ARRAYS_SLOT 0x35d2a68ull
#define DRAW_ARRAYS_OFFSET 0x29e7938ull
#define DRAW_ELEMENTS_SLOT 0x35d2a70ull
#define DRAW_ELEMENTS_OFFSET 0x29e806cull

/* Eight registers pass through untouched and the call is a tail call. */
typedef uint64_t (*draw_fn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t);
static draw_fn draw_orig[2];
static unsigned gui_in_pass, gui_in_list;
static uint64_t gui_draws, gui_pass_draws;

#define DRAW_COUNTER(name, i)                                                        \
    static uint64_t name(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, \
                         uint64_t f, uint64_t g, uint64_t h) {                       \
        gui_pass_draws += gui_in_pass;                                               \
        gui_draws += gui_in_list;                                                    \
        return draw_orig[i](a, b, c, d, e, f, g, h);                                 \
    }
DRAW_COUNTER(count_arrays, 0)
DRAW_COUNTER(count_elements, 1)

static void (*gui_pass_orig)(void *);
static void (*gui_list_orig)(void *, void *);

static void gui_pass(void *gui) {
    gui_in_pass = pthread_main_np() != 0;
    gui_pass_orig(gui);
    gui_in_pass = 0;
}

static const uint8_t *gui_base;

static void wrap_draw_table(void) {
    static const uint64_t slot[2] = { DRAW_ARRAYS_SLOT, DRAW_ELEMENTS_SLOT };
    static const uint64_t fn[2] = { DRAW_ARRAYS_OFFSET, DRAW_ELEMENTS_OFFSET };
    const draw_fn counter[2] = { count_arrays, count_elements };
    for (int i = 0; i < 2; i++) {
        draw_fn *at = (draw_fn *)(uintptr_t)(gui_base + slot[i]);
        const draw_fn now = *at;
        if (now == counter[i]) continue;
        if ((uintptr_t)now != (uintptr_t)gui_base + fn[i]) {
            if (!S.table_refused)
                say("gl_opt gui_counter draw table +0x%llx holds another function, not wrapped",
                    (unsigned long long)slot[i]);
            S.table_refused = true;
            continue;
        }
        draw_orig[i] = now;
        *at = counter[i];
        if (!S.table_wrapped)
            say("gl_opt gui_counter draw table +0x%llx/+0x%llx wrapped", DRAW_ARRAYS_SLOT,
                DRAW_ELEMENTS_SLOT);
        S.table_wrapped = true;
    }
}

static void gui_list(void *gui, void *list) {
    if (!pthread_main_np()) {
        gui_list_orig(gui, list);
        return;
    }
    if (S.gui_live) wrap_draw_table();
    /* Without the upload hook the batcher's vertex copies would go stale. */
    const bool batch = S.gui_batch && S.vbup_live && bs_gui_batch_is_active();
    const unsigned was = gui_in_list;
    gui_in_list = 1;
    if (batch) {
        /* Recorded draws never reach the table; count them here. */
        const uint64_t before = bs_gui_batch_recorded();
        bs_gui_batch_begin(gui);
        gui_list_orig(gui, list);
        bs_gui_batch_end();
        const uint64_t n = bs_gui_batch_recorded() - before;
        gui_draws += n;
        if (gui_in_pass) gui_pass_draws += n;
    } else {
        gui_list_orig(gui, list);
    }
    gui_in_list = was;
}

/* ---- frame statistics ----------------------------------------------------- */

bool bs_gl_times_present(void) { return S.prof || S.tex_live; }

void bs_gl_present_sample(uint64_t present_ns, bool tick) {
    bs_prof_frame(clock_gettime_nsec_np(CLOCK_UPTIME_RAW), present_ns, tick, gui_draws,
                  gui_pass_draws);
}

void bs_gl_reset_stats(void) { bs_prof_reset(); }

static void log_phase9(const char *why) {
    bs_prof_summary p;
    bs_prof_summarize(&p);
    if (S.tex_live) {
        bs_tex_stats t;
        bs_gl_tex_get_stats(&t);
        say("tex_rotate(%s) mode=%s light_calls=%llu other_calls=%llu rotated=%llu "
            "recreations=%llu notick_p50_ms=%.3f tick_p50_ms=%.3f total_ms=%.1f", why,
            S.tex_rotate ? "rotate" : "time_only", (unsigned long long)t.light_calls,
            (unsigned long long)t.other_calls, (unsigned long long)t.rotated,
            (unsigned long long)t.recreations, p.tex_notick_p50_ms, p.tex_tick_p50_ms,
            p.tex_total_ms);
    }
    if (S.glyph_live)
        say("glyph_pbo(%s) calls=%llu pbo_used=%llu fallbacks=%llu bytes=%llu total_ms=%.3f",
            why, (unsigned long long)LOAD(glyph_calls), (unsigned long long)LOAD(glyph_used),
            (unsigned long long)LOAD(glyph_fallbacks), (unsigned long long)LOAD(glyph_bytes),
            (double)LOAD(glyph_ns) / 1e6);
    if (S.msaa_live)
        say("backbuffer_msaa(%s) calls=%llu zeroed=%llu", why,
            (unsigned long long)LOAD(msaa_calls), (unsigned long long)LOAD(msaa_zeroed));
    if (S.prof) {
        const double n = p.frames ? (double)p.frames : 1;
        say("mtl_prof(%s) frames=%llu gpu_busy_ms=%.2f gpu_util=%.1f%% commits_pf=%.1f "
            "passes_pf=%.1f present_p50_ms=%.2f present_p95_ms=%.2f tex_notick_p50_ms=%.3f "
            "tex_tick_p50_ms=%.3f tex_total_ms=%.1f gui_draws_pf=%.1f gui_pass_draws_pf=%.1f "
            "present_avg_ms=%.2f tex_notick_avg_ms=%.3f tex_calls=%llu", why,
            (unsigned long long)p.frames, p.gpu_busy_ms / n,
            p.wall_ms > 0 ? 100 * p.gpu_busy_ms / p.wall_ms : 0, (double)p.commits / n,
            (double)p.passes / n, p.present_p50_ms, p.present_p95_ms, p.tex_notick_p50_ms,
            p.tex_tick_p50_ms, p.tex_total_ms, (double)p.gui_draws / n,
            (double)p.gui_pass_draws / n, p.present_avg_ms, p.tex_notick_avg_ms,
            (unsigned long long)p.tex_calls);
    }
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

/* Hook one BL, after checking that it still calls `target`. */
static bool call_patch(const bs_image_info *img, bs_hook *h, const char *name,
                       uint64_t site, uint64_t target, void *replacement, void **orig) {
    const bs_hook_status rc = bs_hook_install_call(
        h, (void *)((uintptr_t)img->base + site), replacement, orig);
    if (rc == BS_HOOK_OK && *orig != (const void *)(img->base + target)) {
        bs_hook_remove(h);
        say("gl_opt %s@0x%llx refused: unexpected callee", name, (unsigned long long)site);
        return false;
    }
    if (rc != BS_HOOK_OK) {
        say("gl_opt %s@0x%llx NOT installed: %s", name, (unsigned long long)site,
            bs_hook_strerror(rc));
        return false;
    }
    S.installed++;
    say("gl_opt %s@0x%llx verified and installed", name, (unsigned long long)site);
    return true;
}

/* Runs from the shim's constructor: before the window is created. */
static void install_backbuffer(const bs_image_info *img) {
    static bs_hook buffers, samples;
    /* BL +0x261a5c4 */
    static const uint8_t BL_BUFFERS[4] = { 0xef, 0x5b, 0x06, 0x94 };
    static const uint8_t BL_SAMPLES[4] = { 0xec, 0x5b, 0x06, 0x94 };
    S.requested += 2;
    if (!text_matches(img, ATTR_FN_OFFSET, ATTR_FN_LEN, ATTR_FN_HASH) ||
        memcmp(img->base + ATTR_SITE_BUFFERS, BL_BUFFERS, 4) ||
        memcmp(img->base + ATTR_SITE_SAMPLES, BL_SAMPLES, 4)) {
        say("gl_opt backbuffer_msaa@0x%llx refused: game bytes differ from the verified build",
            ATTR_FN_OFFSET);
        return;
    }
    const uint64_t attr = 0x261a5c4ull;
    const bool a = call_patch(img, &buffers, "backbuffer_msaa_buffers", ATTR_SITE_BUFFERS,
                              attr, (void *)bs_gl_sdl_attr, (void **)&bs_gl_sdl_attr_orig);
    const bool b = a && call_patch(img, &samples, "backbuffer_msaa_samples", ATTR_SITE_SAMPLES,
                                   attr, (void *)bs_gl_sdl_attr,
                                   (void **)&bs_gl_sdl_attr_orig);
    S.msaa_live = a && b;
}

/* One hook on +0x287d560 for both users; the profiler adds the pass hook and
 * arms the table wrap. */
static void install_gui(const bs_image_info *img) {
    static bs_hook pass, list;
    /* BL +0x287d1bc (word 0x97ffff17) */
    static const uint8_t BL_LIST[4] = { 0x17, 0xff, 0xff, 0x97 };
    S.requested += S.prof ? 3 : 1;
    if (!text_matches(img, GUI_LIST_OFFSET, GUI_LIST_LEN, GUI_LIST_HASH) ||
        memcmp(img->base + GUI_LIST_SITE, BL_LIST, sizeof BL_LIST) ||
        (S.prof &&
         (!text_matches(img, GUI_PASS_CALLER, GUI_PASS_CALLER_LEN, GUI_PASS_CALLER_HASH) ||
          !text_matches(img, GUI_PASS_OFFSET, GUI_PASS_LEN, GUI_PASS_HASH)))) {
        say("gl_opt gui_list@0x%llx refused: game bytes differ from the verified build",
            GUI_LIST_OFFSET);
        return;
    }
    gui_base = img->base;
    bs_gui_batch_set_draw_alias((void *)count_arrays);
    if (!call_patch(img, &list, "gui_list", GUI_LIST_SITE, GUI_LIST_OFFSET, (void *)gui_list,
                    (void **)&gui_list_orig) ||
        !S.prof ||
        !call_patch(img, &pass, "gui_counter_pass", GUI_PASS_SITE, GUI_PASS_OFFSET,
                    (void *)gui_pass, (void **)&gui_pass_orig))
        return;
    S.installed++;
    S.gui_live = true;
    say("gl_opt gui_counter armed: wraps the draw table at the first GUI list");
}

static void install_phase9(const bs_image_info *img) {
    static bs_hook texup, glyph;
    S.prof = on("BS_MTL_PROFILE");
    S.tex_rotate = on("BS_TEX_ROTATE");
    S.glyph_pbo = on("BS_GLYPH_PBO");
    const char *msaa = getenv("BS_BACKBUFFER_MSAA");
    if (msaa && strcmp(msaa, "0") == 0) install_backbuffer(img);
    if (S.prof) {
        const char *why = "";
        if (bs_prof_gpu_install(&why)) say("mtl_prof: Metal command buffers hooked");
        else say("mtl_prof: no GPU times (%s)", why);
    }
    /* Also without rotation when profiling, to time the stock upload. */
    if (S.tex_rotate || S.prof)
        S.tex_live = entry_patch(img, &texup, "tex_update", TEXUP_OFFSET, TEXUP_LEN, TEXUP_HASH,
                                 (void *)bs_gl_tex_update, (void **)&bs_gl_texup_orig);
    if (S.glyph_pbo || S.prof)
        S.glyph_live = entry_patch(img, &glyph, "glyph_update", GLYPH_OFFSET, GLYPH_LEN,
                                   GLYPH_HASH, (void *)bs_gl_glyph_update,
                                   (void **)&bs_gl_glyph_orig);
    if (S.prof || S.gui_batch) install_gui(img);
}

void bs_gl_setup(const bs_image_info *img, bs_gl_log_fn log) {
    S.log = log;
    bs_gl_vbup_config(img->base, on("BS_GL_ORPHAN"), on("BS_GL_ORPHAN_ALL"),
                      on("BS_GL_VBO_RING"));
    S.cursor = on("BS_CURSOR_DEDUP");
    S.lod = on("BS_ADAPTIVE_LOD");
    S.single = on("BS_GL_SINGLE_DATA");
    S.mt = on("BS_GL_MT");
    S.gui_batch = on("BS_GUI_BATCH");
    bs_gui_batch_set_log(log);
    /* The batcher mirrors vertex uploads through the same hook. */
    if (S.orphan || S.ring || S.gui_batch) install_vbup(img);
    if (S.lod) install_lod(img);
    install_fx(img);
    install_phase9(img);
    /* A cap thins through this hook, so it comes along unless set to 0. */
    const char *guard_env = getenv("BS_EMITTER_GUARD");
    if (guard_env && *guard_env ? on("BS_EMITTER_GUARD") : FX.cap != 0) {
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
    return S.cursor || S.lod_live || S.mt || FX.cap || FX.trail_k || FX.half_live ||
           E.live || bs_gl_times_present();
}
bool bs_gl_wants_render(void) { return S.lod_live; }

void bs_gl_log_stats(const char *why) {
    log_phase9(why);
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
        say("particle_cap(%s) cap=%u mode=%s batches_drawn=%llu emitters_kept=%llu "
            "emitters_dropped=%llu", why, FX.cap, FX.by_type ? "per_type" : "tail_cut",
            (unsigned long long)FX.st.batches_drawn,
            (unsigned long long)FX.st.emitters_kept,
            (unsigned long long)FX.st.emitters_dropped);
    if (FX.trail_k)
        say("trail_thin(%s) k=%u drawn=%llu thinned=%llu", why, FX.trail_k,
            (unsigned long long)FX.st.trails_drawn,
            (unsigned long long)FX.st.trails_thinned);
    if (E.live) {
        bs_emitter_frames f;
        bs_emitter_get_frames(&f);
        say("emitter_guard(%s) draws=%llu dropped=%llu deduped=%llu frames_with_particles=%llu "
            "empty_render_frames=%llu pump_frames=%llu pump_emitters_avg=%.1f "
            "main_frames=%llu main_emitters_avg=%.1f", why, (unsigned long long)E.frames,
            (unsigned long long)E.dropped, (unsigned long long)f.deduped,
            (unsigned long long)f.frames_with_particles,
            (unsigned long long)f.empty_render_frames, (unsigned long long)f.pump_frames,
            f.pump_frames ? (double)f.pump_emitters / (double)f.pump_frames : 0,
            (unsigned long long)f.main_frames,
            f.main_frames ? (double)f.main_emitters / (double)f.main_frames : 0);
    }
    if (FX.half_live)
        say("half_rate_fx(%s) skipped_frames=%llu run_frames=%llu", why,
            (unsigned long long)FX.st.updates_skipped,
            (unsigned long long)FX.st.updates_run);
}
