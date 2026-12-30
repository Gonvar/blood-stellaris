/* Phase 10B: see gfx_opt.h. Offsets are from the image base. */
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arm64_hook.h"
#include "gfx_opt.h"
#include "mesh_opt.h"

#define SCAN_SITE 0x1b42014ull
#define SCAN_WORD 0xb9832528u           /* ldrsw x8, [x9, #0x324] */
#define ENSURE_SITE 0x1b3abacull
#define ENSURE_WORD 0x940000c6u
#define ENSURE_OFFSET 0x1b3aec4ull
#define SCENE_SITE 0x970344ull
#define SCENE_WORD 0x943a1c6du
#define SCENE_OFFSET 0x17f74f8ull
#define SHIP_SITE 0x1b42268ull
#define SHIP_WORD 0x97ffea55u
#define SHIP_OFFSET 0x1b3cbbcull
#define LOCATOR_OFFSET 0x2563544ull

#define CAMERA_GLOBAL 0x35f81e0ull      /* object holding the camera at +0x208 */
#define CAM_OFF 0x208
#define CAM_POS 0x180

#define SCAN_MAX_MS 100
#define ENSURE_MAX_MS 250
#define SHIP_SLOTS 16384                /* power of two */
#define SHIP_PROBES 8
#define MEMO_SLOTS 1024
#define HALF_MAX_PX 5.0f

bs_locator_fn bs_gfx_locator_orig;
bs_ensure_fn bs_gfx_ensure_orig;
bs_scene_fn bs_gfx_scene_orig;
bs_ship_fn bs_gfx_ship_orig;

static struct {
    const uint8_t *base;
    bs_gfx_log_fn log;
    unsigned requested, installed;
    bool shadow;
} G;

/* Main thread only, so plain; the locator runs on any thread. */
static struct {
    uint64_t scan_calls, scan_skips, ensure_calls, ensure_skips, half_calls, half_skips,
        half_inelig;
} C;
static struct { _Atomic uint64_t calls, hits, misses, ok, bad; } LC;

__attribute__((format(printf, 1, 2)))
static void say(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (G.log) G.log(buf);
    else fprintf(stderr, "%s\n", buf);
}

static inline uint64_t cntvct(void) { return __builtin_arm_rsr64("cntvct_el0"); }
static inline uint64_t ms_ticks(uint64_t ms) {
    return ms * __builtin_arm_rsr64("cntfrq_el0") / 1000;
}

static inline int32_t i32_at(const uint8_t *p) { int32_t v; memcpy(&v, p, 4); return v; }
static inline float f32_at(const uint8_t *p) { float v; memcpy(&v, p, 4); return v; }
static inline const uint8_t *ptr_at(const uint8_t *p) {
    const uint8_t *v;
    memcpy(&v, p, sizeof v);
    return v;
}

/* ---- U1: galaxy scan once per tick ---------------------------------------- */

static struct {
    const void *system, *list;
    int32_t count;
    bool valid;
    uint64_t tick, at;
} scan;

int32_t bs_gfx_scan_count(const void *system, const uint8_t *gs) {
    const int32_t count = i32_at(gs + 0x324);
    const void *const list = ptr_at(gs + 0x318);
    const uint64_t tick = bs_perf_sim_ticks(), now = cntvct();
    C.scan_calls++;
    if (scan.valid && scan.system == system && scan.list == list && scan.count == count &&
        scan.tick == tick && now - scan.at < ms_ticks(SCAN_MAX_MS)) {
        C.scan_skips++;
        return 0;                       /* the engine's own empty-list path */
    }
    scan.system = system;
    scan.list = list;
    scan.count = count;
    scan.tick = tick;
    scan.at = now;
    scan.valid = true;
    return count;
}

/* ---- U2: locator memo ----------------------------------------------------- */

typedef struct { const void *mesh, *names, *key; int32_t count, idx; } memo_ent;
static __thread memo_ent memo[MEMO_SLOTS];

/* libc++ std::string: long form when the signed byte at +0x17 is negative. */
static const char *string_at(const uint8_t *p) {
    return (int8_t)p[0x17] < 0 ? (const char *)ptr_at(p) : (const char *)p;
}

