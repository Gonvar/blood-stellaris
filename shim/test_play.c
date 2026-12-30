/* Unit tests for the Phase 2C FPS meter and warp governor. */
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>

#include "fps_meter.h"
#include "gl_opt.h"
#include "perf.h"
#include "play.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
#define NEAR(a, b) ((a) > (b) - 0.05 && (a) < (b) + 0.05)

#define HZ 24000000ull
#define MS (HZ / 1000)

static void test_meter(void) {
    static bs_fps m;
    bs_fps_summary s;
    bs_fps_init(&m, HZ);
    CHECK(!bs_fps_summarize(&m, &s));
    uint64_t t = 1;
    bs_fps_frame(&m, t);
    for (int i = 0; i < 98; i++) bs_fps_frame(&m, t += 16 * MS);
    for (int i = 0; i < 2; i++) bs_fps_frame(&m, t += 100 * MS);
    bs_fps_frame(&m, t += 60 * HZ);         /* a gap is not a frame */
    CHECK(bs_fps_summarize(&m, &s));
    CHECK(s.frames == 100 && NEAR(s.duration_s, 1.768));
    CHECK(NEAR(s.avg_fps, 100 / 1.768) && NEAR(s.p50_fps, 62.5));
    CHECK(NEAR(s.p95_ms, 16) && NEAR(s.p99_ms, 100) && NEAR(s.p1_low_fps, 10));
    CHECK(NEAR(s.pct_60fps, 98));
    for (int i = 0; i < 2 * BS_FPS_RING; i++) bs_fps_frame(&m, t += 10 * MS);
    CHECK(bs_fps_summarize(&m, &s));
    CHECK(s.frames == 100 + 2 * BS_FPS_RING && NEAR(s.p99_ms, 10));
    bs_fps_reset(&m);
    bs_fps_frame(&m, t += MS);
    CHECK(!bs_fps_summarize(&m, &s));       /* no interval across a reset */
}

/* A fake idler and a fake Blood that records what the shim measured. */
static uint8_t idler[0x600];
static uint64_t seen_tick, seen_frame;
static uint32_t seen_flags, updates, answer = 5;
static uint64_t f_init(uint32_t a, uint32_t b, uint32_t c) { (void)a; (void)b; (void)c; return 7; }
static uint32_t f_update(uint64_t h, uint64_t tick, uint64_t frame, uint32_t max,
                         uint32_t paused, uint32_t single) {
    (void)h;
    updates++;
    seen_tick = tick;
    seen_frame = frame;
    seen_flags = max << 2 | paused << 1 | single;
    return max && !paused && single ? answer : 1;
}
static uint32_t f_stats(uint64_t h, bs_warp_stats *o) { (void)h; (void)o; return 0; }
static uint32_t f_free(uint64_t h) { (void)h; return 1; }

static void set_state(int speed, int paused, int multi) {
    memcpy(idler + 0x580, &speed, 4);
    idler[0x584] = (uint8_t)paused;
    idler[0x170] = (uint8_t)multi;
}

static void sim(uint64_t ticks, uint64_t each) {
    atomic_fetch_add(&bs_sim_tick, ticks);
    atomic_fetch_add(&bs_tick_time, ticks * each);
}

static void test_governor(void) {
    static int32_t tpt = 1;
    const bs_warp_api api = { f_init, f_update, f_stats, f_free, NULL };
    CHECK(bs_gov_start(&api, 60, 1, 16, &tpt, HZ));
    set_state(4, 0, 0);
    uint64_t now = 100 * HZ;
    bs_gov_before_turn(idler, now);         /* first call only snapshots */
    CHECK(tpt == 1);
    sim(2, 3 * MS);
    bs_gov_before_turn(idler, now += 10 * MS);
    CHECK(tpt == 5 && seen_flags == 5);
    CHECK(seen_tick > 2990000 && seen_tick < 3010000);
    CHECK(seen_frame > 3990000 && seen_frame < 4010000);
    updates = 0;
    bs_gov_before_turn(idler, now += 30 * MS);  /* no ticks: keep the batch */
    CHECK(tpt == 5 && updates == 0);
    sim(1, 3 * MS);                             /* ...and keep their time */
    bs_gov_before_turn(idler, now += 5 * MS);
    CHECK(updates == 1 && seen_frame > 31990000 && seen_frame < 32010000);
    set_state(4, 1, 0);                         /* a long pause is in no sample */
    bs_gov_before_turn(idler, now += MS);
    set_state(4, 0, 0);
    bs_gov_before_turn(idler, now += 8 * HZ);
    sim(2, 3 * MS);
    bs_gov_before_turn(idler, now += 10 * MS);
    CHECK(seen_frame > 3990000 && seen_frame < 4010000);
    set_state(2, 0, 0);
    bs_gov_before_turn(idler, now += MS);
    CHECK(tpt == 1 && seen_flags == 1);     /* slower speed: stock at once */
    set_state(4, 1, 0);
    bs_gov_before_turn(idler, now += MS);
    CHECK(tpt == 1 && seen_flags == 7);
    set_state(4, 0, 1);
    bs_gov_before_turn(idler, now += MS);
    CHECK(tpt == 1 && seen_flags == 4);     /* multiplayer never warps */
    set_state(4, 0, 0);
    bs_gov_before_turn(idler, now += MS);   /* primes the next sample */
    answer = 0;                             /* Blood's trap sentinel */
    tpt = 9;
    sim(2, MS);
    bs_gov_before_turn(idler, now += 5 * MS);
    CHECK(tpt == 1);
    tpt = 30;
    sim(2, MS);
    bs_gov_before_turn(idler, now += 5 * MS);
    CHECK(tpt == 30);                       /* stays off after a trap */
    bs_play_shutdown();
}

/* ---- gl_opt ------------------------------------------------------------- */

static struct { uint32_t bound, gen_next, deleted; intptr_t size; int datas, origs; } GLF;
static void f_bind(uint32_t target, uint32_t name) { CHECK(target == 0x8892); GLF.bound = name; }
static void f_data(uint32_t target, intptr_t size, const void *p, uint32_t usage) {
    CHECK(target == 0x8892 && !p && usage == 0x88E0);
    GLF.size = size;
    GLF.datas++;
}
static void f_gen(int32_t n, uint32_t *out) { for (int i = 0; i < n; i++) out[i] = ++GLF.gen_next; }
static void f_del(int32_t n, uint32_t *names) { (void)names; GLF.deleted += (uint32_t)n; }
static void f_vbup(void *dev, bs_vb *vb, const void **datas, const int32_t *counts, int n) {
    (void)dev; (void)vb; (void)datas; (void)counts; (void)n;
    GLF.origs++;
}

