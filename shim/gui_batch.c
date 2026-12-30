/*
 * G1: see gui_batch.h. Offsets are from the image base of Stellaris v4.6.2
 * arm64; structure layouts are from the disassembly of the functions verified
 * in bs_gui_batch_init.
 */
#include <ctype.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arm64_hook.h"
#include "gl_opt.h"
#include "gui_batch.h"

#define SLOTS 92
#define TABLE_OFFSET 0x35d29d8ull
#define TEXT_VB_OFFSET 0x3602050ull
#define BIND_TEX_OFFSET 0x29eb13cull
#define BACKEND_LO 0x29e62dcull     /* the GL device functions */
#define BACKEND_HI 0x29fc000ull
#define SLOT(off) (((off) - 0x9d8) / 8)

/* Engine structures. S = *(uint8_t **)ctx. */
#define S_MODE 0x08
#define S_BLEND 0x0c
#define S_DEPTH 0x30
#define S_RASTER 0x54
#define S_PROGRAM 0x70
#define S_BLEND_DEFAULT 0x80
#define S_DEPTH_DEFAULT 0x88
#define S_RASTER_DEFAULT 0x90
#define S_TEX_DEFAULT 0x98
#define S_ANISO 0xa8
#define S_HEIGHT 0xac
#define S_CB 0xc8                   /* + 16 * slot: int vec4 count, +8 cb * */
#define S_VB 0x128
#define S_VB_OFFSET 0x148
#define S_VB_STRIDE 0x158
#define S_LAYOUT_DIRTY 0x168
#define BLEND_BYTES 36
#define DEPTH_BYTES 36
#define RASTER_BYTES 16
#define RASTER_SCISSOR 0x0c

#define GL_TRIANGLES 0x0004
#define GL_TRIANGLE_STRIP 0x0005
#define GL_UNSIGNED_BYTE 0x1401
#define GL_FLOAT 0x1406
#define GL_BGRA 0x80E1
#define GL_RGBA 0x1908
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_NEAREST 0x2600
#define GL_TEXTURE0 0x84C0
#define GL_TEXTURE_FILTER_CONTROL 0x8500
#define GL_TEXTURE_LOD_BIAS 0x8501
#define GL_VIEWPORT 0x0BA2
#define GL_SCISSOR_BOX 0x0C10
#define GL_CURRENT_PROGRAM 0x8B8D
#define GL_MAX_TEXTURE_IMAGE_UNITS 0x8872
#define GL_ARRAY_BUFFER 0x8892
#define GL_STREAM_DRAW 0x88E0
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_SHADER_TYPE 0x8B4F
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_SHADER_SOURCE_LENGTH 0x8B88

#define UNITS 16
#define FLAGS 9
#define FLAG_FLOATS 32
#define FLAG_CB 54                  /* floats of flag_sprite's constants */
#define RING 4
#define MAX_INPUT 8192              /* vertices of one draw */
#define BATCH_VERTS 65536
#define COPY_CREATE_MAX 4096
#define COPY_MAX (4u * 1024 * 1024)
#define BUCKETS 4096
#define PROGRAMS 512
#define MAX_SOURCE (256 * 1024)
#define UNKNOWN_LOGS 64

#define GL_FUNCS(X) \
    X(uint32_t, GetError, (void)) \
    X(void, GetIntegerv, (uint32_t, int *)) \
    X(void, GetAttachedShaders, (uint32_t, int, int *, uint32_t *)) \
    X(void, GetShaderiv, (uint32_t, uint32_t, int *)) \
    X(void, GetShaderSource, (uint32_t, int, int *, char *)) \
    X(uint32_t, CreateShader, (uint32_t)) \
    X(void, ShaderSource, (uint32_t, int, const char *const *, const int *)) \
    X(void, CompileShader, (uint32_t)) \
    X(void, GetShaderInfoLog, (uint32_t, int, int *, char *)) \
    X(void, DeleteShader, (uint32_t)) \
    X(uint32_t, CreateProgram, (void)) \
    X(void, AttachShader, (uint32_t, uint32_t)) \
    X(void, BindAttribLocation, (uint32_t, uint32_t, const char *)) \
    X(void, LinkProgram, (uint32_t)) \
    X(void, GetProgramiv, (uint32_t, uint32_t, int *)) \
    X(void, DeleteProgram, (uint32_t)) \
    X(int, GetUniformLocation, (uint32_t, const char *)) \
    X(void, Uniform1iv, (int, int, const int *)) \
    X(void, Uniform4fv, (int, int, const float *)) \
    X(void, UseProgram, (uint32_t)) \
    X(void, GenBuffers, (int, uint32_t *)) \
    X(void, BindBuffer, (uint32_t, uint32_t)) \
    X(void, BufferData, (uint32_t, intptr_t, const void *, uint32_t)) \
    X(void, BufferSubData, (uint32_t, intptr_t, intptr_t, const void *)) \
    X(void, VertexAttribPointer, (uint32_t, int, uint32_t, uint8_t, int, const void *)) \
    X(void, VertexAttribDivisorARB, (uint32_t, uint32_t)) \
    X(void, EnableVertexAttribArray, (uint32_t)) \
    X(void, DisableVertexAttribArray, (uint32_t)) \
    X(void, GenTextures, (int, uint32_t *)) \
    X(void, ActiveTexture, (uint32_t)) \
    X(void, BindTexture, (uint32_t, uint32_t)) \
    X(void, TexImage2D, (uint32_t, int, int, int, int, int, uint32_t, uint32_t, const void *)) \
    X(void, TexParameteri, (uint32_t, uint32_t, int)) \
    X(void, TexEnvf, (uint32_t, uint32_t, float)) \
    X(void, DrawArrays, (uint32_t, int, int))

#define DECLARE(ret, name, args) static ret (*gl##name) args;
GL_FUNCS(DECLARE)

typedef void (*program_fn)(void *ctx, const uint8_t *prog);
typedef void (*vbbind_fn)(void *ctx, uint32_t n, bs_vb *const *vbs, uint32_t first,
                          const int32_t *offsets, const int32_t *strides);
typedef void (*textures_fn)(void *ctx, uint32_t n, void *const *tex, uint32_t stages,
                            uint32_t first, const void *const *samplers);
typedef void (*state_fn)(void *ctx, const void *state);
typedef void (*draw_fn)(void *ctx, int32_t count, int32_t first);

extern char bs_gui_stubs[];         /* gui_thunks.S */
void *bs_gui_forward(uint32_t slot, const void *arg);

bs_gui_vbnew_fn bs_gui_vbnew_orig;
bs_gui_vbdel_fn bs_gui_vbdel_orig;

enum {
    A10 = SLOT(0xa10), A18 = SLOT(0xa18), A9E8 = SLOT(0x9e8), A58 = SLOT(0xa58),
    B50 = SLOT(0xb50), B48 = SLOT(0xb48), AF8 = SLOT(0xaf8), B00 = SLOT(0xb00),
    AD0 = SLOT(0xad0), B08 = SLOT(0xb08), BE8 = SLOT(0xbe8), B68 = SLOT(0xb68),
    BA8 = SLOT(0xba8), B88 = SLOT(0xb88), C40 = SLOT(0xc40), A68 = SLOT(0xa68),
    /* They take the object in x0: program destroy +0x29e9618, texture destroy
     * +0x29eaae8 and release +0x29eab20, sampler destroy +0x29eb43c. */
    AC8 = SLOT(0xac8), BD8 = SLOT(0xbd8), BE0 = SLOT(0xbe0), C38 = SLOT(0xc38),
};

/* Why a draw goes to the engine instead of the batch. */
enum {
    R_NO_PROGRAM = 1, R_UNKNOWN, R_MODE, R_COUNT, R_VB, R_CONSTANTS, R_TEXTURE,
    R_UNIFORM, R_CLIP, R_PARTIAL, R_REASONS,
};

typedef struct vbent {
    struct vbent *next;
    const void *vb;
    uint8_t *data;
    uint32_t cap, valid, stride;
} vbent;

typedef struct {
    const uint8_t *prog;
    uint32_t name, vs, fs;
    uint64_t frame;
    int kind;                       /* variant, -1 = not ours */
    uint8_t cls, mode;              /* vertex/constant class, M.x in the uber shader */
    bool flip;                      /* uv.y = 1 - uv.y */
    int pos, uv, colour;            /* byte offsets in the vertex */
    bool bgra;
} pinfo;

typedef struct { float p[4], t[4], k[4], m[4], n[4]; } vert;
#define ATTRS 5

typedef struct { void *tex; const void *sampler; uint32_t sampler_id; } texbind;

