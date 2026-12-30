/* Unit tests for mesh_opt: fake objects, resources, camera and queue. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mesh_inst.h"
#include "mesh_opt.h"

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; \
    printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static void f_sphere(void) {}
static void f_queue(void) {}
/* vt+0x68 as in the game: copy the cached world sphere at object+0x7c. */
static uint32_t f_bounds(void *obj, float *out, uint32_t flag) {
    (void)flag;
    memcpy(out, (const uint8_t *)obj + 0x7c, 4 * sizeof *out);
    return 1;
}
static uintptr_t vtable[32];

typedef struct { _Alignas(16) uint8_t raw[0x140]; } blob;
static blob resources[64], objects[BS_MESH_MAX_RECS];
static bs_mesh_rec recs[BS_MESH_MAX_RECS], before[BS_MESH_MAX_RECS],
    seen[BS_MESH_MAX_RECS];
static int32_t seen_count;
static const bs_mesh_rec *seen_ptr;
static bs_mesh_queue q;
static _Alignas(16) uint8_t cam[0x200], gfx[0x100];

/* Fake level and geometry arrays for the sub-mesh tests, and a consumer that
 * filters sub-meshes exactly like +0x2559830. */
static _Alignas(16) uint8_t levels[8][0x18], geoms[8][8 * 0x158];
static struct { uint32_t obj, sub, call; } draws[4096];
static uint32_t ndraws, ncalls;
static int simulate;

static void consume(void) {
    for (int32_t i = 0; i < q.count; i++) {
        const uint8_t *o = q.recs[i].object, *res, *lvl, *g;
        memcpy(&res, o + 0x60, sizeof res);
        memcpy(&lvl, res + 0x58, sizeof lvl);
        memcpy(&g, lvl + 8, sizeof g);
        int32_t n;
        memcpy(&n, lvl + 0x14, sizeof n);
        for (int32_t j = 0; j < n; j++) {
            if ((o[0x78] | (g[j * 0x158 + 0x84] & 2)) != 0 || ndraws >= 4096) continue;
            draws[ndraws].obj = (uint32_t)((const blob *)o - objects);
            draws[ndraws].sub = (uint32_t)j;
            draws[ndraws++].call = ncalls;
            bs_inst_after_draw(4, 6, 0);
        }
    }
    ncalls++;
}

static void (*nest)(void);         /* runs once inside the next draw */

static uint64_t f_render(void *g, const void *c, uint64_t layer, uint64_t w3, uint64_t w4) {
    (void)g; (void)c; (void)layer; (void)w3; (void)w4;
    if (nest) {
        void (*const fn)(void) = nest;
        nest = NULL;
        fn();
    }
    if (q.count > BS_MESH_MAX_RECS) return 7;
    seen_count = q.count;
    seen_ptr = q.recs;
    if (simulate) consume();
    memcpy(seen, q.recs, (size_t)q.count * sizeof *seen);
    return 7;
}

static void putf(uint8_t *p, size_t off, float v) { memcpy(p + off, &v, sizeof v); }
static void putp(uint8_t *p, size_t off, const void *v) { memcpy(p + off, &v, sizeof v); }

/* Eye at the origin, cot(fovy/2) = 1, 1000 px high:
 * diameter_px = radius * 1000 / distance = ratio * 1000. */
static void setup_camera(void) {
    memset(cam, 0, sizeof cam);
    putf(cam, 0x54, 1.0f);
    putf(gfx, 0x98, 1000.0f);
}

static void set_radius(uint32_t i, float r) { putf(objects[i].raw, 0x88, r); }

/* n records cycling over `kinds` resources; record i sits at distance dist(i). */
static void fill(uint32_t n, uint32_t kinds, float (*dist)(uint32_t)) {
    for (uint32_t i = 0; i < n; i++) {
        blob *o = &objects[i];
        memset(o, 0, sizeof *o);
        putp(o->raw, 0, vtable);
        putp(o->raw, 0x60, &resources[i % kinds]);
        putf(o->raw, 0x84, -dist(i));
        set_radius(i, 1.0f);
        o->raw[0xd4] = 1;
        bs_mesh_rec *r = &recs[i];
        memset(r, 0, sizeof *r);
        r->object = o;
        r->m[0] = r->m[5] = r->m[10] = r->m[15] = 1.0f;
        r->m[14] = -dist(i);
    }
    memcpy(before, recs, n * sizeof *recs);
    q = (bs_mesh_queue){ NULL, recs, (int32_t)n + 5, (int32_t)n };
    seen_count = -1;
}

