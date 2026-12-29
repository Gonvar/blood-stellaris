/* Loads libblood_stellaris.dylib the way the shim does and checks exact results.
 *
 *   clang -std=c11 -O2 -Wall -Wextra -Werror -I../build tests_c/smoke_test.c \
 *         -o /tmp/bs_smoke && /tmp/bs_smoke ../build/libblood_stellaris.dylib
 */
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "blood_stellaris.h"

#define MS 1000000ull

#define SYMBOLS(X) \
    X(bs_init) X(bs_shutdown) X(bs_should_render_midtick) X(bs_get_stats) \
    X(bs_get_site_calls) X(bs_next_render_deadline) X(bs_set_outer_render_hz) \
    X(bs_should_render_outer) X(bs_get_outer_stats) X(bs_graph_new) X(bs_graph_path) X(bs_graph_free) \
    X(bs_graph_all_from) X(bs_warp_init) X(bs_warp_update) X(bs_warp_get_stats) X(bs_warp_free) \
    X(blood_last_trap_code) X(blood_thread_enter) X(blood_thread_leave)

#define DECLARE(name) static __typeof__(&name) p_##name;
SYMBOLS(DECLARE)

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            exit(1); \
        } \
    } while (0)

/* The call ran without trapping and returned `want`. */
#define CALL_EQ(expr, want) \
    do { \
        unsigned long long got_ = (unsigned long long)(expr); \
        CHECK(p_blood_last_trap_code() == 0); \
        CHECK(got_ == (unsigned long long)(want)); \
    } while (0)

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void check_probe(void) {
    uint64_t h = p_bs_init(60, 0);
    CHECK(p_blood_last_trap_code() == 0 && h != 0);
    const uint64_t at[] = {1, 2, 3, 40, 41};
    for (int i = 0; i < 5; i++) CALL_EQ(p_bs_should_render_midtick(h, at[i] * MS, 7), 1);
    blood_stellaris_BsStats s = {0};
    CALL_EQ(p_bs_get_stats(h, &s), 1);
    CHECK(s.total_calls == 5 && s.allowed_calls == 5 && s.skipped_calls == 0);
    CHECK(s.last_render_ns == 41 * MS && s.max_gap_ns == 37 * MS);
    CALL_EQ(p_bs_get_site_calls(h, 7), 5);
    CALL_EQ(p_bs_shutdown(h), 1);
}

static void check_throttle(void) {
    uint64_t h = p_bs_init(100, 1); /* one render per 10 ms */
    CHECK(p_blood_last_trap_code() == 0 && h != 0);
    CALL_EQ(p_bs_should_render_midtick(h, 5 * MS, 1), 1);
    CALL_EQ(p_bs_should_render_midtick(h, 6 * MS, 1), 0);
    CALL_EQ(p_bs_should_render_midtick(h, 15 * MS - 1, 2), 0);
    CALL_EQ(p_bs_should_render_midtick(h, 15 * MS, 2), 1);
    CALL_EQ(p_bs_should_render_midtick(h, 40 * MS, 1), 1);
    blood_stellaris_BsStats s = {0};
    CALL_EQ(p_bs_get_stats(h, &s), 1);
    CHECK(s.total_calls == 5 && s.allowed_calls == 3 && s.skipped_calls == 2);
    CHECK(s.last_render_ns == 40 * MS && s.max_gap_ns == 25 * MS);
    CALL_EQ(p_bs_shutdown(h), 1);
    CALL_EQ(p_bs_shutdown(h), 0);
    CALL_EQ(p_bs_should_render_midtick(h, 41 * MS, 1), 1); /* dead handle fails open */
    CALL_EQ(p_bs_get_stats(h, &s), 0);
}