/* What the engine asked for since the bracket opened. */
typedef struct {
    const uint8_t *prog;
    struct { bs_vb *vb; int32_t offset, stride; } vb[4];
    void *tex[UNITS];
    const void *sampler[UNITS];
    uint8_t stages[UNITS];          /* 1 = pixel, 3 = vertex too */
    uint32_t vb_mask, tex_mask;
    uint8_t blend[BLEND_BYTES], depth[DEPTH_BYTES], raster[RASTER_BYTES];
    int32_t scissor[4];             /* left, top, right, bottom; y down */
    bool have_scissor;
} recorded;

static struct {
    void (*log)(const char *line);
    int mode, patches, depth;
    bool init_done, ready, test, broken;
    uint8_t *base;
    void **table;
    bs_gui_bind_fn bind_tex;
    uintptr_t internal_lo, internal_hi;
    void *draw_alias;
    void *saved[SLOTS], *ours[SLOTS];
    void *ctx;                      /* device context of this bracket */
    recorded r;
    bool dirty;                     /* recorded state not applied */

    uint32_t uber, ring[RING], dummy, rotor;
    int loc_f;
    uint32_t dummy_mask;            /* units known to hold the dummy */
    bool have_viewport;
    int viewport[4];

    struct {
        uint32_t n, units, flags;
        uint8_t blend[BLEND_BYTES], depth[DEPTH_BYTES], raster[RASTER_BYTES];
        texbind tex[UNITS];
        float f[FLAGS * FLAG_FLOATS];
    } b;

    bs_gui_stats st;
    uint64_t recorded_draws, lists;
    uint64_t reason[R_REASONS], slot_calls[SLOTS];
} G;

static vert g_batch[BATCH_VERTS], g_input[MAX_INPUT];

/* M.x of the uber shader. */
enum { M_PLAIN, M_STARTEND, M_FLAG, M_PROGRESS, M_GREY, M_TEXT_GREY };

/* Every shader pair we mirror: the class gives the vertex layout, constants and
 * texture count, the mode the pixel code. */
static const struct { uint64_t vert, frag; uint8_t cls, mode; } VARIANTS[BS_GUI_KINDS] = {
    [BS_GUI_SPRITE] = { 0x8282a7fd2258877eull, 0xb5e5007fc478cdb3ull, BS_GUI_SPRITE, M_PLAIN },
    [BS_GUI_TEXT] = { 0x49fcde6e1c6c85f2ull, 0xaade23ff4bd42853ull, BS_GUI_TEXT, M_PLAIN },
    [BS_GUI_BAR] = { 0x187c5f764d50f7fdull, 0x5013b18e7281a1feull, BS_GUI_BAR, M_STARTEND },
    [BS_GUI_FLAG] = { 0xa70ff1be41321565ull, 0x5da7d89a65a9fd10ull, BS_GUI_FLAG, M_FLAG },
    [BS_GUI_SPRITE_GREY] = { 0x8282a7fd2258877eull, 0x58e3418fe297df93ull,
                             BS_GUI_SPRITE, M_GREY },
    [BS_GUI_ONLY_UP] = { 0xb7723384e7225733ull, 0x98763b20f9c1cdedull, BS_GUI_SPRITE, M_PLAIN },
    [BS_GUI_ONLY_GREY] = { 0xb7723384e7225733ull, 0x521f467e4c33178dull, BS_GUI_SPRITE, M_GREY },
    [BS_GUI_TARGET] = { 0x23fbd0a2cbfa3456ull, 0x95e0a85f7a73d37bull, BS_GUI_SPRITE, M_PLAIN },
    [BS_GUI_BUTTON_TEXT] = { 0x49fcde6e1c6c85f2ull, 0x3d73566f114a0f93ull,
                             BS_GUI_TEXT, M_PLAIN },
    [BS_GUI_PROGRESS] = { 0x187c5f764d50f7fdull, 0xfaa0a8906d3fe337ull, BS_GUI_BAR, M_PROGRESS },
};
static struct { uint64_t vert, frag; } g_hashes[BS_GUI_KINDS];

__attribute__((format(printf, 1, 2)))
static void say(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (G.log) G.log(buf);
    else fprintf(stderr, "%s\n", buf);
}

void bs_gui_batch_set_log(void (*log)(const char *line)) { G.log = log; }
void bs_gui_batch_set_draw_alias(void *fn) { G.draw_alias = fn; }
uint64_t bs_gui_batch_recorded(void) { return G.recorded_draws; }

