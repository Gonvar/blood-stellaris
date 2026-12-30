/*
 * W0: Metal GPU profiler and per-frame statistics
 * (docs/research/opus_gl_metal_deep_dive.md §5). Nothing is swizzled unless
 * bs_prof_gpu_install() is called (BS_MTL_PROFILE=1). No framework is linked.
 */
#ifndef BS_MTL_PROF_H
#define BS_MTL_PROF_H

#include <stdbool.h>
#include <stdint.h>

/* Swizzle -commit and -renderCommandEncoderWithDescriptor: on the class that
 * implements them for this device's command buffers. Idempotent. False with
 * *why set if Metal or a selector is missing. */
bool bs_prof_gpu_install(const char **why);

typedef struct {
    uint64_t commits, passes;
    double busy_ms;             /* union of the GPU intervals of completed buffers */
} bs_prof_gpu;
void bs_prof_gpu_read(bs_prof_gpu *out);        /* cumulative */
/* What the completion handler records, in seconds. Exposed for the unit test. */
void bs_prof_add_busy(double start, double end);

/* Main thread only from here on. */

/* One call of the texture update, `ns` long, in the frame being built. */
void bs_prof_tex(uint64_t ns);
/* A swapped frame: the time inside present, whether a sim tick ran in it, and
 * the cumulative GUI draw counts. The first frame, and one more than a second
 * after the last, only set the baseline. */
void bs_prof_frame(uint64_t now_ns, uint64_t present_ns, bool tick, uint64_t gui_draws,
                   uint64_t gui_pass_draws);
void bs_prof_reset(void);

typedef struct {
    uint64_t frames, commits, passes, gui_draws, gui_pass_draws, tex_calls;
    double wall_ms, gpu_busy_ms;                        /* over `frames` */
    double present_avg_ms, present_p50_ms, present_p95_ms;
    /* Time in the texture update per frame that called it. */
    double tex_notick_avg_ms, tex_notick_p50_ms, tex_tick_p50_ms;
    double tex_total_ms;                                /* all calls */
} bs_prof_summary;
void bs_prof_summarize(bs_prof_summary *out);

#endif
