/* Phase 9A and G1 tests on a real offscreen GL 2.1 Metal context. */
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <arm_neon.h>
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "arm64_hook.h"
#include "gl_opt.h"
#include "gui_batch.h"
#include "mtl_prof.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
#define NEAR(a, b) ((a) > (b) - 0.001 && (a) < (b) + 0.001)

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

/* ---- the engine's two texture functions, as disassembled ----------------- */

typedef struct {
    bs_tex_head head;               /* +0x0 sampler, +0x4 name */
    uint8_t pad[0x1c - 8];
    int32_t internal, format, type; /* +0x1c, +0x20, +0x24 */
    uint8_t pad2[0x34 - 0x28];
    uint32_t bpp;                   /* +0x34 */
} engine_tex;

static void engine_texup(void *dev, const void *data, int w, int h, int bpp, bs_tex_head *t) {
    (void)dev; (void)bpp;
    if (!t) return;
    const engine_tex *e = (const engine_tex *)t;
    glBindTexture(GL_TEXTURE_2D, t->name);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, e->internal, w, h, 0, (GLenum)e->format, (GLenum)e->type,
                 data);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindTexture(GL_TEXTURE_2D, 0);
}

static const void *glyph_data_seen;
static void engine_glyph(void *dev, const void *data, int x0, int x1, int y1, int y0,
                         int unused, void *tex) {
    (void)dev; (void)unused;
    if (!tex) return;
    const engine_tex *e = tex;
    glyph_data_seen = data;
    glBindTexture(GL_TEXTURE_2D, e->head.name);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x0, y0, x1 - x0, y1 - y0, (GLenum)e->format,
                    (GLenum)e->type, data);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindTexture(GL_TEXTURE_2D, 0);
}

/* ---- W0 ------------------------------------------------------------------ */

static void draw_and_flush(GLuint fbo) {
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glViewport(0, 0, 1024, 1024);
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_TRIANGLES);
    for (int i = 0; i < 100; i++) {
        glVertex2f(-1, -1);
        glVertex2f(1, -1);
        glVertex2f(0, 1);
    }
    glEnd();
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, 0);
    glFlush();
}

static void test_intervals(void) {
    bs_prof_gpu a, b;
    bs_prof_gpu_read(&a);
    bs_prof_add_busy(10, 11);
    bs_prof_add_busy(12, 13);
    bs_prof_add_busy(10.5, 12.5);           /* joins both: [10, 13] */
    bs_prof_add_busy(11, 12);               /* inside */
    bs_prof_add_busy(9, 9.5);               /* late, earlier */
    bs_prof_add_busy(20, 20);               /* empty */
    bs_prof_add_busy(0, 1);                 /* no timestamp */
    bs_prof_gpu_read(&b);
    CHECK(NEAR((b.busy_ms - a.busy_ms) / 1e3, 3.5));
    for (int i = 0; i < 1000; i++) bs_prof_add_busy(100 + i, 100.25 + i);
    bs_prof_add_busy(100, 100.25);          /* long folded: not counted again */
    bs_prof_gpu_read(&a);
    CHECK(NEAR((a.busy_ms - b.busy_ms) / 1e3, 250));
}

/* Must run before test_intervals, which moves the merge floor far ahead. */
static void test_profiler(void) {
    const char *why = "";
    const bool ok = bs_prof_gpu_install(&why);
    if (!ok) printf("profiler: %s\n", why);
    CHECK(ok);
    CHECK(bs_prof_gpu_install(&why));       /* twice must not swizzle itself */

    GLuint tex, fbo;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1024, 1024, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffersEXT(1, &fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D,
                              tex, 0);
    CHECK(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT);

    bs_prof_reset();
    const uint64_t t0 = now_ns();
    bs_gl_present_sample(0, false);         /* baseline */
    for (int i = 0; i < 20; i++) {
        draw_and_flush(fbo);
        bs_prof_tex(i & 1 ? 3000000 : 1000000);
        glFinish();
        usleep(2000);                       /* let the handler run */
        bs_gl_present_sample(2000000, i & 1);
    }
    const double elapsed_ms = (double)(now_ns() - t0) / 1e6;
    bs_prof_summary s;
    bs_prof_summarize(&s);
    bs_prof_gpu g;
    bs_prof_gpu_read(&g);
    printf("profiler: frames=%llu commits=%llu passes=%llu gpu_busy_ms=%.3f wall_ms=%.1f "
           "(cumulative commits=%llu busy_ms=%.3f)\n", (unsigned long long)s.frames,
           (unsigned long long)s.commits, (unsigned long long)s.passes, s.gpu_busy_ms,
           s.wall_ms, (unsigned long long)g.commits, g.busy_ms);
    CHECK(s.frames == 20 && s.commits >= 20 && s.passes >= 20);
    CHECK(s.gpu_busy_ms > 0 && s.gpu_busy_ms <= s.wall_ms && s.wall_ms <= elapsed_ms);
    CHECK(NEAR(s.present_avg_ms, 2) && s.present_p50_ms > 1.99 && s.present_p95_ms < 2.01);
    CHECK(s.tex_calls == 20 && NEAR(s.tex_total_ms, 40));
    CHECK(s.tex_notick_p50_ms > 0.99 && s.tex_notick_p50_ms < 1.01);
    CHECK(s.tex_tick_p50_ms > 2.99 && s.tex_tick_p50_ms < 3.01);
    CHECK(glGetError() == GL_NO_ERROR);
    glDeleteFramebuffersEXT(1, &fbo);
    glDeleteTextures(1, &tex);
}

/* ---- W1 ------------------------------------------------------------------ */

static unsigned live_textures(void) {
    unsigned n = 0;
    for (GLuint i = 1; i < 512; i++) n += glIsTexture(i) != 0;
    return n;
}

static GLuint bound_2d(void) {
    GLint v = -1;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &v);
    return (GLuint)v;
}

static void test_tex_rotate(void) {
    bs_gl_texup_orig = engine_texup;
    bs_gl_tex_config(true);
    static uint8_t pixels[64 * 64 * 4], back[64 * 64 * 4];
    static float data_map[128 * 4];
    engine_tex t = { .internal = GL_RGBA8, .format = GL_RGBA, .type = GL_UNSIGNED_BYTE,
                     .bpp = 4 };
    engine_tex f = { .internal = 0x8814 /* RGBA32F */, .format = GL_RGBA, .type = GL_FLOAT,
                     .bpp = 16 };
    glGenTextures(1, &t.head.name);
    glGenTextures(1, &f.head.name);
    const GLuint first = t.head.name;
    glBindTexture(GL_TEXTURE_2D, t.head.name);      /* a name alone is no texture */
    glBindTexture(GL_TEXTURE_2D, f.head.name);
    glBindTexture(GL_TEXTURE_2D, 0);
    bs_tex_stats before, s;
    bs_gl_tex_get_stats(&before);
    const unsigned textures = live_textures();

    uint32_t seen[9];
    for (int i = 0; i < 9; i++) {
        memset(pixels, i + 1, sizeof pixels);
        data_map[0] = (float)i;
        t.head.sampler_id = 7;
        bs_gl_tex_update(NULL, pixels, 64, 64, 4, &t.head);
        bs_gl_tex_update(NULL, data_map, 128, 1, 16, &f.head);
        seen[i] = t.head.name;
        CHECK(t.head.sampler_id == 0);
        CHECK(bound_2d() == 0);
        glBindTexture(GL_TEXTURE_2D, t.head.name);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, back);
        CHECK(!memcmp(pixels, back, sizeof back));
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    /* First sight uploads to name[1]; the engine's name comes back every 4th. */
    CHECK(seen[3] == first && seen[7] == first);
    for (int i = 0; i < 4; i++)
        for (int k = i + 1; k < 4; k++) CHECK(seen[i] != seen[k]);
    for (int i = 4; i < 9; i++) CHECK(seen[i] == seen[i - 4]);
    CHECK(live_textures() == textures + 6);     /* three more per tracked texture */
    for (int i = 0; i < 3; i++) {
        GLint level = -1;
        glBindTexture(GL_TEXTURE_2D, seen[i]);
        glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, &level);
        CHECK(level == 0);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    bs_gl_tex_get_stats(&s);
    CHECK(s.rotated - before.rotated == 18 && s.recreations == before.recreations);

    /* The engine re-creates the texture. It deletes the installed name itself;
     * leave that one alive here to prove that the ring does not. */
    const GLuint installed = t.head.name;
    GLuint fresh;
    glGenTextures(1, &fresh);
    glBindTexture(GL_TEXTURE_2D, fresh);
    glBindTexture(GL_TEXTURE_2D, 0);
    t.head.name = fresh;
    const unsigned with_fresh = live_textures();
    bs_gl_tex_update(NULL, pixels, 64, 64, 4, &t.head);
    bs_gl_tex_get_stats(&s);
    CHECK(s.recreations - before.recreations == 1);
    CHECK(glIsTexture(installed) && glIsTexture(fresh));
    CHECK(live_textures() == with_fresh);       /* three deleted, three made */
    CHECK(t.head.name != installed && t.head.name != fresh && bound_2d() == 0);
    for (int i = 0; i < 3; i++) bs_gl_tex_update(NULL, pixels, 64, 64, 4, &t.head);
    CHECK(t.head.name == fresh);

    /* Other textures are left alone, and so is everything with rotation off. */
    engine_tex o = { .internal = GL_RGBA8, .format = GL_RGBA, .type = GL_UNSIGNED_BYTE };
    glGenTextures(1, &o.head.name);
    const GLuint other = o.head.name;
    o.head.sampler_id = 7;
    bs_gl_tex_update(NULL, pixels, 32, 32, 4, &o.head);
    CHECK(o.head.name == other && o.head.sampler_id == 7);
    bs_gl_tex_update(NULL, pixels, 64, 64, 4, NULL);
    bs_gl_tex_config(false);
    o.head.name = other;
    bs_gl_tex_update(NULL, pixels, 64, 64, 4, &o.head);
    CHECK(o.head.name == other && o.head.sampler_id == 7);

    /* More textures than slots: no eviction of rings in use. */
    bs_gl_tex_config(true);
    static engine_tex many[10];
    for (int i = 0; i < 10; i++) {
        many[i] = t;
        glGenTextures(1, &many[i].head.name);
        const GLuint own = many[i].head.name;
        bs_gl_tex_update(NULL, pixels, 64, 64, 4, &many[i].head);
        CHECK((many[i].head.name != own) == (i < 8));
    }
    for (int i = 0; i < 700; i++) bs_gl_tex_update(NULL, pixels, 64, 64, 4, &many[0].head);
    const GLuint late = many[9].head.name;
    bs_gl_tex_update(NULL, pixels, 64, 64, 4, &many[9].head);
    CHECK(many[9].head.name != late);           /* a stale ring made room */
    CHECK(glGetError() == GL_NO_ERROR);
    bs_gl_tex_config(false);
    printf("tex_rotate: 4-slot ring, re-creation and eviction checked\n");
}

/* ---- W3 ------------------------------------------------------------------ */