static uint32_t u32_at(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

static void *ptr_at(const uint8_t *p) {
    void *v;
    memcpy(&v, p, sizeof v);
    return v;
}

static uint8_t *state_of(void *ctx) { return ptr_at(ctx); }

/* ---- CPU copies of vertex buffers ---------------------------------------- */

static struct {
    pthread_mutex_t lock;
    vbent *bucket[BUCKETS];
    const void *stale;              /* text VB whose GL store is behind */
} V = { .lock = PTHREAD_MUTEX_INITIALIZER };

static vbent **vb_slot(const void *vb) {
    vbent **p = &V.bucket[(((uint64_t)(uintptr_t)vb >> 4) * 0x9E3779B97F4A7C15ull) >> 52];
    while (*p && (*p)->vb != vb) p = &(*p)->next;
    return p;
}

static void vb_drop(const void *vb) {
    vbent **p = vb_slot(vb), *e = *p;
    if (e) {
        *p = e->next;
        free(e->data);
        free(e);
    }
    if (V.stale == vb) V.stale = NULL;
}

static vbent *vb_add(const void *vb, uint32_t stride) {
    vbent *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->vb = vb;
    e->stride = stride;
    vbent **p = vb_slot(vb);
    *p = e;
    return e;
}

static bool vb_write(vbent *e, const void *data, uint32_t offset, uint32_t size) {
    const uint64_t end = (uint64_t)offset + size;
    if (end > COPY_MAX || offset > e->valid) return false;
    if (end > e->cap) {
        uint32_t cap = e->cap ? e->cap : 256;
        while (cap < end) cap *= 2;
        uint8_t *d = realloc(e->data, cap);
        if (!d) return false;
        e->data = d;
        e->cap = cap;
    }
    memcpy(e->data + offset, data, size);
    if (end > e->valid) e->valid = (uint32_t)end;
    return true;
}

void *bs_gui_vb_create(void *ctx, const void *data, uint32_t count, uint32_t stride) {
    void *vb = bs_gui_vbnew_orig(ctx, data, count, stride);
    if (vb) {
        const uint64_t bytes = (uint64_t)count * stride;
        pthread_mutex_lock(&V.lock);
        vb_drop(vb);                /* a reused address */
        if (data && bytes && bytes <= COPY_CREATE_MAX) {
            vbent *e = vb_add(vb, stride);
            if (e && !vb_write(e, data, 0, (uint32_t)bytes)) vb_drop(vb);
        }
        pthread_mutex_unlock(&V.lock);
    }
    return vb;
}

void bs_gui_vb_destroy(void *vb) {
    if (vb) {
        pthread_mutex_lock(&V.lock);
        vb_drop(vb);
        pthread_mutex_unlock(&V.lock);
        if (pthread_main_np())
            for (unsigned i = 0; i < 4; i++)
                if (G.r.vb[i].vb == vb) G.r.vb_mask &= ~(1u << i), G.r.vb[i].vb = NULL;
    }
    bs_gui_vbdel_orig(vb);
}

int bs_gui_batch_on_vb_upload(void *vb, const void *data, uint32_t offset, uint32_t size,
                              uint32_t stride) {
    if (!G.ready || !vb || !data) return 0;
    int defer = 0;
    pthread_mutex_lock(&V.lock);
    vbent *e = *vb_slot(vb);
    if (e && e->stride != stride) {
        e->stride = stride;
        e->valid = 0;
    }
    if (!e && stride == 24 && !offset) e = vb_add(vb, stride);
    if (e) {
        if (!vb_write(e, data, offset, size)) {
            vb_drop(vb);
        } else if (G.mode == BS_GUI_BATCH && !G.broken && pthread_main_np() && G.depth &&
                   vb == ptr_at(G.base + TEXT_VB_OFFSET)) {
            V.stale = vb;
            G.st.deferred_uploads++;
            defer = 1;
        }
    }
    pthread_mutex_unlock(&V.lock);
    return defer;
}

/* Bring the GL store of the text VB up to date if the engine's state uses it
 * (or always, at the end of a list). */
static void upload_stale(const uint8_t *s, bool always) {
    pthread_mutex_lock(&V.lock);
    bool wanted = V.stale && (always || !s);
    for (unsigned i = 0; !wanted && V.stale && i < 4; i++)
        wanted = ptr_at(s + S_VB + 8 * i) == V.stale;
    if (wanted) {
        const bs_vb *vb = V.stale;
        const vbent *e = *vb_slot(vb);
        if (e && vb->name) {
            const intptr_t cap = (intptr_t)vb->stride * vb->capacity;
            glBindBuffer(GL_ARRAY_BUFFER, vb->name);
            if ((intptr_t)e->valid <= cap) {
                glBufferData(GL_ARRAY_BUFFER, cap, NULL, GL_STREAM_DRAW);
                glBufferSubData(GL_ARRAY_BUFFER, 0, (intptr_t)e->valid, e->data);
            } else {
                glBufferData(GL_ARRAY_BUFFER, (intptr_t)e->valid, e->data, GL_STREAM_DRAW);
            }
            G.st.stale_uploads++;
        }
        V.stale = NULL;
    }
    pthread_mutex_unlock(&V.lock);
}

/* ---- program recognition ------------------------------------------------- */

static uint64_t fnv_step(uint64_t h, uint8_t c) { return (h ^ c) * 0x100000001b3ull; }

static const char *skip_space(const char *p) {
    while (isspace((unsigned char)*p)) p++;
    return p;
}

/* Past the bracket that closes the one at *p, or NULL. */
static const char *closing(const char *p, char open, char close) {
    for (int depth = 0; *p; p++) {
        if (*p == open) depth++;
        else if (*p == close && !--depth) return p + 1;
    }
    return NULL;
}

uint64_t bs_gui_batch_body_hash(const char *source) {
    if (!source) return 0;
    for (const char *p = strstr(source, "glsl_main"); p; p = strstr(p + 1, "glsl_main")) {
        const char *q = skip_space(p + 9);
        if (*q != '(' || !(q = closing(q, '(', ')'))) continue;
        q = skip_space(q);
        if (*q != '{') continue;    /* the call, not the definition */
        const char *end = closing(q, '{', '}');
        if (!end) return 0;
        uint64_t h = 0xcbf29ce484222325ull;
        for (; q < end; q++)
            if (!isspace((unsigned char)*q)) h = fnv_step(h, (uint8_t)*q);
        return h;
    }
    return 0;
}

static char *source_of(uint32_t shader) {
    int len = 0;
    glGetShaderiv(shader, GL_SHADER_SOURCE_LENGTH, &len);
    if (len < 2 || len > MAX_SOURCE) return NULL;
    char *s = calloc(1, (size_t)len + 1);
    if (s) glGetShaderSource(shader, len, NULL, s);
    return s;
}

static void attached(uint32_t prog, uint32_t *vs, uint32_t *fs) {
    uint32_t ids[4] = { 0 };
    int n = 0;
    *vs = *fs = 0;
    glGetAttachedShaders(prog, 4, &n, ids);
    for (int i = 0; i < n && i < 4; i++) {
        int type = 0;
        glGetShaderiv(ids[i], GL_SHADER_TYPE, &type);
        if (type == GL_VERTEX_SHADER) *vs = ids[i];
        else if (type == GL_FRAGMENT_SHADER) *fs = ids[i];
    }
}

/* The attribute descriptors (0x28 each) must describe the vertex we read. */
static bool layout_of(const uint8_t *prog, pinfo *p) {
    const uint8_t *attrs = ptr_at(prog + 0x10);
    const uint32_t n = u32_at(prog + 0x18);
    if (!attrs || !n || n > 8) return false;
    bool pos = false, uv = false, colour = false;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *a = attrs + 0x28 * i;
        const uint32_t size = u32_at(a + 0x10), type = u32_at(a + 0x14),
                       offset = u32_at(a + 0x18);
        if (u32_at(a + 0x1c) || a[0x20]) return false;      /* stream, divisor */
        if (offset == 0 && type == GL_FLOAT && size == 3) pos = true;
        else if (offset == 12 && type == GL_FLOAT && size == 2) uv = true;
        else if (offset == 20 && p->cls == BS_GUI_TEXT && type == GL_UNSIGNED_BYTE &&
                 a[0x21] && (size == 4 || size == GL_BGRA)) {
            colour = true;
            p->bgra = size == GL_BGRA;
        } else {
            return false;
        }
    }
    p->pos = 0;
    p->uv = 12;
    p->colour = 20;
    return pos && uv && colour == (p->cls == BS_GUI_TEXT);
}

static bool word_char(char c) { return isalnum((unsigned char)c) || c == '_'; }

/* The next whole identifier `word` at or after p. */
static const char *find_word(const char *src, const char *p, const char *word) {
    const size_t n = strlen(word);
    for (p = strstr(p, word); p; p = strstr(p + 1, word))
        if ((p == src || !word_char(p[-1])) && !word_char(p[n])) return p;
    return NULL;
}

static bool defines(const char *src, const char *name) {
    for (const char *p = strstr(src, "#define"); p; p = strstr(p + 7, "#define"))
        if (find_word(src, p + 7, name) == skip_space(p + 7)) return true;
    return false;
}

/* A define the source also tests changes code we do not mirror. One that is
 * never used again (flag_sprite) changes nothing. */
static bool conditional_on(const char *src, const char *name) {
    if (!defines(src, name)) return false;
    unsigned uses = 0;
    for (const char *p = find_word(src, src, name); p; p = find_word(src, p + 1, name)) uses++;
    return uses > 1;
}

static void classify_new(pinfo *p, const uint8_t *prog) {
    p->kind = -1;
    char *v = p->vs ? source_of(p->vs) : NULL;
    char *f = p->fs ? source_of(p->fs) : NULL;
    const uint64_t vh = bs_gui_batch_body_hash(v), fh = bs_gui_batch_body_hash(f);
    const char *why = "hash";
    if (v && f &&
        (conditional_on(v, "ANIMATED") || conditional_on(f, "ANIMATED") ||
         conditional_on(v, "MASKING") || conditional_on(f, "MASKING"))) {
        why = "ANIMATED/MASKING";
    } else if (vh && fh) {
        for (int k = 0; k < BS_GUI_KINDS; k++) {
            if (g_hashes[k].vert != vh || g_hashes[k].frag != fh) continue;
            p->kind = k;
            p->cls = VARIANTS[k].cls;
            p->mode = VARIANTS[k].mode;
        }
    }
    /* The two defines that change code we do mirror. */
    if (p->kind == BS_GUI_BUTTON_TEXT && defines(f, "DISABLED")) p->mode = M_TEXT_GREY;
    if (p->kind == BS_GUI_TARGET) p->flip = defines(v, "PDX_OPENGL");
    if (p->kind >= 0 && !layout_of(prog, p)) {
        p->kind = -1;
        why = "vertex layout";
    }
    free(v);
    free(f);
    if (p->kind >= 0) return;
    if (G.st.unknown_progs++ >= UNKNOWN_LOGS) return;
    say("gui_batch unknown program id=%u vert=0x%016llx frag=0x%016llx (%s)", p->name,
        (unsigned long long)vh, (unsigned long long)fh, why);
    const uint8_t *attrs = ptr_at(prog + 0x10);
    if (strcmp(why, "vertex layout") || !attrs) return;
    for (uint32_t i = 0; i < u32_at(prog + 0x18) && i < 8; i++) {
        const uint8_t *a = attrs + 0x28 * i;
        say("gui_batch   attr loc=%u size=%u type=0x%x offset=%u stream=%u divisor=%u norm=%u",
            u32_at(a + 0xc), u32_at(a + 0x10), u32_at(a + 0x14), u32_at(a + 0x18),
            u32_at(a + 0x1c), a[0x20], a[0x21]);
    }
}

/* Cached by GL name; the attached shaders are re-read once per list in case the
 * engine re-used the name. */
static const pinfo *classify(const uint8_t *prog) {
    static pinfo cache[PROGRAMS];
    const uint32_t name = u32_at(prog);
    if (!name) return NULL;
    pinfo *p = NULL;
    for (uint32_t i = 0; i < 8 && !p; i++) {
        pinfo *c = &cache[(name + i) % PROGRAMS];
        if (!c->name || c->name == name) p = c;
    }
    if (!p) p = &cache[name % PROGRAMS];
    if (p->name == name && p->prog == prog && p->frame == G.lists) return p;
    uint32_t vs, fs;
    attached(name, &vs, &fs);
    if (p->name != name || p->prog != prog || p->vs != vs || p->fs != fs) {
        *p = (pinfo){ .prog = prog, .name = name, .vs = vs, .fs = fs };
        classify_new(p, prog);
    }
    p->frame = G.lists;
    return p;
}

/* ---- the uber shader (tested text of docs §3.4) -------------------------- */