static void put(uint8_t *base, size_t off, const void *p) { memcpy(base + off, &p, sizeof p); }

static void upload(bs_vb *vb, int32_t c0, int32_t c1) {
    const int32_t counts[2] = { c0, c1 };
    bs_gl_vbup(NULL, vb, NULL, counts, 2);
}

static void test_orphan(void) {
    uint8_t *base = calloc(1, 0x3610000);
    CHECK(base != NULL);
    static bs_vb trail = { 32, 1000, 500 }, part = { 64, 100000, 600 },
                 other = { 16, 1000, 700 }, huge = { 16, 100000, 800 };
    void *p;
    p = &trail; put(base, 0x35f90d8, p);
    p = &part;  put(base, 0x36005f0, p);
    put(base, 0x3604710, (void *)f_bind);
    put(base, 0x3604718, (void *)f_data);
    put(base, 0x3604728, (void *)f_del);
    put(base, 0x3604730, (void *)f_gen);
    bs_gl_vbup_orig = f_vbup;

    bs_gl_vbup_config(base, true, false, false);
    upload(&trail, 10, 5);                      /* small: the whole store */
    CHECK(GLF.size == 32000 && GLF.bound == 500 && GLF.datas == 1);
    upload(&part, 10, 5);                       /* large: only what is written */
    CHECK(GLF.size == 15 * 64 && GLF.bound == 600 && GLF.datas == 2);
    upload(&part, 0, 0);
    upload(&other, 10, 0);                      /* untracked: untouched */
    CHECK(GLF.datas == 2 && GLF.origs == 4);
    bs_gl_vbup_config(base, true, true, false);
    upload(&other, 10, 0);
    upload(&huge, 10, 0);                       /* over the ORPHAN_ALL limit */
    CHECK(GLF.datas == 3 && GLF.size == 16000 && GLF.bound == 700);
    bs_gl_stats s;
    bs_gl_get_stats(&s);
    CHECK(s.orphan_calls == 3 && s.trail_calls == 1 && s.particle_calls == 2);
    CHECK(s.other_calls == 3 && s.trail_cap_bytes == 32000 && s.particle_cap_bytes == 6400000);

    bs_gl_vbup_config(base, false, false, true);
    GLF.datas = 0;
    GLF.gen_next = 1000;
    for (int i = 1; i <= 32; i++) {             /* 500, 1001..1015, then again */
        upload(&trail, 1, 0);
        CHECK(trail.name == (i % 16 ? 1000u + (uint32_t)(i % 16) : 500u));
    }
    CHECK(GLF.datas == 15);                     /* each new name sized once */
    trail.name = 2000;                          /* the engine re-created the VB */
    upload(&trail, 1, 0);
    CHECK(GLF.deleted == 15 && trail.name > 1015 && trail.name != 2000);
    free(base);
}

static struct { int n; const void *datas; const int32_t *counts; } ORIG;
static void f_vbup_rec(void *dev, bs_vb *vb, const void **datas, const int32_t *counts, int n) {
    (void)dev; (void)vb;
    ORIG.n = n;
    ORIG.datas = datas;
    ORIG.counts = counts;
}
static const void *DATA_PTR;
static void f_data_rec(uint32_t target, intptr_t size, const void *p, uint32_t usage) {
    CHECK(target == 0x8892 && usage == 0x88E0);
    DATA_PTR = p;
    GLF.size = size;
    GLF.datas++;
}

static void test_single_data(void) {
    uint8_t *base = calloc(1, 0x3610000);
    CHECK(base != NULL);
    static bs_vb part = { 4, 1000000, 600 }, small = { 16, 100, 700 };
    void *p = &part;
    put(base, 0x36005f0, p);
    put(base, 0x3604710, (void *)f_bind);
    put(base, 0x3604718, (void *)f_data_rec);
    bs_gl_vbup_orig = f_vbup_rec;
    bs_gl_vbup_config(base, true, true, false);
    bs_gl_single_data_config(true);
    bs_gl_stats before, after;
    bs_gl_get_stats(&before);

    static const uint8_t payload[1600];
    const void *datas[2] = { payload, payload };
    int32_t counts[2] = { 100, 100 };
    GLF.datas = 0;
    bs_gl_vbup(NULL, &part, datas, counts, 1);      /* one call, no SubData */
    CHECK(GLF.datas == 1 && DATA_PTR == payload && GLF.size == 400 && GLF.bound == 600);
    CHECK(ORIG.n == 0);
    bs_gl_vbup(NULL, &small, datas, counts, 1);     /* fills the whole store */
    CHECK(GLF.datas == 2 && DATA_PTR == payload && GLF.size == 1600 && ORIG.n == 0);
    counts[0] = 50;                                 /* partial small store */
    bs_gl_vbup(NULL, &small, datas, counts, 1);
    CHECK(GLF.datas == 3 && !DATA_PTR && GLF.size == 1600 && ORIG.n == 1);
    bs_gl_vbup(NULL, &part, datas, counts, 2);      /* two chunks */
    CHECK(!DATA_PTR && ORIG.n == 2);
    counts[0] = part.capacity + 1;                  /* over capacity */
    bs_gl_vbup(NULL, &part, datas, counts, 1);
    CHECK(!DATA_PTR && ORIG.n == 1);
    counts[0] = 100;
    datas[0] = NULL;
    bs_gl_vbup(NULL, &part, datas, counts, 1);
    CHECK(!DATA_PTR && ORIG.n == 1);
    bs_gl_get_stats(&after);
    CHECK(after.single_data_calls - before.single_data_calls == 2);
    bs_gl_single_data_config(false);
    free(base);
}

static bool active_flag;
static bool f_active(void) { return active_flag; }
static int slept;
static void f_sleep(const int64_t *ns) { (void)ns; slept++; }

static void test_idle_sleep(void) {
    bs_play_test_sleep(24000000, f_active, f_sleep);
    const int64_t ns = 1000000;
    active_flag = true;
    bs_play_limiter_sleep(&ns);                     /* no in-game state yet */
    set_state(4, 0, 0);
    bs_play_note_idler(idler);
    bs_play_limiter_sleep(&ns);                     /* skipped */
    active_flag = false;
    bs_play_limiter_sleep(&ns);                     /* backgrounded */
    active_flag = true;
    set_state(4, 1, 0);
    bs_play_note_idler(idler);
    bs_play_limiter_sleep(&ns);                     /* paused */
    set_state(2, 0, 0);
    bs_play_note_idler(idler);
    bs_play_limiter_sleep(&ns);                     /* normal speed */
    uint64_t skipped, passed;
    bs_play_sleep_counts(&skipped, &passed);
    CHECK(skipped == 1 && passed == 4 && slept == 4);
}

