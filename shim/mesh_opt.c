/*
 * Phase 4A: see mesh_opt.h. Offsets are from the image base of Stellaris v4.6.2
 * arm64, read from disassembly:
 *
 *   record   +0 int32 level, +8 object*, +0x10 float[16] world matrix
 *   object   +0x60 resource*, +0x70 animation*, +0x78 pass flag byte
 *   resource +0x80 float[3] bounding sphere centre, +0x8c radius, as used by
 *            the virtual GetBoundingSphere +0x2558710 (vtable slot 0x60);
 *            slot 0x78 of the same vtable is the queue producer +0x25588e4
 *   camera   +0x80 float[16] view-projection, +0x180 float[3] position
 *            (+0x2533970 copies both into the shader constants)
 *   gfx      +0x94 float width, +0x98 float height (+0x2533b34)
 */
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mesh_opt.h"

#define CALL_OFFSET 0x25319a8ull
#define CALL_WORD 0x94009e76u
#define CONSUMER_OFFSET 0x2559380ull
#define QUEUE_OFFSET 0x35c68a0ull          /* opaque, layer 1 */
#define SPHERE_OFFSET 0x2558710ull
#define PRODUCER_OFFSET 0x25588e4ull

#define OBJ_RESOURCE 0x60
#define OBJ_ANIM 0x70
#define OBJ_FLAGS 0x78
#define RES_SPHERE 0x80
#define VT_SPHERE 0x60
#define VT_QUEUE 0x78
#define CAM_VIEWPROJ 0x80
#define CAM_POS 0x180
#define GFX_HEIGHT 0x98

#define SORT_MIN 32
#define ANIM_MARGIN 1.5f        /* the bind-pose sphere of an animated model */
#define SLOTS 32768             /* 2 * BS_MESH_MAX_RECS */
#define TOP_SLOTS 512
#define PX_BINS 6
#define PX_UNKNOWN INFINITY

static const float PX_EDGES[PX_BINS - 1] = { 1.0f, 2.5f, 5.0f, 10.0f, 25.0f };

static struct {
    bs_mesh_cfg cfg;
    bs_mesh_log_fn log;
    const uint8_t *base;
    unsigned requested, installed;
    bool live, busy;
    bs_mesh_stats s;
    uint64_t prep_ticks, prep_max;
    uint64_t px_hist[PX_BINS];
} M;

/* All preallocated: nothing is allocated on the render path. */
static struct { uintptr_t res; uint32_t key, stamp, id; } slots[SLOTS];
static uint32_t stamp;
static uint32_t gid_of[BS_MESH_MAX_RECS], group_n[BS_MESH_MAX_RECS];
static float px_of[BS_MESH_MAX_RECS], radius_of[BS_MESH_MAX_RECS], px_tmp[BS_MESH_MAX_RECS];
static uint8_t keep[BS_MESH_MAX_RECS];
static bs_mesh_rec scratch[BS_MESH_MAX_RECS];
static struct { uintptr_t res; uint64_t recs; float radius; } top[TOP_SLOTS];

static inline uint64_t cntvct(void) { return __builtin_arm_rsr64("cntvct_el0"); }

__attribute__((format(printf, 1, 2)))
static void say(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (M.log) M.log(buf);
}

/* A user-space heap or image pointer, aligned. */
static inline bool plausible(uintptr_t p) {
    return p >= 0x100000000ull && p < 0x800000000000ull && !(p & 7);
}

static inline uintptr_t ptr_at(uintptr_t a) {
    uintptr_t p;
    memcpy(&p, (const void *)a, sizeof p);
    return p;
}

typedef struct { float vp[16], pos[3], height, proj; } camera;

/* Refuses anything that does not look like a perspective view-projection with
 * the eye where +0x180 says it is. */
static bool read_camera(const void *cam, const void *gfx, camera *c) {
    if (!plausible((uintptr_t)cam) || !plausible((uintptr_t)gfx)) return false;
    memcpy(c->vp, (const uint8_t *)cam + CAM_VIEWPROJ, sizeof c->vp);
    memcpy(c->pos, (const uint8_t *)cam + CAM_POS, sizeof c->pos);
    memcpy(&c->height, (const uint8_t *)gfx + GFX_HEIGHT, sizeof c->height);
    const float *m = c->vp;
    const float forward = sqrtf(m[3] * m[3] + m[7] * m[7] + m[11] * m[11]);
    c->proj = sqrtf(m[1] * m[1] + m[5] * m[5] + m[9] * m[9]);
    const float eye_w = m[3] * c->pos[0] + m[7] * c->pos[1] + m[11] * c->pos[2] + m[15];
    const float dist = fabsf(c->pos[0]) + fabsf(c->pos[1]) + fabsf(c->pos[2]);
    return forward > 0.99f && forward < 1.01f && c->proj > 0.2f && c->proj < 50.0f &&
           fabsf(eye_w) <= 1.0f + 0.01f * dist && c->height >= 100.0f &&
           c->height <= 10000.0f;
}

