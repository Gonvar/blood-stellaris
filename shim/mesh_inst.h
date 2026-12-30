/*
 * Phase 6 / B3: instanced drawing of identical ships on GL 2.1.
 *
 * gfx_glsl_builder turns a float4x4 constant into
 *     #define WorldMatrix mat4(UNIFORM1[a], UNIFORM1[b], UNIFORM1[c], UNIFORM1[d])
 * once per constant buffer layout. The instanced clone of a program replaces
 * every copy with four vec4 attributes, bs_inst_m0..m3, that advance per
 * instance (ARB_instanced_arrays); gl_InstanceID is not needed.
 *
 * The game draws one representative ship of a group as usual. Right after its
 * draw call the other ships are drawn with the clone, on the same buffers,
 * textures and state. Anything that does not fit makes bs_inst_end() return
 * false, and the caller draws those ships the ordinary way.
 *
 * Animated ships (Phase 7A): the consumer's only use of object+0x70 is to upload
 * the bone palette (UNIFORM2, constant buffer slot 2) before the draw. The
 * representative's upload is copied to the clone like every other uniform, so
 * instances of a skinned ship move and turn on their own but share its pose.
 *
 * Blended skinning (W2A): where the clone's vertex shader holds the game's
 * four-influence skinning loop verbatim, it blends the four bone matrices once
 * instead. Only instances are affected; the representative keeps the stock
 * program. BS_SKIN_BLEND=0 keeps the loop.
 *
 * Env: BS_DUMP_SHADERS=dir writes each program's original and rewritten source.
 * Main thread only.
 */
#ifndef BS_MESH_INST_H
#define BS_MESH_INST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arm64_hook.h"
#include "mesh_opt.h"

typedef struct {
    char array[64];             /* uniform array holding WorldMatrix */
    int column[4];              /* its element per matrix column */
    bool skin_blended;          /* the skinning loop was replaced */
} bs_inst_layout;

/* Rewrite a vertex shader into `out`. False if the shaders do not match the
 * pattern above, the fragment shader needs WorldMatrix too, either shader reads
 * one of the matrix's array elements directly, or out is small. */
bool bs_inst_rewrite(const char *vs, const char *fs, char *out, size_t cap,
                     bs_inst_layout *layout);

/* recs[0] is the representative about to be drawn; recs[1..n-1] follow each of
 * its draws. The records must stay valid until bs_inst_end(). */
void bs_inst_begin(const bs_mesh_rec *recs, uint32_t n);
/* True if every draw since begin was followed by the other n - 1 ships. */
bool bs_inst_end(void);
/* Call after begin for a group of animated objects: it is counted apart, and with
 * rigid_only a program that reads the bone palette is not instanced. */
void bs_inst_anim_group(bool rigid_only);

/* Called after each of the game's indexed draws (type GL_UNSIGNED_SHORT,
 * index offset 0); does nothing outside begin/end. */
void bs_inst_after_draw(uint32_t mode, int32_t count, uint32_t base_vertex);

/* The GL work behind after_draw; the mesh tests replace it. */
typedef bool (*bs_inst_backend_fn)(uint32_t mode, int32_t count,
                                   const bs_mesh_rec *recs, uint32_t n);
extern bs_inst_backend_fn bs_inst_backend;
bool bs_inst_gl_draw(uint32_t mode, int32_t count, const bs_mesh_rec *recs, uint32_t n);

/* Hook the game's draw call (+0x29e806c). False if refused. */
bool bs_inst_install(const bs_image_info *img, void (*log)(const char *line));

typedef struct {
    uint64_t calls, recs, progs_ok, progs_fallback, gl_errors, mismatches,
        /* calls and instances for animated groups (also in calls and recs) */
        anim_calls, anim_recs,
        /* programs that read the bone palette (also in progs_*) */
        anim_progs_ok, anim_progs_fallback,
        /* clones with the blended bone matrix */
        skin_blend_progs;
} bs_inst_stats;
void bs_inst_get_stats(bs_inst_stats *out);
void bs_inst_reset(void);       /* stats and cached programs; the tests use it */

#endif