static const char UBER_VS[] =
    "#version 120\n"
    "attribute vec4 p, t, k, m, n;\n"
    "varying vec4 T, K, M, N;\n"
    "void main() { gl_Position = p; T = t; K = k; M = m; N = n; }\n";

static const char UBER_FS[] =
    "#version 120\n"
    "uniform sampler2D S[16];\n"
    "uniform vec4 F[72];             /* 9 flag designs, 8 vec4 each */\n"
    "varying vec4 T, K, M, N;\n"
    "\n"
    "vec3 grey(vec3 s) {                             /* GreyOutLuminosity */\n"
    "    float g = 0.212671 * s.r + 0.715160 * s.g + 0.072169 * s.b;\n"
    "    return (vec3(g * 0.85) + s * (1.0 - 0.85)) * 0.75;\n"
    "}\n"
    "\n"
    "vec4 X(float u, vec2 a) {\n"
    "    if (u < 7.5) {\n"
    "        if (u < 3.5) {\n"
    "            if (u < 1.5) { if (u < 0.5) return texture2D(S[0], a); return texture2D(S[1], a); }\n"
    "            if (u < 2.5) return texture2D(S[2], a);\n"
    "            return texture2D(S[3], a);\n"
    "        }\n"
    "        if (u < 5.5) { if (u < 4.5) return texture2D(S[4], a); return texture2D(S[5], a); }\n"
    "        if (u < 6.5) return texture2D(S[6], a);\n"
    "        return texture2D(S[7], a);\n"
    "    }\n"
    "    if (u < 11.5) {\n"
    "        if (u < 9.5) { if (u < 8.5) return texture2D(S[8], a); return texture2D(S[9], a); }\n"
    "        if (u < 10.5) return texture2D(S[10], a);\n"
    "        return texture2D(S[11], a);\n"
    "    }\n"
    "    if (u < 13.5) { if (u < 12.5) return texture2D(S[12], a); return texture2D(S[13], a); }\n"
    "    if (u < 14.5) return texture2D(S[14], a);\n"
    "    return texture2D(S[15], a);\n"
    "}\n"
    "\n"
    "void main() {\n"
    "    if (M.x < 0.5) {                            /* sprite, tile, text */\n"
    "        vec4 c = X(M.y, T.xy);\n"
    "        c.rgb += M.w;                           /* text colour add; 0 for sprites */\n"
    "        gl_FragColor = c * K;\n"
    "        return;\n"
    "    }\n"
    "    if (M.x < 1.5) {                            /* progress_startend, Texture */\n"
    "        vec2 v = T.xy, a = v;\n"
    "        a.y /= 3.0; a.y += 1.0 / 3.0;\n"
    "        vec2 b = a; b.y += 1.0 / 3.0;\n"
    "        vec2 e = b; e.y += 1.0 / 3.0; e.x += 1.0 - M.w;\n"
    "        if (v.x <= M.w) {\n"
    "            vec4 q = X(M.y, a), mid = X(M.y, b), z = X(M.y, e);\n"
    "            vec4 c = mix(mid, q, q.a);\n"
    "            c = mix(c, z, z.a);\n"
    "            c.a = mid.a;\n"
    "            gl_FragColor = c * K;\n"
    "        } else gl_FragColor = X(M.z, v) * N;    /* second colour */\n"
    "        return;\n"
    "    }\n"
    "    if (M.x > 4.5) {                            /* button text, disabled */\n"
    "        vec4 c = X(M.y, T.xy);\n"
    "        c.rgb += M.w;\n"
    "        c *= K;\n"
    "        gl_FragColor = vec4(grey(c.rgb), c.a);\n"
    "        return;\n"
    "    }\n"
    "    if (M.x > 3.5) {                            /* button, Disable */\n"
    "        vec4 c = X(M.y, T.xy);\n"
    "        gl_FragColor = vec4(grey(c.rgb), c.a) * K;\n"
    "        return;\n"
    "    }\n"
    "    if (M.x > 2.5) {                            /* progress, Texture */\n"
    "        gl_FragColor = X(T.x <= M.w ? M.y : M.z, T.xy);\n"
    "        return;\n"
    "    }\n"
    "    int d = int(M.w + 0.5) * 8;                 /* flag_sprite, Up */\n"
    "    vec2 v = T.xy, f = T.zw;\n"
    "    vec4 g = X(F[d].y, (f - F[d + 5].xy) / F[d + 5].zw);\n"
    "    vec4 c = vec4(0.0, 0.0, 0.0, 1.0);\n"
    "    c += F[d + 2] * g.r; c += F[d + 3] * g.g; c += F[d + 4] * g.b;\n"
    "    c = clamp(c, 0.0, 1.0);\n"
    "    vec2 u = (f - F[d + 1].xy) / F[d + 1].zw;\n"
    "    if (u.x >= 0.0 && u.x <= 1.0 && u.y >= 0.0 && u.y <= 1.0) {\n"
    "        vec4 y = X(F[d].x, u);\n"
    "        c.rgb = mix(c.rgb, y.rgb, y.a);\n"
    "    }\n"
    "    c.a = clamp(c.a, 0.0, 1.0);\n"
    "    c.a *= X(M.z, (f - F[d + 6].xy) / F[d + 6].zw).a;\n"
    "    vec4 r = X(M.y, v) * K;\n"
    "    c.rgb = mix(c.rgb * c.a, r.rgb, r.a);\n"
    "    c.a = max(c.a, r.a);\n"
    "    gl_FragColor = c;\n"
    "}\n";