/* A stand-in NSCursor: the test does not link AppKit. */
static int cursor_sets;
static void fake_set(id self, SEL cmd) { (void)self; (void)cmd; cursor_sets++; }

static void test_cursor(void) {
    CHECK(!bs_cursor_install());
    setenv("BS_CURSOR_WINDOW_MS", "100", 1);
    Class root = objc_getClass("NSObject");
    Class cls = objc_allocateClassPair(root, "NSCursor", 0);
    CHECK(cls != NULL);
    class_addMethod(cls, sel_registerName("set"), (IMP)fake_set, "v@:");
    objc_registerClassPair(cls);
    CHECK(bs_cursor_install() && bs_cursor_install());
    id a = class_createInstance(cls, 0), b = class_createInstance(cls, 0);
    void (*send)(id, SEL) = (void (*)(id, SEL))objc_msgSend;
    const SEL set = sel_registerName("set");
    send(a, set);
    send(a, set);
    send(b, set);
    send(a, set);
    CHECK(cursor_sets == 3);
    usleep(110000);
    send(a, set);
    uint64_t passed, deduped;
    bs_cursor_counts(&passed, &deduped);
    CHECK(cursor_sets == 4 && passed == 4 && deduped == 1);
}

static void test_lod(void) {
    static bs_fps m;
    double p90;
    bs_fps_init(&m, HZ);
    uint64_t t = 1;
    bs_fps_frame(&m, t);
    for (int i = 0; i < 40; i++) bs_fps_frame(&m, t += 20 * MS);
    CHECK(!bs_fps_window_p90(&m, HZ, &p90));    /* only 0.8 s so far */
    for (int i = 0; i < 100; i++) bs_fps_frame(&m, t += 10 * MS);
    CHECK(bs_fps_window_p90(&m, HZ, &p90) && NEAR(p90, 10));

    static uint8_t trails = 1, particles = 1;
    bs_lod_start(&trails, &particles);
    CHECK(bs_lod_step(20) == 1 && !trails && particles);
    CHECK(bs_lod_step(20) == 2 && !particles);
    CHECK(bs_lod_step(20) == 2);
    CHECK(bs_lod_step(10) == 2 && bs_lod_step(10) == 2 && bs_lod_step(16) == 2);
    CHECK(bs_lod_step(10) == 2 && bs_lod_step(10) == 2);
    CHECK(bs_lod_step(10) == 1 && particles && !trails);
    bs_lod_step(20);
    bs_gl_restore();
    CHECK(trails == 1 && particles == 1);
}

static uint64_t share_tpt_seen;
static bool share_seen;
static int32_t share_tpt = 1;
static uint64_t share_tick(void *state, void *cmd) {
    (void)state; (void)cmd;
    share_tpt_seen = (uint64_t)share_tpt;
    share_seen = bs_share_active;
    return 0;
}

static void test_deadline(void) {
    const uint64_t budget = HZ / 60;
    /* 19 ms battle tick: cut before the first one, a true single tick. */
    CHECK(bs_deadline_last(0, 16, 0, 19 * MS, 50 * MS, budget));
    /* 4 ms tick, 7 ms render: run the first, the second is the last. */
    CHECK(!bs_deadline_last(0, 16, 0, 4 * MS, 7 * MS, budget));
    CHECK(bs_deadline_last(1, 16, 4 * MS, 4 * MS, 7 * MS, budget));
    CHECK(bs_deadline_last(15, 16, 0, 0, 0, budget));       /* the hard limit */
    CHECK(!bs_deadline_last(14, 16, 0, 0, 0, budget));
    CHECK(bs_share_interval(budget, 7 * MS, 0.25) == budget - 7 * MS);
    CHECK(bs_share_interval(budget, 30 * MS, 0.25) == 10 * MS);
    CHECK(bs_share_interval(budget, 30 * MS, 0.5) == 30 * MS);

    const bs_warp_api api = { f_init, f_update, f_stats, f_free, NULL };
    CHECK(bs_gov_start(&api, 60, 1, 16, &share_tpt, HZ));
    bs_play_test_deadline(16, 0.25, 19 * MS, 30 * MS);
    CHECK(!bs_tick_is_last(0));                 /* not warping yet */
    answer = 2;
    set_state(4, 0, 0);
    uint64_t now = 2000 * HZ;
    bs_gov_before_turn(idler, now);
    sim(1, MS);
    bs_gov_before_turn(idler, now += 30 * MS);
    CHECK(share_tpt == 16);                     /* max_n, not Blood's batch */
    CHECK(bs_tick_is_last(0) == 1);

    bs_tick_orig = share_tick;                  /* heavy tick: pump opened */
    bs_tick(NULL, NULL);
    CHECK(share_tpt_seen == 1 && share_seen && share_tpt == 16 && !bs_share_active);
    bs_play_test_deadline(16, 0, 19 * MS, 30 * MS);
    bs_tick(NULL, NULL);
    CHECK(share_tpt_seen == 16 && !share_seen);             /* share off */
    bs_play_test_deadline(16, 0.25, MS, MS);
    bs_tick(NULL, NULL);
    CHECK(share_tpt_seen == 16 && !share_seen);             /* light tick */

    set_state(4, 1, 0);
    bs_gov_before_turn(idler, now += MS);
    CHECK(share_tpt == 1 && !bs_tick_is_last(0));           /* paused: stock */
    bs_tick_enter_hook = NULL;
    bs_tick_exit_hook = NULL;
    bs_play_shutdown();
}

static void test_share_gate(void) {
    const uint64_t budget = HZ / 60;
    static uint8_t flag;
    static int32_t tpt = 1;
    const bs_warp_api api = { f_init, f_update, f_stats, f_free, NULL };
    CHECK(bs_gov_start(&api, 60, 1, 16, &tpt, HZ));
    bs_play_test_deadline(16, 0.35, 19 * MS, 30 * MS);
    bs_play_test_pump_flag(&flag);
    CHECK(!bs_play_share_gate());               /* call sites would reject it */
    flag = 1;
    const uint64_t t0 = __builtin_arm_rsr64("cntvct_el0");
    uint64_t yes = 0;
    for (int i = 0; i < 100000; i++) yes += bs_play_share_gate();
    const uint64_t took = __builtin_arm_rsr64("cntvct_el0") - t0;
    CHECK(yes >= 1 && yes <= 1 + took / budget);    /* no frame came: no storm */
    bs_play_test_deadline(16, 0.35, 19 * MS, 30 * MS);
    bs_play_test_pump_flag(NULL);
    CHECK(bs_play_share_gate());                /* interval 0 before a tick */
    bs_play_shutdown();
}