static void count_up(_Atomic uint64_t *c) {
    atomic_fetch_add_explicit(c, 1, memory_order_relaxed);
}

uint32_t bs_gfx_locator(uint8_t *mesh, const char *name, int32_t *bone, int32_t *loc) {
    const uint8_t *const names = ptr_at(mesh + 0xf0);
    const int32_t count = i32_at(mesh + 0xfc);
    const uint64_t h = (((uint64_t)(uintptr_t)mesh >> 4) * 0xbf58476d1ce4e5b9ull) ^
                       ((uint64_t)(uintptr_t)name * 0x9e3779b97f4a7c15ull);
    memo_ent *const e = &memo[h >> 54];
    _Static_assert(MEMO_SLOTS == 1u << 10, "slot index is h >> 54");
    count_up(&LC.calls);
    if (e->mesh == mesh && e->names == names && e->key == name && e->count == count &&
        !strcmp(string_at(names + 0x70 * (size_t)e->idx), name)) {
        count_up(&LC.hits);
        if (!G.shadow) {
            *bone = -1;
            *loc = e->idx;
            return 1;
        }
        const int32_t want = e->idx;
        const uint32_t r = bs_gfx_locator_orig(mesh, name, bone, loc);
        if (r && *bone == -1 && *loc == want) {
            count_up(&LC.ok);
        } else {
            if (!atomic_fetch_add_explicit(&LC.bad, 1, memory_order_relaxed))
                say("locator_memo shadow mismatch: '%s' memo=%d game=%d/%d r=%u", name, want,
                    *bone, *loc, r);
            e->mesh = NULL;
        }
        return r;
    }
    count_up(&LC.misses);
    const uint32_t r = bs_gfx_locator_orig(mesh, name, bone, loc);
    if (r && *loc >= 0 && *loc < count && names)
        *e = (memo_ent){ mesh, names, name, count, *loc };
    return r;
}

/* ---- ship graphics shared by U3 and U4 ------------------------------------ */

/* The current section's entity, NULL if there is none yet. */
static const uint8_t *entity_of(const uint8_t *g, int32_t *index) {
    const int32_t n = i32_at(g + 0x54);
    const uint8_t *const sections = ptr_at(g + 0x48);
    int32_t i = i32_at(g + 0x38);
    if (i > n - 1) i = n - 1;
    if (i < 0) i = 0;
    *index = i;
    return n > 0 && sections ? ptr_at(sections + (size_t)i * 0x28 + 8) : NULL;
}

static uint32_t ship_hash(uint32_t id) { return (id * 0x9e3779b1u) >> 18; }
_Static_assert(SHIP_SLOTS == 1u << 14, "ship_hash keeps 14 bits");

/* ---- U3: entity check once per tick --------------------------------------- */

typedef struct {
    const uint8_t *g, *entity;
    uint64_t tick, at;                  /* at 0 = empty */
    uint32_t id;
    int32_t idx;
} ensure_ent;
static ensure_ent ensured[SHIP_SLOTS];

/* The ship's slot, else a free one, else its home slot (evicted). */
static ensure_ent *ensure_slot(uint32_t id) {
    const uint32_t home = ship_hash(id);
    for (uint32_t k = 0; k < SHIP_PROBES; k++) {
        ensure_ent *const e = &ensured[(home + k) % SHIP_SLOTS];
        if (!e->at || e->id == id) return e;
    }
    return &ensured[home];
}

uint64_t bs_gfx_ensure(uint8_t *g, void *ship, void *fleet, uint32_t w3) {
    if (!pthread_main_np()) return bs_gfx_ensure_orig(g, ship, fleet, w3);
    C.ensure_calls++;
    int32_t i;
    const uint8_t *entity = entity_of(g, &i);
    const uint32_t id = (uint32_t)i32_at(g + 0x1c);
    const uint64_t tick = bs_perf_sim_ticks(), now = cntvct();
    ensure_ent *const e = ensure_slot(id);
    if (entity && e->at && e->id == id && e->g == g && e->idx == i && e->entity == entity &&
        e->tick == tick && !g[0xa8] && now - e->at < ms_ticks(ENSURE_MAX_MS)) {
        C.ensure_skips++;
        return 0;                       /* the only caller ignores the result */
    }
    const uint64_t r = bs_gfx_ensure_orig(g, ship, fleet, w3);
    entity = entity_of(g, &i);          /* the call may have created it */
    *e = (ensure_ent){ .g = g, .entity = entity, .tick = tick, .at = now, .id = id,
                       .idx = i };
    return r;
}

