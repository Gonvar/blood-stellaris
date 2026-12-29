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
