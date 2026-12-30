/*
 * Phase 4A: see mesh_opt.h. Offsets are from the image base of Stellaris v4.6.2
 * arm64, read from disassembly:
 *
 *   record   +0 int32 level, +8 object*, +0x10 float[16] world matrix
 *   object   +0x60 resource*, +0x70 animation*, +0x78 pass flag byte
 *   object vtable (+0x356a428): slot 0x60 +0x2558710 computes the world sphere,
 *            slot 0x68 +0x25587ec returns it (cached at object+0x7c) as
 *            {cx,cy,cz,r} and is what the game's own culling calls
 *            (+0x256c1e8); slot 0x78 is the queue producer +0x25588e4
 *   camera   +0x40 float[16] projection (so +0x54 = cot(fovy/2), +0x271b3f4),
 *            +0x80 float[16] view-projection, +0x180 float[3] position
 *
 * Phase 4A measured nothing (r=0.00, empty px_hist) because it required
 * gfx+0x98 to be the viewport height before trusting the camera, and the only
 * store to that field (+0x2533b34) has no caller. The height now comes from the
 * GL viewport, and LOD and the draw cap use radius / distance, which needs only
 * the camera position.
 */
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mesh_inst.h"
#include "mesh_opt.h"

#define CALL_OFFSET 0x25319a8ull
#define CALL_WORD 0x94009e76u
#define CONSUMER_OFFSET 0x2559380ull
#define QUEUE_OFFSET 0x35c68a0ull          /* opaque, layer 1 */
#define SPHERE_OFFSET 0x2558710ull
#define BOUNDS_OFFSET 0x25587ecull
#define PRODUCER_OFFSET 0x25588e4ull

#define OBJ_RESOURCE 0x60
#define OBJ_ANIM 0x70
#define OBJ_FLAGS 0x78
#define VT_SPHERE 0x60
#define VT_BOUNDS 0x68
#define VT_QUEUE 0x78
#define CAM_PROJ_Y 0x54
#define CAM_VIEWPROJ 0x80
#define CAM_POS 0x180
#define GFX_HEIGHT 0x98
#define DEFAULT_HEIGHT 1080.0f
#define GL_VIEWPORT_ENUM 0x0BA2

#define SORT_MIN 32
#define TOP_SLOTS 512
#define PX_BINS 6
#define PX_UNKNOWN INFINITY

static const float PX_EDGES[PX_BINS - 1] = { 1.0f, 2.5f, 5.0f, 10.0f, 25.0f };
static const float RATIO_EDGES[PX_BINS - 1] = { 0.0005f, 0.001f, 0.0018f, 0.003f, 0.01f };

static struct {
    bs_mesh_cfg cfg;
    bs_mesh_log_fn log;
    const uint8_t *base;
    unsigned requested, installed;
    bool live;
    int depth;                      /* bs_mesh_run frames now swapping the queue */
    bs_mesh_stats s;
    uint64_t prep_ticks, prep_max;
    uint64_t px_hist[PX_BINS], ratio_hist[PX_BINS];
    bool camera_logged;
    float px_per_ratio;             /* last usable one */
} M;

/*
 * Working memory, one set per nesting depth so that a render inside a render
 * never touches the outer one's queue. Allocated on first use at
 * BS_MESH_INIT_RECS (nothing after that in steady state) and doubled up to
 * BS_MESH_MAX_RECS when a queue outgrows it. One block per depth.
 */
typedef struct { uintptr_t res; uint32_t key, stamp, id; } mesh_slot;
typedef struct {
    uint32_t cap, nslots, stamp;    /* nslots: 4 * cap, a power of two */
    void *block;
    mesh_slot *slots;
    bs_mesh_rec *scratch;           /* the queue the consumer is given */
    uintptr_t *group_res;
    uint32_t *gid_of, *group_n, *group_first, *at;
    float *size_of, *radius_of, *size_tmp;
    uint8_t *keep;
} mesh_work;
static mesh_work works[BS_MESH_DEPTHS];
static struct { uintptr_t res; uint64_t recs; float radius; uint32_t subs; } top[TOP_SLOTS];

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

typedef struct {
    float pos[3];
    float px_per_ratio;             /* diameter in px = ratio * this; 0 = unknown */
} camera;

static bool usable_height(float h) { return h >= 100.0f && h <= 10000.0f; }