/* ---- U4: small distant ships at half rate --------------------------------- */

static struct { uint32_t frame; float prev_s0, prev_s1, last_s0, last_s1; } F;

typedef struct {
    const uint8_t *g, *entity;
    uint32_t id, first, last;           /* frames; last 0 = empty */
} seen_ent;
static seen_ent seen[SHIP_SLOTS];

uint64_t bs_gfx_scene(void *scene, float s0, float s1) {
    F.frame++;
    F.prev_s0 = F.last_s0;
    F.prev_s1 = F.last_s1;
    F.last_s0 = s0;
    F.last_s1 = s1;
    return bs_gfx_scene_orig(scene, s0, s1);
}

/* Has this ship had this entity for two frames before the current one, without
 * a gap? Records the sighting. */
static bool settled(const uint8_t *g, const uint8_t *entity, uint32_t id) {
    const uint32_t home = ship_hash(id);
    seen_ent *e = NULL;
    for (uint32_t k = 0; k < SHIP_PROBES && !e; k++) {
        seen_ent *const s = &seen[(home + k) % SHIP_SLOTS];
        /* A slot not touched for two frames is free. */
        if (s->id == id || !s->last || F.frame - s->last > 1) e = s;
    }
    if (!e) e = &seen[home];
    if (!e->last || e->id != id || e->g != g || e->entity != entity || F.frame - e->last > 1)
        *e = (seen_ent){ .g = g, .entity = entity, .id = id, .first = F.frame };
    e->last = F.frame;
    return F.frame - e->first >= 2;
}

static bool eligible(const uint8_t *g) {
    if (i32_at(g + 0x1e8) || g[0x1ec] || g[0x20] || g[0xa8] || g[0x21] || i32_at(g + 0x1b4))
        return false;
    int32_t i;
    const uint8_t *const entity = entity_of(g, &i);
    if (!entity || !settled(g, entity, (uint32_t)i32_at(g + 0x1c))) return false;
    const uint8_t *const def = ptr_at(entity);
    const uint8_t *const view = ptr_at(G.base + CAMERA_GLOBAL);
    const float px = bs_mesh_px_per_ratio();
    if (!def || !view || !(px > 0.0f)) return false;
    const float r = f32_at(g + 0x228) * f32_at(def + 0x1a0);
    if (!(r > 0.0f)) return false;
    const uint8_t *const eye = view + CAM_OFF + CAM_POS;
    const float x = f32_at(g + 0x118) - f32_at(eye), y = f32_at(g + 0x11c) - f32_at(eye + 4),
                z = f32_at(g + 0x120) - f32_at(eye + 8);
    const float d = sqrtf(x * x + y * y + z * z);
    return d > 0.0f && px * r / d < HALF_MAX_PX;
}

/* a is the scene's s1 and b its s0: the manager swaps them on the way down. */
uint32_t bs_gfx_ship(uint8_t *g, void *list, void *system, float a, float b) {
    if (!pthread_main_np()) return bs_gfx_ship_orig(g, list, system, a, b);
    C.half_calls++;
    if (!eligible(g)) {
        C.half_inelig++;
        return bs_gfx_ship_orig(g, list, system, a, b);
    }
    if (((uint32_t)i32_at(g + 0x1c) ^ F.frame) & 1) {
        C.half_skips++;
        return 1;                       /* 1 = keep this ship */
    }
    return bs_gfx_ship_orig(g, list, system, a + F.prev_s1, b + F.prev_s0);
}

/* ---- installation --------------------------------------------------------- */

typedef struct { uint64_t offset; size_t len; uint64_t hash; } fn_site;