static float near_(uint32_t i) { (void)i; return 100.0f; }
static float every_other_far(uint32_t i) { return i % 2 ? 1000.0f : 100.0f; }
static float by_index(uint32_t i) { return 50.0f + (float)i; }

static bs_mesh_cfg config(bool sort, bool lod, uint32_t max_draws) {
    return (bs_mesh_cfg){ .sort = sort, .lod = lod, .lod_px = 2.5f, .lod_min = 500,
        .max_draws = max_draws, .batch_min = 4, .image_lo = (uintptr_t)vtable,
        .image_hi = (uintptr_t)vtable + sizeof vtable,
        .sphere_fn = (uintptr_t)f_sphere, .bounds_fn = (uintptr_t)f_bounds,
        .queue_fn = (uintptr_t)f_queue };
}

static bs_mesh_stats run(const bs_mesh_cfg *c, uint64_t layer, uint64_t w4) {
    bs_mesh_config(c);
    bs_mesh_reset_stats();
    CHECK(bs_mesh_run(&q, f_render, gfx, cam, layer, 0, w4) == 7);
    bs_mesh_stats s;
    bs_mesh_get_stats(&s);
    return s;
}

static int restored(uint32_t n) {
    return q.recs == recs && q.count == (int32_t)n && q.capacity == (int32_t)n + 5 &&
           !memcmp(recs, before, n * sizeof *recs);
}

static uint32_t index_of(const bs_mesh_rec *r) {
    return (uint32_t)((const blob *)r->object - objects);
}

static void test_grouping(void) {
    bs_mesh_cfg c = config(true, false, 0);
    fill(4000, 5, near_);
    const bs_mesh_stats s = run(&c, 1, 0);
    CHECK(restored(4000) && seen_ptr != recs && seen_count == 4000);
    CHECK(s.frames == 1 && s.total_recs == 4000 && s.max_recs == 4000);
    CHECK(s.distinct_res == 5 && s.groups == 5 && s.grouped_frames == 1);
    CHECK(s.runs_in == 4000 && s.runs_out == 5 && !s.anomalies);
    /* first-appearance order, stable inside, every record exactly once */
    for (int32_t i = 0; i < seen_count; i++) {
        CHECK(index_of(&seen[i]) == (uint32_t)(i / 800 + (i % 800) * 5));
        CHECK(!memcmp(&seen[i], &before[index_of(&seen[i])], sizeof *seen));
    }
    /* level and flag byte are part of the key */
    fill(64, 1, near_);
    for (int i = 0; i < 64; i += 2) recs[i].level = 1;
    for (int i = 0; i < 64; i += 4) objects[i + 1].raw[0x78] = 1;
    memcpy(before, recs, 64 * sizeof *recs);
    CHECK(run(&c, 1, 0).groups == 3 && restored(64));

    fill(31, 5, near_);                     /* small queues are left alone */
    run(&c, 1, 0);
    CHECK(seen_ptr == recs && restored(31));
    fill(100, 5, near_);
    run(&c, 2, 0);                          /* other layers and passes */
    CHECK(seen_ptr == recs);
    run(&c, 1, 1);
    CHECK(seen_ptr == recs);

    c.sort = false;                         /* census is read-only */
    c.census = true;
    fill(1000, 4, every_other_far);
    const bs_mesh_stats census = run(&c, 1, 0);
    CHECK(seen_ptr == recs && restored(1000) && census.distinct_res == 4);
}