static void glyph_case(GLint internal, GLenum format, uint32_t bpp) {
    enum { N = 256 };
    static uint8_t base[N * N * 4], src[N * N * 4], a[N * N * 4], b[N * N * 4];
    for (size_t i = 0; i < sizeof base; i++) base[i] = (uint8_t)(i * 7);
    engine_tex direct = { .format = (int32_t)format, .type = GL_UNSIGNED_BYTE, .bpp = bpp };
    engine_tex pbo = direct;
    engine_tex *both[2] = { &direct, &pbo };
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for (int i = 0; i < 2; i++) {
        glGenTextures(1, &both[i]->head.name);
        glBindTexture(GL_TEXTURE_2D, both[i]->head.name);
        glTexImage2D(GL_TEXTURE_2D, 0, internal, N, N, 0, format, GL_UNSIGNED_BYTE, base);
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindTexture(GL_TEXTURE_2D, 0);

    bs_glyph_stats before, after;
    bs_gl_glyph_get_stats(&before);
    uint64_t bytes = 0;
    unsigned uploads = 0;
    for (int i = 0; i < 40; i++) {          /* odd widths, growing sizes */
        const int w = 1 + i % 37, h = 1 + (i * 3) % 29;
        const int x = (i * 41) % (N - w), y = (i * 53) % (N - h);
        const size_t size = (size_t)w * (size_t)h * bpp;
        for (size_t k = 0; k < size; k++) src[k] = (uint8_t)(k * 13 + (size_t)i * 31);
        engine_glyph(NULL, src, x, x + w, y + h, y, 1, &direct);
        bs_gl_glyph_update(NULL, src, x, x + w, y + h, y, 1, &pbo);
        CHECK(glyph_data_seen == NULL);     /* an offset into the PBO */
        memset(src, 0xee, size);            /* the PBO holds its own copy */
        bytes += size;
        uploads++;
    }
    GLint unpack = -1;
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING_ARB, &unpack);
    CHECK(unpack == 0);
    bs_gl_glyph_get_stats(&after);
    CHECK(after.pbo_used - before.pbo_used == uploads && after.bytes - before.bytes == bytes);
    CHECK(after.fallbacks == before.fallbacks);

    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D, direct.head.name);
    glGetTexImage(GL_TEXTURE_2D, 0, format, GL_UNSIGNED_BYTE, a);
    glBindTexture(GL_TEXTURE_2D, pbo.head.name);
    glGetTexImage(GL_TEXTURE_2D, 0, format, GL_UNSIGNED_BYTE, b);
    glBindTexture(GL_TEXTURE_2D, 0);
    size_t differing = 0, changed = 0;
    for (size_t i = 0; i < (size_t)N * N * bpp; i++) {
        differing += a[i] != b[i];
        changed += a[i] != base[i];
    }
    printf("glyph_pbo: bpp=%u uploads=%u bytes=%llu changed=%zu differing=%zu\n", bpp, uploads,
           (unsigned long long)bytes, changed, differing);
    CHECK(differing == 0 && changed > 0);

    /* Anything odd goes to the original untouched. */
    bs_gl_glyph_update(NULL, src, 5, 5, 4, 0, 1, &pbo);         /* empty */
    CHECK(glyph_data_seen == src);
    pbo.bpp = 0;
    bs_gl_glyph_update(NULL, src, 0, 1, 1, 0, 1, &pbo);
    CHECK(glyph_data_seen == src);
    pbo.bpp = bpp;
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 64);
    bs_gl_glyph_update(NULL, src, 0, 1, 1, 0, 1, &pbo);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    CHECK(glyph_data_seen == src);
    bs_gl_glyph_update(NULL, src, 0, 1, 1, 0, 1, NULL);
    bs_gl_glyph_get_stats(&before);
    CHECK(before.fallbacks - after.fallbacks == 4 && before.pbo_used == after.pbo_used);
    CHECK(glGetError() == GL_NO_ERROR);
}

static void test_glyph(void) {
    bs_gl_glyph_orig = engine_glyph;
    bs_gl_glyph_config(true);
    glyph_case(GL_ALPHA8, GL_ALPHA, 1);
    glyph_case(GL_RGBA8, GL_RGBA, 4);
    bs_gl_glyph_config(false);
}

/* ---- G1: GUI batcher ------------------------------------------------------ */

/* A stand-in engine with the real structure offsets and table slots. The same
 * list is drawn through it directly and then inside the G1 bracket. Shader
 * bodies are our own rewrites; with the game installed its real bodies are
 * read from gfx/FX and drawn too. */

#define SLOT(off) (((off) - 0x9d8) / 8)
#define FAKE_BYTES 0x3604800         /* past bs_gl_vbup's GL pointers */
#define GUI_W 640
#define GUI_H 480
#define PLATES 30

typedef struct { uint32_t name, vs, fs, pad; uint8_t *attrs; uint32_t nattrs; int u0, u1; } gprog;
typedef struct { uint32_t sampler_id, name; uint8_t pad[0x10], cube; } gtex;
typedef struct { uint32_t id, unit; float bias; int32_t min, mag, wrap; } gsampler;
typedef struct { uint32_t floats, pad; float *data; uint32_t version; } gcb;

static uint8_t *fake, gS[0x200];
static uint8_t *gSp = gS;
#define CTX ((void *)&gSp)
static void **gtable;

#define FIELD(type, off) (*(type *)(void *)(gS + (off)))

static void engine_disable_attrs(const gprog *p) {
    for (uint32_t i = 0; p && i < p->nattrs; i++) {
        uint32_t loc;
        memcpy(&loc, p->attrs + 0x28 * i + 0xc, sizeof loc);
        glDisableVertexAttribArray(loc);
    }
}

static void engine_program(void *ctx, gprog *p) {
    (void)ctx;
    if (!p || FIELD(gprog *, 0x70) == p) return;
    engine_disable_attrs(FIELD(gprog *, 0x70));
    glUseProgram(p->name);
    FIELD(gprog *, 0x70) = p;
    gS[0x168] = 1;
}

static void engine_vbbind(void *ctx, uint32_t n, bs_vb **vbs, uint32_t first,
                          const int32_t *offsets, const int32_t *strides) {
    (void)ctx;
    engine_disable_attrs(FIELD(gprog *, 0x70));
    for (uint32_t i = 0; i < n; i++) {
        bs_vb *vb = vbs[i];
        const uint32_t s = first + i;
        if (!vb || !vb->name) continue;
        FIELD(bs_vb *, 0x128 + 8 * s) = vb;
        FIELD(int32_t, 0x148 + 4 * s) = offsets ? offsets[i] : 0;
        FIELD(int32_t, 0x158 + 4 * s) = strides ? strides[i] : vb->stride;
        if (!s) FIELD(int32_t, 0x64) = vb->capacity;
    }
    gS[0x168] = 1;
}

static unsigned dead_binds;         /* binds of a destroyed texture */
static void engine_texdel(gtex *t) { t->pad[0] = 1; }

static void engine_bind_tex(uint32_t unit, void *tex, const void *sampler, uint32_t aniso) {
    (void)aniso;
    gtex *t = tex;
    dead_binds += t->pad[0];
    const gsampler *s = sampler;
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, t->name);
    if (!s) return;
    glTexEnvf(GL_TEXTURE_FILTER_CONTROL, GL_TEXTURE_LOD_BIAS, s->bias);
    if (t->sampler_id == s->id) return;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, s->min);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, s->mag);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, s->wrap);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, s->wrap);
    t->sampler_id = s->id;
}

static void engine_textures(void *ctx, uint32_t n, gtex **tex, uint32_t stages, uint32_t first,
                            const gsampler **samplers) {
    (void)ctx;
    for (uint32_t i = 0; (stages & 1) && i < n; i++) {
        const gsampler *s = samplers ? samplers[i] : NULL;
        engine_bind_tex(s ? s->unit : first + i, tex[i] ? tex[i] : FIELD(gtex *, 0x98), s, 0);
    }
}

typedef struct {
    uint8_t on, alpha_test, separate, pad;
    uint32_t src, dst, eq, src_a, dst_a, eq_a, alpha_func;
    uint8_t mask[4];
} gblend;
typedef struct { uint8_t test, write, pad[2]; uint32_t func; uint8_t stencil, rest[27]; } gdepth;
typedef struct { uint32_t cull_face, polygon, front; uint8_t scissor, cull, pad[2]; } graster;
_Static_assert(sizeof(gblend) == 36 && sizeof(gdepth) == 36 && sizeof(graster) == 16, "state");

static void engine_blend(void *ctx, const gblend *b) {
    (void)ctx;
    if (!b) b = FIELD(const gblend *, 0x80);
    if (b->on) glEnable(GL_BLEND);
    else glDisable(GL_BLEND);
    glBlendFuncSeparate(b->src, b->dst, b->src_a, b->dst_a);
    glBlendEquationSeparate(b->eq, b->eq_a);
    glColorMask(b->mask[0], b->mask[1], b->mask[2], b->mask[3]);
    memcpy(gS + 0x0c, b, sizeof *b);
}

static void engine_depth(void *ctx, const gdepth *d) {
    (void)ctx;
    if (!d) d = FIELD(const gdepth *, 0x88);
    if (d->test) glEnable(GL_DEPTH_TEST);
    else glDisable(GL_DEPTH_TEST);
    glDepthMask(d->write);
    memcpy(gS + 0x30, d, sizeof *d);
}

static void engine_raster(void *ctx, const graster *r) {
    (void)ctx;
    if (!r) r = FIELD(const graster *, 0x90);
    if (r->scissor) glEnable(GL_SCISSOR_TEST);
    else glDisable(GL_SCISSOR_TEST);
    if (r->cull) glEnable(GL_CULL_FACE);
    else glDisable(GL_CULL_FACE);
    glCullFace(r->cull_face);
    glFrontFace(r->front);
    memcpy(gS + 0x54, r, sizeof *r);
}

static void engine_scissor(void *ctx, const int32_t *r) {
    (void)ctx;
    glScissor(r[0], FIELD(int32_t, 0xac) - r[3], r[2] > r[0] ? r[2] - r[0] : 0,
              r[3] > r[1] ? r[3] - r[1] : 0);
}

static void engine_topology(void *ctx, uint32_t mode) {
    (void)ctx;
    FIELD(uint32_t, 0x08) = mode;
}

static void engine_cb_fill(void *ctx, gcb *cb, const float *data, int n) {
    (void)ctx;
    memcpy(cb->data, data, (size_t)n * sizeof *data);
    cb->version++;
}

static void engine_cb_bind(void *ctx, gcb *cb, uint32_t stages, uint32_t slot) {
    (void)ctx, (void)stages;
    FIELD(uint32_t, 0xc8 + 16 * slot) = (cb->floats + 3) / 4;
    FIELD(gcb *, 0xd0 + 16 * slot) = cb;
}

static unsigned vbup_chunks;
static void engine_vbup(void *dev, bs_vb *vb, const void **datas, const int32_t *counts, int n) {
    (void)dev;
    glBindBuffer(GL_ARRAY_BUFFER, vb->name);
    GLintptr at = 0;
    for (int i = 0; i < n; i++) {
        glBufferSubData(GL_ARRAY_BUFFER, at, (GLsizeiptr)counts[i] * vb->stride, datas[i]);
        at += (GLintptr)counts[i] * vb->stride;
        vbup_chunks++;
    }
    engine_disable_attrs(FIELD(gprog *, 0x70));
    gS[0x168] = 1;
}

static void *engine_vbnew(void *ctx, const void *data, uint32_t count, uint32_t stride) {
    (void)ctx;
    bs_vb *vb = malloc(sizeof *vb);
    *vb = (bs_vb){ .stride = (int32_t)stride, .capacity = (int32_t)count };
    glGenBuffers(1, &vb->name);
    glBindBuffer(GL_ARRAY_BUFFER, vb->name);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)count * stride, data, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    return vb;
}

static void engine_vbdel(void *vb) {
    if (!vb) return;
    glDeleteBuffers(1, &((bs_vb *)vb)->name);
    free(vb);
}

static void engine_draw(void *ctx, int32_t count, int32_t first) {
    (void)ctx;
    const gprog *p = FIELD(gprog *, 0x70);
    if (count <= 0) count = FIELD(int32_t, 0x64);
    for (unsigned slot = 0; slot < 2; slot++) {
        const gcb *cb = FIELD(gcb *, 0xd0 + 16 * slot);
        const int loc = slot ? p->u1 : p->u0;
        if (loc >= 0 && cb) glUniform4fv(loc, FIELD(int32_t, 0xc8 + 16 * slot), cb->data);
    }
    if (gS[0x168]) {
        const bs_vb *vb = FIELD(bs_vb *, 0x128);
        glBindBuffer(GL_ARRAY_BUFFER, vb->name);
        for (uint32_t i = 0; i < p->nattrs; i++) {
            const uint8_t *a = p->attrs + 0x28 * i;
            uint32_t v[5];
            memcpy(v, a + 0xc, sizeof v);       /* loc, size, type, offset, stream */
            glVertexAttribPointer(v[0], (GLint)v[1], v[2], a[0x21], FIELD(int32_t, 0x158),
                                  (const void *)(uintptr_t)(v[3] +
                                                            (uint32_t)FIELD(int32_t, 0x148)));
            glVertexAttribDivisorARB(v[0], 0);
            glEnableVertexAttribArray(v[0]);
        }
        gS[0x168] = 0;
    }
    glDrawArrays(FIELD(uint32_t, 0x08), first, count);
}