static uint32_t compile(uint32_t type, const char *src) {
    const uint32_t s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    int ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = "";
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        say("gui_batch shader compile failed: %s", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

/* Needs the game's context; runs in the first bracket. */
static bool gl_objects(void) {
    static int state;       /* 0 untried, 1 ok, -1 failed */
    if (state) return state > 0;
    state = -1;
#define RESOLVE(ret, name, args) \
    *(void **)&gl##name = dlsym(RTLD_DEFAULT, "gl" #name); \
    if (!gl##name) { say("gui_batch: no gl" #name); return false; }
    GL_FUNCS(RESOLVE)
    int units = 0;
    glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &units);
    if (units < UNITS) {
        say("gui_batch: only %d texture units", units);
        return false;
    }
    const uint32_t vs = compile(GL_VERTEX_SHADER, UBER_VS);
    const uint32_t fs = vs ? compile(GL_FRAGMENT_SHADER, UBER_FS) : 0;
    if (!fs) return false;
    const uint32_t p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    static const char *const names[ATTRS] = { "p", "t", "k", "m", "n" };
    for (uint32_t i = 0; i < ATTRS; i++) glBindAttribLocation(p, i, names[i]);
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    int ok = 0, was = 0, unit[UNITS];
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        say("gui_batch: uber program did not link");
        glDeleteProgram(p);
        return false;
    }
    for (int i = 0; i < UNITS; i++) unit[i] = i;
    glGetIntegerv(GL_CURRENT_PROGRAM, &was);
    glUseProgram(p);
    glUniform1iv(glGetUniformLocation(p, "S"), UNITS, unit);
    G.loc_f = glGetUniformLocation(p, "F");
    glUseProgram((uint32_t)was);
    glGenBuffers(RING, G.ring);
    static const uint8_t white[4] = { 255, 255, 255, 255 };
    glGenTextures(1, &G.dummy);
    glBindTexture(GL_TEXTURE_2D, G.dummy);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindTexture(GL_TEXTURE_2D, 0);
    G.uber = p;
    state = 1;
    say("gui_batch uber program %u ready", p);
    return true;
}

/* ---- flush and apply ----------------------------------------------------- */

static void disable_attributes(const uint8_t *prog) {
    if (!prog) return;
    const uint8_t *attrs = ptr_at(prog + 0x10);
    const int32_t n = (int32_t)u32_at(prog + 0x18);
    for (int32_t i = 0; attrs && i < n && i < 32; i++)
        glDisableVertexAttribArray(u32_at(attrs + 0x28 * i + 0xc));
}

/* Draw the batch, leaving the engine's state cache true. */
static void flush(void) {
    if (!G.b.n) return;
    G.st.batches++;
    if (G.mode == BS_GUI_BATCH) {
        uint8_t *s = state_of(G.ctx);
        const uint8_t *prog = ptr_at(s + S_PROGRAM);
        disable_attributes(prog);
        ((state_fn)G.saved[B68])(G.ctx, G.b.blend);
        ((state_fn)G.saved[BA8])(G.ctx, G.b.raster);    /* scissor off */
        ((state_fn)G.saved[B88])(G.ctx, G.b.depth);
        glUseProgram(G.uber);
        const uint32_t aniso = u32_at(s + S_ANISO) > 1;
        for (uint32_t u = 0; u < G.b.units; u++) {
            G.bind_tex(u, G.b.tex[u].tex, G.b.tex[u].sampler, aniso);
            if (!G.b.tex[u].sampler)
                glTexEnvf(GL_TEXTURE_FILTER_CONTROL, GL_TEXTURE_LOD_BIAS, 0);
            G.dummy_mask &= ~(1u << u);
        }
        /* The driver warns about samplers without a loadable texture. */
        for (uint32_t u = G.b.units; u < UNITS; u++) {
            if (G.dummy_mask & (1u << u)) continue;
            glActiveTexture(GL_TEXTURE0 + u);
            glBindTexture(GL_TEXTURE_2D, G.dummy);
            G.dummy_mask |= 1u << u;
        }
        if (G.b.flags) glUniform4fv(G.loc_f, (int)G.b.flags * 8, G.b.f);
        glBindBuffer(GL_ARRAY_BUFFER, G.ring[G.rotor++ % RING]);
        glBufferData(GL_ARRAY_BUFFER, (intptr_t)G.b.n * (intptr_t)sizeof(vert), g_batch,
                     GL_STREAM_DRAW);
        for (uint32_t a = 0; a < ATTRS; a++) {
            glVertexAttribPointer(a, 4, GL_FLOAT, 0, sizeof(vert),
                                  (const void *)(uintptr_t)(16 * a));
            glVertexAttribDivisorARB(a, 0);
            glEnableVertexAttribArray(a);
        }
        glDrawArrays(GL_TRIANGLES, 0, (int)G.b.n);
        for (uint32_t a = 0; a < ATTRS; a++) glDisableVertexAttribArray(a);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glUseProgram(prog ? u32_at(prog) : 0);
        s[S_LAYOUT_DIRTY] = 1;
        G.st.draws_out++;
        G.dirty = true;
    }
    G.b.n = G.b.units = G.b.flags = 0;
}

/* Give the engine the state it asked for, through its own functions. */
static void apply(void) {
    if (!G.ctx || !G.dirty || G.mode != BS_GUI_BATCH) return;
    G.dirty = false;
    recorded *r = &G.r;
    if (r->prog) ((program_fn)G.saved[AD0])(G.ctx, r->prog);
    for (uint32_t i = 0; i < 4; i++)
        if (r->vb_mask & (1u << i))
            ((vbbind_fn)G.saved[B08])(G.ctx, 1, &r->vb[i].vb, i, &r->vb[i].offset,
                                      &r->vb[i].stride);
    for (uint32_t u = 0; u < UNITS; u++)
        if (r->tex_mask & (1u << u))
            ((textures_fn)G.saved[BE8])(G.ctx, 1, &r->tex[u], r->stages[u], u, &r->sampler[u]);
    ((state_fn)G.saved[B68])(G.ctx, r->blend);
    ((state_fn)G.saved[BA8])(G.ctx, r->raster);
    ((state_fn)G.saved[B88])(G.ctx, r->depth);
    if (r->have_scissor) ((state_fn)G.saved[C40])(G.ctx, r->scissor);
    G.dummy_mask = 0;
}

/* Before anything that is not recorded reaches the engine. */
static void settle(void) {
    flush();
    apply();
    if (G.mode == BS_GUI_BATCH) upload_stale(G.ctx ? state_of(G.ctx) : NULL, false);
    G.dummy_mask = 0;
    G.have_viewport = false;
}

/* A destroyed object must not be applied again. */
static void forget(uint32_t slot, const void *object) {
    if (!object) return;
    if (slot == AC8 && G.r.prog == object) G.r.prog = NULL;
    if (slot != BD8 && slot != BE0 && slot != C38) return;
    for (uint32_t u = 0; u < UNITS; u++)
        if ((slot == C38 ? G.r.sampler[u] : G.r.tex[u]) == object) {
            G.r.tex_mask &= ~(1u << u);
            G.r.tex[u] = NULL;
            G.r.sampler[u] = NULL;
        }
}

void *bs_gui_forward(uint32_t slot, const void *arg) {
    if (pthread_main_np() && G.depth) {
        G.slot_calls[slot]++;
        G.st.forwarded++;
        settle();           /* while the object is still alive */
        forget(slot, arg);
    }
    return G.saved[slot];
}

/* ---- recording ----------------------------------------------------------- */

static bool recording(void) { return pthread_main_np() && G.depth; }

/* A call the GL backend makes through the table inside a forwarded function
 * must take effect at once. */
static bool internal(const void *ret) {
    return (uintptr_t)ret >= G.internal_lo && (uintptr_t)ret < G.internal_hi;
}

/* The first recorded call of a bracket: take the state the list inherits. */
static void attach(void *ctx) {
    if (G.ctx == ctx) return;
    if (G.ctx) settle();
    G.ctx = ctx;
    const uint8_t *s = state_of(ctx);
    memset(&G.r, 0, sizeof G.r);
    memcpy(G.r.blend, s + S_BLEND, BLEND_BYTES);
    memcpy(G.r.depth, s + S_DEPTH, DEPTH_BYTES);
    memcpy(G.r.raster, s + S_RASTER, RASTER_BYTES);
    G.dirty = false;
}

static void rec_program(void *ctx, const uint8_t *prog) {
    if (recording()) {
        const bool pass = G.mode != BS_GUI_BATCH || internal(__builtin_return_address(0));
        attach(ctx);
        if (prog) G.r.prog = prog;
        G.dirty = true;
        if (!pass) return;
    }
    ((program_fn)G.saved[AD0])(ctx, prog);
}

static void rec_vbbind(void *ctx, uint32_t n, bs_vb *const *vbs, uint32_t first,
                       const int32_t *offsets, const int32_t *strides) {
    if (recording()) {
        const bool pass = G.mode != BS_GUI_BATCH || internal(__builtin_return_address(0));
        attach(ctx);
        if (!vbs || first > 4 || n > 4 - first) {
            if (!pass) settle();
        } else {
            for (uint32_t i = 0; i < n; i++) {
                bs_vb *vb = vbs[i];
                if (!vb || !vb->name) continue;     /* as the engine does */
                G.r.vb[first + i].vb = vb;
                G.r.vb[first + i].offset = offsets ? offsets[i] : 0;
                G.r.vb[first + i].stride = strides ? strides[i] : vb->stride;
                G.r.vb_mask |= 1u << (first + i);
            }
            G.dirty = true;
            if (!pass) return;
        }
    }
    ((vbbind_fn)G.saved[B08])(ctx, n, vbs, first, offsets, strides);
}

static void rec_textures(void *ctx, uint32_t n, void *const *tex, uint32_t stages,
                         uint32_t first, const void *const *samplers) {
    if (recording()) {
        const bool pass = G.mode != BS_GUI_BATCH || internal(__builtin_return_address(0));
        attach(ctx);
        /* The vertex-only stage binds nothing a GUI shader reads. */
        bool plain = tex && (stages & 1) && n <= UNITS;
        uint32_t units[UNITS];
        for (uint32_t i = 0; plain && i < n; i++) {
            const uint8_t *s = samplers ? samplers[i] : NULL;
            units[i] = s ? u32_at(s + 4) : first + i;
            plain = units[i] < UNITS;
        }
        if (!plain) {
            if (!pass) settle();
        } else {
            for (uint32_t i = 0; i < n; i++) {
                G.r.tex[units[i]] = tex[i];
                G.r.sampler[units[i]] = samplers ? samplers[i] : NULL;
                G.r.stages[units[i]] = (uint8_t)(stages & 3);
                G.r.tex_mask |= 1u << units[i];
            }
            G.dirty = true;
            if (!pass) return;
        }
    }
    ((textures_fn)G.saved[BE8])(ctx, n, tex, stages, first, samplers);
}

/* NULL selects the device's default object, as in the engine. */
static void rec_state(void *ctx, const void *state, int slot, size_t dst, size_t bytes,
                      size_t fallback, const void *ret) {
    if (recording()) {
        const bool pass = G.mode != BS_GUI_BATCH || internal(ret);
        attach(ctx);
        const void *src = state ? state : ptr_at(state_of(ctx) + fallback);
        if (src) memcpy((uint8_t *)&G.r + dst, src, bytes);
        G.dirty = true;
        if (!pass) return;
    }
    ((state_fn)G.saved[slot])(ctx, state);
}

static void rec_blend(void *ctx, const void *state) {
    rec_state(ctx, state, B68, offsetof(recorded, blend), BLEND_BYTES, S_BLEND_DEFAULT,
              __builtin_return_address(0));
}

static void rec_depth(void *ctx, const void *state) {
    rec_state(ctx, state, B88, offsetof(recorded, depth), DEPTH_BYTES, S_DEPTH_DEFAULT,
              __builtin_return_address(0));
}

static void rec_raster(void *ctx, const void *state) {
    rec_state(ctx, state, BA8, offsetof(recorded, raster), RASTER_BYTES, S_RASTER_DEFAULT,
              __builtin_return_address(0));
}

static void rec_scissor(void *ctx, const void *rect) {
    if (recording()) {
        const bool pass = G.mode != BS_GUI_BATCH || internal(__builtin_return_address(0));
        attach(ctx);
        if (rect) {
            memcpy(G.r.scissor, rect, sizeof G.r.scissor);
            G.r.have_scissor = true;
            G.dirty = true;
            if (!pass) return;
        }
    }
    ((state_fn)G.saved[C40])(ctx, rect);
}

/* ---- one draw ------------------------------------------------------------ */

/* Constant slot of which the first `floats` exist. A buffer holds its struct
 * size in floats (progress bars 25, flags 54), not whole vec4s; the slot count
 * is that rounded up. */
static const float *constants(const uint8_t *s, unsigned slot, int floats) {
    const uint8_t *cb = ptr_at(s + S_CB + 16 * slot + 8);
    if (!cb || (int32_t)u32_at(s + S_CB + 16 * slot) < (floats + 3) / 4 ||
        (int64_t)u32_at(cb) < floats)
        return NULL;
    return ptr_at(cb + 8);
}

/* Compare the fields that change pixels; struct padding is ignored. */
static bool same_blend(const uint8_t *a, const uint8_t *b) {
    return !memcmp(a, b, 2) && !memcmp(a + 4, b + 4, 12) &&     /* on, test, src, dst, eq */
           !memcmp(a + 0x1c, b + 0x1c, 8);                      /* alpha func, mask */
}

static bool same_depth(const uint8_t *a, const uint8_t *b) {
    return !memcmp(a, b, 2) && !memcmp(a + 4, b + 4, 5) && !memcmp(a + 0xc, b + 0xc, 0x18);
}

static bool same_raster(const uint8_t *a, const uint8_t *b) {
    return !memcmp(a, b, 12) && a[0xd] == b[0xd];
}

/* 0 = inside the scissor, 1 = outside, -1 = cut by it. */
static int scissor_test(const uint8_t *s, const vert *v, uint32_t n) {
    const float height = (float)(int32_t)u32_at(s + S_HEIGHT);
    if (!G.have_viewport) {
        glGetIntegerv(GL_VIEWPORT, G.viewport);
        G.have_viewport = true;
    }
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (uint32_t i = 0; i < n; i++) {
        const float x = (float)G.viewport[0] +
                        (v[i].p[0] / v[i].p[3] + 1) * 0.5f * (float)G.viewport[2];
        const float y = height - ((float)G.viewport[1] +
                                  (v[i].p[1] / v[i].p[3] + 1) * 0.5f * (float)G.viewport[3]);
        x0 = x < x0 ? x : x0;
        x1 = x > x1 ? x : x1;
        y0 = y < y0 ? y : y0;
        y1 = y > y1 ? y : y1;
    }
    float l, t, r, b;
    if (G.r.have_scissor) {
        const int32_t *c = G.r.scissor;
        const int32_t w = c[2] > c[0] ? c[2] - c[0] : 0, h = c[3] > c[1] ? c[3] - c[1] : 0;
        l = (float)c[0];
        r = (float)(c[0] + w);
        b = (float)c[3];
        t = (float)(c[3] - h);
    } else {
        int box[4];
        glGetIntegerv(GL_SCISSOR_BOX, box);
        l = (float)box[0];
        r = (float)(box[0] + box[2]);
        b = height - (float)box[1];
        t = b - (float)box[3];
    }
    /* Pixel centres are at .5: a quarter pixel of slack covers none. */
    if (x1 <= l + 0.25f || x0 >= r - 0.25f || y1 <= t + 0.25f || y0 >= b - 0.25f) return 1;
    if (x0 >= l - 0.25f && x1 <= r + 0.25f && y0 >= t - 0.25f && y1 <= b + 0.25f) return 0;
    return -1;
}

static float clamp01(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }

/* The draw as vertices in g_input (clip space, constants folded in). Returns
 * the vertex count or -reason. */
static int build(const uint8_t *s, const pinfo *p, int32_t count, int32_t first) {
    const bool own = G.r.vb_mask & 1;
    const bs_vb *vb = own ? G.r.vb[0].vb : ptr_at(s + S_VB);
    if (!vb) return -R_VB;
    const int32_t offset = own ? G.r.vb[0].offset : (int32_t)u32_at(s + S_VB_OFFSET);
    const int32_t stride = own ? G.r.vb[0].stride : (int32_t)u32_at(s + S_VB_STRIDE);
    if (stride != (p->cls == BS_GUI_TEXT ? 24 : 20) || offset < 0 || first < 0) return -R_VB;

    const bool text = p->cls == BS_GUI_TEXT;
    static const int need[4] = { 22, 20, 25, FLAG_CB };     /* floats read below */
    const float *C = constants(s, text ? 1 : 0, need[p->cls]);
    const float *add = text ? constants(s, 0, 3) : NULL;
    if (!C || (text && !add)) return -R_CONSTANTS;
    if (text && (add[0] != add[1] || add[0] != add[2])) return -R_UNIFORM;

    pthread_mutex_lock(&V.lock);
    const vbent *e = *vb_slot(vb);      /* only live buffers have an entry */
    int result = -R_VB;
    if (!e) goto out;
    if (count <= 0) count = vb->capacity;
    if (count <= 0 || count > MAX_INPUT) {
        result = -R_COUNT;
        goto out;
    }
    if ((uint64_t)offset + ((uint64_t)first + (uint64_t)count) * (uint32_t)stride > e->valid)
        goto out;
    const uint8_t *src = e->data + offset + (size_t)first * (size_t)stride;
    for (int32_t i = 0; i < count; i++, src += stride) {
        float q[3], uv[2];
        memcpy(q, src + p->pos, sizeof q);
        memcpy(uv, src + p->uv, sizeof uv);
        vert *o = &g_input[i];
        for (int k = 0; k < 4; k++)
            o->p[k] = C[k] * q[0] + C[4 + k] * q[1] + C[8 + k] * q[2] + C[12 + k];
        if (!(o->p[3] > 0)) {
            result = -R_CLIP;
            goto out;
        }
        o->t[0] = uv[0];
        o->t[1] = uv[1];
        o->t[2] = o->t[3] = 0;
        memcpy(o->k, C + 16, sizeof o->k);
        o->m[0] = (float)p->mode;
        o->m[1] = o->m[2] = o->m[3] = 0;
        memset(o->n, 0, sizeof o->n);
        switch (p->cls) {
        case BS_GUI_SPRITE:
            o->t[0] += C[20];
            o->t[1] += C[21];
            if (p->flip) o->t[1] = 1 - o->t[1];
            break;
        case BS_GUI_TEXT: {
            const uint8_t *c = src + p->colour;
            for (int k = 0; k < 4; k++)
                o->k[k] *= (float)c[p->bgra && k < 3 ? 2 - k : k] / 255.0f;
            o->m[3] = add[0];
            break;
        }
        case BS_GUI_BAR:
            o->t[1] = -o->t[1];
            o->m[3] = C[24];
            memcpy(o->n, C + 20, sizeof o->n);
            break;
        default:
            o->t[0] += C[20];
            o->t[1] += C[21];
            o->t[2] = clamp01(uv[0] * 1000);
            o->t[3] = clamp01(uv[1] * 1000);
            break;
        }
    }
    result = count;
out:
    pthread_mutex_unlock(&V.lock);
    return result;
}

/* Unit of (tex, sampler) in the batch, UNITS if a new one is needed, -1 if the
 * texture is there with another sampler (settings live in the texture). */
static int find_unit(const texbind *list, uint32_t n, const texbind *want) {
    for (uint32_t u = 0; u < n; u++) {
        if (list[u].tex != want->tex) continue;
        return list[u].sampler_id == want->sampler_id ? (int)u : -1;
    }
    return UNITS;
}

/* 0 = in the batch, 1 = scissored away, -reason = the engine must draw it. */
static int batch_draw(int32_t count, int32_t first) {
    const uint8_t *s = state_of(G.ctx);
    const uint8_t *prog = G.r.prog ? G.r.prog : ptr_at(s + S_PROGRAM);
    if (!prog) return -R_NO_PROGRAM;
    const uint32_t mode = u32_at(s + S_MODE);
    if (mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP) return -R_MODE;
    const pinfo *p = classify(prog);
    if (!p || p->kind < 0) return -R_UNKNOWN;

    static const uint32_t units_needed[4] = { 1, 1, 2, 4 };
    const uint32_t ntex = units_needed[p->cls];
    texbind want[4];
    for (uint32_t i = 0; i < ntex; i++) {
        if (!(G.r.tex_mask & (1u << i))) return -R_TEXTURE;
        uint8_t *t = G.r.tex[i] ? G.r.tex[i] : ptr_at(s + S_TEX_DEFAULT);
        if (!t || t[0x18]) return -R_TEXTURE;                   /* cube map */
        const uint8_t *smp = G.r.sampler[i];
        want[i] = (texbind){ t, smp, smp ? u32_at(smp) : 0 };
    }

    const int n = build(s, p, count, first);
    if (n < 0) return n;
    if (n < 3) return 0;
    const uint32_t out = mode == GL_TRIANGLES ? (uint32_t)n / 3 * 3 : 3 * ((uint32_t)n - 2);
    if (G.r.raster[RASTER_SCISSOR]) {
        const int cut = scissor_test(s, g_input, (uint32_t)n);
        if (cut > 0) return 1;
        if (cut < 0) return -R_PARTIAL;
    }

    /* The flag design, once the units are known. */
    float design[FLAG_FLOATS] = { 0 };
    if (p->cls == BS_GUI_FLAG) {
        const float *C = constants(s, 0, FLAG_CB);
        memcpy(design + 4, C + 26, 2 * sizeof(float));          /* SymbolPos */
        memcpy(design + 6, C + 44, 2 * sizeof(float));          /* SymbolSize */
        memcpy(design + 8, C + 28, 12 * sizeof(float));         /* three colours */
        memcpy(design + 20, C + 46, 4 * sizeof(float));         /* BGPos, BGSize */
        memcpy(design + 24, C + 50, 4 * sizeof(float));         /* mask */
    }

    if (G.b.n && (!same_blend(G.b.blend, G.r.blend) || !same_depth(G.b.depth, G.r.depth) ||
                  !same_raster(G.b.raster, G.r.raster) || G.b.n + out > BATCH_VERTS))
        flush();
    uint32_t unit[4];
    for (;;) {
        uint32_t used = G.b.units;
        bool fits = true;
        texbind add[UNITS];
        memcpy(add, G.b.tex, used * sizeof *add);
        for (uint32_t i = 0; fits && i < ntex; i++) {
            const int u = find_unit(add, used, &want[i]);
            if (u < 0 || (u == UNITS && used == UNITS)) fits = false;
            else if (u == UNITS) unit[i] = used, add[used++] = want[i];
            else unit[i] = (uint32_t)u;
        }
        uint32_t d = 0;
        if (fits && p->cls == BS_GUI_FLAG) {
            design[0] = (float)unit[2];                         /* symbol */
            design[1] = (float)unit[3];                         /* background */
            while (d < G.b.flags &&
                   memcmp(G.b.f + d * FLAG_FLOATS, design, sizeof design))
                d++;
            fits = d < FLAGS;
        }
        if (fits) {
            memcpy(G.b.tex, add, used * sizeof *add);
            G.b.units = used;
            if (p->cls == BS_GUI_FLAG) {
                if (d == G.b.flags)
                    memcpy(G.b.f + G.b.flags++ * FLAG_FLOATS, design, sizeof design);
                for (int i = 0; i < n; i++) g_input[i].m[3] = (float)d;
            }
            break;
        }
        if (!G.b.n) return -R_TEXTURE;  /* one texture under two samplers */
        flush();
    }
    if (!G.b.n) {
        memcpy(G.b.blend, G.r.blend, BLEND_BYTES);
        memcpy(G.b.depth, G.r.depth, DEPTH_BYTES);
        memcpy(G.b.raster, G.r.raster, RASTER_BYTES);
        G.b.raster[RASTER_SCISSOR] = 0;
    }
    for (int i = 0; i < n; i++) {
        g_input[i].m[1] = (float)unit[0];
        if (p->cls == BS_GUI_BAR || p->cls == BS_GUI_FLAG) g_input[i].m[2] = (float)unit[1];
    }
    vert *o = g_batch + G.b.n;
    if (mode == GL_TRIANGLES) {
        memcpy(o, g_input, out * sizeof *o);
    } else {
        for (int k = 0; k + 2 < n; k++) {       /* keeps the strip's winding */
            *o++ = g_input[k + (k & 1)];
            *o++ = g_input[k + 1 - (k & 1)];
            *o++ = g_input[k + 2];
        }
    }
    G.b.n += out;
    return 0;
}

static void rec_draw(void *ctx, int32_t count, int32_t first) {
    if (!recording() || internal(__builtin_return_address(0))) {
        ((draw_fn)G.saved[A68])(ctx, count, first);
        return;
    }
    attach(ctx);
    G.st.draws_in++;
    const int r = batch_draw(count, first);
    if (r == 1) G.st.dropped_scissor++;
    if (r == -R_PARTIAL) G.st.partial_scissor++;
    else if (r < 0) G.st.unsupported++;
    if (r < 0) G.reason[-r]++;
    else if (r == 0) G.st.would_batch++;
    if (G.mode == BS_GUI_BATCH) {
        if (r >= 0) {
            G.recorded_draws++;
            return;
        }
        settle();
    } else if (r < 0) {
        flush();                    /* counts the batch it would have ended */
    }
    G.st.draws_out++;
    ((draw_fn)G.saved[A68])(ctx, count, first);
}

/* ---- the bracket --------------------------------------------------------- */

static void *wrapper_of(unsigned i) {
    switch (i) {
    case AD0: return (void *)rec_program;
    case B08: return (void *)rec_vbbind;
    case BE8: return (void *)rec_textures;
    case B68: return (void *)rec_blend;
    case BA8: return (void *)rec_raster;
    case B88: return (void *)rec_depth;
    case C40: return (void *)rec_scissor;
    case A68: return (void *)rec_draw;
    default: return NULL;
    }
}

static bool untouched(unsigned i) {
    return i == A10 || i == A18 || i == A9E8 || i == A58 || i == B50 || i == B48 || i == AF8 ||
           i == B00;
}

/* Every slot we record must hold the verified GL function. */
static bool table_matches(void) {
    static const struct { unsigned slot; uint64_t offset; } want[] = {
        { AD0, 0x29e96ac }, { B08, 0x29e99c0 }, { BE8, 0x29eafb0 }, { B68, 0x29e9f94 },
        { BA8, 0x29ea568 }, { B88, 0x29ea2d4 }, { C40, 0x29eb4e8 }, { A68, 0x29e7938 },
    };
    for (unsigned i = 0; i < sizeof want / sizeof *want; i++) {
        void *have = G.saved[want[i].slot];
        if (!have) return false;
        if (!G.test && have != G.base + want[i].offset &&
            !(want[i].slot == A68 && have == G.draw_alias))
            return false;
    }
    return true;
}

static bool sampled(void) { return G.lists < 600 || !(G.lists % 64); }

void bs_gui_batch_begin(void *gui) {
    (void)gui;              /* its raster state is what the list inherits */
    if (!G.ready || !pthread_main_np()) return;
    if (G.depth) {
        G.depth++;
        return;
    }
    if (G.broken || !gl_objects()) return;
    for (unsigned i = 0; i < SLOTS; i++) {
        void *now = __atomic_load_n(&G.table[i], __ATOMIC_RELAXED);
        if (now != G.ours[i]) G.saved[i] = now;
    }
    if (!table_matches()) {
        G.broken = true;
        say("gui_batch: device table is not the verified GL one, disabled");
        return;
    }
    G.lists++;
    if (sampled())
        for (int i = 0; i < 8 && glGetError(); i++) {}      /* not ours */
    G.ctx = NULL;
    memset(&G.r, 0, sizeof G.r);
    G.dirty = false;
    G.dummy_mask = 0;
    G.have_viewport = false;
    G.depth = 1;
    for (unsigned i = 0; i < SLOTS; i++) {
        if (!G.saved[i] || untouched(i)) continue;
        void *w = wrapper_of(i);
        G.ours[i] = w ? w : (void *)(bs_gui_stubs + 8 * i);
        __atomic_store_n(&G.table[i], G.ours[i], __ATOMIC_RELEASE);
    }
}

void bs_gui_batch_end(void) {
    if (!pthread_main_np() || !G.depth) return;
    if (G.depth > 1) {
        G.depth--;
        return;
    }
    flush();
    apply();
    if (G.mode == BS_GUI_BATCH) upload_stale(NULL, true);
    for (unsigned i = 0; i < SLOTS; i++)
        if (G.ours[i] && __atomic_load_n(&G.table[i], __ATOMIC_RELAXED) == G.ours[i])
            __atomic_store_n(&G.table[i], G.saved[i], __ATOMIC_RELEASE);
    G.depth = 0;
    G.ctx = NULL;
    G.st.frames++;
    if (sampled()) {
        const uint32_t err = glGetError();
        if (err && !G.st.gl_errors++) say("gui_batch: GL error 0x%x in list %llu", err,
                                          (unsigned long long)G.lists);
    }
}

/* ---- installation and statistics ----------------------------------------- */

static void reset_hashes(void) {
    for (int k = 0; k < BS_GUI_KINDS; k++) {
        g_hashes[k].vert = VARIANTS[k].vert;
        g_hashes[k].frag = VARIANTS[k].frag;
    }
}

static bool env_on(const char *name) {
    const char *v = getenv(name);
    return v && !strcmp(v, "1");
}

static bool text_matches(const bs_image_info *img, uint64_t offset, size_t len, uint64_t want) {
    const uintptr_t a = (uintptr_t)img->base + offset;
    if (a < img->text_start || a + len > img->text_end) return false;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < len; i++) h = fnv_step(h, ((const uint8_t *)a)[i]);
    return h == want;
}

