/*
 * Phase 6 / B3: group identical ships and draw each group as one ship
 * plus instances (mesh_inst.h). Included only by mesh_opt.c, after
 * mesh_batch_impl.h.
 *
 * Besides the record's matrix, the consumer +0x2559380 reads per object:
 *
 *   +0x48  16 bytes, constant c4 (+0x25596b4)
 *   +0x60  resource            +0x70 animation     +0x78 pass flags
 *   +0xb0  custom constants, +0xb8 their size, copied to c5.. (+0x25596bc)
 *   +0xc8  per level (stride 0x18) a pointer at +8 to per sub-mesh settings,
 *          stride 0x38: texture ids at +0, +4, +8, +0xc and the opaque layer's
 *          effect at +0x14 (+0x2559854..a40)
 *   +0xf8..+0x120 texture overrides, +0x128 their first slot (+0x2559a44)
 *
 * The consumer copies the record's matrix to c0..c3 unchanged, +0x48 to c4 and
 * the custom bytes to c5.. (UNIFORM1[5..] in the ship shaders: UV animation and
 * bloom, PrimaryColor, ShipVars, ...). Ships share a group only if all of it
 * except the matrix is equal byte for byte, so what the engine sets up for the
 * representative is right for every instance: same empire colour and damage
 * state group together, anything else gets its own group.
 *
 * +0x70 is read once (+0x2559608): +0x2921688 returns the object's bone palette
 * (NULL unless +0x48 or +0xb8 is set, else the pointer at +0x18, with the size
 * in vec4s at **(+0x8)), which is uploaded to slot 2 register c42. Animated
 * objects only share a group with objects in the same state: no animation, an
 * animation without a palette (nothing uploaded), or a palette of one size. The
 * poses themselves differ; the representative's is used for the whole group.
 */
#define OBJ_EXTRA 0x48
#define OBJ_CUSTOM_SIZE 0xb8
#define OBJ_SETTINGS 0xc8
#define OBJ_SLOT 0x128
#define ANIM_INFO 0x8
#define ANIM_PALETTE 0x18
#define ANIM_LIVE 0x48
#define ANIM_PENDING 0xb8
#define ANIM_MAX_VEC4 4096
#define SETTINGS_STRIDE 0x38
#define INST_MAX_SUB 16
#define INST_MAX_CUSTOM 1024
#define INST_MAX_GROUPS 4096
#define INST_BASE_SLOTS (2 * BS_MESH_MAX_RECS)
#define INST_REGS 10                    /* c4..c13 */

typedef struct {
    const uint8_t *obj, *custom, *settings;
    int32_t level, custom_size;
    uint32_t subs;
    uint32_t anim;                  /* 0 none, 1 no palette, else 2 + its size */
    uint64_t base, hash;            /* without and with the per-ship constants */
} inst_key;

static const uint8_t SETTING_FIELDS[] = { 0x0, 0x4, 0x8, 0xc, 0x14 };

static uint64_t mix(uint64_t h, const void *data, size_t len) {
    const uint8_t *p = data;
    for (; len >= 8; p += 8, len -= 8) {
        uint64_t v;
        memcpy(&v, p, sizeof v);
        h = (h ^ v) * 0x100000001b3ull;
    }
    for (; len; p++, len--) h = (h ^ *p) * 0x100000001b3ull;
    return h;
}

/* What +0x2921688 would upload for this object. */
static bool anim_state(uintptr_t obj, uint32_t *state) {
    const uintptr_t anim = ptr_at(obj + OBJ_ANIM);
    *state = 0;
    if (!anim) return true;
    if (!plausible(anim)) return false;
    *state = 1;
    uint32_t pending;
    memcpy(&pending, (const void *)(anim + ANIM_PENDING), sizeof pending);
    if ((!ptr_at(anim + ANIM_LIVE) && !pending) || !ptr_at(anim + ANIM_PALETTE)) return true;
    const uintptr_t info = ptr_at(anim + ANIM_INFO);
    /* an int: not necessarily 8-aligned */
    if (!plausible(info & ~(uintptr_t)4)) return false;
    int32_t size;
    memcpy(&size, (const void *)info, sizeof size);
    if (size < 0 || size > ANIM_MAX_VEC4) return false;
    *state = 2 + (uint32_t)size;
    return true;
}

static uint32_t inst_min_of(bool anim) {
    const uint32_t min = anim ? M.cfg.inst_anim_min : M.cfg.inst_min;
    return min > 2 ? min : 2;
}