static void check_deadline_and_outer(void) {
    uint64_t h = p_bs_init(100, 1), next = 99;
    CALL_EQ(p_bs_next_render_deadline(h, 5 * MS, 1, &next), 1);
    CHECK(next == 15 * MS);
    CALL_EQ(p_bs_next_render_deadline(h, 6 * MS, 1, &next), 0);
    CHECK(next == 15 * MS);
    CALL_EQ(p_bs_set_outer_render_hz(h, 10), 1);
    /* 1,000 gate calls per ms: the sim is running, so 10 Hz applies. */
    uint64_t rendered = 0;
    for (uint64_t t = 1; t <= 2000; t++)
        rendered += p_bs_should_render_outer(h, t * MS, t * 1000);
    CHECK(rendered >= 118 && rendered <= 122); /* ~100 free, then ~19 paced */
    blood_stellaris_BsStats s = {0};
    CALL_EQ(p_bs_get_outer_stats(h, &s), 1);
    CHECK(s.allowed_calls == rendered && s.max_gap_ns == 100 * MS);
    CALL_EQ(p_bs_shutdown(h), 1);
    CALL_EQ(p_bs_next_render_deadline(h, 7 * MS, 1, &next), 1);
    CHECK(next == 0);
    CALL_EQ(p_bs_should_render_outer(h, 7 * MS, 0), 1);
}

/* A refused call returns 0 and leaves a trap record; the next call clears it. */
static void check_trap_reporting(void) {
    uint64_t h = p_bs_init(60, 1);
    CHECK(p_bs_get_stats(h, NULL) == 0);
    CHECK(p_blood_last_trap_code() != 0);
    CALL_EQ(p_bs_shutdown(h), 1);
}

#define CALLS_PER_THREAD 200000

static void *hammer(void *arg) {
    uint64_t h = *(uint64_t *)arg;
    CHECK(p_blood_thread_enter() == 0);
    for (int i = 0; i < CALLS_PER_THREAD; i++) {
        uint32_t r = p_bs_should_render_midtick(h, now_ns(), 3);
        CHECK(p_blood_last_trap_code() == 0 && r <= 1);
    }
    p_blood_thread_leave();
    return NULL;
}

/* Contention must never trap or corrupt: a busy handle just answers 1. */
static void check_threads(void) {
    uint64_t h = p_bs_init(60, 1);
    pthread_t a, b;
    CHECK(pthread_create(&a, NULL, hammer, &h) == 0);
    CHECK(pthread_create(&b, NULL, hammer, &h) == 0);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    blood_stellaris_BsStats s = {0};
    CALL_EQ(p_bs_get_stats(h, &s), 1);
    CHECK(s.allowed_calls + s.skipped_calls == s.total_calls);
    CHECK(s.total_calls > 0 && s.total_calls <= 2 * CALLS_PER_THREAD);
    printf("contention: %llu of %d calls recorded\n",
           (unsigned long long)s.total_calls, 2 * CALLS_PER_THREAD);
    CALL_EQ(p_bs_shutdown(h), 1);
}

static void bench_pacer(void) {
    uint64_t h = p_bs_init(60, 1);
    const int calls = 2000000;
    uint64_t sink = 0, start = now_ns();
    for (int i = 0; i < calls; i++) sink += p_bs_should_render_midtick(h, (uint64_t)i * 1000, 1);
    double per = (double)(now_ns() - start) / calls;
    CHECK(p_blood_last_trap_code() == 0 && sink == 120);
    printf("bs_should_render_midtick: %.1f ns/call\n", per);
    CALL_EQ(p_bs_shutdown(h), 1);
}