/* The catch-all stubs: every argument register, x8 and a stack argument. */
typedef struct { long v[4]; } probe_result;
typedef probe_result (*probe_fn)(long, long, long, long, long, long, long, long, long,
                                 float32x4_t, float32x4_t, float32x4_t, float32x4_t,
                                 float32x4_t, float32x4_t, float32x4_t, float32x4_t);
static unsigned probe_ok;
static probe_result engine_probe(long a, long b, long c, long d, long e, long f, long g, long h,
                                 long s, float32x4_t q0, float32x4_t q1, float32x4_t q2,
                                 float32x4_t q3, float32x4_t q4, float32x4_t q5, float32x4_t q6,
                                 float32x4_t q7) {
    const float32x4_t q[8] = { q0, q1, q2, q3, q4, q5, q6, q7 };
    bool ok = a == 11 && b == 12 && c == 13 && d == 14 && e == 15 && f == 16 && g == 17 &&
              h == 18 && s == 19;
    for (int i = 0; i < 8; i++)
        ok = ok && vgetq_lane_f32(q[i], 0) == (float)(100 + i) &&
             vgetq_lane_f32(q[i], 3) == (float)(200 + i);
    probe_ok += ok;
    return (probe_result){ { a + h, b + s, 3, 4 } };
}

static void call_probe(void) {
    float32x4_t q[8];
    for (int i = 0; i < 8; i++)
        q[i] = (float32x4_t){ (float)(100 + i), 0, 0, (float)(200 + i) };
    const probe_fn f = (probe_fn)gtable[SLOT(0xc98)];
    const probe_result r = f(11, 12, 13, 14, 15, 16, 17, 18, 19, q[0], q[1], q[2], q[3], q[4],
                             q[5], q[6], q[7]);
    CHECK(r.v[0] == 29 && r.v[1] == 31 && r.v[2] == 3 && r.v[3] == 4);
}

static void *probe_thread(void *unused) {
    call_probe();
    return unused;
}

/* Like the backend functions that set state through the table (+0x29e75f0):
 * such calls must take effect at once. */
static const gblend *reset_blend;
static unsigned reset_applied;
__attribute__((noinline)) static void engine_reset(void *ctx) {
    ((void (*)(void *, const gblend *))gtable[SLOT(0xb68)])(ctx, reset_blend);
    GLint src = 0, dst = 0;
    glGetIntegerv(GL_BLEND_SRC_RGB, &src);
    glGetIntegerv(GL_BLEND_DST_RGB, &dst);
    reset_applied += (uint32_t)src == reset_blend->src && (uint32_t)dst == reset_blend->dst;
}

/* ---- shaders ---- */

#define PRE "#version 120\n#define float4 vec4\n#define float3 vec3\n#define float2 vec2\n" \
    "#define float4x4 mat4\n#define tex2D texture2D\n#define lerp mix\n"                   \
    "#define mul(a, b) ((a) * (b))\n#define saturate(x) clamp(x, 0.0, 1.0)\n"
#define M4(n) "mat4(" n "[0], " n "[1], " n "[2], " n "[3])"

/* %s: helper functions, then the glsl_main body. */
static const char *const TEMPLATE[4][2] = {
    [BS_GUI_SPRITE] = {
        PRE "uniform vec4 UNIFORM0[7];\n#define WorldViewProjectionMatrix " M4("UNIFORM0") "\n"
        "#define Offset UNIFORM0[5].xy\n"
        "struct VS_INPUT { vec3 vPosition; vec2 vTexCoord; };\n"
        "struct VS_OUTPUT { vec4 vPosition; vec2 vTexCoord; };\n"
        "attribute vec3 a0; attribute vec2 a1; varying vec2 V0;\n%s\n"
        "VS_OUTPUT glsl_main(VS_INPUT v) %s\n"
        "void main() { VS_OUTPUT o = glsl_main(VS_INPUT(a0, a1)); gl_Position = o.vPosition;"
        " V0 = o.vTexCoord; }\n",
        PRE "uniform vec4 UNIFORM0[7];\n#define Color UNIFORM0[4]\n"
        "uniform sampler2D MapTexture;\n"
        "struct VS_OUTPUT { vec4 vPosition; vec2 vTexCoord; };\nvarying vec2 V0;\n%s\n"
        "vec4 glsl_main(VS_OUTPUT v) %s\n"
        "void main() { gl_FragColor = glsl_main(VS_OUTPUT(vec4(0.0), V0)); }\n" },
    [BS_GUI_TEXT] = {
        PRE "uniform vec4 UNIFORM1[5];\n#define _TextMatrix_ " M4("UNIFORM1") "\n"
        "#define _TextModColor_ UNIFORM1[4]\n"
        "struct VS_DEFAULT_TEXT_INPUT { vec4 vPosition; vec2 vTexCoord; vec4 vColor; };\n"
        "struct VS_DEFAULT_TEXT_OUTPUT { vec4 vPosition; vec2 vTexCoord; vec4 vColor; };\n"
        "attribute vec4 a0; attribute vec2 a1; attribute vec4 a2;\n"
        "varying vec2 V0; varying vec4 V1;\n%s\n"
        "VS_DEFAULT_TEXT_OUTPUT glsl_main(VS_DEFAULT_TEXT_INPUT v) %s\n"
        "void main() { VS_DEFAULT_TEXT_OUTPUT o ="
        " glsl_main(VS_DEFAULT_TEXT_INPUT(a0, a1, a2)); gl_Position = o.vPosition;"
        " V0 = o.vTexCoord; V1 = o.vColor; }\n",
        PRE "uniform vec4 UNIFORM0[1];\n#define _TextColorAdd_ UNIFORM0[0]\n"
        "uniform sampler2D SimpleTexture;\n"
        "struct VS_DEFAULT_TEXT_OUTPUT { vec4 vPosition; vec2 vTexCoord; vec4 vColor; };\n"
        "varying vec2 V0; varying vec4 V1;\n%s\n"
        "vec4 glsl_main(VS_DEFAULT_TEXT_OUTPUT v) %s\n"
        "void main() { gl_FragColor ="
        " glsl_main(VS_DEFAULT_TEXT_OUTPUT(vec4(0.0), V0, V1)); }\n" },
    [BS_GUI_BAR] = {
        PRE "uniform vec4 UNIFORM0[7];\n#define WorldViewProjectionMatrix " M4("UNIFORM0") "\n"
        "struct VS_INPUT { vec4 vPosition; vec2 vTexCoord; };\n"
        "struct VS_OUTPUT { vec4 vPosition; vec2 vTexCoord0; };\n"
        "attribute vec4 a0; attribute vec2 a1; varying vec2 V0;\n%s\n"
        "VS_OUTPUT glsl_main(VS_INPUT v) %s\n"
        "void main() { VS_OUTPUT o = glsl_main(VS_INPUT(a0, a1)); gl_Position = o.vPosition;"
        " V0 = o.vTexCoord0; }\n",
        PRE "uniform vec4 UNIFORM0[7];\n#define vFirstColor UNIFORM0[4]\n"
        "#define vSecondColor UNIFORM0[5]\n#define CurrentState UNIFORM0[6].x\n"
        "uniform sampler2D TextureOne, TextureTwo;\n"
        "struct VS_OUTPUT { vec4 vPosition; vec2 vTexCoord0; };\nvarying vec2 V0;\n%s\n"
        "vec4 glsl_main(VS_OUTPUT v) %s\n"
        "void main() { gl_FragColor = glsl_main(VS_OUTPUT(vec4(0.0), V0)); }\n" },
    [BS_GUI_FLAG] = {
        PRE "uniform vec4 UNIFORM0[14];\n#define WorldViewProjectionMatrix " M4("UNIFORM0") "\n"
        "#define Offset UNIFORM0[5].xy\n"
        "struct VS_INPUT { vec3 vPosition; vec2 vTexCoord; };\n"
        "struct VS_OUTPUT { vec4 vPosition; vec2 vTexCoord; vec2 vFullTexCoord; };\n"
        "attribute vec3 a0; attribute vec2 a1; varying vec2 V0, V1;\n%s\n"
        "VS_OUTPUT glsl_main(VS_INPUT v) %s\n"
        "void main() { VS_OUTPUT o = glsl_main(VS_INPUT(a0, a1)); gl_Position = o.vPosition;"
        " V0 = o.vTexCoord; V1 = o.vFullTexCoord; }\n",
        PRE "uniform vec4 UNIFORM0[14];\n#define ModulateColor UNIFORM0[4]\n"
        "#define SymbolPos UNIFORM0[6].zw\n#define SymbolSize UNIFORM0[11].xy\n"
        "#define BGPos UNIFORM0[11].zw\n#define BGSize UNIFORM0[12].xy\n"
        "#define MaskOffset UNIFORM0[12].zw\n#define MaskSize UNIFORM0[13].xy\n"
        "vec4 BackgroundColor[4];\n"
        "uniform sampler2D FrameTexture, MaskingTexture, SymbolTexture, BackgroundTexture;\n"
        "struct VS_OUTPUT { vec4 vPosition; vec2 vTexCoord; vec2 vFullTexCoord; };\n"
        "varying vec2 V0, V1;\n%s\n"
        "vec4 glsl_main(VS_OUTPUT v) %s\n"
        "void main() { for (int i = 0; i < 3; i++) BackgroundColor[i] = UNIFORM0[7 + i];\n"
        " gl_FragColor = glsl_main(VS_OUTPUT(vec4(0.0), V0, V1)); }\n" },
};

static const char *const OWN_BODY[4][2] = {
    [BS_GUI_SPRITE] = {
        "{ VS_OUTPUT o; o.vPosition = mul(WorldViewProjectionMatrix, float4(v.vPosition, 1.0));"
        " o.vTexCoord = v.vTexCoord + Offset; return o; }",
        "{ return tex2D(MapTexture, v.vTexCoord) * Color; }" },
    [BS_GUI_TEXT] = {
        "{ VS_DEFAULT_TEXT_OUTPUT o; o.vPosition = mul(_TextMatrix_, v.vPosition);"
        " o.vTexCoord = v.vTexCoord; o.vColor = v.vColor * _TextModColor_; return o; }",
        "{ vec4 c = tex2D(SimpleTexture, v.vTexCoord); c.rgb += _TextColorAdd_.rgb;"
        " return c * v.vColor; }" },
    [BS_GUI_BAR] = {
        "{ VS_OUTPUT o; o.vPosition = mul(WorldViewProjectionMatrix, v.vPosition);"
        " o.vTexCoord0 = vec2(v.vTexCoord.x, -v.vTexCoord.y); return o; }",
        "{ vec2 a = v.vTexCoord0; a.y = a.y / 3.0 + 1.0 / 3.0;"
        " vec2 b = a + vec2(0.0, 1.0 / 3.0);"
        " vec2 e = b + vec2(1.0 - CurrentState, 1.0 / 3.0);"
        " if (v.vTexCoord0.x > CurrentState)"
        " return tex2D(TextureTwo, v.vTexCoord0) * vSecondColor;"
        " vec4 q = tex2D(TextureOne, a), m = tex2D(TextureOne, b), z = tex2D(TextureOne, e);"
        " vec4 c = mix(mix(m, q, q.a), z, z.a); c.a = m.a; return c * vFirstColor; }" },
    [BS_GUI_FLAG] = {
        "{ VS_OUTPUT o; o.vPosition = mul(WorldViewProjectionMatrix, float4(v.vPosition, 1.0));"
        " o.vTexCoord = v.vTexCoord + Offset;"
        " o.vFullTexCoord = saturate(v.vTexCoord * 1000.0); return o; }",
        "{ vec2 f = v.vFullTexCoord; vec4 g = tex2D(BackgroundTexture, (f - BGPos) / BGSize);"
        " vec4 c = saturate(vec4(0.0, 0.0, 0.0, 1.0) + BackgroundColor[0] * g.r"
        " + BackgroundColor[1] * g.g + BackgroundColor[2] * g.b);"
        " vec2 u = (f - SymbolPos) / SymbolSize;"
        " if (u.x >= 0.0 && u.x <= 1.0 && u.y >= 0.0 && u.y <= 1.0) {"
        " vec4 y = tex2D(SymbolTexture, u); c.rgb = mix(c.rgb, y.rgb, y.a); }"
        " c.a = saturate(c.a) * tex2D(MaskingTexture, (f - MaskOffset) / MaskSize).a;"
        " vec4 r = tex2D(FrameTexture, v.vTexCoord) * ModulateColor;"
        " c.rgb = mix(c.rgb * c.a, r.rgb, r.a); c.a = max(c.a, r.a); return c; }" },
};