static bool inst_key_of(const bs_mesh_rec *r, inst_key *k) {
    uintptr_t geom;
    if (!record_geometry(r, &geom, &k->subs) || k->subs > INST_MAX_SUB) return false;
    const uintptr_t obj = (uintptr_t)r->object;
    if (!anim_state(obj, &k->anim)) return false;
    k->obj = (const uint8_t *)obj;
    k->level = r->level;
    k->custom = (const uint8_t *)ptr_at(obj + OBJ_CUSTOM);
    k->custom_size = 0;
    if (k->custom) {
        memcpy(&k->custom_size, k->obj + OBJ_CUSTOM_SIZE, sizeof k->custom_size);
        if (!plausible((uintptr_t)k->custom) || k->custom_size < 0 ||
            k->custom_size > INST_MAX_CUSTOM)
            return false;
    }
    const uintptr_t levels = ptr_at(obj + OBJ_SETTINGS);
    if (!plausible(levels)) return false;
    const uintptr_t s = ptr_at(levels + (uintptr_t)r->level * LVL_STRIDE + LVL_DATA);
    if (!plausible(s)) return false;
    k->settings = (const uint8_t *)s;

    uint64_t h = 0xcbf29ce484222325ull;
    h = mix(h, k->obj + OBJ_RESOURCE, 8);
    h = mix(h, &k->level, sizeof k->level);
    h = mix(h, &k->anim, sizeof k->anim);
    h = mix(h, k->obj + OBJ_OVERRIDES, 8 * OVERRIDE_COUNT);
    h = mix(h, k->obj + OBJ_SLOT, 4);
    for (uint32_t j = 0; j < k->subs; j++)
        for (size_t f = 0; f < sizeof SETTING_FIELDS; f++)
            h = mix(h, k->settings + j * SETTINGS_STRIDE + SETTING_FIELDS[f], 4);
    k->base = h;
    h = mix(h, k->obj + OBJ_EXTRA, 16);
    k->hash = mix(h, k->custom, (size_t)k->custom_size);
    return true;
}

static bool inst_key_equal(const inst_key *a, const inst_key *b) {
    if (a->hash != b->hash || a->level != b->level || a->subs != b->subs ||
        a->anim != b->anim ||
        a->custom_size != b->custom_size || !a->custom != !b->custom ||
        memcmp(a->obj + OBJ_RESOURCE, b->obj + OBJ_RESOURCE, 8) ||
        memcmp(a->obj + OBJ_EXTRA, b->obj + OBJ_EXTRA, 16) ||
        memcmp(a->obj + OBJ_OVERRIDES, b->obj + OBJ_OVERRIDES, 8 * OVERRIDE_COUNT) ||
        memcmp(a->obj + OBJ_SLOT, b->obj + OBJ_SLOT, 4) ||
        (a->custom_size && memcmp(a->custom, b->custom, (size_t)a->custom_size)))
        return false;
    for (uint32_t j = 0; j < a->subs; j++)
        for (size_t f = 0; f < sizeof SETTING_FIELDS; f++)
            if (memcmp(a->settings + j * SETTINGS_STRIDE + SETTING_FIELDS[f],
                       b->settings + j * SETTINGS_STRIDE + SETTING_FIELDS[f], 4))
                return false;
    return true;
}

static struct { inst_key key; uint32_t first, count, at; } inst_groups[INST_MAX_GROUPS];
static uint16_t inst_slot[2 * INST_MAX_GROUPS];   /* group + 1 */
static uint16_t inst_gid[BS_MESH_MAX_RECS];       /* group + 1, 0 = ordinary */
static bs_mesh_rec inst_recs[BS_MESH_MAX_RECS], inst_rest[BS_MESH_MAX_RECS];
/* Census: records per everything-but-constants, to tell why one was left out. */
static struct { uint64_t base; uint32_t count, rec; } inst_bases[INST_BASE_SLOTS];
static uint32_t inst_base_of[BS_MESH_MAX_RECS];   /* slot + 1, 0 = no key */

/* `mask` + 1 slots are in use: a power of two, at least twice the records. */
static uint32_t inst_base_add(uint64_t base, uint32_t rec, uint32_t mask) {
    for (uint32_t s = (uint32_t)(base >> 32);; s++) {
        s &= mask;
        if (!inst_bases[s].count) {
            inst_bases[s].base = base;
            inst_bases[s].rec = rec;
        } else if (inst_bases[s].base != base) {
            continue;
        }
        inst_bases[s].count++;
        return s;
    }
}

static uint32_t inst_split(const bs_mesh_rec *src, uint32_t n) {
    uint32_t groups = 0;
    memset(inst_slot, 0, sizeof inst_slot);
    /* Only as much of the table as n records need: all of it is 2 MB. */
    uint32_t bases = 64;
    while (bases < 2 * n && bases < INST_BASE_SLOTS) bases *= 2;
    memset(inst_bases, 0, bases * sizeof *inst_bases);
    for (uint32_t i = 0; i < n; i++) {
        inst_key k;
        inst_gid[i] = 0;
        inst_base_of[i] = 0;
        const uintptr_t obj = (uintptr_t)src[i].object;
        if (plausible(obj) && *(const uint8_t *)(obj + OBJ_FLAGS)) {
            M.s.b3_skip_flags++;
            continue;
        }
        if (plausible(obj) && !M.cfg.inst_anim && ptr_at(obj + OBJ_ANIM)) {
            M.s.b3_skip_anim++;
            continue;
        }
        if (!inst_key_of(&src[i], &k)) {
            M.s.b3_skip_other++;
            continue;
        }
        inst_base_of[i] = inst_base_add(k.base, i, bases - 1) + 1;
        for (uint32_t s = (uint32_t)(k.hash >> 32);; s++) {
            s &= 2 * INST_MAX_GROUPS - 1;
            const uint32_t g = inst_slot[s];
            if (g && inst_key_equal(&inst_groups[g - 1].key, &k)) {
                inst_groups[g - 1].count++;
                inst_gid[i] = (uint16_t)g;
                break;
            }
            if (g) continue;
            if (groups < INST_MAX_GROUPS) {
                inst_groups[groups].key = k;
                inst_groups[groups].count = 1;
                inst_slot[s] = inst_gid[i] = (uint16_t)++groups;
            }
            break;
        }
    }
    return groups;
}

