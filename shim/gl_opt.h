/*
 * Phase 3 render-side patches for Stellaris v4.6.2 arm64.
 *
 * Env:
 *   BS_GL_ORPHAN      1 = orphan the trail and particle VBs before the game's
 *                     offset-0 glBufferSubData (+0x29e98c4)
 *   BS_GL_ORPHAN_ALL  1 = also orphan every other VB up to 256 KB
 *   BS_GL_VBO_RING    1 = rotate 16 GL names per tracked VB instead (A/B)
 *   BS_GL_SINGLE_DATA 1 = with BS_GL_ORPHAN, upload one-chunk writes with a
 *                     single glBufferData when the store is that size
 *   BS_GL_MT          1 = CGLEnable(kCGLCEMPEngine) once (experiment)
 *   BS_CURSOR_DEDUP   1 = drop repeated -[NSCursor set] within
 *                     BS_CURSOR_WINDOW_MS (default 1000)
 *   BS_ADAPTIVE_LOD   1 = turn trails, then particles, off while p90 > 18 ms
 *   BS_PARTICLE_CAP   N = once N particle batches are drawn in a frame, append
 *                     no more emitters (0 = off; changes visuals)
 *   BS_TRAIL_THIN     K = with more than 100 trails, draw 1 in K (0 = off;
 *                     changes visuals)
 *   BS_HALF_RATE_FX   1 = over 16 ms per frame, simulate particles every other
 *                     frame with the accumulated time step
 *   BS_EMITTER_GUARD  1 = before each particle draw, drop queued emitters that
 *                     are no longer live emitter objects (crash guard)
 *   BS_MTL_PROFILE    1 = Metal GPU profiler and GUI draw counter (mtl_prof.h)
 *   BS_GUI_BATCH      1 = bracket the GUI list for the batcher and mirror
 *                     vertex uploads to it (gui_batch.h)
 *   BS_TEX_ROTATE     1 = upload the two light textures into four names in turn
 *                     (+0x29ea964); with the profiler alone the hook only times
 *   BS_GLYPH_PBO      1 = upload new glyphs through a PBO (+0x29eaa34)
 *   BS_BACKBUFFER_MSAA 0 = no MSAA on the window back buffer (default: stock)
 *   BS_ICON_HZ        not supported: any value only logs why (see gl_opt.c)
 */
#ifndef BS_GL_OPT_H
#define BS_GL_OPT_H

#include <stdbool.h>
#include <stdint.h>

#include "arm64_hook.h"
#include "fps_meter.h"

typedef void (*bs_gl_log_fn)(const char *line);

/* Read the environment and install. Call once, single-threaded. */
void bs_gl_setup(const bs_image_info *img, bs_gl_log_fn log);
void bs_gl_counts(unsigned *requested, unsigned *installed);
void bs_gl_log_stats(const char *why);
/* Cursor dedup, the MT experiment and adaptive LOD are driven by the present hook. */
bool bs_gl_wants_present(void);
/* Adaptive LOD also needs the Render hook, for the pause flag. */
bool bs_gl_wants_render(void);
/* Main thread, after every present. */
void bs_gl_frame(const bs_fps *fps, uint64_t now, bool paused);
/* Put the game's render toggles back. */
void bs_gl_restore(void);

/* ---- internals, exposed for the unit tests ------------------------------- */

typedef struct { int32_t stride, capacity; uint32_t name; } bs_vb;
typedef void (*bs_vbup_fn)(void *dev, bs_vb *vb, const void **datas,
                           const int32_t *counts, int n);
extern bs_vbup_fn bs_gl_vbup_orig;
void bs_gl_vbup(void *dev, bs_vb *vb, const void **datas, const int32_t *counts, int n);
/* `base` stands in for the game image (VB globals and GL proc pointers). */
void bs_gl_vbup_config(const uint8_t *base, bool orphan, bool orphan_all, bool ring);
typedef struct {
    uint64_t orphan_calls, trail_calls, particle_calls, other_calls, ring_uploads,
        trail_cap_bytes, particle_cap_bytes, single_data_calls;
} bs_gl_stats;
void bs_gl_single_data_config(bool single);
void bs_gl_get_stats(bs_gl_stats *out);

/* Swizzle -[NSCursor set]; false if the class is not there. */
bool bs_cursor_install(void);
void bs_cursor_counts(uint64_t *passed, uint64_t *deduped);

/* ---- particle cap, trail thinning, half-rate particle simulation --------- */