/* Viewport height: BS_MESH_HEIGHT, else the GL viewport of the draw that is
 * about to happen, else gfx+0x98 if it holds one, else 1080. */
static float viewport_height(const void *gfx, const char **source) {
    static void (*get_integerv)(unsigned, int *);
    static bool looked;
    float h = M.cfg.height;
    *source = "env";
    if (usable_height(h)) return h;
    if (!looked) {
        looked = true;
        *(void **)&get_integerv = dlsym(RTLD_DEFAULT, "glGetIntegerv");
    }
    if (get_integerv) {
        int v[4] = { 0 };
        get_integerv(GL_VIEWPORT_ENUM, v);
        *source = "viewport";
        if (usable_height((float)v[3])) return (float)v[3];
    }
    if (plausible((uintptr_t)gfx)) {
        memcpy(&h, (const uint8_t *)gfx + GFX_HEIGHT, sizeof h);
        *source = "gfx";
        if (usable_height(h)) return h;
    }
    *source = "default";
    return DEFAULT_HEIGHT;
}

/* One line with the raw camera values, so a live run can be checked. */
static void log_camera(const uint8_t *cam, const void *gfx, const camera *c, float cot,
                       float height, const char *source) {
    float vp[16], g[2] = { 0 };
    memcpy(vp, cam + CAM_VIEWPROJ, sizeof vp);
    if (plausible((uintptr_t)gfx)) memcpy(g, (const uint8_t *)gfx + 0x94, sizeof g);
    say("mesh_opt camera pos=(%.1f,%.1f,%.1f) cot=%.3f height=%.0f(%s) vp_w=(%.3f,%.3f,"
        "%.3f,%.1f) gfx+0x94=%g gfx+0x98=%g", c->pos[0], c->pos[1], c->pos[2], cot,
        height, source, vp[3], vp[7], vp[11], vp[15], g[0], g[1]);
}

/* Only the position is required; a bad projection just disables pixel sizes. */
static bool read_camera(const void *cam, const void *gfx, camera *c) {
    if (!plausible((uintptr_t)cam)) return false;
    const uint8_t *p = cam;
    memcpy(c->pos, p + CAM_POS, sizeof c->pos);
    for (int i = 0; i < 3; i++)
        if (!(fabsf(c->pos[i]) < 1e8f)) return false;
    float cot;
    memcpy(&cot, p + CAM_PROJ_Y, sizeof cot);
    cot = fabsf(cot);
    const char *source;
    const float height = viewport_height(gfx, &source);
    c->px_per_ratio = cot > 0.2f && cot < 50.0f ? cot * height : 0.0f;
    if (c->px_per_ratio > 0.0f) M.px_per_ratio = c->px_per_ratio;
    if (!M.camera_logged) {
        M.camera_logged = true;
        log_camera(p, gfx, c, cot, height, source);
    }
    return true;
}

/* An object of the one verified class. */
static bool known_object(uintptr_t obj) {
    if (!plausible(obj)) return false;
    const uintptr_t vt = ptr_at(obj);
    return plausible(vt) && vt >= M.cfg.image_lo && vt + VT_QUEUE + 8 <= M.cfg.image_hi &&
           ptr_at(vt + VT_SPHERE) == M.cfg.sphere_fn &&
           ptr_at(vt + VT_BOUNDS) == M.cfg.bounds_fn &&
           ptr_at(vt + VT_QUEUE) == M.cfg.queue_fn;
}

/* The engine's own world bounding sphere. False = unknown object: keep it. */
static bool world_sphere(const bs_mesh_rec *r, float s[4]) {
    const uintptr_t obj = (uintptr_t)r->object;
    if (!known_object(obj)) return false;
    uint32_t (*bounds)(void *, float *, uint32_t);
    const uintptr_t fn = ptr_at(ptr_at(obj) + VT_BOUNDS);
    memcpy(&bounds, &fn, sizeof bounds);
    s[0] = s[1] = s[2] = s[3] = 0.0f;
    return (bounds(r->object, s, 0) & 1) && s[3] > 0.0f && s[3] < 1e7f &&
           isfinite(s[0] + s[1] + s[2]);
}