static float column_sq(const float *col) {
    return col[0] * col[0] + col[1] * col[1] + col[2] * col[2];
}

/* The engine's own world bounding sphere. False = unknown object: keep it. */
static bool world_sphere(const bs_mesh_rec *r, float centre[3], float *radius) {
    const uintptr_t obj = (uintptr_t)r->object;
    if (!plausible(obj)) return false;
    const uintptr_t vt = ptr_at(obj);
    if (!plausible(vt) || vt < M.cfg.image_lo || vt + VT_QUEUE + 8 > M.cfg.image_hi ||
        ptr_at(vt + VT_SPHERE) != M.cfg.sphere_fn || ptr_at(vt + VT_QUEUE) != M.cfg.queue_fn)
        return false;
    const uintptr_t res = ptr_at(obj + OBJ_RESOURCE);
    if (!plausible(res)) return false;
    float s[4];
    memcpy(s, (const void *)(res + RES_SPHERE), sizeof s);
    const float *m = r->m;
    const float scale = sqrtf(fmaxf(column_sq(m), fmaxf(column_sq(m + 4), column_sq(m + 8))));
    float rad = s[3] * scale;
    if (ptr_at(obj + OBJ_ANIM)) rad *= ANIM_MARGIN;
    for (int i = 0; i < 3; i++)
        centre[i] = m[i] * s[0] + m[4 + i] * s[1] + m[8 + i] * s[2] + m[12 + i];
    if (!(s[3] > 0.0f) || !(rad > 0.0f) || !(rad < 1e7f) ||
        !isfinite(centre[0] + centre[1] + centre[2]))
        return false;
    *radius = rad;
    return true;
}

/* Projected diameter in pixels; unknown and near-plane objects are "huge". */
static float projected_px(const camera *c, const bs_mesh_rec *r, float *radius) {
    float p[3], rad;
    *radius = 0.0f;
    if (!world_sphere(r, p, &rad)) return PX_UNKNOWN;
    *radius = rad;
    const float *m = c->vp;
    const float w = m[3] * p[0] + m[7] * p[1] + m[11] * p[2] + m[15];
    if (!(w > rad)) return PX_UNKNOWN;
    return rad * c->proj * c->height / w;
}

/* Find or insert; true if the key is new in this frame. */
static bool slot_for(uintptr_t res, uint32_t key, uint32_t new_id, uint32_t *id) {
    uint64_t h = (uint64_t)(res >> 3) * 0x9e3779b97f4a7c15ull + key * 0xbf58476d1ce4e5b9ull;
    for (uint32_t i = (uint32_t)(h >> 40);; i++) {
        i &= SLOTS - 1;
        if (slots[i].stamp != stamp) {
            slots[i].stamp = stamp;
            slots[i].res = res;
            slots[i].key = key;
            slots[i].id = *id = new_id;
            return true;
        }
        if (slots[i].res == res && slots[i].key == key) {
            *id = slots[i].id;
            return false;
        }
    }
}

static void top_add(uintptr_t res, uint32_t n, float radius) {
    const uint32_t start = (uint32_t)((uint64_t)(res >> 3) * 0x9e3779b97f4a7c15ull >> 40);
    for (uint32_t k = 0; k < 16; k++) {
        const uint32_t i = (start + k) % TOP_SLOTS;
        if (top[i].res && top[i].res != res) continue;
        top[i].res = res;
        top[i].recs += n;
        if (radius > 0.0f) top[i].radius = radius;
        return;
    }
}

static int by_px_desc(const void *a, const void *b) {
    const float x = *(const float *)a, y = *(const float *)b;
    return x < y ? 1 : x > y ? -1 : 0;
}

/* Keep the `cap` largest of the kept records; returns how many were dropped. */
static uint32_t cap_draws(uint32_t n, uint32_t kept, uint32_t cap) {
    if (kept <= cap) return 0;
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++)
        if (keep[i]) px_tmp[k++] = px_of[i];
    qsort(px_tmp, k, sizeof *px_tmp, by_px_desc);
    const float edge = px_tmp[cap - 1];
    uint32_t room = 0;
    for (uint32_t i = 0; i < cap; i++) room += px_tmp[i] == edge;
    uint32_t dropped = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!keep[i] || px_of[i] > edge) continue;
        if (px_of[i] == edge && room) { room--; continue; }
        keep[i] = 0;
        dropped++;
    }
    return dropped;
}