static void check_warp(void) {
    /* 10 fps: 100 ms budget, 20 ms frame, 2 ms ticks -> 40 ticks. */
    uint64_t h = p_bs_warp_init(10, 2, 100);
    CHECK(p_blood_last_trap_code() == 0 && h != 0);
    CALL_EQ(p_bs_warp_update(h, 2 * MS, 20 * MS, 1, 1, 1), 1); /* paused */
    CALL_EQ(p_bs_warp_update(h, 2 * MS, 20 * MS, 0, 0, 1), 1); /* slow speed */
    CALL_EQ(p_bs_warp_update(h, 2 * MS, 20 * MS, 1, 0, 0), 1); /* multiplayer */
    const uint32_t ramp[] = {2, 3, 4, 5, 6, 7, 8, 10, 12, 15, 18, 22, 27, 33, 40, 40};
    uint64_t sum = 0;
    for (size_t i = 0; i < sizeof ramp / sizeof *ramp; i++) {
        CALL_EQ(p_bs_warp_update(h, 2 * MS, 20 * MS, 1, 0, 1), ramp[i]);
        sum += ramp[i];
    }
    blood_stellaris_BsWarpStats s = {0};
    CALL_EQ(p_bs_warp_get_stats(h, &s), 1);
    CHECK(s.updates == 19 && s.warp_updates == 16 && s.idle_updates == 3);
    CHECK(s.current_n == 40 && s.sum_n == sum);
    CHECK(s.ema_tick_ns == 2 * MS && s.ema_frame_ns == 20 * MS);
    CALL_EQ(p_bs_warp_free(h), 1);
    CALL_EQ(p_bs_warp_free(h), 0);
    CALL_EQ(p_bs_warp_update(h, 2 * MS, 20 * MS, 1, 0, 1), 1); /* dead handle */
    CALL_EQ(p_bs_warp_get_stats(h, &s), 0);
}

/* Every row entry must equal the targeted query for that destination. */
static void check_rows(uint64_t h, uint32_t stars) {
    static uint16_t hops[1001];
    static uint64_t costs[1001];
    static uint32_t path[1000];
    const uint32_t sources[] = {0, 7, 499, 999};
    for (int k = 0; k < 4; k++) {
        hops[stars] = 12345;
        costs[stars] = 67890;
        CALL_EQ(p_bs_graph_all_from(h, sources[k], hops, costs, stars + 1), 1);
        CHECK(hops[stars] == 12345 && costs[stars] == 67890);
        for (uint32_t dst = 0; dst < stars; dst++) {
            uint32_t len = 0;
            uint64_t cost = 0;
            CALL_EQ(p_bs_graph_path(h, sources[k], dst, path, stars, &len, &cost), 1);
            CHECK(hops[dst] == len - 1 && costs[dst] == cost);
        }
    }
    /* Either output may be NULL. */
    static uint16_t only_hops[1000];
    static uint64_t only_costs[1000];
    CALL_EQ(p_bs_graph_all_from(h, 999, only_hops, NULL, stars), 1);
    CALL_EQ(p_bs_graph_all_from(h, 999, NULL, only_costs, stars), 1);
    CHECK(memcmp(only_hops, hops, sizeof only_hops) == 0);
    CHECK(memcmp(only_costs, costs, sizeof only_costs) == 0);
    CALL_EQ(p_bs_graph_all_from(h, 999, NULL, NULL, stars), 1);
    /* Refusals write nothing. */
    only_hops[0] = 4242;
    CALL_EQ(p_bs_graph_all_from(h, 0, only_hops, NULL, stars - 1), 0);
    CALL_EQ(p_bs_graph_all_from(h, stars, only_hops, NULL, stars), 0);
    CALL_EQ(p_bs_graph_all_from(0, 0, only_hops, NULL, stars), 0);
    CHECK(only_hops[0] == 4242);

    const int queries = 20000;
    uint32_t x = 2463534242u;
    uint64_t start = now_ns();
    for (int i = 0; i < queries; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        CHECK(p_bs_graph_all_from(h, x % stars, hops, costs, stars) == 1);
    }
    double per = (double)(now_ns() - start) / queries;
    CHECK(p_blood_last_trap_code() == 0);
    printf("bs_graph_all_from (1000 stars, full row): %.1f us/query\n", per / 1000.0);
}