static void test_lod(void) {
    bs_mesh_cfg c = config(false, true, 0);
    fill(1000, 4, every_other_far);         /* 10 px near, 1 px far */
    bs_mesh_stats s = run(&c, 1, 0);
    CHECK(s.lod_culled == 500 && seen_count == 500 && restored(1000) && !s.cam_rejected);
    for (int32_t i = 0; i < seen_count; i++) CHECK(index_of(&seen[i]) == (uint32_t)i * 2);

    c.lod_ratio = 0.0018f;                  /* ratio 0.01 near, 0.001 far */
    c.lod_px = 0.0f;
    fill(1000, 4, every_other_far);
    CHECK(run(&c, 1, 0).lod_culled == 500 && seen_count == 500);
    putf(cam, 0x54, 0.0f);                  /* no projection: ratio still works */
    fill(1000, 4, every_other_far);
    CHECK(run(&c, 1, 0).lod_culled == 500);
    c.lod_ratio = 0.0f;                     /* but pixel mode keeps everything */
    c.lod_px = 2.5f;
    fill(1000, 4, every_other_far);
    CHECK(run(&c, 1, 0).lod_culled == 0 && seen_ptr == recs);
    setup_camera();
    c.height = 3000.0f;                     /* explicit height: far = 3 px */
    fill(1000, 4, every_other_far);
    CHECK(run(&c, 1, 0).lod_culled == 0);
    c.height = 0.0f;
    putf(gfx, 0x98, 0.0f);                  /* the Phase 4A case: still measured */
    fill(1000, 4, every_other_far);
    s = run(&c, 1, 0);                      /* 1080 default: far = 1.08 px */
    CHECK(s.cam_rejected == 0 && s.lod_culled == 500);
    setup_camera();

    c.sort = true;                          /* together with grouping */
    fill(1000, 5, every_other_far);
    s = run(&c, 1, 0);
    CHECK(s.lod_culled == 500 && seen_count == 500 && s.runs_out == 5 && restored(1000));
    c.sort = false;

    fill(500, 4, every_other_far);          /* not over the swarm threshold */
    CHECK(run(&c, 1, 0).lod_culled == 0 && seen_ptr == recs);

    /* Unknown objects, other vtables, a bigger radius: kept. */
    fill(1000, 4, every_other_far);
    static uintptr_t other[32];
    memcpy(other, vtable, sizeof other);
    other[0x68 / 8] = (uintptr_t)f_queue;
    putp(objects[1].raw, 0, other);         /* not the verified class */
    set_radius(3, 3.0f);                    /* 3 px */
    s = run(&c, 1, 0);
    CHECK(s.unknown == 1 && s.lod_culled == 498 && seen_count == 502);
    c.lod_max_r = 0.5f;                     /* radius cap protects big objects */
    fill(1000, 4, every_other_far);
    CHECK(run(&c, 1, 0).lod_culled == 0);
    c.lod_max_r = 0;

    fill(1000, 4, every_other_far);         /* unusable camera: no culling */
    putf(cam, 0x180, __builtin_nanf(""));
    s = run(&c, 1, 0);
    CHECK(s.cam_rejected == 1 && s.lod_culled == 0 && seen_ptr == recs);
    setup_camera();

    c = config(false, false, 100);          /* closest/largest N */
    fill(1000, 4, by_index);
    s = run(&c, 1, 0);
    CHECK(seen_count == 100 && s.capped == 900 && restored(1000));
    for (int32_t i = 0; i < seen_count; i++) CHECK(index_of(&seen[i]) == (uint32_t)i);
    fill(1000, 4, near_);                   /* ties */
    CHECK(run(&c, 1, 0).capped == 900 && seen_count == 100);
    fill(1000, 4, by_index);                /* no camera: every 10th */
    putf(cam, 0x180, __builtin_nanf(""));
    s = run(&c, 1, 0);
    CHECK(seen_count == 100 && s.capped == 900 && restored(1000));
    for (int32_t i = 0; i < seen_count; i++)
        CHECK(index_of(&seen[i]) == (uint32_t)i * 10 + 9);
    setup_camera();
}

/* Resources 0..kinds-1 get `subs` sub-meshes. */
static void give_geometry(uint32_t kinds, int32_t subs) {
    memset(geoms, 0, sizeof geoms);
    for (uint32_t k = 0; k < kinds; k++) {
        putp(resources[k].raw, 0x58, levels[k]);
        putp(levels[k], 8, geoms[k]);
        memcpy(levels[k] + 0x14, &subs, sizeof subs);
    }
}

static int draw_key(const void *a, const void *b) {
    const uint32_t *x = a, *y = b;
    return x[0] != y[0] ? (x[0] < y[0] ? -1 : 1) : x[1] < y[1] ? -1 : x[1] > y[1];
}