/* Fill scratch[] from recs[0..n); returns the number of records to submit, or
 * -1 to leave the queue as it is. */
static int32_t prepare(const bs_mesh_rec *recs, uint32_t n, const void *cam,
                       const void *gfx) {
    if (!++stamp) {
        memset(slots, 0, sizeof slots);
        stamp = 1;
    }
    uint32_t groups = 0, runs_in = 0, prev = UINT32_MAX, distinct = 0;
    static uintptr_t group_res[BS_MESH_MAX_RECS];
    static uint32_t group_first[BS_MESH_MAX_RECS];
    for (uint32_t i = 0; i < n; i++) {
        const uintptr_t obj = (uintptr_t)recs[i].object;
        uintptr_t res = 0;
        uint8_t flags = 0;
        if (plausible(obj)) {
            res = ptr_at(obj + OBJ_RESOURCE);
            flags = *(const uint8_t *)(obj + OBJ_FLAGS);
        }
        uint32_t id;
        if (slot_for(res, ((uint32_t)recs[i].level << 8) | flags, groups, &id)) {
            group_res[id] = res;
            group_first[id] = i;
            group_n[id] = 0;
            groups++;
            uint32_t unused;
            distinct += slot_for(res, UINT32_MAX, 0, &unused);
        }
        gid_of[i] = id;
        group_n[id]++;
        runs_in += id != prev;
        prev = id;
        keep[i] = 1;
    }

    camera c;
    const bool lod = M.cfg.lod && n > M.cfg.lod_min;
    const bool capping = M.cfg.max_draws && n > M.cfg.max_draws;
    bool measured = false;
    if (M.cfg.census || lod || capping) {
        measured = read_camera(cam, gfx, &c);
        if (!measured) M.s.cam_rejected++;
    }
    uint32_t kept = n;
    if (measured) {
        for (uint32_t i = 0; i < n; i++) {
            px_of[i] = projected_px(&c, &recs[i], &radius_of[i]);
            if (radius_of[i] == 0.0f) { M.s.unknown++; continue; }
            unsigned bin = 0;
            while (bin < PX_BINS - 1 && px_of[i] >= PX_EDGES[bin]) bin++;
            M.px_hist[bin]++;
            if (lod && px_of[i] < M.cfg.lod_px &&
                !(M.cfg.lod_max_r > 0.0f && radius_of[i] > M.cfg.lod_max_r)) {
                keep[i] = 0;
                kept--;
                M.s.lod_culled++;
            }
        }
        if (capping) {
            const uint32_t d = cap_draws(n, kept, M.cfg.max_draws);
            kept -= d;
            M.s.capped += d;
        }
    }
    for (uint32_t g = 0; g < groups; g++)
        if (group_res[g])
            top_add(group_res[g], group_n[g], measured ? radius_of[group_first[g]] : 0.0f);

    M.s.distinct_res += distinct;
    M.s.groups += groups;
    M.s.runs_in += runs_in;

    const bool sort = M.cfg.sort && n >= SORT_MIN && runs_in > groups;
    if (!sort && kept == n) {
        M.s.runs_out += runs_in;
        return -1;
    }
    if (sort) {
        /* Counting sort: groups in first-appearance order, stable inside. */
        static uint32_t at[BS_MESH_MAX_RECS];
        memset(group_n, 0, groups * sizeof *group_n);
        for (uint32_t i = 0; i < n; i++) group_n[gid_of[i]] += keep[i];
        uint32_t sum = 0;
        for (uint32_t g = 0; g < groups; g++) {
            at[g] = sum;
            sum += group_n[g];
            M.s.runs_out += group_n[g] != 0;
        }
        for (uint32_t i = 0; i < n; i++)
            if (keep[i]) scratch[at[gid_of[i]]++] = recs[i];
        M.s.grouped_frames++;
    } else {
        uint32_t k = 0;
        prev = UINT32_MAX;
        for (uint32_t i = 0; i < n; i++) {
            if (!keep[i]) continue;
            scratch[k++] = recs[i];
            M.s.runs_out += gid_of[i] != prev;
            prev = gid_of[i];
        }
    }
    return (int32_t)kept;
}

