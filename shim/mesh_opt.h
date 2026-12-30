/*
 * Phase 4A/5A: census, grouping, sub-mesh-first drawing and small-part LOD for the opaque layer-1 mesh
 * queue of Stellaris v4.6.2 arm64.
 *
 * The queue (base+0x35c68a0) is read by the consumer +0x2559380 and only by it
 * during that call, so every change is made on a private copy that is swapped
 * in for the duration of the call at +0x25319a8 and swapped out right after.
 *
 * Env:
 *   BS_MESH_CENSUS    1 = count only (the queue is left alone)
 *   BS_MESH_SORT      1 = group records by (resource, level, object flag byte)
 *   BS_MESH_BATCH     1 = draw rigid groups sub-mesh first (B2); also
 *                     BS_MESH_SUBMESH_SORT=1
 *   BS_MESH_BATCH_MIN smallest group drawn sub-mesh first (4)
 *   BS_MESH_INSTANCE  1 = draw identical rigid ships instanced (B3, mesh_inst.h)
 *   BS_MESH_INSTANCE_MIN smallest group drawn instanced (8)
 *   BS_MESH_INST_ANIM 0 = leave animated objects (+0x70) out of instancing (1);
 *                     instances of a skinned ship share one pose
 *   BS_MESH_INST_ANIM_MIN_GROUP smallest animated group drawn instanced (8)
 *   BS_MESH_INST_ANIM_ONLY_RIGID 1 = animated objects are instanced only if the
 *                     shader does not read the bone palette
 *   BS_MESH_LOD       1 = drop small records when more than BS_MESH_LOD_MIN
 *                     are queued
 *   BS_MESH_LOD_RATIO bounding radius / camera distance to drop below (0.0018)
 *   BS_MESH_LOD_PX    if set, use a projected diameter in pixels instead
 *   BS_MESH_LOD_MIN   queue size above which LOD acts (500)
 *   BS_MESH_LOD_MAX_R never drop objects with a larger world radius (0 = off)
 *   BS_MESH_HEIGHT    viewport height for pixel sizes (0 = ask GL)
 *   BS_MESH_MAX_DRAWS keep only the N largest records on screen, or N spread
 *                     evenly if the camera is unusable (0 = off; A/B)
 */
#ifndef BS_MESH_OPT_H
#define BS_MESH_OPT_H

#include <stdbool.h>
#include <stdint.h>

#include "arm64_hook.h"

typedef void (*bs_mesh_log_fn)(const char *line);

/* Read the environment and install. Call once, single-threaded. */
void bs_mesh_setup(const bs_image_info *img, bs_mesh_log_fn log);
void bs_mesh_counts(unsigned *requested, unsigned *installed);
void bs_mesh_log_stats(const char *why);
/* cot(fovy/2) * viewport height from the last usable camera (main thread);
 * 0 until a queue has been measured (LOD, census or draw cap). */
float bs_mesh_px_per_ratio(void);

/* ---- internals, exposed for the unit tests ------------------------------- */

#define BS_MESH_INIT_RECS 16384     /* preallocated on the first frame */
#define BS_MESH_MAX_RECS 65536      /* larger queues are left to the game */
#define BS_MESH_DEPTHS 4            /* nested renders with their own scratch */

typedef struct {
    int32_t level;
    uint32_t pad;
    void *object;
    float m[16];                    /* column-major world matrix */
} bs_mesh_rec;
_Static_assert(sizeof(bs_mesh_rec) == 0x50, "record stride");

typedef struct {
    void *vtable;
    bs_mesh_rec *recs;              /* +0x08 */
    int32_t capacity, count;        /* +0x10, +0x14 */
} bs_mesh_queue;
_Static_assert(sizeof(bs_mesh_queue) == 0x18, "queue layout");

typedef struct {
    bool sort, lod, census, batch, inst;
    float lod_px, lod_ratio, lod_max_r, height;   /* lod_ratio > 0 wins over lod_px */
    uint32_t lod_min, max_draws, batch_min, inst_min;
    bool inst_anim, inst_anim_only_rigid;
    uint32_t inst_anim_min;
    /* An object is trusted only if its vtable lies in [image_lo, image_hi) and
     * has these methods in slots 0x60, 0x68 and 0x78. */
    uintptr_t image_lo, image_hi, sphere_fn, bounds_fn, queue_fn;
} bs_mesh_cfg;

typedef uint64_t (*bs_mesh_render_fn)(void *gfx, const void *camera, uint64_t layer,
                                      uint64_t w3, uint64_t w4);

void bs_mesh_config(const bs_mesh_cfg *cfg);
uint64_t bs_mesh_run(bs_mesh_queue *q, bs_mesh_render_fn orig, void *gfx,
                     const void *camera, uint64_t layer, uint64_t w3, uint64_t w4);

typedef struct {
    uint64_t frames, total_recs, max_recs, distinct_res, groups, grouped_frames,
        lod_culled, capped, unknown, cam_rejected, overflow, runs_in, runs_out,
        anomalies, b2_frames, b2_calls, b2_draws, b2_runs, b2_recs, fallback_recs,
        b3_groups, b3_ships, b3_max_group,
        b3_anim_groups, b3_anim_ships,      /* also in b3_groups and b3_ships */
        /* records left out of instancing, summed over frames */
        b3_skip_small, b3_skip_anim, b3_skip_flags, b3_skip_custom, b3_skip_other,
        /* skip_custom records differing from their siblings in c4..c13 */
        b3_diff[10],
        nested_calls, max_depth,    /* depth 0 = not nested */
        grows;                      /* scratch allocations */
} bs_mesh_stats;
void bs_mesh_get_stats(bs_mesh_stats *out);
void bs_mesh_reset_stats(void);

#endif