typedef struct { char *helpers[BS_GUI_KINDS][2], *body[BS_GUI_KINDS][2]; } game_bodies;

static char *slurp(const char *dir, const char *name) {
    char path[1024];
    snprintf(path, sizeof path, "%s/gfx/FX/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *s = calloc(1, 1 << 20);
    const size_t n = fread(s, 1, (1 << 20) - 1, f);
    fclose(f);
    s[n] = 0;
    return s;
}

/* The [[ ]] block containing `needle`. */
static char *block_with(const char *file, const char *needle) {
    for (const char *p = file ? strstr(file, "[[") : NULL; p; p = strstr(p + 2, "[[")) {
        const char *end = strstr(p, "]]");
        const char *hit = strstr(p, needle);
        if (end && hit && hit < end) return strndup(p + 2, (size_t)(end - p - 2));
    }
    return NULL;
}

/* The braces of main() in `MainCode <name>`. */
static char *main_body(const char *file, const char *name) {
    char key[64];
    snprintf(key, sizeof key, "MainCode %s", name);
    const char *p = file ? strstr(file, key) : NULL;
    while (p && isalnum((unsigned char)p[strlen(key)])) p = strstr(p + 1, key);
    p = p ? strstr(p, "[[") : NULL;
    p = p ? strstr(p, "main") : NULL;
    p = p ? strchr(p, '{') : NULL;
    if (!p) return NULL;
    int depth = 0;
    for (const char *q = p; *q; q++) {
        if (*q == '{') depth++;
        else if (*q == '}' && !--depth) return strndup(p, (size_t)(q - p + 1));
    }
    return NULL;
}

/* The class (template and vertex layout) of each variant. */
static const int CLASS[BS_GUI_KINDS] = {
    BS_GUI_SPRITE, BS_GUI_TEXT, BS_GUI_BAR, BS_GUI_FLAG, BS_GUI_SPRITE,
    BS_GUI_SPRITE, BS_GUI_SPRITE, BS_GUI_SPRITE, BS_GUI_TEXT, BS_GUI_BAR,
};

/* utils.fxh's GreyOutLuminosity and its constants from constants.fxh. */
static char *grey_helper(const char *utils, const char *constants) {
    const char *fn = utils ? strstr(utils, "float3 GreyOutLuminosity") : NULL;
    const char *end = fn ? strchr(fn, '{') : NULL;
    for (int depth = 0; end && *end; end++) {
        if (*end == '{') depth++;
        else if (*end == '}' && !--depth) break;
    }
    if (!end || !*end || !constants) return NULL;
    char *out = calloc(1, 4096);
    static const char *const names[3] = { "GREY_OUT_VECTOR", "GREY_OUT_GREYNESS",
                                          "GREY_OUT_BRIGHTNESS" };
    size_t at = 0;
    for (int i = 0; i < 3; i++) {
        char key[64];
        snprintf(key, sizeof key, " %s", names[i]);
        const char *hit = strstr(constants, key);
        while (hit && hit > constants && hit[-1] != '\n') hit--;
        const char *semi = hit ? strchr(hit, ';') : NULL;
        if (!semi || strncmp(hit, "static ", 7)) return free(out), NULL;
        at += (size_t)snprintf(out + at, 4096 - at, "%.*s\n", (int)(semi + 1 - hit - 7), hit + 7);
    }
    snprintf(out + at, 4096 - at, "%.*s\n", (int)(end + 1 - fn), fn);
    return out;
}

static char *join(const char *a, const char *b) {
    char *s = NULL;
    if (a && b) asprintf(&s, "%s\n%s", a, b);
    return s;
}

static bool load_game(game_bodies *g) {
    char fallback[1024];
    const char *dir = getenv("STELLARIS_DIR");
    if (!dir) {
        snprintf(fallback, sizeof fallback,
                 "%s/Library/Application Support/Steam/steamapps/common/Stellaris",
                 getenv("HOME"));
        dir = fallback;
    }
    char *button = slurp(dir, "buttonstate.shader"), *text = slurp(dir, "text.shader"),
         *lib = slurp(dir, "text.fxh"), *bar = slurp(dir, "progress_startend.shader"),
         *flag = slurp(dir, "flag_sprite.shader"),
         *only = slurp(dir, "buttonstate_onlydisable.shader"),
         *target = slurp(dir, "buttonstate_rendertarget.shader"),
         *progress = slurp(dir, "progress.shader"), *utils = slurp(dir, "utils.fxh"),
         *constants = slurp(dir, "constants.fxh");
    memset(g, 0, sizeof *g);
    static const struct { int kind; int vs_file, fs_file; const char *vs, *fs; } from[] = {
        { BS_GUI_SPRITE, 0, 0, "VertexShader", "PixelShaderUp" },
        { BS_GUI_TEXT, 1, 1, "VertexShaderText", "PixelShaderText" },
        { BS_GUI_BAR, 2, 2, "VertexShader", "PixelTexture" },
        { BS_GUI_FLAG, 3, 3, "VertexShader", "PixelShaderUp" },
        { BS_GUI_SPRITE_GREY, 0, 0, "VertexShader", "PixelShaderDisable" },
        { BS_GUI_ONLY_UP, 4, 4, "VertexShader", "PixelShaderUp" },
        { BS_GUI_ONLY_GREY, 4, 4, "VertexShader", "PixelShaderDisable" },
        { BS_GUI_TARGET, 5, 5, "VertexShader", "PixelShader" },
        { BS_GUI_BUTTON_TEXT, 0, 0, "VertexShaderText", "PixelShaderText" },
        { BS_GUI_PROGRESS, 6, 6, "VertexShader", "PixelTexture" },
    };
    const char *const files[] = { button, text, bar, flag, only, target, progress };
    for (unsigned i = 0; i < sizeof from / sizeof *from; i++) {
        g->body[from[i].kind][0] = main_body(files[from[i].vs_file], from[i].vs);
        g->body[from[i].kind][1] = main_body(files[from[i].fs_file], from[i].fs);
    }
    char *grey = grey_helper(utils, constants);
    char *text_vs = block_with(lib, "DefaultTextVertexShader"),
         *text_fs = block_with(lib, "DefaultTextPixelShader");
    g->helpers[BS_GUI_TEXT][0] = text_vs;
    g->helpers[BS_GUI_TEXT][1] = text_fs;
    g->helpers[BS_GUI_BUTTON_TEXT][0] = text_vs;
    g->helpers[BS_GUI_BUTTON_TEXT][1] =
        join("uniform sampler2D MapTexture;", join(grey, text_fs));
    g->helpers[BS_GUI_SPRITE_GREY][1] = grey;
    g->helpers[BS_GUI_ONLY_GREY][1] = grey;
    g->helpers[BS_GUI_FLAG][1] = block_with(flag, "GetFlagColor( float2 vUV )");
    for (int k = 0; k < BS_GUI_KINDS; k++)
        if (!g->body[k][0] || !g->body[k][1]) return false;
    return text_vs && text_fs && grey && g->helpers[BS_GUI_FLAG][1];
}

static GLuint gui_shader(GLenum type, const char *src) {
    const GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        printf("%s\n%s\n", log, src);
    }
    CHECK(ok);
    return s;
}

static void gui_program(gprog *p, int kind, const char *vs_src, const char *fs_src) {
    static uint8_t attrs[64][3 * 0x28];
    static unsigned next;
    *p = (gprog){ .name = glCreateProgram(), .attrs = attrs[next++] };
    const GLuint vs = gui_shader(GL_VERTEX_SHADER, vs_src),
                 fs = gui_shader(GL_FRAGMENT_SHADER, fs_src);
    glAttachShader(p->name, vs);
    glAttachShader(p->name, fs);
    /* Not locations 0..2 in order: the batcher must use the engine's. */
    glBindAttribLocation(p->name, 0, "a0");
    glBindAttribLocation(p->name, 5, "a1");
    glBindAttribLocation(p->name, 2, "a2");
    glLinkProgram(p->name);
    GLint ok = 0;
    glGetProgramiv(p->name, GL_LINK_STATUS, &ok);
    CHECK(ok);
    p->nattrs = CLASS[kind] == BS_GUI_TEXT ? 3 : 2;
    for (uint32_t i = 0; i < p->nattrs; i++) {
        uint8_t *a = p->attrs + 0x28 * i;
        const char name[3] = { 'a', (char)('0' + i), 0 };
        const uint32_t v[5] = { (uint32_t)glGetAttribLocation(p->name, name),
                                i == 0 ? 3 : i == 1 ? 2 : 4,
                                i == 2 ? GL_UNSIGNED_BYTE : GL_FLOAT,
                                i == 0 ? 0 : i == 1 ? 12 : 20, 0 };
        memset(a, 0, 0x28);
        memcpy(a + 0xc, v, sizeof v);
        a[0x21] = i == 2;
    }
    p->u0 = glGetUniformLocation(p->name, "UNIFORM0");
    p->u1 = glGetUniformLocation(p->name, "UNIFORM1");
    glUseProgram(p->name);
    static const char *const samplers[] = { "MapTexture", "SimpleTexture", "TextureOne",
        "TextureTwo", "FrameTexture", "MaskingTexture", "SymbolTexture", "BackgroundTexture" };
    static const int unit[] = { 0, 0, 0, 1, 0, 1, 2, 3 };
    for (int i = 0; i < 8; i++) glUniform1i(glGetUniformLocation(p->name, samplers[i]), unit[i]);
    glUseProgram(0);
}

/* ---- scene ---- */

static uint32_t seed;
static uint32_t rnd(uint32_t n) {
    seed = seed * 1664525u + 1013904223u;
    return (seed >> 8) % n;
}

static void gui_texture(gtex *t, int w, int h, bool mips) {
    uint8_t *d = malloc((size_t)w * (size_t)h * 4);
    for (int i = 0; i < w * h * 4; i++)
        d[i] = (uint8_t)((i & 3) == 3 && rnd(4) ? 255 : rnd(256));
    *t = (gtex){ 0 };
    glGenTextures(1, &t->name);
    glBindTexture(GL_TEXTURE_2D, t->name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_BGRA, GL_UNSIGNED_BYTE, d);
    if (mips) glGenerateMipmapEXT(GL_TEXTURE_2D);
    else glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    free(d);
}

typedef struct { float p[3], t[2]; } sprite_vertex;
typedef struct { float p[3], t[2]; uint8_t c[4]; } text_vertex;

static struct {
    gprog prog[4], unknown, other_text;
    gtex tile, icon, strip, font, inline_icon, bar, empty, frame, mask, symbol[3], back[3],
        many[20];
    bs_vb *tile_vb, *icon_vb, *strip_vb, *bar_vb, *flag_vb, *count_vb, *text_vb, *dyn_vb;
    gcb cb0, cb1;
    float data0[64], data1[64];
    unsigned draws, expect_unsupported, expect_dropped, expect_partial;
    bool probe_in_list, threads;
} SC;