int bs_gui_batch_init(uintptr_t base) {
    if (G.init_done) return G.patches;
    G.init_done = true;
    if (!env_on("BS_GUI_BATCH")) return 0;
    /* +0x29e98c4 (upload) and +0x287d560 are gl_opt's and verified there. */
    static const struct { const char *name; uint64_t offset; size_t len; uint64_t hash; }
    code[] = {
        { "gui_list", 0x287d1bc, 0x274, 0xd562f35923020233ull },
        { "draw", 0x29e7938, 0x3b8, 0x0b89ec3fe92cbb7full },
        { "program", 0x29e96ac, 0xb4, 0xd45fe2bf4b5110c8ull },
        { "vb_create", 0x29e976c, 0xb8, 0x24feee16ccddbf66ull },
        { "vb_destroy", 0x29e9824, 0x50, 0x5a449a6512260d56ull },
        { "vb_bind", 0x29e99c0, 0x200, 0x91ef9131464cf2caull },
        { "cb_bind", 0x29e9ea8, 0x4c, 0xa616bdd21fc999efull },
        { "cb_fill", 0x29e9ef4, 0x4c, 0xea8bfd5baf307efaull },
        { "blend", 0x29e9f94, 0x260, 0xea53fdeaf19f9e48ull },
        { "depth", 0x29ea2d4, 0x1cc, 0x2dcb2dcfb1789ec4ull },
        { "raster", 0x29ea568, 0x180, 0x1a75738de7ed7f31ull },
        { "textures", 0x29eafb0, 0x18c, 0x29b6d6cc4fa3f345ull },
        { "bind_texture", BIND_TEX_OFFSET, 0x104, 0x8ac591181fdb996dull },
        { "scissor", 0x29eb4e8, 0x30, 0x225b1f7e022c0678ull },
    };
    static bs_image_info img;
    if (!bs_hook_main_image(&img) || (uintptr_t)img.base != base) {
        say("gui_batch refused: not the main image");
        return 0;
    }
    for (unsigned i = 0; i < sizeof code / sizeof *code; i++) {
        if (text_matches(&img, code[i].offset, code[i].len, code[i].hash)) continue;
        say("gui_batch %s@0x%llx refused: game bytes differ from the verified build",
            code[i].name, (unsigned long long)code[i].offset);
        return 0;
    }
    G.base = (uint8_t *)base;
    static bs_hook create, destroy;
    bs_hook_status rc = bs_hook_install_entry(&create, G.base + 0x29e976c,
                                              (void *)bs_gui_vb_create,
                                              (void **)&bs_gui_vbnew_orig, img.text_end);
    if (rc == BS_HOOK_OK) {
        rc = bs_hook_install_entry(&destroy, G.base + 0x29e9824, (void *)bs_gui_vb_destroy,
                                   (void **)&bs_gui_vbdel_orig, img.text_end);
        if (rc != BS_HOOK_OK) bs_hook_remove(&create);
    }
    if (rc != BS_HOOK_OK) {
        say("gui_batch NOT installed: %s", bs_hook_strerror(rc));
        return 0;
    }
    reset_hashes();
    G.table = (void **)(G.base + TABLE_OFFSET);
    G.bind_tex = (bs_gui_bind_fn)(void *)(G.base + BIND_TEX_OFFSET);
    G.internal_lo = base + BACKEND_LO;
    G.internal_hi = base + BACKEND_HI;
    G.mode = env_on("BS_GUI_BATCH_RECORD_ONLY") ? BS_GUI_RECORD_ONLY : BS_GUI_BATCH;
    G.patches = 2;
    G.ready = true;
    say("gui_batch vb_create@0x29e976c and vb_destroy@0x29e9824 verified and installed%s",
        G.mode == BS_GUI_RECORD_ONLY ? " (record only)" : "");
    return G.patches;
}

