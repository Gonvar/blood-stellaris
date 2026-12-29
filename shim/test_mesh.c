/* Unit tests for mesh_opt: fake objects, resources, camera and queue. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mesh_opt.h"

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; \
    printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static void f_sphere(void) {}
static void f_queue(void) {}
static uintptr_t vtable[32];

typedef struct { _Alignas(16) uint8_t raw[0x100]; } blob;
static blob resources[8], objects[BS_MESH_MAX_RECS];
static bs_mesh_rec recs[BS_MESH_MAX_RECS], before[BS_MESH_MAX_RECS],
    seen[BS_MESH_MAX_RECS];
static int32_t seen_count;
static const bs_mesh_rec *seen_ptr;
static bs_mesh_queue q;
static _Alignas(16) uint8_t cam[0x200], gfx[0x100];

static uint64_t f_render(void *g, const void *c, uint64_t layer, uint64_t w3, uint64_t w4) {
    (void)g; (void)c; (void)layer; (void)w3; (void)w4;
    seen_count = q.count;
    seen_ptr = q.recs;
    memcpy(seen, q.recs, (size_t)q.count * sizeof *seen);
    return 7;
}

static void putf(uint8_t *p, size_t off, float v) { memcpy(p + off, &v, sizeof v); }
static void putp(uint8_t *p, size_t off, const void *v) { memcpy(p + off, &v, sizeof v); }

/* Eye at the origin looking down -z, 90 degree fov, 1000 px high:
 * diameter_px = radius * 1000 / distance. */
static void setup_camera(void) {
    static const float vp[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, -1, 0, 0, -2, 0 };
    memcpy(cam + 0x80, vp, sizeof vp);
    putf(gfx, 0x98, 1000.0f);
}

/* n records cycling over `kinds` resources; record i sits at distance dist(i). */
static void fill(uint32_t n, uint32_t kinds, float (*dist)(uint32_t)) {
    for (uint32_t i = 0; i < n; i++) {
        blob *o = &objects[i];
        memset(o, 0, sizeof *o);
        putp(o->raw, 0, vtable);
        putp(o->raw, 0x60, &resources[i % kinds]);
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
        .max_draws = max_draws, .image_lo = (uintptr_t)vtable,
        .image_hi = (uintptr_t)vtable + sizeof vtable,
        .sphere_fn = (uintptr_t)f_sphere, .queue_fn = (uintptr_t)f_queue };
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
    for (int i = 0; i < 8; i++) putf(resources[i].raw, 0x8c, 1.0f);
    bs_mesh_cfg c = config(false, true, 0);
    fill(1000, 4, every_other_far);         /* 10 px near, 1 px far */
    bs_mesh_stats s = run(&c, 1, 0);
    CHECK(s.lod_culled == 500 && seen_count == 500 && restored(1000) && !s.cam_rejected);
    for (int32_t i = 0; i < seen_count; i++) CHECK(index_of(&seen[i]) == (uint32_t)i * 2);

    c.sort = true;                          /* together with grouping */
    fill(1000, 5, every_other_far);
    s = run(&c, 1, 0);
    CHECK(s.lod_culled == 500 && seen_count == 500 && s.runs_out == 5 && restored(1000));
    c.sort = false;

    fill(500, 4, every_other_far);          /* not over the swarm threshold */
    CHECK(run(&c, 1, 0).lod_culled == 0 && seen_ptr == recs);

    /* Unknown objects, other vtables, animation margin, scale: kept. */
    fill(1000, 4, every_other_far);
    static uintptr_t other[32];
    memcpy(other, vtable, sizeof other);
    other[0x60 / 8] = (uintptr_t)f_queue;
    putp(objects[1].raw, 0, other);         /* vtable outside the image window */
    vtable[20] = 0;
    recs[3].m[0] = 3.0f;                    /* 3x scale: 3 px */
    s = run(&c, 1, 0);
    CHECK(s.unknown == 1 && s.lod_culled == 498 && seen_count == 502);
    q.count = 1000;
    for (int i = 0; i < 1000; i++) putp(objects[i].raw, 0x70, &resources[0]);
    c.lod_px = 1.2f;                        /* 1 px * 1.5 for animated */
    CHECK(run(&c, 1, 0).lod_culled == 0);
    c.lod_px = 2.5f;
    c.lod_max_r = 0.5f;                     /* radius cap protects big objects */
    fill(1000, 4, every_other_far);
    CHECK(run(&c, 1, 0).lod_culled == 0);
    c.lod_max_r = 0;

    fill(1000, 4, every_other_far);         /* implausible camera: no culling */
    putf(cam, 0x80 + 3 * 4, 9.0f);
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
    vtable[0x78 / 8] = (uintptr_t)f_queue;
    setup_camera();
    test_grouping();
    test_lod();
    test_speed();
    printf("test_mesh: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