static bs_mesh_stats simulate_run(const bs_mesh_cfg *c) {
    static uint8_t saved[sizeof geoms];
    memcpy(saved, geoms, sizeof geoms);
    ndraws = ncalls = 0;
    simulate = 1;
    const bs_mesh_stats s = run(c, 1, 0);
    simulate = 0;
    CHECK(!memcmp(saved, geoms, sizeof geoms));         /* bits restored */
    return s;
}

/* Changes of (resource, sub-mesh) between consecutive draws. */
static uint32_t switches(uint32_t kinds) {
    uint32_t n = 0;
    for (uint32_t i = 1; i < ndraws; i++)
        n += draws[i].sub != draws[i - 1].sub ||
             draws[i].obj % kinds != draws[i - 1].obj % kinds;
    return n;
}

static void test_batch(void) {
    static struct { uint32_t obj, sub, call; } plain[4096];
    bs_mesh_cfg c = config(true, false, 0);
    give_geometry(3, 3);
    geoms[2][1 * 0x158 + 0x84] = 2;         /* a transparent sub-mesh */
    fill(300, 3, near_);
    putp(objects[0].raw, 0x70, &resources[0]);          /* skinned */
    putp(objects[1].raw, 0xb0, &resources[0]);          /* custom constants */
    putp(objects[2].raw, 0x100, &resources[0]);         /* texture override */
    objects[3].raw[0xd4] = 0;                           /* level out of range */
    simulate_run(&c);
    const uint32_t nplain = ndraws, grouped_switches = switches(3);
    memcpy(plain, draws, sizeof draws);
    CHECK(nplain == 800);

    c.batch = true;
    fill(300, 3, near_);
    putp(objects[0].raw, 0x70, &resources[0]);
    putp(objects[1].raw, 0xb0, &resources[0]);
    putp(objects[2].raw, 0x100, &resources[0]);
    objects[3].raw[0xd4] = 0;
    const bs_mesh_stats s = simulate_run(&c);
    CHECK(restored(300) && !s.anomalies);
    CHECK(s.b2_frames == 1 && s.b2_runs == 3 && s.fallback_recs == 4 && s.b2_recs == 296);
    CHECK(s.b2_calls == 3 && ncalls == 4 && ndraws == nplain);
    CHECK(switches(3) < grouped_switches / 10);
    /* each batched pass draws one sub-mesh; fallback records only in the last */
    for (uint32_t i = 0; i < ndraws; i++) {
        if (draws[i].call < 3) CHECK(draws[i].sub == draws[i].call && draws[i].obj >= 4);
        else CHECK(draws[i].obj < 4);
    }
    qsort(plain, nplain, sizeof *plain, draw_key);      /* same draws, each once */
    qsort(draws, ndraws, sizeof *draws, draw_key);
    for (uint32_t i = 0; i < nplain; i++)
        CHECK(plain[i].obj == draws[i].obj && plain[i].sub == draws[i].sub);

    give_geometry(3, 1);                    /* one sub-mesh: nothing to gain */
    fill(300, 3, near_);
    bs_mesh_stats t = simulate_run(&c);
    CHECK(t.b2_calls == 0 && ncalls == 1 && ndraws == 300 && restored(300));
    give_geometry(3, 9);                    /* more than supported */
    fill(30, 3, near_);
    CHECK(simulate_run(&c).b2_calls == 0 && ndraws == 270);
    give_geometry(3, 2);                    /* small groups stay ordinary */
    fill(9, 3, near_);
    CHECK(simulate_run(&c).b2_calls == 0 && ndraws == 18);
    fill(12, 3, near_);                     /* unsorted small queue: runs of 1 */
    CHECK(simulate_run(&c).b2_calls == 0 && ndraws == 24);
    fill(16, 1, near_);                     /* one group, not sorted, batched */
    t = simulate_run(&c);
    CHECK(t.b2_calls == 2 && ncalls == 2 && ndraws == 32 && restored(16));
}

/* Per sub-mesh settings shared by all objects unless a test changes them. */
static _Alignas(16) uint8_t settings[2][8 * 0x38], setting_levels[2][0x18];
static uint32_t inst_calls;
static bool refuse_instancing;