static const gsampler smp_linear = { 1, 0, 0, GL_LINEAR, GL_LINEAR, GL_CLAMP_TO_EDGE };
static const gsampler smp_wrap = { 2, 0, 0, GL_LINEAR, GL_LINEAR, GL_REPEAT };
static const gsampler smp_near = { 3, 0, 0, GL_NEAREST, GL_NEAREST, GL_REPEAT };
static const gsampler smp_near1 = { 3, 1, 0, GL_NEAREST, GL_NEAREST, GL_REPEAT };
static const gsampler smp_flag[4] = {
    { 4, 0, 0, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR, GL_CLAMP_TO_EDGE },
    { 4, 1, 0, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR, GL_CLAMP_TO_EDGE },
    { 4, 2, 0, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR, GL_CLAMP_TO_EDGE },
    { 4, 3, 0, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR, GL_CLAMP_TO_EDGE },
};

#define GB(src_, dst_, eqa) { .on = 1, .separate = 1, .src = src_, .dst = dst_,            \
    .eq = GL_FUNC_ADD, .src_a = src_, .dst_a = dst_, .eq_a = eqa, .mask = { 1, 1, 1, 1 } }
static const gblend blend_normal = GB(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_FUNC_ADD);
static const gblend blend_text = GB(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_MAX);
static const gblend blend_add = GB(GL_SRC_ALPHA, GL_ONE, GL_FUNC_ADD);
static const gdepth depth_off = { .func = GL_ALWAYS };
/* The quads are clockwise on screen: a flipped expansion would be culled. */
static const graster raster_gui = { GL_BACK, 0, GL_CW, 0, 1, { 0 } };
static const graster raster_clip = { GL_BACK, 0, GL_CW, 1, 1, { 0 } };

#define T(type, off) ((type)gtable[SLOT(off)])
static void use(gprog *p) { T(void (*)(void *, gprog *), 0xad0)(CTX, p); }
static void set_blend(const gblend *b) { T(void (*)(void *, const gblend *), 0xb68)(CTX, b); }
static void set_raster(const graster *r) { T(void (*)(void *, const graster *), 0xba8)(CTX, r); }
static void set_depth(const gdepth *d) { T(void (*)(void *, const gdepth *), 0xb88)(CTX, d); }
static void set_scissor(int l, int t, int r, int b) {
    const int32_t rect[4] = { l, t, r, b };
    T(void (*)(void *, const int32_t *), 0xc40)(CTX, rect);
}
static void set_vb(bs_vb *vb) {
    T(void (*)(void *, uint32_t, bs_vb **, uint32_t, const int32_t *, const int32_t *), 0xb08)
        (CTX, 1, &vb, 0, NULL, NULL);
}
static void set_tex(gtex *t, const gsampler *s) {
    T(void (*)(void *, uint32_t, gtex **, uint32_t, uint32_t, const gsampler **), 0xbe8)
        (CTX, 1, &t, 1, 0, &s);
}
/* `floats` is the struct size, as the engine makes its buffers. */
static void constants_of(gcb *cb, const float *data, int floats, uint32_t slot) {
    cb->floats = (uint32_t)floats;
    T(void (*)(void *, gcb *, const float *, int), 0xb50)(CTX, cb, data, floats);
    T(void (*)(void *, gcb *, uint32_t, uint32_t), 0xb48)(CTX, cb, 2, slot);
}
static void topology(uint32_t mode) { T(void (*)(void *, uint32_t), 0xa58)(CTX, mode); }
static void draw(int count) {
    SC.draws++;
    T(void (*)(void *, int32_t, int32_t), 0xa68)(CTX, count, 0);
}
static void upload(bs_vb *vb, const void *data, int count) {
    const void *datas[1] = { data };
    const int32_t counts[1] = { count };
    T(bs_vbup_fn, 0xb00)(CTX, vb, datas, counts, 1);
}

static void matrix(float *m, float x, float y, float sx, float sy) {
    memset(m, 0, 16 * sizeof *m);
    m[0] = 2.f / GUI_W * sx;
    m[5] = -2.f / GUI_H * sy;
    m[10] = 1;
    m[12] = x * 2.f / GUI_W - 1;
    m[13] = 1 - y * 2.f / GUI_H;
    m[15] = 1;
}

/* Constant slot 0 of a sprite: matrix, colour, offset. */
static void sprite_constants(float x, float y, float alpha, float off_x) {
    matrix(SC.data0, x, y, 1, 1);
    for (int k = 16; k < 28; k++) SC.data0[k] = 0;
    SC.data0[16] = 0.9f, SC.data0[17] = 0.8f, SC.data0[18] = 1, SC.data0[19] = alpha;
    SC.data0[20] = off_x;
    constants_of(&SC.cb0, SC.data0, 26, 0);
}

static void sprite(bs_vb *vb, gtex *t, const gsampler *s, float x, float y, float alpha,
                   float off_x) {
    use(&SC.prog[BS_GUI_SPRITE]);
    set_vb(vb);
    set_tex(t, s);
    sprite_constants(x, y, alpha, off_x);
    set_blend(&blend_normal);
    topology(vb == SC.tile_vb ? GL_TRIANGLES : GL_TRIANGLE_STRIP);
    draw(vb->capacity);
}

static void bar(float x, float y, float state) {
    use(&SC.prog[BS_GUI_BAR]);
    set_vb(SC.bar_vb);
    set_tex(&SC.bar, &smp_near);
    set_tex(&SC.empty, &smp_near1);
    matrix(SC.data0, x, y, 1, 1);
    for (int k = 16; k < 24; k++) SC.data0[k] = 1;
    SC.data0[17] = 0.7f;
    SC.data0[20] = 0.4f, SC.data0[22] = 0.8f, SC.data0[23] = 0.6f;  /* second colour */
    SC.data0[24] = state;
    constants_of(&SC.cb0, SC.data0, 25, 0);
    set_blend(&blend_normal);
    topology(GL_TRIANGLE_STRIP);
    draw(4);
}

static void flag(float x, float y, int design) {
    use(&SC.prog[BS_GUI_FLAG]);
    set_vb(SC.flag_vb);
    gtex *t[4] = { &SC.frame, &SC.mask, &SC.symbol[design], &SC.back[design] };
    const gsampler *s[4] = { &smp_flag[0], &smp_flag[1], &smp_flag[2], &smp_flag[3] };
    T(void (*)(void *, uint32_t, gtex **, uint32_t, uint32_t, const gsampler **), 0xbe8)
        (CTX, 4, t, 1, 0, s);
    matrix(SC.data0, x, y, 1, 1);
    float *c = SC.data0;
    memset(c + 16, 0, 48 * sizeof *c);
    c[16] = c[17] = c[18] = c[19] = 1;
    c[26] = c[27] = 5 / 30.f;                               /* SymbolPos */
    for (int k = 28; k < 40; k++)
        c[k] = (k & 3) == 3 ? 1 : 0.15f * (float)((k + design * 3) % 7);
    c[44] = c[45] = 20 / 30.f;                              /* SymbolSize */
    c[46] = c[47] = 1 / 30.f;                               /* BGPos */
    c[48] = c[49] = 28 / 30.f;
    c[50] = c[51] = 1 / 30.f;                               /* mask */
    c[52] = c[53] = 28 / 30.f;
    constants_of(&SC.cb0, SC.data0, 54, 0);
    set_blend(&blend_normal);
    topology(GL_TRIANGLE_STRIP);
    draw(4);
}

static void glyph_quad(text_vertex *q, float x, float w, float h, float u, float v) {
    const text_vertex a[4] = {
        { { x, 0, 0 }, { u, v }, { 255, 240, 200, 255 } },
        { { x + w, 0, 0 }, { u + w / 128, v }, { 255, 200, 240, 255 } },
        { { x, h, 0 }, { u, v + h / 128 }, { 200, 240, 255, 230 } },
        { { x + w, h, 0 }, { u + w / 128, v + h / 128 }, { 255, 255, 255, 255 } },
    };
    static const int order[6] = { 0, 1, 2, 2, 1, 3 };
    for (int k = 0; k < 6; k++) q[k] = a[order[k]];
}

static void text_constants(float x, float y, float add) {
    matrix(SC.data1, x, y, 1, 1);
    SC.data1[16] = 1, SC.data1[17] = 0.9f, SC.data1[18] = 0.95f, SC.data1[19] = 1;
    constants_of(&SC.cb1, SC.data1, 20, 1);
    const float color_add[4] = { add, add, add, 0 };
    constants_of(&SC.cb0, color_add, 4, 0);
}

/* As the engine's text path: upload, then draw from the start of the buffer. */
static void text(gprog *p, bs_vb *vb, gtex *t, float x, float y, int chars, float add) {
    text_vertex q[8 * 6];
    for (int i = 0; i < chars; i++)
        glyph_quad(q + 6 * i, (float)(i * 9), 8, 12, (float)rnd(14) / 16, (float)rnd(14) / 16);
    upload(vb, q, chars * 6);
    use(p);
    set_vb(vb);
    set_tex(t, &smp_wrap);
    text_constants(x, y, add);
    set_blend(&blend_text);
    topology(GL_TRIANGLES);
    draw(chars * 6);
}

static void gui_list_scene(void) {
    set_raster(&raster_gui);
    for (int i = 0; i < PLATES; i++) {
        const float x = (float)(40 + rnd(420)), y = (float)(20 + rnd(360));
        sprite(SC.tile_vb, &SC.tile, &smp_linear, x, y, 0.8f, 0);
        for (int b = 0; b < 3; b++)
            bar(x + 10, y + 3 + 6 * (float)b, (float)rnd(81) / 80);
        sprite(SC.strip_vb, &SC.strip, &smp_linear, x - 20, y + 2, 1, (float)rnd(20) / 20);
        flag(x + 70, y + 18, (int)rnd(3));
        text(&SC.prog[BS_GUI_TEXT], SC.text_vb, &SC.font, x + 8, y + 22, 1 + (int)rnd(6),
             rnd(2) ? 0.25f : 0);
        text(&SC.prog[BS_GUI_TEXT], SC.dyn_vb, &SC.inline_icon, x + 66, y + 4, 1, 0);

        if (i % 5 == 2) {                   /* a blend change ends the batch */
            use(&SC.prog[BS_GUI_SPRITE]);
            set_vb(SC.icon_vb);
            set_tex(&SC.icon, &smp_linear);
            sprite_constants(x + 30, y, 0.5f, 0);
            set_blend(&blend_add);
            topology(GL_TRIANGLE_STRIP);
            draw(0);                        /* count <= 0: the whole buffer */
        }
        if (i % 7 == 3) {                   /* clipped list elements */
            set_raster(&raster_clip);
            set_scissor((int)x - 25, (int)y - 5, (int)x + 30, (int)y + 40);
            sprite(SC.icon_vb, &SC.icon, &smp_linear, x, y, 1, 0);          /* inside */
            sprite(SC.icon_vb, &SC.icon, &smp_linear, x + 40, y, 1, 0);     /* outside */
            sprite(SC.icon_vb, &SC.icon, &smp_linear, x + 20, y, 1, 0);     /* cut */
            SC.expect_dropped++;
            SC.expect_partial++;
            set_raster(&raster_gui);
        }
        if (i == 8) {                       /* unknown shader on the text VB */
            text(&SC.other_text, SC.text_vb, &SC.font, x, y + 30, 5, 0);
            SC.expect_unsupported++;
            /* The same state again, through draw-elements' slot. */
            T(void (*)(void *, int32_t, int32_t), 0xa70)(CTX, 12, 0);
        }
        if (i == 11)                        /* more textures than units */
            for (int k = 0; k < 20; k++)
                sprite(SC.icon_vb, &SC.many[k], &smp_linear, (float)(20 + 29 * k), 440, 1, 0);
        if (i == 13) {                      /* one texture, two samplers */
            sprite(SC.icon_vb, &SC.icon, &smp_linear, x, y, 1, 0);
            sprite(SC.icon_vb, &SC.icon, &smp_near, x + 9, y + 9, 1, 0);
        }
        if (i == 16) {
            sprite(SC.icon_vb, &SC.icon, &smp_linear, x, y, 1, 0);      /* pending */
            call_probe();
            if (SC.threads) {
                pthread_t other;
                pthread_create(&other, NULL, probe_thread, NULL);
                pthread_join(other, NULL);
            }
        }
        if (i == 19) {                      /* a backend function that resets state */
            reset_blend = &blend_add;
            T(void (*)(void *), 0xa00)(CTX);
            use(&SC.prog[BS_GUI_SPRITE]);
            set_vb(SC.icon_vb);
            set_tex(&SC.icon, &smp_linear);
            sprite_constants(x, y, 0.6f, 0);
            topology(GL_TRIANGLE_STRIP);
            draw(4);                        /* with the reset's blend */
        }
        if (i == 21) {                      /* a texture destroyed mid-list */
            static gtex doomed;
            doomed = (gtex){ .name = SC.tile.name };
            gtex *t = &doomed;
            const gsampler *none = NULL;
            T(void (*)(void *, uint32_t, gtex **, uint32_t, uint32_t, const gsampler **), 0xbe8)
                (CTX, 1, &t, 1, 5, &none);
            T(void (*)(gtex *), 0xbd8)(&doomed);
            sprite(SC.icon_vb, &SC.icon, &smp_linear, x, y, 0.7f, 0);
            call_probe();                   /* applies the recorded state again */
        }
        if (i == 22) {                      /* a buffer made and freed mid-list */
            const sprite_vertex q[4] = { { { 0, 16, 0 }, { 0, 1 } }, { { 0, 0, 0 }, { 0, 0 } },
                                         { { 16, 16, 0 }, { 1, 1 } }, { { 16, 0, 0 }, { 1, 0 } } };
            bs_vb *tmp = T(bs_gui_vbnew_fn, 0xae8)(CTX, q, 4, 20);
            sprite(tmp, &SC.tile, &smp_linear, x + 50, y + 30, 1, 0);
            T(bs_gui_vbdel_fn, 0xaf0)(tmp);
        }
    }
    text(&SC.prog[BS_GUI_TEXT], SC.text_vb, &SC.font, 300, 455, 6, 0);
}