uint64_t bs_mesh_run(bs_mesh_queue *q, bs_mesh_render_fn orig, void *gfx,
                     const void *cam, uint64_t layer, uint64_t w3, uint64_t w4) {
    if ((uint32_t)layer != 1 || (uint32_t)w3 || (uint32_t)w4 || M.busy ||
        !pthread_main_np())
        return orig(gfx, cam, layer, w3, w4);
    bs_mesh_rec *const recs = q->recs;
    const int32_t n = q->count;
    if (n <= 0 || !recs || n > BS_MESH_MAX_RECS) {
        M.s.overflow += n > BS_MESH_MAX_RECS;
        return orig(gfx, cam, layer, w3, w4);
    }
    const uint64_t t0 = cntvct();
    M.s.frames++;
    M.s.total_recs += (uint32_t)n;
    if ((uint32_t)n > M.s.max_recs) M.s.max_recs = (uint32_t)n;
    const int32_t m = prepare(recs, (uint32_t)n, cam, gfx);
    const uint64_t cost = cntvct() - t0;
    M.prep_ticks += cost;
    if (cost > M.prep_max) M.prep_max = cost;
    if (m < 0) return orig(gfx, cam, layer, w3, w4);

    M.busy = true;
    q->recs = scratch;
    q->count = m;
    const uint64_t ret = orig(gfx, cam, layer, w3, w4);
    /* Nothing appends during the draw; count it if that ever changes. */
    M.s.anomalies += q->recs != scratch || q->count != m;
    q->recs = recs;
    q->count = n;
    M.busy = false;
    return ret;
}

void bs_mesh_config(const bs_mesh_cfg *cfg) { M.cfg = *cfg; }
void bs_mesh_get_stats(bs_mesh_stats *out) { *out = M.s; }

void bs_mesh_reset_stats(void) {
    M.s = (bs_mesh_stats){ 0 };
    M.prep_ticks = M.prep_max = 0;
    memset(M.px_hist, 0, sizeof M.px_hist);
    memset(top, 0, sizeof top);
}

void bs_mesh_log_stats(const char *why) {
    if (!M.live) return;
    const bs_mesh_stats *s = &M.s;
    const double f = s->frames ? (double)s->frames : 1.0;
    char tops[192] = "-";
    size_t len = 0;
    bool used[TOP_SLOTS] = { false };
    for (int k = 0; k < 5; k++) {
        int best = -1;
        for (int i = 0; i < TOP_SLOTS; i++)
            if (!used[i] && top[i].res && (best < 0 || top[i].recs > top[best].recs))
                best = i;
        if (best < 0) break;
        used[best] = true;
        const int w = snprintf(tops + len, sizeof tops - len, "%s0x%lx:%llu:r=%.2f",
                               k ? "," : "", (unsigned long)top[best].res,
                               (unsigned long long)top[best].recs, top[best].radius);
        if (w < 0 || (size_t)w >= sizeof tops - len) break;
        len += (size_t)w;
    }
    say("mesh_opt(%s) frames=%llu total_recs=%llu max_recs=%llu distinct_res_avg=%.1f "
        "grouped_frames=%llu lod_culled=%llu top_res=%s", why,
        (unsigned long long)s->frames, (unsigned long long)s->total_recs,
        (unsigned long long)s->max_recs, (double)s->distinct_res / f,
        (unsigned long long)s->grouped_frames, (unsigned long long)s->lod_culled, tops);
    const double us = 1e6 / (double)__builtin_arm_rsr64("cntfrq_el0");
    say("mesh_opt(%s) groups_avg=%.1f runs_in_avg=%.1f runs_out_avg=%.1f capped=%llu "
        "unknown=%llu cam_rejected=%llu overflow=%llu anomalies=%llu prep_avg_us=%.1f "
        "prep_max_us=%.1f", why, (double)s->groups / f, (double)s->runs_in / f,
        (double)s->runs_out / f, (unsigned long long)s->capped,
        (unsigned long long)s->unknown, (unsigned long long)s->cam_rejected,
        (unsigned long long)s->overflow, (unsigned long long)s->anomalies,
        (double)M.prep_ticks / f * us, (double)M.prep_max * us);
    say("mesh_opt(%s) px_hist <1=%llu <2.5=%llu <5=%llu <10=%llu <25=%llu >=25=%llu", why,
        (unsigned long long)M.px_hist[0], (unsigned long long)M.px_hist[1],
        (unsigned long long)M.px_hist[2], (unsigned long long)M.px_hist[3],
        (unsigned long long)M.px_hist[4], (unsigned long long)M.px_hist[5]);
}

/* ---- installation --------------------------------------------------------- */