/* Stands in for the GL draw: the last sub-mesh drawn, for every other ship. */
static bool fake_backend(uint32_t mode, int32_t count, const bs_mesh_rec *list, uint32_t n) {
    CHECK(mode == 4 && count == 6);
    if (refuse_instancing) return false;
    inst_calls++;
    for (uint32_t i = 1; i < n && ndraws < 4096; i++) {
        draws[ndraws].obj = (uint32_t)((const blob *)list[i].object - objects);
        draws[ndraws].sub = draws[ndraws - i].sub;
        draws[ndraws++].call = ncalls;
    }
    return true;
}

static void fill_inst(uint32_t n) {
    fill(n, 3, near_);
    for (uint32_t i = 0; i < n; i++) {
        putp(objects[i].raw, 0xc8, setting_levels[0]);
        recs[i].m[12] = before[i].m[12] = (float)i;
    }
}

static uint32_t times_drawn(uint32_t obj, uint32_t sub) {
    uint32_t c = 0;
    for (uint32_t i = 0; i < ndraws; i++) c += draws[i].obj == obj && draws[i].sub == sub;
    return c;
}

/* The fields +0x2921688 reads. */
typedef struct { _Alignas(16) uint8_t raw[0xc0]; } anim;

static void test_instance_anim(bs_mesh_cfg c) {
    static int32_t size[2] = { 200, 100 };
    static float palette[4];
    static anim anims[4];                   /* 200, 200 live, 100, no palette */
    memset(anims, 0, sizeof anims);
    for (int i = 0; i < 3; i++) {
        putp(anims[i].raw, 0x8, &size[i == 2]);
        putp(anims[i].raw, 0x18, palette);
        anims[i].raw[0xb8] = 1;
    }
    anims[1].raw[0xb8] = 0;
    putp(anims[1].raw, 0x48, palette);
    c.inst_anim = true;
    c.inst_anim_min = 8;
    for (int refuse = 0; refuse < 2; refuse++) {
        refuse_instancing = refuse;
        give_geometry(1, 2);
        fill_inst(100);
        for (uint32_t i = 0; i < 100; i++)
            putp(objects[i].raw, 0x60, &resources[0]);
        /* 0..39 rigid, 40..79 palette 200, 80..91 palette 100, 92..99 none */
        for (uint32_t i = 40; i < 80; i++) putp(objects[i].raw, 0x70, &anims[i % 2]);
        for (uint32_t i = 80; i < 92; i++) putp(objects[i].raw, 0x70, &anims[2]);
        for (uint32_t i = 92; i < 100; i++) putp(objects[i].raw, 0x70, &anims[3]);
        objects[0].raw[0x78] = 1;           /* another pass: never instanced */
        const bs_mesh_stats s = simulate_run(&c);
        CHECK(restored(100) && !s.anomalies);
        for (uint32_t i = 1; i < 100; i++)
            CHECK(times_drawn(i, 0) == 1 && times_drawn(i, 1) == 1);
        CHECK(s.b3_skip_flags == 1 && !s.b3_skip_anim && !s.b3_skip_small);
        CHECK(s.b3_groups == (refuse ? 0u : 4u) && s.b3_anim_groups == (refuse ? 0u : 3u));
        CHECK(s.b3_anim_ships == (refuse ? 0u : 60u));
    }
    refuse_instancing = false;
    give_geometry(1, 1);
    c.inst_anim_min = 16;                   /* only the animated threshold moves */
    fill_inst(52);
    for (uint32_t i = 0; i < 52; i++) putp(objects[i].raw, 0x60, &resources[0]);
    for (uint32_t i = 40; i < 52; i++) putp(objects[i].raw, 0x70, &anims[0]);
    bs_mesh_stats s = simulate_run(&c);
    CHECK(s.b3_groups == 1 && !s.b3_anim_groups && s.b3_skip_small == 12 && ndraws == 52);
    c.inst_anim = false;
    fill_inst(52);
    for (uint32_t i = 0; i < 52; i++) putp(objects[i].raw, 0x60, &resources[0]);
    for (uint32_t i = 40; i < 52; i++) putp(objects[i].raw, 0x70, &anims[0]);
    s = simulate_run(&c);
    CHECK(s.b3_groups == 1 && s.b3_skip_anim == 12 && ndraws == 52);
}