/* One frame: the state the GUI pass sets, the list, then a draw that relies on
 * what the list left behind. */
static void gui_frame(bool bracket, uint8_t *pixels) {
    seed = 99;
    SC.draws = SC.expect_unsupported = SC.expect_dropped = SC.expect_partial = 0;
    memset(gS + 0x70, 0, 8);
    memset(gS + 0x128, 0, 32);
    glUseProgram(0);
    glScissor(0, 0, GUI_W, GUI_H);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.1f, 0.2f, 0.3f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    set_depth(&depth_off);
    set_raster(&raster_gui);
    set_blend(&blend_normal);
    if (bracket) bs_gui_batch_begin(NULL);
    gui_list_scene();
    if (bracket) bs_gui_batch_end();
    text_constants(200, 420, 0.1f);
    T(void (*)(void *, int32_t, int32_t), 0xa68)(CTX, 36, 0);
    glReadPixels(0, 0, GUI_W, GUI_H, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
}

static void compare(const char *what, const uint8_t *a, const uint8_t *b) {
    int worst = 0;
    long differ = 0, drawn = 0;
    for (long i = 0; i < (long)GUI_W * GUI_H; i++) {
        int d = 0;
        for (int k = 0; k < 3; k++) {
            const int e = abs(a[4 * i + k] - b[4 * i + k]);
            if (e > d) d = e;
        }
        if (d > worst) worst = d;
        differ += d > 0;
        drawn += a[4 * i] != a[0] || a[4 * i + 1] != a[1];
    }
    printf("gui_batch %s: max channel difference %d, %ld of %d pixels differ (%ld drawn)\n",
           what, worst, differ, GUI_W * GUI_H, drawn);
    CHECK(worst <= 1 && drawn > GUI_W * GUI_H / 8);
}

/* ---- one shader variant at a time ---- */

/* A variant's program, optionally with a define as the engine adds them. */
static void variant_program(gprog *p, const game_bodies *game, int kind, const char *define) {
    static char src[2][32768];
    for (int s = 0; s < 2; s++) {
        const char *helpers = game->helpers[kind][s] ? game->helpers[kind][s] : "";
        snprintf(src[s], sizeof src[s], TEMPLATE[CLASS[kind]][s], helpers, game->body[kind][s]);
        if (!define) continue;
        const size_t at = strlen("#version 120\n"), n = strlen(define);
        memmove(src[s] + at + n, src[s] + at, strlen(src[s] + at) + 1);
        memcpy(src[s] + at, define, n);
    }
    gui_program(p, kind, src[0], src[1]);
}

enum { CASE_W = 6, CASE_H = 5, CASE_DRAWS = CASE_W * CASE_H };

static void case_draw(gprog *p, int kind, int i, int floats) {
    const float x = (float)(8 + (i % CASE_W) * 84), y = (float)(6 + (i / CASE_W) * 94);
    const int cls = CLASS[kind];
    use(p);
    if (cls == BS_GUI_SPRITE) {
        set_vb(SC.icon_vb);
        set_tex(&SC.icon, &smp_linear);
        matrix(SC.data0, x, y, 2.7f, 2.9f);
        for (int k = 16; k < 28; k++) SC.data0[k] = 0;
        SC.data0[16] = 0.55f + 0.015f * (float)i, SC.data0[17] = 0.9f, SC.data0[18] = 0.4f;
        SC.data0[19] = 0.5f + 0.0166f * (float)i;
        SC.data0[20] = (float)(i % 4) / 9, SC.data0[21] = (float)(i % 3) / 7;
        constants_of(&SC.cb0, SC.data0, floats ? floats : 26, 0);
        topology(GL_TRIANGLE_STRIP);
        set_blend(&blend_normal);
        draw(4);
    } else if (cls == BS_GUI_TEXT) {
        text_vertex q[8 * 6];
        for (int c = 0; c < 8; c++)
            glyph_quad(q + 6 * c, (float)(c * 9), 8, 12, (float)((i + c) % 14) / 16,
                       (float)((i * 3 + c) % 14) / 16);
        upload(SC.text_vb, q, 48);
        set_vb(SC.text_vb);
        set_tex(&SC.font, &smp_wrap);
        matrix(SC.data1, x, y, 1.1f, 6);
        SC.data1[16] = 0.8f, SC.data1[17] = 1, SC.data1[18] = 0.55f, SC.data1[19] = 0.9f;
        constants_of(&SC.cb1, SC.data1, floats ? floats : 20, 1);
        const float e = i % 2 ? 0.3f : 0, color_add[4] = { e, e, e, 0 };
        constants_of(&SC.cb0, color_add, 4, 0);
        topology(GL_TRIANGLES);
        set_blend(&blend_text);
        draw(48);
    } else if (cls == BS_GUI_BAR) {
        set_vb(SC.bar_vb);
        set_tex(&SC.bar, &smp_near);
        set_tex(&SC.icon, &smp_near1);
        matrix(SC.data0, x, y, 1, 20);
        for (int k = 16; k < 28; k++) SC.data0[k] = 0;
        SC.data0[16] = 0.9f, SC.data0[17] = 0.5f, SC.data0[18] = 1, SC.data0[19] = 0.95f;
        SC.data0[20] = 0.3f, SC.data0[21] = 0.9f, SC.data0[22] = 0.04f * (float)(i % 25);
        SC.data0[23] = 0.4f + 0.02f * (float)i;                     /* second colour */
        SC.data0[24] = (float)i / (CASE_DRAWS - 1);
        constants_of(&SC.cb0, SC.data0, floats ? floats : 25, 0);
        topology(GL_TRIANGLE_STRIP);
        set_blend(&blend_normal);
        draw(4);
    } else {
        set_vb(SC.flag_vb);
        const int design = i % 3;
        gtex *t[4] = { &SC.frame, &SC.mask, &SC.symbol[design], &SC.back[design] };
        const gsampler *s[4] = { &smp_flag[0], &smp_flag[1], &smp_flag[2], &smp_flag[3] };
        T(void (*)(void *, uint32_t, gtex **, uint32_t, uint32_t, const gsampler **), 0xbe8)
            (CTX, 4, t, 1, 0, s);
        float *c = SC.data0;
        matrix(c, x, y, 2.5f, 2.7f);
        memset(c + 16, 0, 48 * sizeof *c);
        c[16] = c[17] = 1, c[18] = 0.8f, c[19] = 0.95f;
        c[26] = c[27] = 5 / 30.f;
        for (int k = 28; k < 40; k++)
            c[k] = (k & 3) == 3 ? 1 : 0.15f * (float)((k + design * 3) % 7);
        c[44] = c[45] = 20 / 30.f;
        c[46] = c[47] = 1 / 30.f;
        c[48] = c[49] = 28 / 30.f;
        c[50] = c[51] = 1 / 30.f;
        c[52] = c[53] = 28 / 30.f;
        constants_of(&SC.cb0, c, floats ? floats : 54, 0);
        topology(GL_TRIANGLE_STRIP);
        set_blend(&blend_normal);
        draw(4);
    }
}

/* Engine against batch for one variant. `floats` shrinks its constants;
 * `rejected` says the batcher must hand every draw back. */
static void variant_case(const char *name, const game_bodies *game, int kind, const char *define,
                         int floats, bool rejected, uint8_t *a, uint8_t *b) {
    gprog p;
    variant_program(&p, game, kind, define);
    bs_gui_stats before = { 0 }, after = { 0 };
    for (int bracket = 0; bracket < 2; bracket++) {
        uint8_t *pixels = bracket ? b : a;
        SC.draws = 0;
        memset(gS + 0x70, 0, 8);
        memset(gS + 0x128, 0, 32);
        glUseProgram(0);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.1f, 0.2f, 0.3f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        set_depth(&depth_off);
        set_raster(&raster_gui);
        set_blend(&blend_normal);
        bs_gui_batch_get_stats(&before);
        if (bracket) bs_gui_batch_begin(NULL);
        for (int i = 0; i < CASE_DRAWS; i++) case_draw(&p, kind, i, floats);
        if (bracket) bs_gui_batch_end();
        bs_gui_batch_get_stats(&after);
        glReadPixels(0, 0, GUI_W, GUI_H, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    }
    compare(name, a, b);
    const uint64_t back = after.unsupported - before.unsupported;
    CHECK(after.draws_in - before.draws_in == CASE_DRAWS);
    CHECK(back == (rejected ? CASE_DRAWS : 0));
    CHECK(after.would_batch - before.would_batch == (rejected ? 0 : CASE_DRAWS));
    CHECK(after.gl_errors == 0 && glGetError() == GL_NO_ERROR);
    printf("gui_batch %s: %llu of %d draws left to the engine, %llu batches\n", name,
           (unsigned long long)back, CASE_DRAWS,
           (unsigned long long)(after.batches - before.batches));
}

static void gui_variant_cases(const game_bodies *game, uint8_t *a, uint8_t *b) {
    bs_gui_batch_test_setup(fake, engine_bind_tex, (uintptr_t)engine_reset,
                            (uintptr_t)engine_reset + 128, BS_GUI_BATCH);
    SC.text_vb = T(bs_gui_vbnew_fn, 0xae8)(CTX, NULL, 8 * 6, 24);
    memcpy(fake + 0x3602050, &SC.text_vb, sizeof SC.text_vb);
#define CASE(name, kind, define, floats, rejected) \
    variant_case(name, game, kind, define, floats, rejected, a, b)
    CASE("sprite (26 floats)", BS_GUI_SPRITE, NULL, 0, false);
    CASE("button disabled", BS_GUI_SPRITE_GREY, NULL, 0, false);
    CASE("onlydisable up", BS_GUI_ONLY_UP, NULL, 0, false);
    CASE("onlydisable disabled", BS_GUI_ONLY_GREY, NULL, 0, false);
    CASE("rendertarget", BS_GUI_TARGET, NULL, 0, false);
    CASE("rendertarget, PDX_OPENGL", BS_GUI_TARGET, "#define PDX_OPENGL\n", 0, false);
    CASE("button text", BS_GUI_BUTTON_TEXT, NULL, 0, false);
    CASE("button text, DISABLED", BS_GUI_BUTTON_TEXT, "#define DISABLED\n", 0, false);
    CASE("progress_startend (25 floats)", BS_GUI_BAR, NULL, 0, false);
    CASE("progress (25 floats)", BS_GUI_PROGRESS, NULL, 0, false);
    CASE("flag (54 floats)", BS_GUI_FLAG, NULL, 0, false);
    CASE("flag, unused MASKING", BS_GUI_FLAG, "#define MASKING\n", 0, false);
    /* The templates have no masking varying: undef keeps the code compiling
     * while the source still tests the name. */
    CASE("button, MASKING tested", BS_GUI_SPRITE_GREY, "#define MASKING\n#undef MASKING\n", 0,
         true);
    CASE("progress, short constants", BS_GUI_PROGRESS, NULL, 24, true);
#undef CASE
    T(bs_gui_vbdel_fn, 0xaf0)(SC.text_vb);
}

static void gui_log(const char *line) { printf("  %s\n", line); }

static void gui_setup(void) {
    fake = calloc(1, FAKE_BYTES);
    gtable = (void **)(void *)(fake + 0x35d29d8);
    static const struct { unsigned off; void *fn; } slots[] = {
        { 0xa00, (void *)engine_reset }, { 0xa58, (void *)engine_topology },
        { 0xa68, (void *)engine_draw }, { 0xa70, (void *)engine_draw },
        { 0xad0, (void *)engine_program }, { 0xae8, (void *)bs_gui_vb_create },
        { 0xaf0, (void *)bs_gui_vb_destroy }, { 0xb00, (void *)bs_gl_vbup },
        { 0xb08, (void *)engine_vbbind }, { 0xb48, (void *)engine_cb_bind },
        { 0xb50, (void *)engine_cb_fill }, { 0xb68, (void *)engine_blend },
        { 0xb88, (void *)engine_depth }, { 0xba8, (void *)engine_raster },
        { 0xbd8, (void *)engine_texdel }, { 0xbe8, (void *)engine_textures },
        { 0xc40, (void *)engine_scissor },
        { 0xc98, (void *)engine_probe },
    };
    for (unsigned i = 0; i < sizeof slots / sizeof *slots; i++)
        gtable[SLOT(slots[i].off)] = slots[i].fn;
    bs_gui_vbnew_orig = engine_vbnew;
    bs_gui_vbdel_orig = engine_vbdel;
    bs_gl_vbup_orig = engine_vbup;
    bs_gl_vbup_config(fake, false, false, false);
    bs_gui_batch_set_log(gui_log);

    static gtex white;
    gui_texture(&white, 2, 2, false);
    static const graster r0 = { GL_BACK, 0, GL_CW, 0, 1, { 0 } };
    FIELD(const gblend *, 0x80) = &blend_normal;
    FIELD(const gdepth *, 0x88) = &depth_off;
    FIELD(const graster *, 0x90) = &r0;
    FIELD(gtex *, 0x98) = &white;
    FIELD(int32_t, 0xac) = GUI_H;

    static float u0[64], u1[64];
    SC.cb0 = (gcb){ .data = u0 };
    SC.cb1 = (gcb){ .data = u1 };

    seed = 7;
    gui_texture(&SC.tile, 64, 64, false);
    gui_texture(&SC.icon, 28, 28, false);
    gui_texture(&SC.strip, 560, 28, false);
    gui_texture(&SC.font, 128, 128, false);
    gui_texture(&SC.inline_icon, 64, 64, false);
    gui_texture(&SC.bar, 80, 12, false);
    gui_texture(&SC.empty, 80, 4, false);
    gui_texture(&SC.frame, 64, 64, true);
    gui_texture(&SC.mask, 64, 64, true);
    for (int i = 0; i < 3; i++) {
        gui_texture(&SC.symbol[i], 64, 64, true);
        gui_texture(&SC.back[i], 64, 64, true);
    }
    for (int i = 0; i < 20; i++) gui_texture(&SC.many[i], 16, 16, false);

#define QUAD(w, h, us, vs) { { { 0, h, 0 }, { 0, vs } }, { { 0, 0, 0 }, { 0, 0 } },  \
                             { { w, h, 0 }, { us, vs } }, { { w, 0, 0 }, { us, 0 } } }
    const sprite_vertex icon[4] = QUAD(28, 28, 1, 1), strip[4] = QUAD(28, 28, 1.f / 20, 1),
                        health[4] = QUAD(80, 4, 1, 1), banner[4] = QUAD(30, 30, 1, 1);
    sprite_vertex tile[54];
    const float xs[4] = { 0, 5, 99, 104 }, ys[4] = { 0, 4, 30, 34 },
                us[4] = { 0, 0.1f, 0.9f, 1 };
    for (int a = 0, n = 0; a < 3; a++)
        for (int b = 0; b < 3; b++) {
            const sprite_vertex c[4] = {
                { { xs[a], ys[b], 0 }, { us[a], us[b] } },
                { { xs[a + 1], ys[b], 0 }, { us[a + 1], us[b] } },
                { { xs[a], ys[b + 1], 0 }, { us[a], us[b + 1] } },
                { { xs[a + 1], ys[b + 1], 0 }, { us[a + 1], us[b + 1] } } };
            static const int order[6] = { 0, 1, 2, 2, 1, 3 };
            for (int k = 0; k < 6; k++) tile[n++] = c[order[k]];
        }
    SC.tile_vb = T(bs_gui_vbnew_fn, 0xae8)(CTX, tile, 54, 20);
    SC.icon_vb = T(bs_gui_vbnew_fn, 0xae8)(CTX, icon, 4, 20);
    SC.strip_vb = T(bs_gui_vbnew_fn, 0xae8)(CTX, strip, 4, 20);
    SC.bar_vb = T(bs_gui_vbnew_fn, 0xae8)(CTX, health, 4, 20);
    SC.flag_vb = T(bs_gui_vbnew_fn, 0xae8)(CTX, banner, 4, 20);
}

static void gui_variant(const char *name, const game_bodies *game, uint8_t *a, uint8_t *b) {
    bs_gui_batch_test_setup(fake, engine_bind_tex, (uintptr_t)engine_reset,
                            (uintptr_t)engine_reset + 128, BS_GUI_BATCH);
    static char src[2][16384];
    for (int k = 0; k < 4; k++) {
        for (int s = 0; s < 2; s++) {
            const char *helpers = game && game->helpers[k][s] ? game->helpers[k][s] : "";
            snprintf(src[s], sizeof src[s], TEMPLATE[k][s], helpers,
                     game ? game->body[k][s] : OWN_BODY[k][s]);
        }
        gui_program(&SC.prog[k], k, src[0], src[1]);
        if (!game)
            bs_gui_batch_test_hashes(k, bs_gui_batch_body_hash(src[0]),
                                     bs_gui_batch_body_hash(src[1]));
        if (k == BS_GUI_TEXT) {             /* a text shader we do not know */
            snprintf(src[1], sizeof src[1], TEMPLATE[k][1], "",
                     "{ return tex2D(SimpleTexture, v.vTexCoord).bgra * v.vColor; }");
            gui_program(&SC.other_text, k, src[0], src[1]);
        }
    }
    /* Fresh buffers per variant: the text VB is the shared one. */
    SC.text_vb = T(bs_gui_vbnew_fn, 0xae8)(CTX, NULL, 8 * 6, 24);
    SC.dyn_vb = T(bs_gui_vbnew_fn, 0xae8)(CTX, NULL, 6, 24);
    memcpy(fake + 0x3602050, &SC.text_vb, sizeof SC.text_vb);

    bs_gui_stats before, after;
    SC.threads = true;
    probe_ok = reset_applied = dead_binds = 0;
    gui_frame(false, a);
    CHECK(probe_ok == 3 && reset_applied == 1 && !dead_binds);
    const gprog *end_program = FIELD(gprog *, 0x70);
    uint8_t end_blend[36];
    memcpy(end_blend, gS + 0x0c, sizeof end_blend);
    void *table_before[92];
    memcpy(table_before, gtable, sizeof table_before);

    for (int frame = 0; frame < 2; frame++) {   /* cold, then cached */
        bs_gui_batch_get_stats(&before);
        probe_ok = reset_applied = 0;
        const unsigned chunks = vbup_chunks;
        gui_frame(true, b);
        bs_gui_batch_get_stats(&after);
        compare(name, a, b);
        CHECK(probe_ok == 3 && reset_applied == 1 && !dead_binds);
        CHECK(!memcmp(table_before, gtable, sizeof table_before));
        CHECK(FIELD(gprog *, 0x70) == end_program && !memcmp(end_blend, gS + 0x0c, 36));
        GLint current = -1;
        glGetIntegerv(GL_CURRENT_PROGRAM, &current);
        CHECK(end_program && (GLuint)current == end_program->name);
        /* Shared text uploads are deferred; only the other stride-24 buffer
         * reaches the engine. */
        CHECK(vbup_chunks - chunks == PLATES);
        CHECK(after.draws_in - before.draws_in == SC.draws);
        CHECK(after.unsupported - before.unsupported == SC.expect_unsupported);
        CHECK(after.dropped_scissor - before.dropped_scissor == SC.expect_dropped);
        CHECK(after.partial_scissor - before.partial_scissor == SC.expect_partial);
        CHECK(after.deferred_uploads - before.deferred_uploads == PLATES + 2);
        CHECK(after.stale_uploads > before.stale_uploads);
        CHECK(after.unknown_progs - before.unknown_progs == (frame ? 0u : 1u));
        CHECK(after.gl_errors == 0 && after.frames - before.frames == 1);
        CHECK((after.draws_out - before.draws_out) * 5 < SC.draws);
        printf("gui_batch %s: draws_in=%u draws_out=%llu batches=%llu\n", name, SC.draws,
               (unsigned long long)(after.draws_out - before.draws_out),
               (unsigned long long)(after.batches - before.batches));
    }
    CHECK(glGetError() == GL_NO_ERROR);

    bs_gui_batch_test_setup(fake, engine_bind_tex, (uintptr_t)engine_reset,
                            (uintptr_t)engine_reset + 128, BS_GUI_RECORD_ONLY);
    if (!game)
        for (int k = 0; k < 4; k++) {
            /* test_setup restores the game's hashes. */
            GLuint ids[2];
            GLsizei n = 0;
            glGetAttachedShaders(SC.prog[k].name, 2, &n, ids);
            uint64_t h[2] = { 0, 0 };
            for (int i = 0; i < n; i++) {
                GLint type = 0;
                glGetShaderiv(ids[i], GL_SHADER_TYPE, &type);
                glGetShaderSource(ids[i], sizeof src[0], NULL, src[0]);
                h[type == GL_FRAGMENT_SHADER] = bs_gui_batch_body_hash(src[0]);
            }
            bs_gui_batch_test_hashes(k, h[0], h[1]);
        }
    bs_gui_batch_get_stats(&before);
    const unsigned chunks = vbup_chunks;
    gui_frame(true, b);
    bs_gui_batch_get_stats(&after);
    compare("record only", a, b);
    CHECK(after.draws_out - before.draws_out == SC.draws);
    CHECK(after.would_batch - before.would_batch ==
          SC.draws - SC.expect_unsupported - SC.expect_dropped - SC.expect_partial);
    CHECK(after.deferred_uploads == before.deferred_uploads);
    CHECK(vbup_chunks - chunks == 2 * PLATES + 2);
    CHECK(!memcmp(table_before, gtable, sizeof table_before));
    CHECK(glGetError() == GL_NO_ERROR);
    bs_gui_batch_print_stats("test");

    T(bs_gui_vbdel_fn, 0xaf0)(SC.text_vb);
    T(bs_gui_vbdel_fn, 0xaf0)(SC.dyn_vb);
}

static void test_gui_batch(void) {
    GLuint tex, fbo;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, GUI_W, GUI_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffersEXT(1, &fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D,
                              tex, 0);
    CHECK(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT);
    glViewport(0, 0, GUI_W, GUI_H);
    CHECK(!bs_gui_batch_is_active());

    gui_setup();
    uint8_t *a = malloc(GUI_W * GUI_H * 4), *b = malloc(GUI_W * GUI_H * 4);
    gui_variant("own shaders", NULL, a, b);
    game_bodies game;
    if (load_game(&game)) {
        gui_variant("game shaders", &game, a, b);
        gui_variant_cases(&game, a, b);
    } else printf("gui_batch: Stellaris gfx/FX not found, game shader bodies not checked\n");
    bs_gui_batch_test_setup(fake, engine_bind_tex, 0, 0, BS_GUI_OFF);
    bs_gl_vbup_config(NULL, false, false, false);
    free(a);
    free(b);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, 0);
    glDeleteFramebuffersEXT(1, &fbo);
    glDeleteTextures(1, &tex);
}

