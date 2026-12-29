/*
 * Phase 5A / B2: sub-mesh-first drawing of rigid groups. Included only by
 * mesh_opt.c, after its helpers and state.
 *
 * The engine's consumer +0x2559380 is not reimplemented. It draws, for every
 * record, every sub-mesh j that passes (+0x2559830)
 *
 *     ((object[0x78] | (geometry_j[0x84] & 2)) != 0) == w4          (w4 = 0 here)
 *
 * so it is called once per j over the rigid records, with bit 1 of every other
 * sub-mesh temporarily set. All material, effect, texture, buffer and constant
 * handling stays the engine's; only the draw order changes from AB AB AB to
 * AAA BBB. The bits are restored after each call. The consumer resets its
 * "last bound" caches on entry, so each call costs one extra rebind.
 *
 *   resource +0x58  level array, 0x18 per level     (+0x255974c)
 *   level    +0x08  geometry array, 0x158 per entry (+0x2559828)
 *            +0x14  int32 sub-mesh count            (+0x255975c)
 *   object   +0x70  animation, +0xb0 custom constants, +0xd4 int32 level count,
 *            +0xf8..+0x128 six texture override pointers (+0x2559a74..ab8)
 *
 * A record that is skinned, has custom constants or texture overrides, or
 * fails any check is drawn by one ordinary call, untouched.
 */
#define RES_LEVELS 0x58
#define LVL_DATA 0x08
#define LVL_COUNT 0x14
#define LVL_STRIDE 0x18
#define GEOM_STRIDE 0x158
#define GEOM_FLAGS 0x84
#define GEOM_HIDE 2
#define OBJ_CUSTOM 0xb0
#define OBJ_LEVELS 0xd4
#define OBJ_OVERRIDES 0xf8
#define OVERRIDE_COUNT 6
#define BATCH_MAX_SUB 8
#define BATCH_MAX_RUNS 512
#define BATCH_MAX_LEVEL 16

typedef struct {
    uint32_t first, count;          /* into batch_recs[] */
    uintptr_t geom;
    uint32_t subs, visible;         /* visible: bit j = sub-mesh j is opaque */
} batch_run;

static batch_run batch_runs[BATCH_MAX_RUNS];
static bs_mesh_rec batch_recs[BS_MESH_MAX_RECS], batch_rest[BS_MESH_MAX_RECS],
    batch_pass[BS_MESH_MAX_RECS];
static uint8_t *batch_undo[BATCH_MAX_RUNS * BATCH_MAX_SUB];

/* The geometry array and sub-mesh count a record is drawn with. The level is
 * checked against the object first, as the engine does (+0x25596e0), so the
 * level array is never read out of range. */
static bool record_geometry(const bs_mesh_rec *r, uintptr_t *geom, uint32_t *subs) {
    const uintptr_t obj = (uintptr_t)r->object;
    if (!known_object(obj)) return false;
    int32_t count, n;
    memcpy(&count, (const void *)(obj + OBJ_LEVELS), sizeof count);
    if (r->level < 0 || r->level >= count || r->level >= BATCH_MAX_LEVEL) return false;
    const uintptr_t res = ptr_at(obj + OBJ_RESOURCE);
    if (!plausible(res)) return false;
    const uintptr_t levels = ptr_at(res + RES_LEVELS);
    if (!plausible(levels)) return false;
    const uintptr_t l = levels + (uintptr_t)r->level * LVL_STRIDE;
    memcpy(&n, (const void *)(l + LVL_COUNT), sizeof n);
    const uintptr_t g = ptr_at(l + LVL_DATA);
    if (n < 1 || n > 1024 || !plausible(g)) return false;
    *geom = g;
    *subs = (uint32_t)n;
    return true;
}

static bool rigid(const bs_mesh_rec *r) {
    const uintptr_t obj = (uintptr_t)r->object;
    if (*(const uint8_t *)(obj + OBJ_FLAGS) || ptr_at(obj + OBJ_ANIM) ||
        ptr_at(obj + OBJ_CUSTOM))
        return false;
    for (int i = 0; i < OVERRIDE_COUNT; i++)
        if (ptr_at(obj + OBJ_OVERRIDES + 8u * (unsigned)i)) return false;
    return true;
}

