/*
 * G1: GUI draw recorder and 16-texture uber shader for Stellaris v4.6.2 arm64
 * (docs/research/opus_phase10_battle_cpu.md §3).
 *
 * While gl_opt's bracket around +0x287d1bc runs on the main thread, the engine's
 * 92-entry device table points at this module: program, vertex buffer, texture,
 * blend, raster, depth, scissor and draw calls are recorded, every other slot
 * flushes, applies the recorded state through the engine's own functions and is
 * then forwarded untouched (gui_thunks.S).
 *
 * Env:
 *   BS_GUI_BATCH              1 = on (default 0)
 *   BS_GUI_BATCH_RECORD_ONLY  1 = with BS_GUI_BATCH, classify and count only;
 *                             every call still reaches the engine
 */
#ifndef BS_GUI_BATCH_H
#define BS_GUI_BATCH_H

#include <stddef.h>
#include <stdint.h>

/* Install the VB create and destroy hooks and verify the code this module
 * relies on. Call after bs_gl_setup, before the renderer exists. Returns the
 * number of installed patches (0 if disabled or binary mismatch); later calls
 * return the same number. The +0x287d560 call-site hook belongs to gl_opt. */
int bs_gui_batch_init(uintptr_t base);

/* Called from bs_gl_vbup on every VB upload chunk; `offset` and `size` are
 * bytes. Returns 1 if the upload should be deferred (shared text VB while
 * recording on the main thread), 0 to proceed with the normal upload. Always
 * mirrors stride-24 CPU bytes into the VB map. */
int bs_gui_batch_on_vb_upload(void *vb, const void *data, uint32_t offset, uint32_t size,
                              uint32_t stride);

/* True once init (or the test setup) succeeded. */
int bs_gui_batch_is_active(void);
/* Bracket one GUI list. Main thread only; nested brackets are merged. */
void bs_gui_batch_begin(void *gui);
void bs_gui_batch_end(void);

/* gui_batch(tag) mode=... frames=... draws_in=... draws_out=... batches=...
 * unsupported=... dropped_scissor=... unknown_progs=... gl_errors=... */
void bs_gui_batch_print_stats(const char *tag);

/* ---- for gl_opt ---------------------------------------------------------- */

void bs_gui_batch_set_log(void (*log)(const char *line));
/* A wrapper that table slot a68 may hold instead of +0x29e7938 (W5 counter). */
void bs_gui_batch_set_draw_alias(void *fn);
/* Draws taken off the engine so far (batched or scissored away). */
uint64_t bs_gui_batch_recorded(void);

/* ---- internals, exposed for the unit tests ------------------------------- */

typedef struct {
    uint64_t frames, draws_in, draws_out, batches, would_batch, unsupported,
        dropped_scissor, partial_scissor, unknown_progs, gl_errors, forwarded,
        deferred_uploads, stale_uploads;
} bs_gui_stats;
void bs_gui_batch_get_stats(bs_gui_stats *out);

typedef void (*bs_gui_bind_fn)(uint32_t unit, void *tex, const void *sampler, uint32_t aniso);
typedef void *(*bs_gui_vbnew_fn)(void *ctx, const void *data, uint32_t count, uint32_t stride);
typedef void (*bs_gui_vbdel_fn)(void *vb);
extern bs_gui_vbnew_fn bs_gui_vbnew_orig;
extern bs_gui_vbdel_fn bs_gui_vbdel_orig;
void *bs_gui_vb_create(void *ctx, const void *data, uint32_t count, uint32_t stride);
void bs_gui_vb_destroy(void *vb);

enum { BS_GUI_OFF, BS_GUI_BATCH, BS_GUI_RECORD_ONLY };
/* The first four are also the vertex/constant classes of the others. */
enum {
    BS_GUI_SPRITE,          /* buttonstate Up */
    BS_GUI_TEXT,            /* text */
    BS_GUI_BAR,             /* progress_startend Texture */
    BS_GUI_FLAG,            /* flag_sprite Up */
    BS_GUI_SPRITE_GREY,     /* buttonstate Disable */
    BS_GUI_ONLY_UP,         /* buttonstate_onlydisable Up */
    BS_GUI_ONLY_GREY,       /* buttonstate_onlydisable Disable */
    BS_GUI_TARGET,          /* buttonstate_rendertarget Up */
    BS_GUI_BUTTON_TEXT,     /* buttonstate TextUp.. and TextDisable */
    BS_GUI_PROGRESS,        /* progress Texture */
    BS_GUI_KINDS
};

/* `base` stands in for the game image (device table, shared text VB global).
 * Calls returning into [internal_lo, internal_hi) count as the GL backend's. */
void bs_gui_batch_test_setup(uint8_t *base, bs_gui_bind_fn bind_tex, uintptr_t internal_lo,
                             uintptr_t internal_hi, int mode);
/* Replace the body hashes of one kind. */
void bs_gui_batch_test_hashes(int kind, uint64_t vert, uint64_t frag);
/* FNV-1a of the glsl_main body without whitespace; 0 if there is none. */
uint64_t bs_gui_batch_body_hash(const char *source);

#endif