/* Shader register c4 + reg of an object, zero where it has no constants. */
static void inst_register(const inst_key *k, uint32_t reg, float v[4]) {
    memset(v, 0, 16);
    if (!reg) {
        memcpy(v, k->obj + OBJ_EXTRA, 16);
        return;
    }
    const size_t at = 16 * (size_t)(reg - 1);
    if (at < (size_t)k->custom_size) {
        const size_t left = (size_t)k->custom_size - at;
        memcpy(v, k->custom + at, left < 16 ? left : 16);
    }
}

/* Why does a record stay ordinary: too few like it, or only its constants? */
static void inst_census(const bs_mesh_rec *src, uint32_t i) {
    const uint32_t b = inst_base_of[i];
    if (!b) return;                             /* counted by inst_split */
    const bool anim = ptr_at((uintptr_t)src[i].object + OBJ_ANIM) != 0;
    if (inst_bases[b - 1].count < inst_min_of(anim)) {
        M.s.b3_skip_small++;
        return;
    }
    M.s.b3_skip_custom++;
    inst_key mine, first;
    if (!inst_key_of(&src[i], &mine) || !inst_key_of(&src[inst_bases[b - 1].rec], &first))
        return;
    for (uint32_t reg = 0; reg < INST_REGS; reg++) {
        float x[4], y[4];
        inst_register(&mine, reg, x);
        inst_register(&first, reg, y);
        if (!memcmp(x, y, sizeof x)) continue;
        if (!M.s.b3_diff[reg]++)
            say("mesh_instance constants differ: c%u (%g,%g,%g,%g) vs (%g,%g,%g,%g)",
                4 + reg, x[0], x[1], x[2], x[3], y[0], y[1], y[2], y[3]);
    }
}

/* Draw src[0..n). False: nothing was drawn, use another path. */
static bool inst_render(bs_mesh_queue *q, bs_mesh_render_fn orig, void *gfx,
                        const void *cam, uint64_t layer, const bs_mesh_rec *src,
                        uint32_t n, uint64_t *ret) {
    const uint32_t groups = inst_split(src, n);
    uint32_t total = 0, rest = 0;
    for (uint32_t g = 0; g < groups; g++) {
        if (inst_groups[g].count < inst_min_of(inst_groups[g].key.anim)) continue;
        inst_groups[g].first = inst_groups[g].at = total;
        total += inst_groups[g].count;
    }
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t g = inst_gid[i];
        if (g && inst_groups[g - 1].count >= inst_min_of(inst_groups[g - 1].key.anim)) {
            inst_recs[inst_groups[g - 1].at++] = src[i];
        } else {
            inst_census(src, i);
            inst_rest[rest++] = src[i];
        }
    }
    if (!total) return false;
    bs_mesh_rec *const recs = q->recs;
    const int32_t count = q->count;
    for (uint32_t g = 0; g < groups; g++) {
        const uint32_t m = inst_groups[g].count, first = inst_groups[g].first;
        const bool anim = inst_groups[g].key.anim != 0;
        if (m < inst_min_of(anim)) continue;
        bs_inst_begin(&inst_recs[first], m);
        if (anim) bs_inst_anim_group(M.cfg.inst_anim_only_rigid);
        *ret = batch_call(q, orig, gfx, cam, layer, &inst_recs[first], 1);
        if (bs_inst_end()) {
            M.s.b3_groups++;
            M.s.b3_ships += m;
            M.s.b3_anim_groups += anim;
            M.s.b3_anim_ships += anim ? m : 0;
            if (m > M.s.b3_max_group) M.s.b3_max_group = m;
        } else {                        /* the others still have to be drawn */
            memcpy(&inst_rest[rest], &inst_recs[first + 1],
                   (m - 1) * sizeof *inst_rest);
            rest += m - 1;
        }
    }
    if (rest && !(M.cfg.batch && batch_render(q, orig, gfx, cam, layer, inst_rest, rest, ret))) {
        *ret = batch_call(q, orig, gfx, cam, layer, inst_rest, rest);
        M.s.fallback_recs += rest;
    }
    q->recs = recs;
    q->count = count;
    return true;
}
