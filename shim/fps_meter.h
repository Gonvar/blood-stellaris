/* Rendered-frame meter: main thread only, one array write per frame. */
#ifndef BS_FPS_METER_H
#define BS_FPS_METER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BS_FPS_RING 4096
#define BS_HITCH_TOP 16
#define BS_HITCH_MS 25.0

/* What was going on in a frame; the caller fills all but frame_ms. */
typedef struct {
    double frame_ms, render_ms;
    uint64_t sim_tick;
    uint32_t ticks_run, mid_renders, vblank_holds;
    bool had_daily, had_monthly, had_autosave;
} bs_hitch;

typedef struct {
    uint64_t hz;                    /* clock ticks per second */
    uint64_t last;                  /* previous frame; 0 = none since reset */
    uint64_t frames;                /* measured frame intervals */
    uint64_t total;                 /* sum of those intervals, ticks */
    uint64_t at_60;                 /* intervals short enough for 60 FPS */
    uint64_t ring[BS_FPS_RING];     /* the last intervals */
    /* hitch ledger: frames over BS_HITCH_MS, the worst first */
    uint64_t over25, over50;
    double max_ms;
    uint32_t n_top;
    bs_hitch top[BS_HITCH_TOP];
} bs_fps;

typedef struct {
    uint64_t frames;
    double duration_s, avg_fps, p50_fps, p1_low_fps, avg_ms, p95_ms, p99_ms, pct_60fps;
} bs_fps_summary;

void bs_fps_init(bs_fps *m, uint64_t hz);
/* Forget everything, including the frame in progress. */
void bs_fps_reset(bs_fps *m);
/* One frame was swapped at time `now`. Gaps over 30 s are not frames. */
void bs_fps_frame(bs_fps *m, uint64_t now);
/* The same, remembering `ctx` (may be NULL) if the frame is a hitch. */
void bs_fps_frame_ctx(bs_fps *m, uint64_t now, const bs_hitch *ctx);
/* "hitch(why) ...": counts and the 8 worst frames as ms/kind/ticks. */
void bs_fps_format_hitches(const bs_fps *m, const char *why, char *buf, size_t len);
/* The same 8 as render_ms/mid_renders/vblank_holds/sim_tick. */
void bs_fps_format_hitch_detail(const bs_fps *m, const char *why, char *buf, size_t len);
/* avg/duration/pct_60fps cover everything since the reset; the percentiles and
 * the 1% low (mean of the slowest 1% of frames) the last BS_FPS_RING frames. */
bool bs_fps_summarize(const bs_fps *m, bs_fps_summary *out);
/* p90 frame time over the last `window` ticks of intervals; false if fewer. */
bool bs_fps_window_p90(const bs_fps *m, uint64_t window, double *ms);
void bs_fps_format(const bs_fps_summary *s, const char *why, char *buf, size_t len);

#endif