static const fn_site MANAGER = { 0x1b41e88, 0x544, 0x67698c3493dacdfeull };
static const fn_site LOCATOR = { LOCATOR_OFFSET, 0xcc, 0xa8724deb36fec7e0ull };
static const fn_site STATE = { 0x1b3aa1c, 0x438, 0x2258212770d70b97ull };
static const fn_site ENSURE = { ENSURE_OFFSET, 0x4c0, 0xca3a928a6b9b79ddull };
static const fn_site SCENE = { SCENE_OFFSET, 0x22c, 0x4f2778fc46fa6910ull };
static const fn_site SHIP = { SHIP_OFFSET, 0x77c, 0x3bc5fe94b16d0497ull };

/* 0 = unknown (a test image): then only the hashes guard the reads. */
static uintptr_t text_lo, text_hi;

static bool readable(uint64_t offset, size_t len) {
    const uintptr_t a = (uintptr_t)G.base + offset;
    return !text_hi || (a >= text_lo && a + len <= text_hi);
}

static bool matches(const fn_site *f) {
    if (!readable(f->offset, f->len)) return false;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t k = 0; k < f->len; k++) h = (h ^ G.base[f->offset + k]) * 0x100000001b3ull;
    return h == f->hash;
}

static bool word_is(uint64_t offset, uint32_t word) {
    return readable(offset, 4) && (uint32_t)i32_at(G.base + offset) == word;
}

static void *at(uint64_t offset) { return (void *)((uintptr_t)G.base + offset); }

static bool refused(const char *name, uint64_t offset) {
    say("gfx_opt %s@0x%llx refused: game bytes differ from the verified build", name,
        (unsigned long long)offset);
    return false;
}

static bool done(const char *name, uint64_t offset, bs_hook_status rc) {
    if (rc != BS_HOOK_OK) {
        say("gfx_opt %s@0x%llx NOT installed: %s", name, (unsigned long long)offset,
            bs_hook_strerror(rc));
        return false;
    }
    say("gfx_opt %s@0x%llx verified and installed", name, (unsigned long long)offset);
    return true;
}

/* Redirect one BL, after checking its word and the callee it names. */
static bs_hook_status call_hook(bs_hook *h, uint64_t site, uint32_t word, uint64_t callee,
                                void *replacement, void **orig) {
    if (!word_is(site, word)) return BS_HOOK_E_STATE;
    bs_hook_status rc = bs_hook_install_call(h, at(site), replacement, orig);
    if (rc == BS_HOOK_OK && *orig != at(callee)) {
        bs_hook_remove(h);
        rc = BS_HOOK_E_STATE;
    }
    return rc;
}

static bool install_scan(void) {
    static bs_hook h;
    if (!matches(&MANAGER) || !word_is(SCAN_SITE, SCAN_WORD))
        return refused("scan_tick", SCAN_SITE);
    return done("scan_tick", SCAN_SITE,
                bs_hook_install_bl_insn(&h, at(SCAN_SITE), SCAN_WORD,
                                        (void *)bs_gfx_scan_thunk));
}

static bool install_locator(void) {
    static bs_hook h;
    if (!matches(&LOCATOR)) return refused("locator_memo", LOCATOR_OFFSET);
    return done("locator_memo", LOCATOR_OFFSET,
                bs_hook_install_entry(&h, at(LOCATOR_OFFSET), (void *)bs_gfx_locator,
                                      (void **)&bs_gfx_locator_orig,
                                      (uintptr_t)at(LOCATOR_OFFSET + LOCATOR.len)));
}

static bool install_ensure(void) {
    static bs_hook h;
    if (!matches(&STATE) || !matches(&ENSURE) || !word_is(ENSURE_SITE, ENSURE_WORD))
        return refused("entity_ensure", ENSURE_SITE);
    return done("entity_ensure", ENSURE_SITE,
                call_hook(&h, ENSURE_SITE, ENSURE_WORD, ENSURE_OFFSET, (void *)bs_gfx_ensure,
                          (void **)&bs_gfx_ensure_orig));
}