/* Peacetime at fastest speed: 4.83 ms ticks, 5 ms from the batch to present. */
static void test_pacing(void) {
    const uint64_t budget = HZ / 60, tick = 483 * MS / 100;
    CHECK(!bs_deadline_last(0, 16, 0, tick, 5 * MS, budget));
    CHECK(bs_deadline_last(1, 16, tick, tick, 5 * MS, budget));     /* never a third */
    CHECK(bs_deadline_last(0, 16, 2 * MS, tick, 5 * MS, budget));   /* late start */

    static int32_t tpt = 1;
    const bs_warp_api api = { f_init, f_update, f_stats, f_free, NULL };
    CHECK(bs_gov_start(&api, 60, 1, 16, &tpt, HZ));
    bs_play_test_deadline(16, 0, tick, MS);
    set_state(4, 0, 0);
    answer = 2;
    bs_gov_before_turn(idler, 3000 * HZ);
    sim(1, MS);
    bs_gov_before_turn(idler, 3000 * HZ + 10 * MS);
    uint64_t now = __builtin_arm_rsr64("cntvct_el0");
    bs_play_test_present(now);
    CHECK(!bs_tick_is_last(0));                 /* 1 ms render alone: room */
    bs_play_test_turn_end(now - 9 * MS);
    bs_play_test_present(now);                  /* but the tail is 9 ms */
    CHECK(bs_tick_is_last(0));
    bs_play_test_deadline(16, 0, tick, MS);
    now = __builtin_arm_rsr64("cntvct_el0");
    bs_play_test_present(now - 8 * MS);         /* the frame began 8 ms ago */
    CHECK(bs_tick_is_last(0));
    bs_tick_enter_hook = NULL;
    bs_tick_exit_hook = NULL;
    bs_play_shutdown();
}

/* ---- stutter guard -------------------------------------------------------- */

static struct {
    uint32_t sim_ms, render_ms;
    bool reject;                /* the call site's own checks say no */
    uint64_t yes, tpt_inside;
} SG;
static int32_t sg_tpt = 1;

static uint64_t now_ticks(void) { return __builtin_arm_rsr64("cntvct_el0"); }
static void spin(uint64_t ticks) {
    const uint64_t end = now_ticks() + ticks;
    while (now_ticks() < end) {}
}
static void sg_render(void *i, uint64_t run_sim) {
    (void)i; (void)run_sim;
    spin(SG.render_ms * MS);
    bs_play_test_present(now_ticks());
}
/* A tick of sim_ms of sim work with a pump point every 0.5 ms. */
static uint64_t sg_tick(void *state, void *cmd) {
    (void)state; (void)cmd;
    SG.tpt_inside = (uint64_t)sg_tpt;
    for (uint32_t i = 0; i < 2 * SG.sim_ms; i++) {
        spin(MS / 2);
        if (bs_share_active && bs_play_share_gate()) {
            SG.yes++;
            if (SG.reject) continue;
            spin(5 * MS);       /* the pump's work ahead of Render */
            bs_play_render(sg_render, idler, 0);
        }
    }
    return 0;
}

static uint64_t sg_run(uint32_t sim_ms, uint32_t render_ms, bool reject) {
    SG.sim_ms = sim_ms;
    SG.render_ms = render_ms;
    SG.reject = reject;
    SG.yes = 0;
    bs_play_test_present(now_ticks());
    const uint64_t t0 = now_ticks();
    bs_tick(NULL, NULL);
    return now_ticks() - t0;
}

static void sg_start(const char *guard_ms, const char *share, uint64_t now) {
    const bs_warp_api api = { f_init, f_update, f_stats, f_free, NULL };
    if (guard_ms) setenv("BS_STUTTER_GUARD_MS", guard_ms, 1);
    else unsetenv("BS_STUTTER_GUARD_MS");
    setenv("BS_SIM_SHARE_MIN", share, 1);
    bs_play_config();
    sg_tpt = 1;
    CHECK(bs_gov_start(&api, 60, 1, 16, &sg_tpt, HZ));
    bs_play_test_deadline(16, strtod(share, NULL), 4 * MS, 5 * MS);
    bs_play_test_pump_flag(NULL);
    set_state(4, 0, 0);
    answer = 2;
    bs_gov_before_turn(idler, now);
    sim(1, MS);
    bs_gov_before_turn(idler, now + 10 * MS);
    CHECK(sg_tpt == 16);
}

static void test_stutter_guard(void) {
    setenv("BS_TARGET_FPS", "60", 1);
    setenv("BS_DEADLINE_CUT", "1", 1);
    bs_tick_orig = sg_tick;
    uint64_t armed, mid, saved;

    sg_start(NULL, "0", 4000 * HZ);             /* on by default, 14 ms */
    for (int i = 0; i < 5; i++) sg_run(4, 5, false);
    bs_play_guard_counts(&armed, &mid, &saved);
    CHECK(SG.tpt_inside == 1 && sg_tpt == 16 && !bs_share_active);
    CHECK(armed == 5 && mid == 0 && saved == 0);

    bs_gov_before_turn(idler, 4000 * HZ + 200 * MS);    /* drop those ticks */
    const uint64_t took = sg_run(60, 10, false);
    bs_play_guard_counts(&armed, &mid, &saved);
    CHECK(mid >= 2 && mid <= 1 + took / (14 * MS) && saved == 1 && sg_tpt == 16);
    CHECK(SG.yes == mid);
    /* The frames (15 ms each with the pump's own work) are not tick cost. */
    bs_gov_before_turn(idler, 4000 * HZ + 400 * MS);
    CHECK(seen_tick > 58000000 && seen_tick < 69000000);

    const uint64_t rejected = sg_run(60, 10, true);     /* no storm */
    bs_play_guard_counts(&armed, &mid, &saved);
    CHECK(SG.yes >= 1 && SG.yes <= 1 + rejected / (14 * MS) && saved == 1);

    set_state(4, 1, 0);                         /* paused: not armed */
    bs_gov_before_turn(idler, 4000 * HZ + 500 * MS);
    sg_run(1, 1, false);
    uint64_t armed_after;
    bs_play_guard_counts(&armed_after, &mid, &saved);
    CHECK(SG.tpt_inside == 1 && sg_tpt == 1 && armed_after == armed);
    bs_play_shutdown();

    sg_start("0", "0", 4100 * HZ);              /* switched off */
    sg_run(30, 1, false);
    bs_play_guard_counts(&armed, &mid, &saved);
    CHECK(SG.tpt_inside == 16 && armed == 0 && mid == 0);
    bs_play_shutdown();

    sg_start(NULL, "0.25", 4200 * HZ);          /* --play60-max is covered too */
    const uint64_t long_took = sg_run(60, 5, false);    /* average tick fits */
    bs_play_guard_counts(&armed, &mid, &saved);
    CHECK(SG.tpt_inside == 1 && sg_tpt == 16 && armed == 1 && mid >= 2 && saved == 1);
    CHECK(mid <= 1 + long_took / (14 * MS));
    sg_run(30, 5, false);                       /* now heavy: the share path */
    uint64_t armed_share;
    bs_play_guard_counts(&armed_share, &mid, &saved);
    CHECK(armed_share == armed && SG.tpt_inside == 1 && SG.yes >= 1 && sg_tpt == 16);
    bs_play_shutdown();

    sg_start(NULL, "0", 4300 * HZ);             /* known heavy: ask early */
    bs_play_test_tick_costs(20 * MS, 20 * MS, 20 * MS);
    sg_run(13, 5, false);                       /* shorter than the 14 ms guard */
    CHECK(SG.yes == 1);                         /* 16.7 - 5 ms */
    bs_play_shutdown();

    sg_start(NULL, "0", 4350 * HZ);
    bs_play_test_tick_costs(20 * MS, 20 * MS, 20 * MS);
    const uint64_t refused = sg_run(60, 5, true);       /* and no storm */
    CHECK(SG.yes >= 1 && SG.yes <= 1 + refused / (HZ / 60));
    bs_play_shutdown();

    unsetenv("BS_TARGET_FPS");
    unsetenv("BS_DEADLINE_CUT");
    unsetenv("BS_STUTTER_GUARD_MS");
    unsetenv("BS_SIM_SHARE_MIN");
    bs_play_config();
    bs_tick_enter_hook = NULL;
    bs_tick_exit_hook = NULL;
}

