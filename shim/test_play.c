/* Unit tests for the Phase 2C FPS meter and warp governor. */
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include "fps_meter.h"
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
static uint32_t seen_flags, answer = 5;
static uint64_t f_init(uint32_t a, uint32_t b, uint32_t c) { (void)a; (void)b; (void)c; return 7; }
static uint32_t f_update(uint64_t h, uint64_t tick, uint64_t frame, uint32_t max,
                         uint32_t paused, uint32_t single) {
    (void)h;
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
    bs_gov_before_turn(idler, now += MS);   /* no ticks: keep the batch */
    CHECK(tpt == 5);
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

int main(void) {
    test_meter();
    test_governor();
    test_real_blood();
    printf("test_play: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