/* Split src into batched runs and the rest. Returns the number of runs. */
static uint32_t batch_split(const bs_mesh_rec *src, uint32_t n, uint32_t *rest,
                            uint32_t *max_subs) {
    uint32_t runs = 0, batched = 0, other = 0;
    *max_subs = 0;
    for (uint32_t i = 0, end; i < n; i = end) {
        const uintptr_t obj = (uintptr_t)src[i].object;
        const uintptr_t res = plausible(obj) ? ptr_at(obj + OBJ_RESOURCE) : 0;
        for (end = i + 1; end < n && src[end].level == src[i].level; end++) {
            const uintptr_t o = (uintptr_t)src[end].object;
            if (!plausible(o) || ptr_at(o + OBJ_RESOURCE) != res) break;
        }
        const uint32_t first = batched;
        uintptr_t geom = 0;
        uint32_t subs = 0, visible = 0, shown = 0;
        for (uint32_t k = i; k < end; k++) {
            uintptr_t g;
            uint32_t c;
            if (runs < BATCH_MAX_RUNS && record_geometry(&src[k], &g, &c) && rigid(&src[k])) {
                batch_recs[batched++] = src[k];
                geom = g;               /* same resource and level: same array */
                subs = c;
            } else {
                batch_rest[other++] = src[k];
            }
        }
        if (batched - first >= M.cfg.batch_min && subs >= 2 && subs <= BATCH_MAX_SUB)
            for (uint32_t j = 0; j < subs; j++)
                if (!(*(const uint8_t *)(geom + j * GEOM_STRIDE + GEOM_FLAGS) & GEOM_HIDE)) {
                    visible |= 1u << j;
                    shown++;
                }
        if (shown >= 2) {
            batch_runs[runs++] = (batch_run){ first, batched - first, geom, subs, visible };
            if (subs > *max_subs) *max_subs = subs;
        } else {
            while (batched > first) batch_rest[other++] = batch_recs[--batched];
        }
    }
    *rest = other;
    return runs;
}

/* One consumer call over list[0..n). The caller restores the queue. */
static uint64_t batch_call(bs_mesh_queue *q, bs_mesh_render_fn orig, void *gfx,
                           const void *cam, uint64_t layer, bs_mesh_rec *list,
                           uint32_t n) {
    q->recs = list;
    q->count = (int32_t)n;
    const uint64_t ret = orig(gfx, cam, layer, 0, 0);
    M.s.anomalies += q->recs != list || q->count != (int32_t)n;
    return ret;
}

/* Draw src[0..n) sub-mesh first. False: nothing was drawn, use the normal call. */
static bool batch_render(bs_mesh_queue *q, bs_mesh_render_fn orig, void *gfx,
                         const void *cam, uint64_t layer, const bs_mesh_rec *src,
                         uint32_t n, uint64_t *ret) {
    uint32_t rest, max_subs;
    const uint32_t runs = batch_split(src, n, &rest, &max_subs);
    if (!runs) {
        M.s.fallback_recs += n;
        return false;
    }
    bs_mesh_rec *const recs = q->recs;
    const int32_t count = q->count;
    for (uint32_t j = 0; j < max_subs; j++) {
        uint32_t m = 0, undo = 0;
        for (uint32_t r = 0; r < runs; r++) {
            const batch_run *b = &batch_runs[r];
            if (j >= b->subs || !(b->visible & 1u << j)) continue;
            memcpy(&batch_pass[m], &batch_recs[b->first], b->count * sizeof *batch_pass);
            m += b->count;
        }
        if (!m) continue;
        for (uint32_t r = 0; r < runs; r++) {
            const batch_run *b = &batch_runs[r];
            for (uint32_t k = 0; k < b->subs; k++) {
                uint8_t *f = (uint8_t *)(b->geom + k * GEOM_STRIDE + GEOM_FLAGS);
                if (k == j || (*f & GEOM_HIDE)) continue;
                *f |= GEOM_HIDE;
                batch_undo[undo++] = f;
            }
        }
        *ret = batch_call(q, orig, gfx, cam, layer, batch_pass, m);
        while (undo) *batch_undo[--undo] &= (uint8_t)~GEOM_HIDE;
        M.s.b2_calls++;
        M.s.b2_draws += m;
    }
    if (rest) *ret = batch_call(q, orig, gfx, cam, layer, batch_rest, rest);
    q->recs = recs;
    q->count = count;
    M.s.b2_frames++;
    M.s.b2_runs += runs;
    M.s.b2_recs += n - rest;
    M.s.fallback_recs += rest;
    return true;
}
