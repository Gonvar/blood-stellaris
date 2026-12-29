/* Stand-in for libblood_stellaris.dylib so the shim is testable on its own. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t total_calls, allowed_calls, skipped_calls, last_render_ns, max_gap_ns;
} BsStats;

static BsStats st;
static uint64_t interval;
static int throttle;

uint64_t bs_init(uint32_t hz, uint32_t mode) {
    if (mode > 1) return 0;                /* same contract as the Blood core */
    memset(&st, 0, sizeof st);
    interval = 1000000000ull / hz;
    throttle = mode == 1;
    return 1;
}

uint32_t bs_shutdown(uint64_t h) { return h == 1; }

int32_t blood_last_trap_code(void) { return getenv("BS_STUB_TRAP") != NULL; }

uint32_t bs_should_render_midtick(uint64_t h, uint64_t now, uint32_t site) {
    (void)h; (void)site;
    if (getenv("BS_STUB_TRAP")) return 0;
    st.total_calls++;
    if (throttle && st.last_render_ns && now - st.last_render_ns < interval) {
        st.skipped_calls++;
        return 0;
    }
    if (st.last_render_ns && now - st.last_render_ns > st.max_gap_ns)
        st.max_gap_ns = now - st.last_render_ns;
    st.last_render_ns = now;
    st.allowed_calls++;
    return 1;
}

uint32_t bs_get_stats(uint64_t h, BsStats *out) {
    if (h != 1 || !out) return 0;
    *out = st;
    return 1;
}

uint32_t bs_next_render_deadline(uint64_t h, uint64_t now, uint32_t site, uint64_t *next) {
    *next = 0;
    const uint32_t r = bs_should_render_midtick(h, now, site);
    if (throttle && !getenv("BS_STUB_TRAP")) *next = st.last_render_ns + interval;
    return r;
}

static BsStats outer;
static uint64_t outer_interval, outer_calls, running_until;

uint32_t bs_set_outer_render_hz(uint64_t h, uint32_t hz) {
    outer_interval = hz ? 1000000000ull / hz : 0;
    return h == 1;
}

/* Cruder than the Blood core: "running" = 1000 gate calls since the last ask. */
uint32_t bs_should_render_outer(uint64_t h, uint64_t now, uint64_t sim_calls) {
    (void)h;
    if (getenv("BS_STUB_TRAP")) return 0;
    if (sim_calls - outer_calls >= 1000) running_until = now + 500000000ull;
    outer_calls = sim_calls;
    outer.total_calls++;
    if (throttle && now < running_until && now - outer.last_render_ns < outer_interval) {
        outer.skipped_calls++;
        return 0;
    }
    outer.last_render_ns = now;
    outer.allowed_calls++;
    return 1;
}

uint32_t bs_get_outer_stats(uint64_t h, BsStats *out) {
    if (h != 1 || !out) return 0;
    *out = outer;
    return 1;
}