/* ---- phase 8A ------------------------------------------------------------- */

static void test_hitches(void) {
    static bs_fps m;
    bs_fps_init(&m, HZ);
    uint64_t t = 1;
    bs_fps_frame(&m, t);
    bs_fps_frame(&m, t += 25 * MS);             /* not over the limit */
    for (int i = 0; i < 20; i++) {              /* 30..68 ms, out of order */
        const bs_hitch h = { .ticks_run = (uint32_t)i, .had_daily = true };
        bs_fps_frame_ctx(&m, t += (uint64_t)(30 + 2 * ((i * 7) % 20)) * MS, &h);
    }
    const bs_hitch save = { .had_autosave = true, .had_monthly = true, .ticks_run = 12 };
    bs_fps_frame_ctx(&m, t += 400 * MS, &save);
    CHECK(m.over25 == 21 && m.over50 == 10 && NEAR(m.max_ms, 400));
    CHECK(m.n_top == BS_HITCH_TOP);
    for (uint32_t i = 1; i < m.n_top; i++) CHECK(m.top[i - 1].frame_ms >= m.top[i].frame_ms);
    CHECK(m.top[0].had_autosave && m.top[0].ticks_run == 12);
    CHECK(NEAR(m.top[1].frame_ms, 68) && NEAR(m.top[15].frame_ms, 40));
    char buf[512];
    bs_fps_format_hitches(&m, "exit", buf, sizeof buf);
    CHECK(strstr(buf, "over25ms=21 over50ms=10 max_ms=400.0 worst=[400.0/save/12, 68.0/daily/"));
    bs_fps_format_hitch_detail(&m, "exit", buf, sizeof buf);
    CHECK(strstr(buf, "hitch_detail(exit)") && buf[strlen(buf) - 1] == ']');
    bs_fps_reset(&m);
    CHECK(!m.over25 && !m.over50 && !m.n_top && m.max_ms == 0);
}

static void env_8a(const char *smooth) {
    setenv("BS_TARGET_FPS", "60", 1);
    setenv("BS_DEADLINE_CUT", "1", 1);
    if (smooth) setenv("BS_SMOOTH_AUTOSAVE", smooth, 1);
    else unsetenv("BS_SMOOTH_AUTOSAVE");
}

static void env_8a_clear(void) {
    unsetenv("BS_TARGET_FPS");
    unsetenv("BS_DEADLINE_CUT");
    unsetenv("BS_SMOOTH_AUTOSAVE");
    unsetenv("BS_SIM_SHARE_MIN");
    bs_play_config();
    bs_tick_enter_hook = NULL;
    bs_tick_exit_hook = NULL;
}

static uint32_t save_frames, save_tpt_seen;
/* The save task's loop body: the pump, then the 1 ms sleep. */
static void f_save_sleep(const int64_t *ns) {
    (void)ns;
    save_tpt_seen = (uint32_t)sg_tpt;
    if (bs_share_active && bs_play_share_gate()) {
        save_frames++;
        idler[0x5b8] = 1;                       /* the pump's nested Idle */
        bs_play_render(sg_render, idler, 0);
        idler[0x5b8] = 0;
    }
    spin(MS);
}

static uint32_t turn_ticks;
static uint64_t f_turn(void *i, float dt) {
    (void)i; (void)dt;
    if (turn_ticks) sim(turn_ticks, MS);
    return 0;
}

static void save_wait(uint32_t ms) {
    const int64_t ns = 1000000;
    const uint64_t end = now_ticks() + ms * MS;
    while (now_ticks() < end) bs_play_save_sleep(&ns);
}

static void test_smooth_autosave(void) {
    env_8a(NULL);
    bs_play_test_save_orig(f_save_sleep);
    bs_play_test_turn_orig(f_turn);
    sg_start(NULL, "0", 5000 * HZ);
    bs_play_test_present(now_ticks());
    const uint64_t t0 = now_ticks();
    save_frames = 0;
    save_wait(120);
    const uint64_t took = now_ticks() - t0;
    CHECK(save_tpt_seen == 1 && sg_tpt == 1 && bs_share_active);
    CHECK(save_frames >= 3 && save_frames <= 1 + took / (HZ / 60));
    CHECK(bs_play_save_renders() == save_frames);
    turn_ticks = 0;
    idler[0x5b8] = 1;                           /* a pump's turn changes nothing */
    bs_play_turn(idler, 0);
    idler[0x5b8] = 0;
    CHECK(sg_tpt == 1 && bs_share_active);
    set_state(4, 1, 0);
    bs_play_turn(idler, 0);                     /* the next real turn restores */
    set_state(4, 0, 0);
    CHECK(!bs_share_active);
    bs_play_shutdown();

    sg_start(NULL, "0", 5100 * HZ);             /* ...or the next main-loop frame */
    save_wait(3);
    CHECK(sg_tpt == 1);
    bs_play_render(sg_render, idler, 1);
    CHECK(sg_tpt == 16 && !bs_share_active);
    bs_play_shutdown();

    env_8a("0");
    sg_start(NULL, "0", 5200 * HZ);
    save_frames = 0;
    save_wait(3);
    CHECK(save_tpt_seen == 16 && sg_tpt == 16 && !bs_share_active && !save_frames);
    bs_play_shutdown();
    env_8a_clear();
}