/* ---- W4 and the hooked prologues ----------------------------------------- */

static int attr_value;
static int engine_attr(int attr, int value) { attr_value = value; return attr; }

/* The first four instructions of +0x29ea964 (x5) and +0x29eaa34 (x7). */
#define PROLOGUE(name, reg)                                                     \
    int name(long, long, long, long, long, long, long, long);                   \
    __asm__(".text\n.p2align 2\n.globl _" #name "\n_" #name ":\n"               \
            "cbz " reg ", 1f\n"                                                 \
            "sub sp, sp, #0x50\n"                                               \
            "stp x22, x21, [sp, #0x10]\n"                                       \
            "stp x20, x19, [sp, #0x20]\n"                                       \
            "add sp, sp, #0x50\n"                                               \
            "mov w0, #1\n"                                                      \
            "ret\n"                                                             \
            "1: mov w0, #2\n"                                                   \
            "ret\n");
PROLOGUE(like_texup, "x5")
PROLOGUE(like_glyph, "x7")

typedef int (*eight_fn)(long, long, long, long, long, long, long, long);
static eight_fn prologue_orig[2];
static int through0(long a, long b, long c, long d, long e, long f, long g, long h) {
    return 10 + prologue_orig[0](a, b, c, d, e, f, g, h);
}
static int through1(long a, long b, long c, long d, long e, long f, long g, long h) {
    return 10 + prologue_orig[1](a, b, c, d, e, f, g, h);
}