static void test_instance(void) {
    bs_inst_backend = fake_backend;
    memset(settings, 0, sizeof settings);
    for (int i = 0; i < 2; i++) putp(setting_levels[i], 8, settings[i]);
    settings[1][0x14] = 9;                  /* another effect */
    static float custom[3][16];
    memset(custom, 0, sizeof custom);
    custom[2][0] = 1.0f;
    bs_mesh_cfg c = config(true, false, 0);
    c.inst = true;
    c.inst_min = 8;
    for (int refuse = 0; refuse < 2; refuse++) {
        refuse_instancing = refuse;
        give_geometry(3, 2);
        fill_inst(300);
        putp(objects[0].raw, 0x70, &resources[0]);              /* skinned */
        putp(objects[3].raw, 0xc8, setting_levels[1]);          /* other effect */
        for (uint32_t i = 1; i < 300; i += 3) {                 /* custom: two values */
            const int k = i % 2 ? 2 : 0;
            putp(objects[i].raw, 0xb0, custom[k]);
            objects[i].raw[0xb8] = sizeof custom[0];
        }
        /* Equal bytes in another allocation share the group. */
        putp(objects[4].raw, 0xb0, custom[1]);
        inst_calls = 0;
        const bs_mesh_stats s = simulate_run(&c);
        CHECK(restored(300) && !s.anomalies && ndraws == 600);
        for (uint32_t i = 0; i < 300; i++)
            CHECK(times_drawn(i, 0) == 1 && times_drawn(i, 1) == 1);
        /* resource 0, resource 2, and resource 1 once per custom value */
        CHECK(s.b3_groups == (refuse ? 0 : 4) && inst_calls == (refuse ? 0 : 8));
        CHECK(s.fallback_recs == (refuse ? 296u : 2u));
        CHECK(ncalls == 5);                 /* one per group, one for the rest */
        CHECK(s.b3_skip_anim == 1 && s.b3_skip_small == 1 && !s.b3_skip_custom);
        CHECK(s.b3_ships == (refuse ? 0u : 298u) && (refuse || s.b3_max_group == 100));
    }
    refuse_instancing = false;
    give_geometry(3, 1);                    /* one damaged ship among equals */
    fill_inst(96);
    putp(objects[5].raw, 0xb0, custom[2]);
    objects[5].raw[0xb8] = sizeof custom[0];
    bs_mesh_stats d = simulate_run(&c);
    CHECK(d.b3_groups == 3 && d.b3_skip_custom == 1 && !d.b3_skip_small && ndraws == 96);
    CHECK(d.b3_diff[1] == 1 && !d.b3_diff[0] && !d.b3_diff[2]);
    give_geometry(3, 1);                    /* small groups: ordinary path */
    fill_inst(21);
    CHECK(simulate_run(&c).b3_groups == 0 && ncalls == 1 && ndraws == 21);
    test_instance_anim(c);
    fill_inst(96);                          /* with B2 behind it */
    c.batch = true;
    CHECK(simulate_run(&c).b3_groups == 3 && ndraws == 96);
    bs_inst_backend = bs_inst_gl_draw;
}

/* A nested render builds its own queue while the outer one's scratch is the
 * queue, draws it, and puts the fields back. */
enum { INNER = 20000 };
static bs_mesh_rec inner[2][INNER];
static int inner_level;
static const bs_mesh_rec *outer_list[BS_MESH_DEPTHS + 2];
static uint32_t nest_levels;

static void nested_render(void) {
    static bs_mesh_rec snapshot[BS_MESH_DEPTHS + 2][INNER];
    const int level = inner_level++;
    bs_mesh_rec *const list = q.recs;
    const int32_t count = q.count, capacity = q.capacity;
    outer_list[level] = list;
    CHECK(count <= INNER);
    memcpy(snapshot[level], list, (size_t)count * sizeof *list);
    bs_mesh_rec *const mine = inner[level & 1];
    static bs_mesh_rec own[BS_MESH_DEPTHS + 2][INNER];
    bs_mesh_rec *const use = level < 2 ? mine : own[level];
    for (uint32_t i = 0; i < INNER; i++) use[i] = recs[(i + (uint32_t)level + 1) % INNER];
    q.recs = use;
    q.count = q.capacity = INNER;
    if (inner_level < (int)nest_levels) nest = nested_render;
    CHECK(bs_mesh_run(&q, f_render, gfx, cam, 1, 0, 0) == 7);
    CHECK(q.recs == use && q.count == INNER);
    q.recs = list;
    q.count = count;
    q.capacity = capacity;
    CHECK(!memcmp(snapshot[level], list, (size_t)count * sizeof *list));
}