/* A CGameState: the tick of the day and the date in hours. */
static uint8_t gs[0x200];
static const uint8_t *gs_ptr = gs;
static void gs_set(int32_t tick, int32_t day) {
    const int32_t date = 43800000 + 24 * day;
    memcpy(gs + 0x8, &tick, 4);
    memcpy(gs + 0xb8, &date, 4);
}
/* micro 1 ms, daily 20 ms, monthly 40 ms */
static uint64_t cal_tick(void *state, void *cmd) {
    (void)state; (void)cmd;
    int32_t tick, date;
    memcpy(&tick, gs + 0x8, 4);
    memcpy(&date, gs + 0xb8, 4);
    uint32_t ms = 1;
    if (++tick % 10 == 0) {
        tick = 0;
        date += 24;
        ms = (date - 43800000) / 24 % 30 == 0 ? 40 : 20;
    }
    memcpy(gs + 0x8, &tick, 4);
    memcpy(gs + 0xb8, &date, 4);
    spin(ms * MS);
    return 0;
}

static void test_tick_types(void) {
    env_8a(NULL);
    sg_start("0", "0", 6000 * HZ);
    bs_play_test_gamestate(&gs_ptr);
    bs_play_test_tick_costs(0, 0, 0);
    bs_tick_orig = cal_tick;
    uint64_t cost[3];
    gs_set(0, 792000);                          /* 1 Jan 2200: day % 30 == 0 */
    for (int i = 0; i < 10; i++) bs_tick(NULL, NULL);
    bs_play_tick_costs(cost);
    CHECK(cost[0] > MS / 2 && cost[0] < 3 * MS);        /* not poisoned */
    CHECK(cost[1] >= 20 * MS && cost[2] == 0);
    gs_set(0, 792029);                          /* the next day starts a month */
    for (int i = 0; i < 10; i++) bs_tick(NULL, NULL);
    bs_play_tick_costs(cost);
    CHECK(cost[2] >= 40 * MS && cost[0] < 3 * MS && cost[1] < 30 * MS);

    bs_play_test_deadline(16, 0, 2 * MS, MS);
    bs_play_test_gamestate(&gs_ptr);
    bs_play_test_tick_costs(2 * MS, 12 * MS, 60 * MS);
    bs_play_test_present(now_ticks() - 9 * MS);
    gs_set(0, 792000);                          /* micro then micro: room */
    CHECK(!bs_tick_is_last(0));
    gs_set(8, 792000);                          /* micro then daily: cut now */
    CHECK(bs_tick_is_last(0));
    gs_set(9, 792000);                          /* the daily one, alone */
    CHECK(bs_tick_is_last(0));
    gs_set(8, 792029);                          /* micro then monthly */
    CHECK(bs_tick_is_last(0));
    bs_play_test_present(now_ticks() - 3 * MS); /* too young to present: go on */
    gs_set(8, 792000);
    CHECK(!bs_tick_is_last(0));
    bs_play_test_gamestate(NULL);
    bs_play_shutdown();
    env_8a_clear();
}

static void test_empty_passes(void) {
    env_8a(NULL);
    static uint8_t gfx[0x100];
    void *p = gfx;
    memcpy(idler + 0xd8, &p, sizeof p);
    bs_play_test_turn_orig(f_turn);
    sg_start("0", "0", 7000 * HZ);
    turn_ticks = 1;
    bs_play_turn(idler, 0);                     /* drew nothing... */
    bs_play_turn(idler, 0);
    CHECK(bs_play_empty_passes() == 1);
    bs_play_test_present(now_ticks());          /* ...this one drew */
    bs_play_turn(idler, 0);
    CHECK(bs_play_empty_passes() == 1);

    /* A cut batch is presented however soon after the last frame it ends. */
    const double stamp = 5.0;
    double seen;
    bs_play_test_deadline(16, 0, 19 * MS, MS);
    bs_play_test_present(now_ticks());
    memcpy(gfx + 0xd0, &stamp, sizeof stamp);
    bs_play_render(sg_render, idler, 1);        /* no cut, young: left alone */
    memcpy(&seen, gfx + 0xd0, sizeof seen);
    CHECK(seen == stamp);
    bs_play_test_present(now_ticks());
    CHECK(bs_tick_is_last(0));
    bs_play_render(sg_render, idler, 1);
    memcpy(&seen, gfx + 0xd0, sizeof seen);
    CHECK(seen == 0);
    memset(idler + 0xd8, 0, sizeof p);
    turn_ticks = 0;
    bs_play_shutdown();
    env_8a_clear();
}

