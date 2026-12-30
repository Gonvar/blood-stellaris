/* Phase 9A tests on a real offscreen GL 2.1 Metal context. */
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "arm64_hook.h"
#include "gl_opt.h"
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

int main(void) {
    test_small();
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