/* radius / distance to the eye; unknown objects and the eye inside are "huge". */
static float apparent_size(const camera *c, const float s[4]) {
    const float x = s[0] - c->pos[0], y = s[1] - c->pos[1], z = s[2] - c->pos[2];
    const float d = sqrtf(x * x + y * y + z * z);
    return d > s[3] ? s[3] / d : PX_UNKNOWN;
}

static unsigned bin_of(float v, const float *edges) {
    unsigned bin = 0;
    while (bin < PX_BINS - 1 && v >= edges[bin]) bin++;
    return bin;
}

/* Room for `need` records (need <= BS_MESH_MAX_RECS); contents are not kept.
 * False: out of memory, the work is as it was. */
static bool reserve(mesh_work *w, uint32_t need) {
    if (need <= w->cap) return true;
    uint32_t cap = BS_MESH_INIT_RECS;
    while (cap < need) cap *= 2;
    const size_t nslots = 4 * (size_t)cap;
    /* In order of alignment, the records first (malloc gives 16). */
    const size_t bytes = cap * sizeof(bs_mesh_rec) + nslots * sizeof(mesh_slot) +
        cap * (sizeof(uintptr_t) + 4 * sizeof(uint32_t) + 3 * sizeof(float) + 1);
    uint8_t *p = calloc(1, bytes);
    if (!p) return false;
    free(w->block);
    *w = (mesh_work){ .cap = cap, .nslots = (uint32_t)nslots, .block = p };
    w->scratch = (bs_mesh_rec *)(void *)p;      p += cap * sizeof *w->scratch;
    w->slots = (mesh_slot *)(void *)p;          p += nslots * sizeof *w->slots;
    w->group_res = (uintptr_t *)(void *)p;      p += cap * sizeof *w->group_res;
    w->gid_of = (uint32_t *)(void *)p;          p += cap * sizeof *w->gid_of;
    w->group_n = (uint32_t *)(void *)p;         p += cap * sizeof *w->group_n;
    w->group_first = (uint32_t *)(void *)p;     p += cap * sizeof *w->group_first;
    w->at = (uint32_t *)(void *)p;              p += cap * sizeof *w->at;
    w->size_of = (float *)(void *)p;            p += cap * sizeof *w->size_of;
    w->radius_of = (float *)(void *)p;          p += cap * sizeof *w->radius_of;
    w->size_tmp = (float *)(void *)p;           p += cap * sizeof *w->size_tmp;
    w->keep = p;
    M.s.grows++;
    return true;
}

/* Find or insert; true if the key is new in this frame. */
static bool slot_for(mesh_work *w, uintptr_t res, uint32_t key, uint32_t new_id,
                     uint32_t *id) {
    uint64_t h = (uint64_t)(res >> 3) * 0x9e3779b97f4a7c15ull + key * 0xbf58476d1ce4e5b9ull;
    mesh_slot *const slots = w->slots;
    for (uint32_t i = (uint32_t)(h >> 40);; i++) {
        i &= w->nslots - 1;
        if (slots[i].stamp != w->stamp) {
            slots[i].stamp = w->stamp;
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

static void top_add(uintptr_t res, uint32_t n, float radius, uint32_t subs) {
    const uint32_t start = (uint32_t)((uint64_t)(res >> 3) * 0x9e3779b97f4a7c15ull >> 40);
    for (uint32_t k = 0; k < 16; k++) {
        const uint32_t i = (start + k) % TOP_SLOTS;
        if (top[i].res && top[i].res != res) continue;
        top[i].res = res;
        top[i].recs += n;
        if (radius > 0.0f) top[i].radius = radius;
        if (subs) top[i].subs = subs;
        return;
    }
}

static int by_size_desc(const void *a, const void *b) {
    const float x = *(const float *)a, y = *(const float *)b;
    return x < y ? 1 : x > y ? -1 : 0;
}

/* Keep the `cap` largest of the kept records; returns how many were dropped. */
static uint32_t cap_draws(mesh_work *w, uint32_t n, uint32_t kept, uint32_t cap) {
    if (kept <= cap) return 0;
    const float *const size_of = w->size_of;
    float *const size_tmp = w->size_tmp;
    uint8_t *const keep = w->keep;
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++)
        if (keep[i]) size_tmp[k++] = size_of[i];
    qsort(size_tmp, k, sizeof *size_tmp, by_size_desc);
    const float edge = size_tmp[cap - 1];
    uint32_t room = 0;
    for (uint32_t i = 0; i < cap; i++) room += size_tmp[i] == edge;
    uint32_t dropped = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!keep[i] || size_of[i] > edge) continue;
        if (size_of[i] == edge && room) { room--; continue; }
        keep[i] = 0;
        dropped++;
    }
    return dropped;
}