typedef struct { uint64_t offset; size_t len; uint64_t hash; } site;

/* FNV-1a of the game bytes, so no game code has to be stored here. */
static const site SITES[] = {
    { CALL_OFFSET - 0x3c, 0x180, 0xee5668e9aa88f562ull },  /* caller +0x253196c */
    { CONSUMER_OFFSET, 0xd20, 0xaa8ba78be844c1c9ull },
    { PRODUCER_OFFSET, 0x12c, 0xec8a22e58c66155dull },
    { SPHERE_OFFSET, 0xdc, 0xb6d9e10599ff60ull },
    { 0x2533970, 0x124, 0x25cae8e877d8caf7ull },            /* camera constants */
};

static bool verified(const bs_image_info *img) {
    for (size_t i = 0; i < sizeof SITES / sizeof *SITES; i++) {
        const uintptr_t a = (uintptr_t)img->base + SITES[i].offset;
        if (a < img->text_start || a + SITES[i].len > img->text_end) return false;
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t k = 0; k < SITES[i].len; k++)
            h = (h ^ ((const uint8_t *)a)[k]) * 0x100000001b3ull;
        if (h != SITES[i].hash) return false;
    }
    uint32_t word;
    memcpy(&word, img->base + CALL_OFFSET, sizeof word);
    return word == CALL_WORD;
}

static bs_mesh_render_fn render_orig;

static uint64_t render_detour(void *gfx, const void *cam, uint64_t layer, uint64_t w3,
                              uint64_t w4) {
    return bs_mesh_run((bs_mesh_queue *)(uintptr_t)(M.base + QUEUE_OFFSET), render_orig,
                       gfx, cam, layer, w3, w4);
}

static bool on(const char *name) {
    const char *v = getenv(name);
    return v && strcmp(v, "1") == 0;
}

static double env_num(const char *name, double fallback) {
    const char *v = getenv(name);
    if (!v || !*v) return fallback;
    const double d = strtod(v, NULL);
    return d >= 0 && d < 1e9 ? d : fallback;
}

void bs_mesh_setup(const bs_image_info *img, bs_mesh_log_fn log) {
    static bs_hook hook;
    M.log = log;
    M.base = img->base;
    const uintptr_t base = (uintptr_t)img->base;
    const bs_mesh_cfg cfg = {
        .sort = on("BS_MESH_SORT"), .lod = on("BS_MESH_LOD"),
        .census = on("BS_MESH_CENSUS"),
        .lod_px = (float)env_num("BS_MESH_LOD_PX", 2.5),
        .lod_max_r = (float)env_num("BS_MESH_LOD_MAX_R", 0),
        .lod_min = (uint32_t)env_num("BS_MESH_LOD_MIN", 500),
        .max_draws = (uint32_t)env_num("BS_MESH_MAX_DRAWS", 0),
        /* __DATA_CONST (the vtables) follows __TEXT inside this window. */
        .image_lo = base, .image_hi = base + 0x4000000,
        .sphere_fn = base + SPHERE_OFFSET, .queue_fn = base + PRODUCER_OFFSET,
    };
    bs_mesh_config(&cfg);
    if (!cfg.sort && !cfg.lod && !cfg.census && !cfg.max_draws) return;

    M.requested++;
    if (!verified(img)) {
        say("mesh_opt layer1@0x%llx refused: game bytes differ from the verified build",
            CALL_OFFSET);
        return;
    }
    void *at = (void *)(base + CALL_OFFSET);
    const bs_hook_status rc = bs_hook_install_call(&hook, at, (void *)render_detour,
                                                   (void **)&render_orig);
    if (rc != BS_HOOK_OK) {
        say("mesh_opt layer1@0x%llx NOT installed: %s", CALL_OFFSET, bs_hook_strerror(rc));
        return;
    }
    if ((uintptr_t)render_orig != base + CONSUMER_OFFSET) {
        bs_hook_remove(&hook);
        say("mesh_opt layer1@0x%llx refused: unexpected call target", CALL_OFFSET);
        return;
    }
    M.installed++;
    M.live = true;
    say("mesh_opt layer1@0x%llx verified and installed (sort=%d lod=%d census=%d "
        "lod_px=%.2f lod_min=%u max_r=%.1f max_draws=%u)", CALL_OFFSET, cfg.sort,
        cfg.lod, cfg.census, cfg.lod_px, cfg.lod_min, cfg.lod_max_r, cfg.max_draws);
}

void bs_mesh_counts(unsigned *requested, unsigned *installed) {
    *requested = M.requested;
    *installed = M.installed;
}
