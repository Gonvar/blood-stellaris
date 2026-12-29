/*
 * Dummy "game" for the injected shim.
 *   test_target --offsets            print hook offsets (hex) and exit
 *   test_target off|probe|active     run and verify behaviour
 *   test_target gate probe|active    same, for the typed redraw-gate hook
 *   test_target render probe|active  render hook, fed by the gate hook
 */
#include <mach-o/ldsyms.h>
#include <stdint.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

uint64_t g_value = 41, g_hot_runs;

extern uint64_t t_hot(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                      uint64_t, uint64_t, uint64_t, uint64_t, double, double);
extern uint64_t t_adrp(uint64_t), t_caller(uint64_t);
extern void t_callsite(void);
extern bool t_gate(const uint64_t *due, double slack);
extern void t_render(uint64_t counts[2], uint64_t run_sim);

typedef uint64_t (*hot_fn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                           uint64_t, uint64_t, uint64_t, uint64_t, double, double);
static volatile hot_fn hot = t_hot;

#define HOT() hot(1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2.5, 4.0)
#define HOT_RESULT 65u                  /* 1+2+...+10 + 10 */
#define SKIP_RESULT 0x5151u             /* BS_HOOK_RETVAL in the test run */

static void *off_main(void *out) {
    uint64_t ok = 0;
    for (int i = 0; i < 100; i++) ok += HOT() == HOT_RESULT;
    *(uint64_t *)out = ok;
    return NULL;
}

/* The game's own answer alternates; the shim may only turn a yes into a no. */
static int run_gate(const char *mode) {
    static bool (*volatile gate)(const uint64_t *, double) = t_gate;
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t calls = 0, due_n = 0, yes = 0, bad = 0, due = 0;
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start < 1000000000ull) {
        due = calls++ & 1;
        due_n += due;
        const bool r = gate(&due, 0.001);
        yes += r;
        bad += r && !due;
        usleep(1000);
    }
    const bool ok = !bad && (strcmp(mode, "active") == 0
        ? yes >= 10 && yes <= 18                    /* ~15 Hz for one second */
        : yes == due_n);
    printf("test_target gate %s: calls=%llu due=%llu allowed=%llu: %s\n", mode,
           calls, due_n, yes, ok ? "PASS" : "FAIL");

    /* Cost per call when the game is spinning on the gate. */
    const uint64_t n = 20000000;
    due = 1;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (uint64_t i = 0; i < n; i++) (void)gate(&due, 0.001);
    printf("test_target gate %s: %.2f ns/call\n", mode,
           (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / (double)n);
    return !ok;
}

/* One second each: a quiet (paused) game, then a spinning simulation. */
static int run_render(const char *mode) {
    static bool (*volatile gate)(const uint64_t *, double) = t_gate;
    static void (*volatile render)(uint64_t *, uint64_t) = t_render;
    uint64_t due = 0, paused[2] = { 0 }, running[2] = { 0 }, frames[2] = { 0 };
    for (int phase = 0; phase < 2; phase++) {
        uint64_t *counts = phase ? running : paused;
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start < 1000000000ull) {
            for (int i = 0; i < (phase ? 2000 : 1); i++) (void)gate(&due, 0.001);
            render(counts, 1);
            render(counts, 0);
            frames[phase]++;
            usleep(1000);
        }
    }
    /* Pump frames (run_sim == 0) are never skipped. */
    bool ok = paused[0] == frames[0] && running[0] == frames[1] && paused[1] == frames[0];
    /* 10 Hz for one second, after up to ~100 ms of detection. */
    ok &= strcmp(mode, "active") == 0 ? running[1] >= 8 && running[1] <= 120
                                      : running[1] == frames[1];
    printf("test_target render %s: paused %llu/%llu running %llu/%llu: %s\n", mode,
           paused[1], frames[0], running[1], frames[1], ok ? "PASS" : "FAIL");
    return !ok;
}

int main(int argc, char **argv) {
    const uintptr_t base = (uintptr_t)&_mh_execute_header;
    if (argc > 1 && strcmp(argv[1], "--offsets") == 0) {
        printf("%lx %lx %lx %lx %lx\n", (uintptr_t)t_hot - base, (uintptr_t)t_adrp - base,
               (uintptr_t)t_callsite - base, (uintptr_t)t_gate - base,
               (uintptr_t)t_render - base);
        return 0;
    }
    if (argc > 2 && strcmp(argv[1], "gate") == 0) return run_gate(argv[2]);
    if (argc > 2 && strcmp(argv[1], "render") == 0) return run_render(argv[2]);
    const char *mode = argc > 1 ? argv[1] : "off";
    const int active = strcmp(mode, "active") == 0;
    int failures = 0;

    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t calls = 0, ran = 0, skipped = 0, adrp_ran = 0, site_ran = 0, bad = 0;
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start < 1000000000ull) {
        const uint64_t r = HOT();
        calls++;
        if (r == HOT_RESULT) ran++;
        else if (r == SKIP_RESULT) skipped++;
        else bad++;

        const uint64_t a = t_adrp(1);
        if (a == 42) adrp_ran++;
        else if (a != SKIP_RESULT) bad++;

        const uint64_t c = t_caller(5);           /* skipped BL -> retval + 1 */
        if (c == 11) site_ran++;
        else if (c != SKIP_RESULT + 1) bad++;
        usleep(1000);
    }
    const uint64_t body_runs = g_hot_runs;

    uint64_t thread_ok = 0;
    pthread_t th;
    pthread_create(&th, NULL, off_main, &thread_ok);
    pthread_join(th, NULL);

    printf("mode=%s calls=%llu hot: ran=%llu skipped=%llu body=%llu adrp_ran=%llu "
           "site_ran=%llu off_main_ok=%llu bad=%llu\n", mode, calls, ran, skipped,
           body_runs, adrp_ran, site_ran, thread_ok, bad);

#define CHECK(c) do { if (!(c)) { printf("FAIL %s\n", #c); failures++; } } while (0)
    CHECK(bad == 0);
    CHECK(body_runs == ran);
    CHECK(thread_ok == 100);                  /* never throttled off-main */
    if (active) {
        /* 15 Hz for 1s, per hook (the stub shares one clock across the three) */
        CHECK(ran + adrp_ran + site_ran >= 12 && ran + adrp_ran + site_ran <= 18);
        CHECK(skipped > calls / 2);
    } else {
        CHECK(ran == calls && adrp_ran == calls && site_ran == calls && skipped == 0);
    }
    printf("test_target %s: %s\n", mode, failures ? "FAIL" : "PASS");
    return failures != 0;
}