/* No camera: keep `cap` records spread evenly over the queue. */
static uint32_t cap_evenly(mesh_work *w, uint32_t n, uint32_t kept, uint32_t cap) {
    if (kept <= cap) return 0;
    uint8_t *const keep = w->keep;
    uint64_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!keep[i]) continue;
        keep[i] = (k + 1) * cap / kept > k * cap / kept;
        k++;
    }
    return kept - cap;
}

#include "mesh_batch_impl.h"
#include "mesh_inst_impl.h"

/* Fill w->scratch from recs[0..n); returns the number of records to submit, or
 * -1 to leave the queue as it is. */
static int32_t prepare(mesh_work *w, const bs_mesh_rec *recs, uint32_t n, const void *cam,
                       const void *gfx) {
    if (!++w->stamp) {
        memset(w->slots, 0, w->nslots * sizeof *w->slots);
        w->stamp = 1;
    }
    uint32_t groups = 0, runs_in = 0, prev = UINT32_MAX, distinct = 0;
    uintptr_t *const group_res = w->group_res;
    uint32_t *const group_first = w->group_first, *const gid_of = w->gid_of,
             *const group_n = w->group_n;
    float *const size_of = w->size_of, *const radius_of = w->radius_of;
    uint8_t *const keep = w->keep;
    bs_mesh_rec *const scratch = w->scratch;
    for (uint32_t i = 0; i < n; i++) {
        const uintptr_t obj = (uintptr_t)recs[i].object;
        uintptr_t res = 0;
        uint8_t flags = 0;
        if (plausible(obj)) {
            res = ptr_at(obj + OBJ_RESOURCE);
            flags = *(const uint8_t *)(obj + OBJ_FLAGS);
        }
        uint32_t id;
        if (slot_for(w, res, ((uint32_t)recs[i].level << 8) | flags, groups, &id)) {
            group_res[id] = res;
            group_first[id] = i;
            group_n[id] = 0;
            groups++;
            uint32_t unused;
            distinct += slot_for(w, res, UINT32_MAX, 0, &unused);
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
    const bool measuring = M.cfg.census || lod || capping;
    bool have_camera = false;
    uint32_t kept = n;
    if (measuring) {
        have_camera = read_camera(cam, gfx, &c);
        if (!have_camera) M.s.cam_rejected++;
        const bool by_ratio = M.cfg.lod_ratio > 0.0f;
        for (uint32_t i = 0; i < n; i++) {
            float s[4];
            size_of[i] = PX_UNKNOWN;
            radius_of[i] = 0.0f;
            if (!world_sphere(&recs[i], s)) { M.s.unknown++; continue; }
            radius_of[i] = s[3];
            if (!have_camera) continue;
            const float ratio = size_of[i] = apparent_size(&c, s);
            const float px = c.px_per_ratio > 0.0f ? ratio * c.px_per_ratio : PX_UNKNOWN;
            M.ratio_hist[bin_of(ratio, RATIO_EDGES)]++;
            if (c.px_per_ratio > 0.0f) M.px_hist[bin_of(px, PX_EDGES)]++;
            if (lod && (by_ratio ? ratio < M.cfg.lod_ratio : px < M.cfg.lod_px) &&
                !(M.cfg.lod_max_r > 0.0f && s[3] > M.cfg.lod_max_r)) {
                keep[i] = 0;
                kept--;
                M.s.lod_culled++;
            }
        }
        if (capping) {
            const uint32_t d = have_camera ? cap_draws(w, n, kept, M.cfg.max_draws)
                                           : cap_evenly(w, n, kept, M.cfg.max_draws);
            kept -= d;
            M.s.capped += d;
        }
    }
    for (uint32_t g = 0; g < groups; g++) {
        if (!group_res[g]) continue;
        uintptr_t geom;
        uint32_t subs = 0;
        if (measuring) record_geometry(&recs[group_first[g]], &geom, &subs);
        top_add(group_res[g], group_n[g], measuring ? radius_of[group_first[g]] : 0.0f, subs);
    }

    M.s.distinct_res += distinct;
    M.s.groups += groups;
    M.s.runs_in += runs_in;

    const bool sort = (M.cfg.sort || M.cfg.batch || M.cfg.inst) && n >= SORT_MIN && runs_in > groups;
    if (!sort && kept == n) {
        M.s.runs_out += runs_in;
        return -1;
    }
    if (sort) {
        /* Counting sort: groups in first-appearance order, stable inside. */
        uint32_t *const at = w->at;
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
    if ((uint32_t)layer != 1 || (uint32_t)w3 || (uint32_t)w4 || !pthread_main_np())
        return orig(gfx, cam, layer, w3, w4);
    const int depth = M.depth;
    if (depth) {
        M.s.nested_calls++;
        if ((uint64_t)depth > M.s.max_depth) M.s.max_depth = (uint64_t)depth;
    }
    bs_mesh_rec *const recs = q->recs;
    const int32_t n = q->count, capacity = q->capacity;
    if (n <= 0 || !recs || depth >= BS_MESH_DEPTHS)
        return orig(gfx, cam, layer, w3, w4);
    mesh_work *const w = &works[depth];
    /* Room for the game's whole capacity too: while scratch stands in for the
     * queue, an append below that capacity must stay inside it. */
    uint32_t need = (uint32_t)n;
    if (capacity > n)
        need = capacity < BS_MESH_MAX_RECS ? (uint32_t)capacity : BS_MESH_MAX_RECS;
    if (n > BS_MESH_MAX_RECS || !reserve(w, need)) {
        M.s.overflow++;
        return orig(gfx, cam, layer, w3, w4);
    }
    const uint64_t t0 = cntvct();
    M.s.frames++;
    M.s.total_recs += (uint32_t)n;
    if ((uint32_t)n > M.s.max_recs) M.s.max_recs = (uint32_t)n;
    const int32_t m = prepare(w, recs, (uint32_t)n, cam, gfx);
    const uint64_t cost = cntvct() - t0;
    M.prep_ticks += cost;
    if (cost > M.prep_max) M.prep_max = cost;
    M.depth = depth + 1;
    /* B2 and B3 keep their lists in one place: only the outermost uses them. */
    if (!depth && (M.cfg.batch || M.cfg.inst)) {
        uint64_t ret = 0;
        const bs_mesh_rec *const src = m < 0 ? recs : w->scratch;
        const uint32_t count = (uint32_t)(m < 0 ? n : m);
        const bool drawn =
            (M.cfg.inst && inst_render(q, orig, gfx, cam, layer, src, count, &ret)) ||
            (M.cfg.batch && batch_render(q, orig, gfx, cam, layer, src, count, &ret));
        if (drawn) {
            M.depth = depth;
            return ret;
        }
    }
    uint64_t ret;
    if (m < 0) {
        ret = orig(gfx, cam, layer, w3, w4);
    } else {
        q->recs = w->scratch;
        q->count = m;
        ret = orig(gfx, cam, layer, w3, w4);
        /* Nothing appends during the draw; count it if that ever changes. */
        M.s.anomalies += q->recs != w->scratch || q->count != m;
        q->recs = recs;
        q->count = n;
    }
    M.depth = depth;
    return ret;
}

float bs_mesh_px_per_ratio(void) { return M.px_per_ratio; }
void bs_mesh_config(const bs_mesh_cfg *cfg) { M.cfg = *cfg; }
void bs_mesh_get_stats(bs_mesh_stats *out) { *out = M.s; }

void bs_mesh_reset_stats(void) {
    M.s = (bs_mesh_stats){ 0 };
    M.prep_ticks = M.prep_max = 0;
    memset(M.px_hist, 0, sizeof M.px_hist);
    memset(M.ratio_hist, 0, sizeof M.ratio_hist);
    memset(top, 0, sizeof top);
}

void bs_mesh_log_stats(const char *why) {
    if (!M.live) return;
    const bs_mesh_stats *s = &M.s;
    const double f = s->frames ? (double)s->frames : 1.0;
    char tops[320] = "-";
    size_t len = 0;
    bool used[TOP_SLOTS] = { false };
    for (int k = 0; k < 5; k++) {
        int best = -1;
        for (int i = 0; i < TOP_SLOTS; i++)
            if (!used[i] && top[i].res && (best < 0 || top[i].recs > top[best].recs))
                best = i;
        if (best < 0) break;
        used[best] = true;
        const int w = snprintf(tops + len, sizeof tops - len, "%s0x%lx:%llu:r=%.2f:sub=%u",
                               k ? "," : "", (unsigned long)top[best].res,
                               (unsigned long long)top[best].recs, top[best].radius,
                               top[best].subs);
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
    say("mesh_opt(%s) nested_calls=%llu max_depth=%llu scratch_grows=%llu "
        "scratch_recs=%u", why, (unsigned long long)s->nested_calls,
        (unsigned long long)s->max_depth, (unsigned long long)s->grows, works[0].cap);
    say("mesh_opt(%s) px_hist <1=%llu <2.5=%llu <5=%llu <10=%llu <25=%llu >=25=%llu", why,
        (unsigned long long)M.px_hist[0], (unsigned long long)M.px_hist[1],
        (unsigned long long)M.px_hist[2], (unsigned long long)M.px_hist[3],
        (unsigned long long)M.px_hist[4], (unsigned long long)M.px_hist[5]);
    say("mesh_opt(%s) ratio_hist <.0005=%llu <.001=%llu <.0018=%llu <.003=%llu <.01=%llu "
        ">=.01=%llu", why, (unsigned long long)M.ratio_hist[0],
        (unsigned long long)M.ratio_hist[1], (unsigned long long)M.ratio_hist[2],
        (unsigned long long)M.ratio_hist[3], (unsigned long long)M.ratio_hist[4],
        (unsigned long long)M.ratio_hist[5]);
    if (M.cfg.batch || M.cfg.inst) {
        bs_inst_stats b3;
        bs_inst_get_stats(&b3);
        say("mesh_batch(%s) b2_draws=%llu b2_calls=%llu b2_recs=%llu b2_runs=%llu "
            "b2_frames=%llu fallback_recs=%llu", why,
            (unsigned long long)s->b2_draws, (unsigned long long)s->b2_calls,
            (unsigned long long)s->b2_recs, (unsigned long long)s->b2_runs,
            (unsigned long long)s->b2_frames, (unsigned long long)s->fallback_recs);
        /* Two more lines: say() holds 512 bytes. */
        say("mesh_batch(%s) b3_instanced_calls=%llu b3_instanced_recs=%llu b3_groups=%llu "
            "b3_ships=%llu b3_max_group=%llu b3_progs_ok=%llu b3_progs_fallback=%llu "
            "b3_gl_errors=%llu b3_layout_mismatches=%llu", why,
            (unsigned long long)b3.calls, (unsigned long long)b3.recs,
            (unsigned long long)s->b3_groups, (unsigned long long)s->b3_ships,
            (unsigned long long)s->b3_max_group, (unsigned long long)b3.progs_ok,
            (unsigned long long)b3.progs_fallback, (unsigned long long)b3.gl_errors,
            (unsigned long long)b3.mismatches);
        char diff[256] = "-";
        size_t used_diff = 0;
        for (int i = 0; i < 10; i++) {
            if (!s->b3_diff[i]) continue;
            const int w = snprintf(diff + used_diff, sizeof diff - used_diff, "%sc%d:%llu",
                                   used_diff ? "," : "", 4 + i,
                                   (unsigned long long)s->b3_diff[i]);
            if (w < 0 || (size_t)w >= sizeof diff - used_diff) break;
            used_diff += (size_t)w;
        }
        say("mesh_batch(%s) b3_anim_calls=%llu b3_anim_recs=%llu b3_anim_groups=%llu "
            "b3_anim_ships=%llu b3_anim_progs_ok=%llu b3_anim_progs_fallback=%llu", why,
            (unsigned long long)b3.anim_calls, (unsigned long long)b3.anim_recs,
            (unsigned long long)s->b3_anim_groups, (unsigned long long)s->b3_anim_ships,
            (unsigned long long)b3.anim_progs_ok,
            (unsigned long long)b3.anim_progs_fallback);
        say("mesh_batch(%s) b3_skip_small=%llu b3_skip_anim=%llu b3_skip_flags=%llu "
            "b3_skip_custom=%llu b3_skip_other=%llu b3_custom_diff=%s", why,
            (unsigned long long)s->b3_skip_small, (unsigned long long)s->b3_skip_anim,
            (unsigned long long)s->b3_skip_flags,
            (unsigned long long)s->b3_skip_custom, (unsigned long long)s->b3_skip_other, diff);
    }
}

/* ---- installation --------------------------------------------------------- */

typedef struct { uint64_t offset; size_t len; uint64_t hash; } site;

/* FNV-1a of the game bytes, so no game code has to be stored here. */
static const site SITES[] = {
    { CALL_OFFSET - 0x3c, 0x180, 0xee5668e9aa88f562ull },  /* caller +0x253196c */
    { CONSUMER_OFFSET, 0xd20, 0xaa8ba78be844c1c9ull },
    { PRODUCER_OFFSET, 0x12c, 0xec8a22e58c66155dull },
    { SPHERE_OFFSET, 0xdc, 0xb6d9e10599ff60ull },
    { BOUNDS_OFFSET, 0xf8, 0x2e21c35f0e47ffaeull },
    { 0x2533970, 0x124, 0x25cae8e877d8caf7ull },            /* camera constants */
    { 0x2921688, 0x38, 0x6b6963461845fd14ull },             /* bone palette getter */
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
    const char *px = getenv("BS_MESH_LOD_PX");
    const bs_mesh_cfg cfg = {
        .sort = on("BS_MESH_SORT"), .lod = on("BS_MESH_LOD"),
        .census = on("BS_MESH_CENSUS"),
        .batch = on("BS_MESH_BATCH") || on("BS_MESH_SUBMESH_SORT"),
        .inst = on("BS_MESH_INSTANCE"),
        .inst_min = (uint32_t)env_num("BS_MESH_INSTANCE_MIN", 8),
        .inst_anim = env_num("BS_MESH_INST_ANIM", 1) != 0,
        .inst_anim_only_rigid = on("BS_MESH_INST_ANIM_ONLY_RIGID"),
        .inst_anim_min = (uint32_t)env_num("BS_MESH_INST_ANIM_MIN_GROUP", 8),
        .lod_px = (float)env_num("BS_MESH_LOD_PX", 2.5),
        /* An explicit pixel threshold selects pixel mode. */
        .lod_ratio = px && *px ? 0.0f : (float)env_num("BS_MESH_LOD_RATIO", 0.0018),
        .lod_max_r = (float)env_num("BS_MESH_LOD_MAX_R", 0),
        .height = (float)env_num("BS_MESH_HEIGHT", 0),
        .lod_min = (uint32_t)env_num("BS_MESH_LOD_MIN", 500),
        .max_draws = (uint32_t)env_num("BS_MESH_MAX_DRAWS", 0),
        .batch_min = (uint32_t)env_num("BS_MESH_BATCH_MIN", 4),
        /* __DATA_CONST (the vtables) follows __TEXT inside this window. */
        .image_lo = base, .image_hi = base + 0x4000000,
        .sphere_fn = base + SPHERE_OFFSET, .bounds_fn = base + BOUNDS_OFFSET,
        .queue_fn = base + PRODUCER_OFFSET,
    };
    bs_mesh_config(&cfg);
    if (!cfg.sort && !cfg.lod && !cfg.census && !cfg.batch && !cfg.inst && !cfg.max_draws)
        return;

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
    if (cfg.inst) {
        M.requested++;
        if (bs_inst_install(img, log)) M.installed++;
        else M.cfg.inst = false;
    }
    say("mesh_opt layer1@0x%llx verified and installed (sort=%d lod=%d census=%d batch=%d "
        "lod_ratio=%.4f lod_px=%.2f lod_min=%u max_r=%.2f max_draws=%u inst_anim=%d "
        "anim_min=%u anim_only_rigid=%d)", CALL_OFFSET, cfg.sort, cfg.lod, cfg.census,
        cfg.batch, cfg.lod_ratio, cfg.lod_px, cfg.lod_min, cfg.lod_max_r, cfg.max_draws,
        cfg.inst && cfg.inst_anim, cfg.inst_anim_min, cfg.inst_anim_only_rigid);
}

void bs_mesh_counts(unsigned *requested, unsigned *installed) {
    *requested = M.requested;
    *installed = M.installed;
}