static void test_growth_and_nesting(void) {
    bs_mesh_cfg c = config(true, false, 0);
    static const uint32_t sizes[] = { 16385, 24576, BS_MESH_MAX_RECS };
    for (int k = 0; k < 3; k++) {
        const uint32_t n = sizes[k];
        fill(n, 40, near_);
        const bs_mesh_stats s = run(&c, 1, 0);
        CHECK(!s.overflow && s.max_recs == n && s.runs_out == 40 && !s.anomalies);
        CHECK(restored(n) && seen_count == (int32_t)n && seen_ptr != recs);
        for (uint32_t i = 0; i < n; i++)
            CHECK(!memcmp(&seen[i], &before[index_of(&seen[i])], sizeof *seen));
        fill(n, 40, near_);                 /* steady state: nothing allocated */
        CHECK(!run(&c, 1, 0).grows);
    }
    fill(64, 4, near_);                     /* past the cap: the game's own path */
    q.count = BS_MESH_MAX_RECS + 1;
    CHECK(run(&c, 1, 0).overflow == 1);

    /* All-unique resources at the cap of one size: the hash table still ends. */
    fill(32768, 64, near_);
    static blob unique[32768];
    for (uint32_t i = 0; i < 32768; i++) putp(objects[i].raw, 0x60, &unique[i]);
    CHECK(run(&c, 1, 0).groups == 32768);

    for (nest_levels = 1; nest_levels <= BS_MESH_DEPTHS + 1; nest_levels++) {
        fill(INNER, 7, near_);
        inner_level = 0;
        nest = nested_render;
        const bs_mesh_stats s = run(&c, 1, 0);
        const uint32_t deepest = nest_levels < BS_MESH_DEPTHS ? nest_levels
                                                              : BS_MESH_DEPTHS;
        CHECK(inner_level == (int)nest_levels && !s.overflow && !s.anomalies);
        CHECK(s.nested_calls == nest_levels && s.max_depth == deepest);
        CHECK(restored(INNER));
        /* Every depth that swapped the queue has a list of its own. */
        for (uint32_t i = 0; i < deepest; i++) {
            CHECK(outer_list[i] != recs);
            for (uint32_t j = 0; j < i; j++) CHECK(outer_list[i] != outer_list[j]);
        }
    }

    c.batch = c.inst = true;                /* B2/B3 stay with the outermost */
    c.inst_min = c.batch_min = 8;
    give_geometry(3, 1);
    nest_levels = 1;
    fill(INNER, 3, near_);
    inner_level = 0;
    nest = nested_render;
    CHECK(!run(&c, 1, 0).overflow && restored(INNER));
    nest = NULL;
    printf("test_mesh: 16385..%u records and depth %d nesting, overflow=0\n",
           (unsigned)BS_MESH_MAX_RECS, BS_MESH_DEPTHS);
}

static void test_speed(void) {
    bs_mesh_cfg c = config(true, false, 0);
    fill(4000, 40, near_);
    bs_mesh_config(&c);
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < 200; i++) bs_mesh_run(&q, f_render, gfx, cam, 1, 0, 0);
    const double us = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 200e3;
    printf("test_mesh: group 4000 records %.1f us (incl. a 320 KB test copy)\n", us);
}

int main(void) {
    vtable[0x60 / 8] = (uintptr_t)f_sphere;
    vtable[0x68 / 8] = (uintptr_t)f_bounds;
    vtable[0x78 / 8] = (uintptr_t)f_queue;
    setup_camera();
    test_grouping();
    test_lod();
    test_batch();
    test_instance();
    test_growth_and_nesting();
    test_speed();
    printf("test_mesh: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