static void test_small(void) {
    bs_gl_sdl_attr_orig = engine_attr;
    CHECK(bs_gl_sdl_attr(13, 1) == 13 && attr_value == 0);
    CHECK(bs_gl_sdl_attr(14, 2) == 14 && attr_value == 0);
    CHECK(bs_gl_sdl_attr(6, 32) == 6 && attr_value == 32);

    static bs_hook h[2];
    CHECK(bs_hook_install_entry(&h[0], (void *)like_texup, (void *)through0,
                                (void **)&prologue_orig[0], 0) == BS_HOOK_OK);
    CHECK(bs_hook_install_entry(&h[1], (void *)like_glyph, (void *)through1,
                                (void **)&prologue_orig[1], 0) == BS_HOOK_OK);
    eight_fn volatile t = like_texup, g = like_glyph;
    CHECK(t(0, 0, 0, 0, 0, 1, 0, 0) == 11 && t(0, 0, 0, 0, 0, 0, 0, 0) == 12);
    CHECK(g(0, 0, 0, 0, 0, 0, 0, 1) == 11 && g(0, 0, 0, 0, 0, 0, 0, 0) == 12);
    printf("cbz prologue relocation: ok\n");
}

/* ---- per-type particle thinning ------------------------------------------ */

#define SPARKS 400
static uintptr_t fx_emitter[6 + SPARKS][16], corona_list[6], spark_list[SPARKS];
static uint8_t fx_entries[2 * 0x20];
static int fx_appends;
static void fx_append(const void *r, int n) { (void)r; (void)n; fx_appends++; }
static void fx_flush(void *c, void *a, void *b) { (void)c; (void)a; (void)b; }

/* Queue both types as the engine does each frame, sanitize, and mark which
 * sparks are left. Returns the number of dead emitters dropped. */
static uint32_t fx_frame(const uint8_t *base, int32_t sparks, int *coronas,
                         bool kept[SPARKS], int *n_kept) {
    for (int i = 0; i < 6; i++) corona_list[i] = (uintptr_t)fx_emitter[i];
    for (int i = 0; i < sparks; i++) spark_list[i] = (uintptr_t)fx_emitter[6 + i];
    const int32_t six = 6;
    memcpy(fx_entries + 0x1c, &six, 4);
    memcpy(fx_entries + 0x20 + 0x1c, &sparks, 4);
    const uint32_t dead = bs_emitter_sanitize(base, 0);
    int32_t a, b;
    memcpy(&a, fx_entries + 0x1c, 4);
    memcpy(&b, fx_entries + 0x20 + 0x1c, 4);
    *coronas = a;
    *n_kept = b;
    memset(kept, 0, SPARKS * sizeof *kept);
    for (int i = 0; i < b; i++)
        kept[(spark_list[i] - (uintptr_t)fx_emitter[6]) / sizeof fx_emitter[0]] = true;
    return dead;
}

/* A pointer queued twice for a type is drawn once; two types may share it, and
 * the dead ones count as dropped, not as repeats. */
static void test_emitter_dedup(void) {
    uint8_t *base = calloc(1, 0x35c7000);
    CHECK(base != NULL);
    static uintptr_t emitter[3][16], twice[7], shared[2];
    static uint8_t entries[2 * 0x20];
    static int16_t index[2] = { 0, 1 };
    for (int i = 0; i < 2; i++) emitter[i][0] = (uintptr_t)base + 0x356aa68;
    emitter[2][0] = 0x1234;                     /* freed */
    const uintptr_t a = (uintptr_t)emitter[0], b = (uintptr_t)emitter[1],
                    dead = (uintptr_t)emitter[2];
    memcpy(twice, (uintptr_t[]){ a, b, dead, a, b, dead, a }, sizeof twice);
    shared[0] = shared[1] = a;
    const uintptr_t lists[2] = { (uintptr_t)twice, (uintptr_t)shared },
                    at = (uintptr_t)index, all = (uintptr_t)entries;
    const int32_t n[2] = { 7, 2 }, two = 2;
    for (int i = 0; i < 2; i++) {
        memcpy(entries + 0x20 * i + 0x10, &lists[i], 8);
        memcpy(entries + 0x20 * i + 0x1c, &n[i], 4);
    }
    memcpy(base + 0x35c6b70 + 8, &at, 8);
    memcpy(base + 0x35c6b70 + 0x14, &two, 4);
    memcpy(base + 0x35c6ac8 + 8, &all, 8);

    bs_emitter_frames before, after;
    bs_emitter_get_frames(&before);
    CHECK(bs_emitter_listed(base, 0) == 9);
    CHECK(bs_emitter_sanitize(base, 0) == 2);
    bs_emitter_get_frames(&after);
    CHECK(after.deduped - before.deduped == 4);
    CHECK(bs_emitter_listed(base, 0) == 3);
    CHECK(twice[0] == a && twice[1] == b && shared[0] == a);
    CHECK(bs_emitter_sanitize(base, 0) == 0);   /* 4 more queues draw it */
    bs_emitter_get_frames(&before);
    CHECK(before.deduped == after.deduped);
    free(base);
}

static void test_particle_thinning(void) {
    uint8_t *base = calloc(1, 0x35c7000);
    CHECK(base != NULL);
    static int16_t index[2] = { 0, 1 };
    for (int i = 0; i < 6 + SPARKS; i++) fx_emitter[i][0] = (uintptr_t)base + 0x356aa68;
    fx_emitter[1][0] = 0x1234;                  /* a corona freed and reused */
    fx_emitter[4][0x70 / 8] = 0x293874;         /* one with a garbage instance */
    fx_emitter[6 + 7][0] = 0x1234;              /* and a dead spark */
    const uintptr_t a = (uintptr_t)corona_list, b = (uintptr_t)spark_list,
                    entries = (uintptr_t)fx_entries, at = (uintptr_t)index;
    memcpy(fx_entries + 0x10, &a, 8);
    memcpy(fx_entries + 0x20 + 0x10, &b, 8);
    const int32_t two = 2;
    memcpy(base + 0x35c6b70 + 8, &at, 8);
    memcpy(base + 0x35c6b70 + 0x14, &two, 4);
    memcpy(base + 0x35c6ac8 + 8, &entries, 8);

    bs_fx_config(base, 120, 0, false);
    int coronas, n200, n400, n;
    bool k200[SPARKS], k400[SPARKS], now[SPARKS];
    CHECK(fx_frame(base, 200, &coronas, k200, &n200) == 3);
    CHECK(coronas == 4 && corona_list[0] == (uintptr_t)fx_emitter[0] &&
          corona_list[1] == (uintptr_t)fx_emitter[2] &&
          corona_list[2] == (uintptr_t)fx_emitter[3] &&
          corona_list[3] == (uintptr_t)fx_emitter[5]);
    CHECK(n200 >= 3 && n200 <= 32 && !k200[7]);
    for (int f = 0; f < 3; f++) {
        fx_frame(base, 200, &coronas, now, &n);
        CHECK(coronas == 4 && n == n200 && !memcmp(now, k200, sizeof now));
    }
    fx_frame(base, SPARKS, &coronas, k400, &n400);
    CHECK(coronas == 4 && n400 >= 3 && n400 <= 32 && !k400[7]);
    for (int i = 0; i < 200; i++) CHECK(!k400[i] || k200[i]);     /* nested */
    fx_frame(base, SPARKS, &coronas, now, &n);
    CHECK(n == n400 && !memcmp(now, k400, sizeof now));

    bs_fx_stats st;
    bs_fx_get_stats(&st);
    CHECK(st.emitters_kept == 6u * 4 + 4u * (unsigned)n200 + 2u * (unsigned)n400);
    CHECK(st.emitters_kept + st.emitters_dropped == 6u * 4 + 4u * 199 + 2u * 399);

    /* A count hovering where the stride changes does not blink. */
    bs_fx_config(base, 120, 0, false);
    fx_frame(base, 290, &coronas, k200, &n200);                  /* 289 live */
    for (int f = 0; f < 6; f++) {
        fx_frame(base, f & 1 ? 290 : 288, &coronas, now, &n);
        for (int i = 0; i < 286; i++) CHECK(now[i] == k200[i]);
    }
    fx_frame(base, 9, &coronas, now, &n);
    CHECK(n == 8);                              /* small again: whole */

    /* Once the queue is thinned, the batch count no longer cuts appends. */
    static uint8_t bucket[0x18];
    const int32_t bytes = 64, one = 1;
    const uintptr_t buckets = (uintptr_t)bucket;
    memcpy(bucket + 8, &bytes, 4);
    memcpy(base + 0x35c6c20, &buckets, 8);
    memcpy(base + 0x35c6c2c, &one, 4);
    bs_gl_append_orig = fx_append;
    bs_gl_flush_orig = fx_flush;
    bs_fx_config(base, 1, 0, false);
    bs_fx_frame(10);
    bs_particle_flush(NULL, NULL, NULL);
    bs_particle_append(NULL, 1);
    CHECK(fx_appends == 0);                     /* no guard: the old cutoff */
    fx_frame(base, 9, &coronas, now, &n);
    bs_particle_append(NULL, 1);
    CHECK(fx_appends == 1);
    bs_fx_config(NULL, 0, 0, false);
    free(base);
    printf("particle thinning: kept 4/4 coronas, %d/199 and %d/399 sparks\n", n200, n400);
}

int main(void) {
    test_small();
    test_emitter_dedup();
    test_particle_thinning();
    const CGLPixelFormatAttribute attrs[] = { kCGLPFAAccelerated, kCGLPFAColorSize,
                                              (CGLPixelFormatAttribute)24,
                                              (CGLPixelFormatAttribute)0 };
    CGLPixelFormatObj format = NULL;
    CGLContextObj context = NULL;
    GLint n = 0;
    if (CGLChoosePixelFormat(attrs, &format, &n) || !format ||
        CGLCreateContext(format, NULL, &context) || CGLSetCurrentContext(context)) {
        printf("test_gl: no GL context\n");
        return 1;
    }
    printf("GL %s, %s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER));
    test_profiler();
    test_intervals();
    test_tex_rotate();
    test_glyph();
    test_gui_batch();
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(context);
    CGLDestroyPixelFormat(format);
    if (failures) {
        printf("test_gl: %d FAILURES\n", failures);
        return 1;
    }
    printf("test_gl: all passed\n");
    return 0;
}