/* Unreachable stars get the sentinels. */
static void check_unreachable_row(void) {
    const blood_stellaris_BsLane lanes[] = {{0, 1, 5}, {2, 3, 7}};
    uint64_t h = p_bs_graph_new(4, lanes, 2, NULL, 0, NULL, 0, 0, 100);
    CHECK(p_blood_last_trap_code() == 0 && h != 0);
    uint16_t hops[4];
    uint64_t costs[4];
    CALL_EQ(p_bs_graph_all_from(h, 0, hops, costs, 4), 1);
    CHECK(hops[0] == 0 && costs[0] == 0 && hops[1] == 1 && costs[1] == 5);
    CHECK(hops[2] == UINT16_MAX && hops[3] == UINT16_MAX);
    CHECK(costs[2] == UINT64_MAX && costs[3] == UINT64_MAX);
    CALL_EQ(p_bs_graph_free(h), 1);
}

static void check_graph(void) {
    /* 1,000 stars on a 40x25 grid, 20 gateways, 400 relays in the west. */
    enum { COLS = 40, ROWS = 25, STARS = COLS * ROWS };
    static blood_stellaris_BsLane lanes[2 * STARS];
    static uint32_t relays[400], gateways[20], path[STARS];
    size_t n_lanes = 0, n_relays = 0;
    for (uint32_t i = 0; i < STARS; i++) {
        uint32_t col = i % COLS, row = i / COLS;
        if (col + 1 < COLS) lanes[n_lanes++] = (blood_stellaris_BsLane){i, i + 1, 100};
        if (row + 1 < ROWS) lanes[n_lanes++] = (blood_stellaris_BsLane){i, i + COLS, 100};
        if (col < 16) relays[n_relays++] = i;
    }
    for (uint32_t g = 0; g < 20; g++) gateways[g] = g * 50 + 7;
    CHECK(n_relays == 400);

    uint64_t h = p_bs_graph_new(STARS, lanes, n_lanes, gateways, 20, relays, n_relays, 50, 40);
    CHECK(p_blood_last_trap_code() == 0 && h != 0);

    uint32_t len = 0;
    uint64_t cost = 0;
    /* Two relay lanes at 40 each. */
    CALL_EQ(p_bs_graph_path(h, 0, 2, path, STARS, &len, &cost), 1);
    CHECK(len == 3 && cost == 80 && path[0] == 0 && path[1] == 1 && path[2] == 2);
    /* Gateway to gateway is one hop. */
    CALL_EQ(p_bs_graph_path(h, 7, 957, path, STARS, &len, &cost), 1);
    CHECK(len == 2 && cost == 50 && path[0] == 7 && path[1] == 957);
    CALL_EQ(p_bs_graph_path(h, 0, 2, path, 2, &len, &cost), 3);
    CHECK(len == 3);
    CALL_EQ(p_bs_graph_path(h, 0, STARS, path, STARS, &len, &cost), 0);

    const int queries = 20000;
    uint32_t x = 2463534242u;
    uint64_t start = now_ns();
    for (int i = 0; i < queries; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        uint32_t src = x % STARS;
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        CHECK(p_bs_graph_path(h, src, x % STARS, path, STARS, &len, &cost) == 1);
    }
    double per = (double)(now_ns() - start) / queries;
    CHECK(p_blood_last_trap_code() == 0);
    printf("bs_graph_path (1000 stars, random pairs): %.1f us/query, %.0f queries/s\n",
           per / 1000.0, 1e9 / per);
    check_rows(h, STARS);
    CALL_EQ(p_bs_graph_free(h), 1);
    CALL_EQ(p_bs_graph_free(h), 0);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s path/to/libblood_stellaris.dylib\n", argv[0]);
        return 2;
    }
    void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
#define LOAD(name) \
    p_##name = (__typeof__(p_##name))dlsym(lib, #name); \
    CHECK(p_##name != NULL);
    SYMBOLS(LOAD)

    check_probe();
    check_throttle();
    check_deadline_and_outer();
    check_trap_reporting();
    check_threads();
    bench_pacer();
    check_warp();
    check_unreachable_row();
    check_graph();
    puts("smoke test: PASS");
    return 0;
}