static void test_vblank(void) {
    const uint64_t p = 8333333;
    CHECK(bs_vblank_next(100, 100, 10) == 100 && bs_vblank_next(101, 100, 10) == 110);
    CHECK(bs_vblank_next(85, 100, 10) == 90 && bs_vblank_next(100, 130, 10) == 100);
    CHECK(bs_vblank_divisor(p, 60) == 2 && bs_vblank_divisor(p, 40) == 3);
    CHECK(bs_vblank_divisor(2 * p, 60) == 1 && bs_vblank_divisor(2 * p, 120) == 1);
    CHECK(bs_vblank_cadence(0, 2, 3, 10000000) == 2);
    CHECK(bs_vblank_cadence(2, 2, 3, 18000000) == 3);
    CHECK(bs_vblank_cadence(3, 2, 3, 16500000) == 3);   /* hysteresis */
    CHECK(bs_vblank_cadence(2, 2, 3, 16500000) == 2);
    CHECK(bs_vblank_cadence(3, 2, 3, 15000000) == 2);
    CHECK(bs_vblank_cadence(2, 2, 0, 90000000) == 2);   /* no battle cadence */
    CHECK(bs_vblank_deadline(100, 2, 10, 105) == 120);
    CHECK(bs_vblank_deadline(100, 2, 10, 135) == 140);  /* late: same grid */

    env_8a(NULL);
    sg_start("0", "0", 8000 * HZ);
    bs_play_test_deadline(16, 0, 2 * MS, MS);
    uint64_t now = now_ticks(), ns = (uint64_t)((double)now * 1e9 / (double)HZ);
    bs_play_test_present(now);
    bs_play_test_vblank(true, 0, ns, p, ns);            /* a whole frame ahead */
    CHECK(!bs_tick_is_last(0));
    bs_play_test_vblank(true, 0, ns, p, ns - 12000000); /* 4.7 ms to the refresh */
    CHECK(bs_tick_is_last(0));
    bs_play_test_vblank(false, 0, 0, 0, 0);
    CHECK(!bs_tick_is_last(0));                         /* off: present anchored */
    bs_play_shutdown();
    env_8a_clear();

    if (!bs_play_vblank_start()) {
        printf("test_play: no display link, CVDisplayLink not tested\n");
        return;
    }
    uint64_t last = 0, period = 0;
    for (int i = 0; i < 100 && !bs_play_vblank(&last, &period); i++) usleep(5000);
    if (last) {
        now = now_ticks();
        ns = (uint64_t)((double)now * 1e9 / (double)HZ);
        printf("test_play: display refresh %.3f ms, last %.1f ms ago\n",
               (double)period / 1e6, ((double)ns - (double)last) / 1e6);
        CHECK(period > 3000000 && period < 50000000);
        CHECK((double)ns - (double)last < 100e6 && (double)last - (double)ns < 100e6);
    } else {
        printf("test_play: the display link never fired\n");
    }
    bs_play_vblank_stop();
    CHECK(!bs_play_vblank(&last, &period));
}

static struct { int appends, flushes, trails, updates; double dt; } FXC;
static void f_append(const void *r, int n) { (void)r; (void)n; FXC.appends++; }
static void f_flush(void *c, void *a, void *b) { (void)c; (void)a; (void)b; FXC.flushes++; }
static void f_trail(void *t, void *c) { (void)t; (void)c; FXC.trails++; }
static void f_up(void *s, const void *e, const void *d, double dt) {
    (void)s; (void)e; (void)d;
    FXC.updates++;
    FXC.dt += dt;
}

static void test_fx(void) {
    uint8_t *base = calloc(1, 0x3610000);
    CHECK(base != NULL);
    static uint8_t buckets[3 * 0x18];
    const int32_t n = 3, bytes = 64;
    memcpy(buckets + 8, &bytes, 4);
    memcpy(buckets + 2 * 0x18 + 8, &bytes, 4);  /* two of three hold data */
    put(base, 0x35c6c20, buckets);
    memcpy(base + 0x35c6c2c, &n, 4);
    bs_gl_append_orig = f_append;
    bs_gl_flush_orig = f_flush;
    bs_gl_trail_orig = f_trail;
    bs_gl_update_orig = f_up;

    bs_fx_config(base, 3, 4, true);
    for (int i = 0; i < 3; i++) bs_particle_flush(NULL, NULL, NULL);
    bs_particle_append(NULL, 1);                /* no present yet: no cap */
    CHECK(FXC.appends == 1);
    bs_fx_frame(10);
    bs_particle_append(NULL, 1);
    bs_particle_flush(NULL, NULL, NULL);        /* 2 batches */
    bs_particle_append(NULL, 1);
    bs_particle_flush(NULL, NULL, NULL);        /* 4 */
    bs_particle_append(NULL, 1);
    CHECK(FXC.appends == 3 && FXC.flushes == 5);
    bs_fx_frame(10);
    bs_particle_append(NULL, 1);
    CHECK(FXC.appends == 4);

    static uint8_t trails[400 * 0xe50];
    for (int i = 0; i < 400; i++) bs_trail_draw(trails + i * 0xe50, NULL);
    CHECK(FXC.trails == 400);                   /* the first frame is whole */
    bs_fx_frame(10);
    FXC.trails = 0;
    for (int i = 0; i < 400; i++) bs_trail_draw(trails + i * 0xe50, NULL);
    const int drawn = FXC.trails;
    CHECK(drawn > 60 && drawn < 140);
    bs_fx_frame(10);
    FXC.trails = 0;
    for (int i = 0; i < 400; i++) bs_trail_draw(trails + i * 0xe50, NULL);
    CHECK(FXC.trails == drawn);                 /* the same choice each frame */
    for (int f = 0; f < 2; f++) {
        bs_fx_frame(10);
        for (int i = 0; i < 50; i++) bs_trail_draw(trails + i * 0xe50, NULL);
    }
    FXC.trails = 0;
    bs_fx_frame(10);
    for (int i = 0; i < 50; i++) bs_trail_draw(trails + i * 0xe50, NULL);
    CHECK(FXC.trails == 50);                    /* small fleets are whole */

    static int sys;
    for (int i = 0; i < 4; i++) bs_particle_update(&sys, NULL, NULL, 0.5);
    CHECK(FXC.updates == 4 && FXC.dt == 2.0);   /* light frames: every call */
    for (int i = 0; i < 40; i++) bs_fx_frame(40);
    FXC.updates = 0;
    FXC.dt = 0;
    for (int i = 0; i < 9; i++) bs_particle_update(&sys, NULL, NULL, 0.5);
    CHECK(FXC.updates == 4 && FXC.dt == 4.0);   /* one step still carried */
    bs_particle_update(&sys, NULL, NULL, 0);    /* paused: passed through */
    CHECK(FXC.updates == 5 && FXC.dt == 4.0);
    for (int i = 0; i < 40; i++) bs_fx_frame(8);
    bs_particle_update(&sys, NULL, NULL, 0.5);
    CHECK(FXC.dt == 5.0);                       /* carried time is not lost */
    bs_fx_stats st;
    bs_fx_get_stats(&st);
    CHECK(st.emitters_dropped == 1 && st.batches_drawn == 10 && st.updates_skipped == 5);
    bs_fx_config(NULL, 0, 0, false);
    free(base);
}