typedef void (*bs_append_fn)(const void *records, int count);
typedef void (*bs_flush_fn)(void *ctx, void *a, void *b);
typedef void (*bs_trail_fn)(void *trail, void *camera);
typedef void (*bs_update_fn)(void *system, const void *eye, const void *dir, double dt);
extern bs_append_fn bs_gl_append_orig;
extern bs_flush_fn bs_gl_flush_orig;
extern bs_trail_fn bs_gl_trail_orig;
extern bs_update_fn bs_gl_update_orig;
void bs_particle_append(const void *records, int count);
void bs_particle_flush(void *ctx, void *a, void *b);
void bs_trail_draw(void *trail, void *camera);
void bs_particle_update(void *system, const void *eye, const void *dir, double dt);
/* `base` stands in for the game image (particle bucket globals). */
void bs_fx_config(const uint8_t *base, uint32_t cap, uint32_t trail_k, bool half_rate);
/* A frame was presented `ms` after the one before. */
void bs_fx_frame(double ms);
typedef struct {
    uint64_t batches_drawn, emitters_kept, emitters_dropped, trails_drawn,
        trails_thinned, updates_skipped, updates_run;
} bs_fx_stats;
void bs_fx_get_stats(bs_fx_stats *out);

/* ---- particle draw queue guard ------------------------------------------- */

/* Drop entries of draw queue `queue` whose vtable is not the emitter's or whose
 * instance pointer is implausible. Returns how many; `base` is the image.
 * A pointer listed twice for one type is kept once.
 * With a particle cap (bs_fx_config) it then thins each particle type, which
 * the return value does not count, and the append cutoff stays off. */
uint32_t bs_emitter_sanitize(const uint8_t *base, uint32_t queue);
/* Flicker diagnostic (main thread). _note adds the emitters draw queue `queue`
 * is about to draw (call after _sanitize: it reads them); _frame_end closes a
 * presented frame, `pump` for one rendered mid-tick. */
typedef struct {
    uint64_t frames_with_particles, empty_render_frames;
    uint64_t pump_frames, pump_emitters, main_frames, main_emitters;
    uint64_t deduped;       /* repeats _sanitize removed from a type's list */
} bs_emitter_frames;
/* Entries listed in draw queue `queue`, without reading any emitter. */
uint64_t bs_emitter_listed(const uint8_t *base, uint32_t queue);
void bs_emitter_note(const uint8_t *base, uint32_t queue);
void bs_emitter_frame_end(bool pump);
void bs_emitter_get_frames(bs_emitter_frames *out);

/* ---- light texture rotation, glyph PBO, back buffer, frame stats --------- */

typedef struct { uint32_t sampler_id, name; } bs_tex_head;    /* engine texture */
typedef void (*bs_texup_fn)(void *dev, const void *data, int w, int h, int bpp,
                            bs_tex_head *tex);
extern bs_texup_fn bs_gl_texup_orig;
void bs_gl_tex_update(void *dev, const void *data, int w, int h, int bpp, bs_tex_head *tex);
void bs_gl_tex_config(bool rotate);                         /* forgets all rings */
typedef struct { uint64_t light_calls, other_calls, rotated, recreations; } bs_tex_stats;
void bs_gl_tex_get_stats(bs_tex_stats *out);

/* Uploads (x0, y0)-(x1, y1); the engine passes x0, x1, y1, y0 in that order. */
typedef void (*bs_glyph_fn)(void *dev, const void *data, int x0, int x1, int y1, int y0,
                            int unused, void *tex);
extern bs_glyph_fn bs_gl_glyph_orig;
void bs_gl_glyph_update(void *dev, const void *data, int x0, int x1, int y1, int y0,
                        int unused, void *tex);
void bs_gl_glyph_config(bool pbo);
typedef struct { uint64_t calls, pbo_used, fallbacks, bytes; } bs_glyph_stats;
void bs_gl_glyph_get_stats(bs_glyph_stats *out);

typedef int (*bs_sdl_attr_fn)(int attr, int value);         /* SDL_GL_SetAttribute */
extern bs_sdl_attr_fn bs_gl_sdl_attr_orig;
int bs_gl_sdl_attr(int attr, int value);

/* The present hook times the swap for the frame statistics when this is true. */
bool bs_gl_times_present(void);
void bs_gl_present_sample(uint64_t present_ns, bool tick);
void bs_gl_reset_stats(void);

void bs_lod_start(uint8_t *trails, uint8_t *particles);
/* One decision per second of p90 frame time; returns the level 0..2. */
int bs_lod_step(double p90_ms);

#endif