int bs_gui_batch_is_active(void) { return G.ready && !G.broken; }

void bs_gui_batch_test_setup(uint8_t *base, bs_gui_bind_fn bind_tex, uintptr_t internal_lo,
                             uintptr_t internal_hi, int mode) {
    reset_hashes();
    G.base = base;
    G.table = (void **)(base + TABLE_OFFSET);
    G.bind_tex = bind_tex;
    G.internal_lo = internal_lo;
    G.internal_hi = internal_hi;
    G.mode = mode;
    G.test = true;
    G.broken = false;
    G.ready = mode != BS_GUI_OFF;
}

void bs_gui_batch_test_hashes(int kind, uint64_t vert_hash, uint64_t frag_hash) {
    if (kind < 0 || kind >= BS_GUI_KINDS) return;
    g_hashes[kind].vert = vert_hash;
    g_hashes[kind].frag = frag_hash;
}

void bs_gui_batch_get_stats(bs_gui_stats *out) { *out = G.st; }

void bs_gui_batch_print_stats(const char *tag) {
    if (G.mode == BS_GUI_OFF) return;
    const bs_gui_stats *s = &G.st;
    say("gui_batch(%s) mode=%s frames=%llu draws_in=%llu draws_out=%llu batches=%llu "
        "unsupported=%llu dropped_scissor=%llu unknown_progs=%llu gl_errors=%llu "
        "would_batch=%llu partial_scissor=%llu forwarded=%llu deferred_uploads=%llu "
        "stale_uploads=%llu", tag,
        G.broken ? "broken" : G.mode == BS_GUI_BATCH ? "batch" : "record_only",
        (unsigned long long)s->frames, (unsigned long long)s->draws_in,
        (unsigned long long)s->draws_out, (unsigned long long)s->batches,
        (unsigned long long)s->unsupported, (unsigned long long)s->dropped_scissor,
        (unsigned long long)s->unknown_progs, (unsigned long long)s->gl_errors,
        (unsigned long long)s->would_batch, (unsigned long long)s->partial_scissor,
        (unsigned long long)s->forwarded, (unsigned long long)s->deferred_uploads,
        (unsigned long long)s->stale_uploads);
    say("gui_batch(%s) why no_program=%llu unknown=%llu mode=%llu count=%llu vb=%llu "
        "constants=%llu texture=%llu uniform=%llu clip=%llu", tag,
        (unsigned long long)G.reason[R_NO_PROGRAM], (unsigned long long)G.reason[R_UNKNOWN],
        (unsigned long long)G.reason[R_MODE], (unsigned long long)G.reason[R_COUNT],
        (unsigned long long)G.reason[R_VB], (unsigned long long)G.reason[R_CONSTANTS],
        (unsigned long long)G.reason[R_TEXTURE], (unsigned long long)G.reason[R_UNIFORM],
        (unsigned long long)G.reason[R_CLIP]);
    /* The busiest slots that end batches. */
    char line[256] = "";
    size_t at = 0;
    bool shown[SLOTS] = { false };
    for (int k = 0; k < 6; k++) {
        unsigned best = SLOTS;
        for (unsigned i = 0; i < SLOTS; i++)
            if (!shown[i] && G.slot_calls[i] &&
                (best == SLOTS || G.slot_calls[i] > G.slot_calls[best]))
                best = i;
        if (best == SLOTS) break;
        shown[best] = true;
        at += (size_t)snprintf(line + at, sizeof line - at, " %x=%llu", 0x9d8 + 8 * best,
                               (unsigned long long)G.slot_calls[best]);
        if (at >= sizeof line) break;
    }
    if (*line) say("gui_batch(%s) forwarded_slots%s", tag, line);
}