static void test_real_blood(void) {
    void *lib = dlopen("../build/libblood_stellaris.dylib", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        printf("test_play: no Blood library, real governor not tested\n");
        return;
    }
    bs_warp_api api = { 0 };
    *(void **)&api.init = dlsym(lib, "bs_warp_init");
    *(void **)&api.update = dlsym(lib, "bs_warp_update");
    *(void **)&api.stats = dlsym(lib, "bs_warp_get_stats");
    *(void **)&api.free = dlsym(lib, "bs_warp_free");
    *(void **)&api.trap_code = dlsym(lib, "blood_last_trap_code");
    int32_t (*enter)(void);
    *(void **)&enter = dlsym(lib, "blood_thread_enter");
    CHECK(api.init && api.update && api.stats && api.free && enter && enter() == 0);
    if (failures) return;
    static int32_t tpt = 1;
    CHECK(bs_gov_start(&api, 60, 1, 16, &tpt, HZ));
    set_state(4, 0, 0);
    uint64_t now = 1000 * HZ;
    for (int i = 0; i < 100; i++) {         /* 1 ms ticks, 4 ms of other work */
        const uint64_t n = tpt < 2 ? 2 : (uint64_t)tpt;
        sim(n, MS);
        bs_gov_before_turn(idler, now += n * MS + 4 * MS);
    }
    printf("test_play: real Blood settles on ticks_per_turn=%d\n", tpt);
    CHECK(tpt >= 11 && tpt <= 12);          /* (16.67 - 4) / 1 */
    for (int i = 0; i < 100; i++) {         /* 100 ms ticks: keep the pump */
        const uint64_t n = tpt < 2 ? 2 : (uint64_t)tpt;
        sim(n, 100 * MS);
        bs_gov_before_turn(idler, now += n * 100 * MS + 4 * MS);
    }
    CHECK(tpt == 1);
    bs_play_shutdown();
}

static char queue_calls[64];
static unsigned queue_n;
static void clear_mesh(uint32_t q) { queue_calls[queue_n++] = (char)('a' + q); }
static void clear_emit(uint32_t q) { queue_calls[queue_n++] = (char)('A' + q); }
static void clear_other(uint32_t q) { queue_calls[queue_n++] = (char)('0' + q); }
static uintptr_t fake_cull(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e,
                           uintptr_t f, double g, double h) {
    queue_calls[queue_n++] = '.';
    return a + b + c + d + e + f + (uintptr_t)g + (uintptr_t)h;
}
static void no_render(void *p, uint64_t run_sim) { (void)p, (void)run_sim; }

/* A pump's render makes the next cull start from empty queues, once. */
static void test_queue_reset(void) {
    void (*const clear[3])(uint32_t) = { clear_mesh, clear_emit, clear_other };
    static uint8_t game[0x600];
    bs_play_test_queues(clear, (void *)fake_cull);
    bs_play_render(no_render, game, 1);
    CHECK(bs_play_cull(1, 2, 3, 4, 5, 6, 7.0, 8.0) == 36);
    CHECK(queue_n == 1);
    game[0x5b8] = 1;                        /* two pumps in one turn */
    bs_play_render(no_render, game, 0);
    bs_play_render(no_render, game, 0);
    game[0x5b8] = 0;
    queue_n = 0;
    bs_play_cull(0, 0, 0, 0, 0, 0, 0, 0);
    CHECK(queue_n == 19 && !memcmp(queue_calls, "aA0bB1cC2dD3eE4fF5.", 19));
    queue_n = 0;
    bs_play_cull(0, 0, 0, 0, 0, 0, 0, 0);
    CHECK(queue_n == 1);
}

static void test_emitter_guard(void) {
    uint8_t *base = calloc(1, 0x35c7000);
    const uintptr_t vt = (uintptr_t)base + 0x356aa68;
    static uintptr_t emitters[6][16], instance[2], inner;
    static uint8_t entries[2 * 0x20];
    static int16_t index[1] = { 1 };
    static uintptr_t list[6];
    instance[0] = (uintptr_t)&inner;
    for (int i = 0; i < 6; i++) {
        memset(emitters[i], 0, sizeof emitters[i]);
        emitters[i][0] = vt;
        emitters[i][0x70 / 8] = (uintptr_t)instance;
        list[i] = (uintptr_t)emitters[i];
    }
    emitters[1][0x70 / 8] = 0x293874;       /* the crash's garbage instance */
    emitters[2][0] = 0x1234;                /* freed and reused */
    emitters[3][0x70 / 8] = 0;              /* no instance: the game skips it */
    list[4] = 0x293874;                     /* not a pointer at all */
    const uintptr_t list_at = (uintptr_t)list, entries_at = (uintptr_t)entries,
                    index_at = (uintptr_t)index;
    const int32_t n = 6, one = 1;
    memcpy(entries + 0x20 + 0x10, &list_at, 8);
    memcpy(entries + 0x20 + 0x1c, &n, 4);
    uint8_t *used = base + 0x35c6b70 + 2 * 0x18, *types = base + 0x35c6ac8 + 2 * 0x18;
    memcpy(used + 8, &index_at, 8);
    memcpy(used + 0x14, &one, 4);
    memcpy(types + 8, &entries_at, 8);
    CHECK(bs_emitter_sanitize(base, 6) == 0);       /* out of range */
    CHECK(bs_emitter_sanitize(base, 0) == 0);       /* empty queue */
    CHECK(bs_emitter_sanitize(base, 2) == 3);
    int32_t left;
    memcpy(&left, entries + 0x20 + 0x1c, 4);
    CHECK(left == 3 && list[0] == (uintptr_t)emitters[0] &&
          list[1] == (uintptr_t)emitters[3] && list[2] == (uintptr_t)emitters[5]);
    CHECK(bs_emitter_sanitize(base, 2) == 0);

    /* Frame counters: of the 3 kept, the two with an instance and bit 0 draw. */
    emitters[0][0x68 / 8] = emitters[3][0x68 / 8] = emitters[5][0x68 / 8] = 1;
    bs_emitter_frames f;
    bs_emitter_frame_end(false);            /* no particle pass: not a frame */
    bs_emitter_note(base, 2);
    bs_emitter_note(base, 0);
    bs_emitter_frame_end(false);
    bs_emitter_note(base, 2);
    bs_emitter_frame_end(true);
    bs_emitter_note(base, 0);               /* drew, nothing queued */
    bs_emitter_note(base, 6);
    bs_emitter_frame_end(true);
    bs_emitter_get_frames(&f);
    CHECK(f.frames_with_particles == 2 && f.empty_render_frames == 1);
    CHECK(f.main_frames == 1 && f.main_emitters == 2);
    CHECK(f.pump_frames == 2 && f.pump_emitters == 2);
    CHECK(f.deduped == 0);
    CHECK(bs_emitter_listed(base, 2) == 3 && bs_emitter_listed(base, 6) == 0);
    free(base);
}

int main(void) {
    test_meter();
    test_governor();
    test_orphan();
    test_single_data();
    test_idle_sleep();
    test_cursor();
    test_lod();
    test_deadline();
    test_share_gate();
    test_pacing();
    test_stutter_guard();
    test_hitches();
    test_smooth_autosave();
    test_tick_types();
    test_empty_passes();
    test_vblank();
    test_fx();
    test_real_blood();
    test_emitter_guard();
    test_queue_reset();
    printf("test_play: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