/* Both call sites or neither: skipping without the frame count would freeze. */
static bool install_half_rate(void) {
    static bs_hook scene, ship;
    if (!matches(&SCENE) || !matches(&SHIP) || !word_is(SCENE_SITE, SCENE_WORD) ||
        !word_is(SHIP_SITE, SHIP_WORD))
        return refused("ship_half_rate", SHIP_SITE);
    bs_hook_status rc = call_hook(&scene, SCENE_SITE, SCENE_WORD, SCENE_OFFSET,
                                  (void *)bs_gfx_scene, (void **)&bs_gfx_scene_orig);
    if (rc == BS_HOOK_OK) {
        rc = call_hook(&ship, SHIP_SITE, SHIP_WORD, SHIP_OFFSET, (void *)bs_gfx_ship,
                       (void **)&bs_gfx_ship_orig);
        if (rc != BS_HOOK_OK) bs_hook_remove(&scene);
    }
    return done("ship_half_rate", SHIP_SITE, rc);
}

static bool on(const char *name) {
    const char *v = getenv(name);
    return v && strcmp(v, "1") == 0;
}

static void want(bool wanted, bool (*install)(void)) {
    if (!wanted) return;
    G.requested++;
    G.installed += install();
}

void bs_gfx_opt_set_log(bs_gfx_log_fn log) { G.log = log; }

void bs_gfx_opt_init(const uint8_t *base) {
    bs_image_info img;
    G.base = base;
    text_lo = text_hi = 0;
    if (bs_hook_main_image(&img) && img.base == base) {
        text_lo = img.text_start;
        text_hi = img.text_end;
    }
    G.requested = G.installed = 0;
    G.shadow = on("BS_LOCATOR_MEMO_SHADOW");
    want(on("BS_GFX_SCAN_TICK"), install_scan);
    want(on("BS_LOCATOR_MEMO") || G.shadow, install_locator);
    want(on("BS_ENTITY_ENSURE_TICK"), install_ensure);
    want(on("BS_SHIP_HALF_RATE"), install_half_rate);
}

void bs_gfx_opt_counts(unsigned *requested, unsigned *installed) {
    *requested = G.requested;
    *installed = G.installed;
}

void bs_gfx_get_stats(bs_gfx_stats *out) {
    *out = (bs_gfx_stats){
        C.scan_calls, C.scan_skips, C.ensure_calls, C.ensure_skips, C.half_calls,
        C.half_skips, C.half_inelig, atomic_load(&LC.calls), atomic_load(&LC.hits),
        atomic_load(&LC.misses), atomic_load(&LC.ok), atomic_load(&LC.bad),
    };
}

void bs_gfx_opt_print_stats(const char *tag) {
    if (!G.installed) return;
    bs_gfx_stats s;
    bs_gfx_get_stats(&s);
    say("gfx_opt(%s) scan_calls=%llu scan_skips=%llu ensure_calls=%llu ensure_skips=%llu "
        "half_calls=%llu half_skips=%llu half_inelig=%llu", tag,
        (unsigned long long)s.scan_calls, (unsigned long long)s.scan_skips,
        (unsigned long long)s.ensure_calls, (unsigned long long)s.ensure_skips,
        (unsigned long long)s.half_calls, (unsigned long long)s.half_skips,
        (unsigned long long)s.half_inelig);
    say("locator_memo(%s) calls=%llu hits=%llu misses=%llu shadow_ok=%llu "
        "shadow_mismatches=%llu", tag, (unsigned long long)s.memo_calls,
        (unsigned long long)s.memo_hits, (unsigned long long)s.memo_misses,
        (unsigned long long)s.shadow_ok, (unsigned long long)s.shadow_mismatches);
}

void bs_gfx_test_reset(const uint8_t *base, int shadow) {
    G.base = base;
    G.shadow = shadow != 0;
    memset(&C, 0, sizeof C);
    atomic_store(&LC.calls, 0);
    atomic_store(&LC.hits, 0);
    atomic_store(&LC.misses, 0);
    atomic_store(&LC.ok, 0);
    atomic_store(&LC.bad, 0);
    memset(memo, 0, sizeof memo);       /* this thread's */
    memset(&scan, 0, sizeof scan);
    memset(&F, 0, sizeof F);
    memset(ensured, 0, sizeof ensured);
    memset(seen, 0, sizeof seen);
}
