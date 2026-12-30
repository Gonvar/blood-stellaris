/* B3: the shader rewrite, and an end-to-end instanced draw on a real OpenGL
 * 2.1 (legacy profile) context, rendered off screen and read back. */
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mesh_inst.h"

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; \
    printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

#define MATRIX \
    "#define WorldMatrix mat4(UNIFORM1[0], UNIFORM1[1], UNIFORM1[2], UNIFORM1[3])\n"

/* The shape gfx_glsl_builder emits: #version 120, vec4 arrays per constant
 * buffer and a define per member, repeated per buffer layout. */
#define HEAD \
    "#version 120\n#define PDX_OPENGL 1\n#define float4x4 mat4\n" \
    "uniform vec4 UNIFORM0[4];\nuniform vec4 UNIFORM1[28];\n" \
    "#define ViewProjectionMatrix mat4(UNIFORM0[0], UNIFORM0[1], UNIFORM0[2], UNIFORM0[3])\n" \
    MATRIX \
    "#define Erosion UNIFORM1[4]\n" \
    "vec4 CamLightDir(int nIndex) { return UNIFORM1[8 + nIndex]; }\n" \
    "// uniform vec4 UNIFORM1[10];\n" \
    MATRIX \
    "#define Erosion UNIFORM1[4]\n" \
    "// uniform vec4 UNIFORM1[9];\n" \
    MATRIX

static const char VS[] = HEAD
    "attribute vec3 in_POSITION;\nattribute vec2 in_TEXCOORD0;\nvarying vec2 v_uv;\n"
    "// WorldMatrix in a comment\n"
    "void main() {\n"
    "    v_uv = in_TEXCOORD0;\n"
    "    vec4 p = WorldMatrix * vec4( in_POSITION, 1.0 );\n"
    "    gl_Position = ViewProjectionMatrix * p;\n}\n";
static const char FS[] = HEAD
    "uniform sampler2D Diffuse;\nvarying vec2 v_uv;\n"
    "void main() { gl_FragColor = texture2D( Diffuse, v_uv ) + Erosion; }\n";
/* A pixel shader that needs the matrix (like the extra-dimensional ships). */
static const char FS_WORLD[] = HEAD
    "void main() { gl_FragColor = WorldMatrix * vec4( 0.0, 0.0, 0.0, 1.0 ); }\n";

static void test_rewrite(void) {
    char out[4096];
    bs_inst_layout l;
    CHECK(bs_inst_rewrite(VS, FS, out, sizeof out, &l));
    CHECK(!strcmp(l.array, "UNIFORM1") && l.column[0] == 0 && l.column[3] == 3);
    CHECK(strstr(out, "attribute vec4 bs_inst_m3;\n#define WorldMatrix mat4(bs_inst_m0, "
                      "bs_inst_m1, bs_inst_m2, bs_inst_m3)\n#define Erosion"));
    int defines = 0;
    for (const char *p = out; (p = strstr(p, "#define WorldMatrix mat4(bs_inst_m0")); p++)
        defines++;
    CHECK(defines == 3);
    CHECK(!bs_inst_rewrite(HEAD "#define WorldMatrix mat4(A[0], A[1], A[2], A[3])\n"
                           "void main() { WorldMatrix; }\n", FS, out, sizeof out, &l));
    /* the matrix reached through its array instead */
    CHECK(!bs_inst_rewrite(VS, HEAD "void main() { gl_FragColor = UNIFORM1[3]; }\n", out,
                           sizeof out, &l));
    CHECK(!strstr(out, "#define WorldMatrix mat4(UNIFORM1"));
    CHECK(strstr(out, "gl_Position = ViewProjectionMatrix * p;"));
    CHECK(!bs_inst_rewrite(VS, FS_WORLD, out, sizeof out, &l));
    CHECK(!bs_inst_rewrite(VS, FS, out, 64, &l));
    CHECK(!bs_inst_rewrite("#version 120\nvoid main() {}\n", FS, out, sizeof out, &l));
    CHECK(!bs_inst_rewrite("#define WorldMatrix mat4(A[0], B[1], A[2], A[3])\n"
                           "void main() { WorldMatrix; }\n", FS, out, sizeof out, &l));
    CHECK(!bs_inst_rewrite("#define WorldMatrix mat4(A[0], A[1])\n"
                           "void main() { WorldMatrix; }\n", FS, out, sizeof out, &l));
    /* defined but never used by the vertex shader */
    CHECK(!bs_inst_rewrite(HEAD "void main() {}\n", FS, out, sizeof out, &l));
}

static GLuint shader(GLenum type, const char *src) {
    const GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    CHECK(ok);
    return s;
}

static GLuint program(const char *vs, const char *fs) {
    const GLuint p = glCreateProgram(), v = shader(GL_VERTEX_SHADER, vs),
                 f = shader(GL_FRAGMENT_SHADER, fs);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "in_POSITION");
    glBindAttribLocation(p, 7, "in_TEXCOORD0");
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    CHECK(ok);
    /* Flagged for deletion shaders stay attached and readable. */
    glDeleteShader(v);
    glDeleteShader(f);
    return p;
}

#define SIZE 64
#define SHIPS 5
static bs_mesh_rec ships[SHIPS];

static int lit(float x, float y) {
    unsigned char c[4];
    glReadPixels((int)((x + 1) * SIZE / 2), (int)((y + 1) * SIZE / 2), 1, 1, GL_RGBA,
                 GL_UNSIGNED_BYTE, c);
    return c[1] > 200;
}

static void upload(GLuint p, const float *world) {
    static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    glUseProgram(p);
    glUniform4fv(glGetUniformLocation(p, "UNIFORM0[0]"), 4, identity);
    glUniform4fv(glGetUniformLocation(p, "UNIFORM1[0]"), 4, world);
    glUniform1i(glGetUniformLocation(p, "Diffuse"), 3);
}

/* One engine draw of the representative plus the hook's work. */
static bool draw_group(GLuint p, const float *world, int draws) {
    upload(p, world);
    bs_inst_begin(ships, SHIPS);
    for (int i = 0; i < draws; i++) {
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
        bs_inst_after_draw(GL_TRIANGLES, 6, 0);
    }
    return bs_inst_end();
}

static void test_gl(void) {
    const CGLPixelFormatAttribute attrs[] = {
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_Legacy,
        kCGLPFAColorSize, (CGLPixelFormatAttribute)32, (CGLPixelFormatAttribute)0 };
    CGLPixelFormatObj format = NULL;
    CGLContextObj ctx = NULL;
    GLint count = 0;
    CHECK(!CGLChoosePixelFormat(attrs, &format, &count) && format);
    CHECK(format && !CGLCreateContext(format, NULL, &ctx) && ctx);
    if (!ctx) return;
    CGLSetCurrentContext(ctx);
    printf("test_inst: GL %s, GLSL %s\n", glGetString(GL_VERSION),
           glGetString(GL_SHADING_LANGUAGE_VERSION));

    GLuint fbo, color, vb, ib, tex;
    glGenFramebuffersEXT(1, &fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glGenRenderbuffersEXT(1, &color);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, color);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_RGBA8, SIZE, SIZE);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                                 GL_RENDERBUFFER_EXT, color);
    CHECK(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT);
    glViewport(0, 0, SIZE, SIZE);

    static const float quad[] = { -0.1f, -0.1f, 0, 0.5f, 0.5f,  0.1f, -0.1f, 0, 0.5f, 0.5f,
                                  0.1f, 0.1f, 0, 0.5f, 0.5f,  -0.1f, 0.1f, 0, 0.5f, 0.5f };
    static const unsigned short index[] = { 0, 1, 2, 0, 2, 3 };
    glGenBuffers(1, &vb);
    glBindBuffer(GL_ARRAY_BUFFER, vb);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glGenBuffers(1, &ib);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof index, index, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, 0, 20, NULL);
    glVertexAttribPointer(7, 2, GL_FLOAT, 0, 20, (const void *)12);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(7);

    static const unsigned char green[4] = { 0, 255, 0, 255 };
    glActiveTexture(GL_TEXTURE3);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, green);

    static const float at[SHIPS][2] = {
        { -0.6f, -0.6f }, { 0.6f, -0.6f }, { 0.0f, 0.0f }, { -0.6f, 0.6f }, { 0.6f, 0.6f } };
    for (int i = 0; i < SHIPS; i++) {
        ships[i].m[0] = ships[i].m[5] = ships[i].m[10] = ships[i].m[15] = 1;
        ships[i].m[12] = at[i][0];
        ships[i].m[13] = at[i][1];
    }
    while (glGetError() != GL_NO_ERROR) {}
    bs_inst_reset();

    const GLuint ship = program(VS, FS);
    glClear(GL_COLOR_BUFFER_BIT);
    CHECK(draw_group(ship, ships[0].m, 2));         /* two sub-meshes */
    for (int i = 0; i < SHIPS; i++) CHECK(lit(at[i][0], at[i][1]));
    CHECK(!lit(0.0f, 0.6f) && !lit(-0.6f, 0.0f));
    bs_inst_stats s;
    bs_inst_get_stats(&s);
    CHECK(s.progs_ok == 1 && !s.progs_fallback && s.calls == 2 && s.recs == 2 * (SHIPS - 1) &&
          !s.gl_errors && !s.mismatches);
    GLint v = 0;                                    /* state restored */
    glGetIntegerv(GL_CURRENT_PROGRAM, &v);
    CHECK((GLuint)v == ship);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &v);
    CHECK((GLuint)v == vb);
    for (GLuint a = 1; a < 16; a++) {
        GLint on = 0, divisor = 0;
        glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &on);
        glGetVertexAttribiv(a, GL_VERTEX_ATTRIB_ARRAY_DIVISOR_ARB, &divisor);
        CHECK(on == (a == 7) && !divisor);
    }
    CHECK(glGetError() == GL_NO_ERROR);

    /* Changed uniforms reach the clone: the texture moves to another unit. */
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glClear(GL_COLOR_BUFFER_BIT);
    CHECK(draw_group(ship, ships[0].m, 1) && lit(at[4][0], at[4][1]));

    /* The array does not hold the representative's matrix: stock draws. */
    glClear(GL_COLOR_BUFFER_BIT);
    CHECK(!draw_group(ship, ships[1].m, 1));
    CHECK(!lit(at[4][0], at[4][1]));
    bs_inst_get_stats(&s);
    CHECK(s.mismatches == 1);

    const GLuint other = program(VS, FS_WORLD);
    CHECK(!draw_group(other, ships[0].m, 1));
    CHECK(!draw_group(other, ships[0].m, 1));       /* cached */
    bs_inst_get_stats(&s);
    CHECK(s.progs_ok == 1 && s.progs_fallback == 1 && !s.gl_errors);

    CHECK(!bs_inst_end());                          /* no draw: not instanced */
    CHECK(glGetError() == GL_NO_ERROR);
    printf("test_inst: instanced_calls=%llu recs=%llu gl_errors=%llu\n",
           (unsigned long long)s.calls, (unsigned long long)s.recs,
           (unsigned long long)s.gl_errors);
    bs_inst_reset();
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(ctx);
    CGLDestroyPixelFormat(format);
}

static char *slurp(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    static const size_t cap = 256 * 1024;
    char *s = calloc(1, cap);
    const size_t n = fread(s, 1, cap - 1, f);
    fclose(f);
    CHECK(n > 0 && n < cap - 1);
    return s;
}

#define BIG 128
/* Column-major, turned about z and x so a transposed upload would show. */
static void pose(float m[16], float x, float y, float turn) {
    const float c = cosf(turn), s = sinf(turn);
    const float v[16] = { c, s, 0, 0,  -s * 0.8f, c * 0.8f, 0.6f, 0,
                          s * 0.6f, -c * 0.6f, 0.8f, 0,  x, y, 0, 1 };
    memcpy(m, v, sizeof v);
}

/* The programs that drew the ships in a live battle, if they have been dumped
 * (BS_DUMP_SHADERS=/tmp/bs_shaders): the instanced draw must give the picture
 * that one stock draw per ship gives. */
static void test_real_shaders(void) {
    static const int progs[] = { 322, 382, 634 };
    static const char *const attribs[] = { "in_POSITION", "in_TEXCOORD0", "in_TEXCOORD1",
                                           "in_TEXCOORD2", "in_TEXCOORD3" };
    if (access("/tmp/bs_shaders/prog322.vert", R_OK)) {
        printf("test_inst: no /tmp/bs_shaders, real ship shaders not tested\n");
        return;
    }
    const CGLPixelFormatAttribute attrs[] = {
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_Legacy,
        kCGLPFAColorSize, (CGLPixelFormatAttribute)32, (CGLPixelFormatAttribute)0 };
    CGLPixelFormatObj format = NULL;
    CGLContextObj ctx = NULL;
    GLint count = 0;
    CHECK(!CGLChoosePixelFormat(attrs, &format, &count) && format);
    CHECK(format && !CGLCreateContext(format, NULL, &ctx) && ctx);
    if (!ctx) return;
    CGLSetCurrentContext(ctx);

    GLuint fbo, color, vb, ib;
    glGenFramebuffersEXT(1, &fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glGenRenderbuffersEXT(1, &color);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, color);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_RGBA8, BIG, BIG);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                                 GL_RENDERBUFFER_EXT, color);
    glViewport(0, 0, BIG, BIG);
    static const float quad[] = { -0.15f, -0.15f, 0,  0.15f, -0.15f, 0,
                                  0.15f, 0.15f, 0,  -0.15f, 0.15f, 0 };
    static const unsigned short index[] = { 0, 1, 2, 0, 2, 3 };
    glGenBuffers(1, &vb);
    glBindBuffer(GL_ARRAY_BUFFER, vb);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glGenBuffers(1, &ib);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof index, index, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, 0, 12, NULL);
    glEnableVertexAttribArray(0);
    glVertexAttrib3f(1, 0, 0, 1);               /* normal */
    glVertexAttrib4f(2, 1, 0, 0, 1);            /* tangent */
    glVertexAttrib2f(3, 0.5f, 0.5f);            /* uv */

    static const float at[SHIPS][2] = {
        { -0.6f, -0.6f }, { 0.6f, -0.6f }, { 0.0f, 0.0f }, { -0.6f, 0.6f }, { 0.6f, 0.6f } };
    static bs_mesh_rec fleet[SHIPS];
    for (int i = 0; i < SHIPS; i++) pose(fleet[i].m, at[i][0], at[i][1], 0.3f * (float)i);
    static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    bs_inst_reset();

    for (size_t k = 0; k < sizeof progs / sizeof *progs; k++) {
        char path[64];
        snprintf(path, sizeof path, "/tmp/bs_shaders/prog%d.vert", progs[k]);
        char *vs = slurp(path);
        snprintf(path, sizeof path, "/tmp/bs_shaders/prog%d.frag", progs[k]);
        char *fs = slurp(path);
        CHECK(vs && fs);
        if (!vs || !fs) { free(vs); free(fs); continue; }

        /* The rewritten source on its own, with every location we care about. */
        const size_t cap = 2 * strlen(vs);
        char *out = malloc(cap);
        bs_inst_layout l;
        CHECK(bs_inst_rewrite(vs, fs, out, cap, &l));
        CHECK(!strcmp(l.array, "UNIFORM1") && l.column[0] == 0 && l.column[3] == 3);
        const GLuint v = shader(GL_VERTEX_SHADER, out), f = shader(GL_FRAGMENT_SHADER, fs);
        const GLuint clone = glCreateProgram();
        glAttachShader(clone, v);
        glAttachShader(clone, f);
        for (GLuint a = 0; a < 5; a++) glBindAttribLocation(clone, a, attribs[a]);
        for (int c = 0; c < 4; c++) {
            char name[16];
            snprintf(name, sizeof name, "bs_inst_m%d", c);
            glBindAttribLocation(clone, (GLuint)(12 + c), name);
        }
        glLinkProgram(clone);
        GLint ok = 0;
        glGetProgramiv(clone, GL_LINK_STATUS, &ok);
        CHECK(ok);
        for (GLuint a = 0; a < 4; a++) CHECK(glGetAttribLocation(clone, attribs[a]) == (GLint)a);
        for (int c = 0; c < 4; c++) {
            char name[16];
            snprintf(name, sizeof name, "bs_inst_m%d", c);
            CHECK(glGetAttribLocation(clone, name) == 12 + c);
        }
        glDeleteProgram(clone);

        /* The stock program, then the module's own clone of it. */
        const GLuint stock = glCreateProgram();
        glAttachShader(stock, shader(GL_VERTEX_SHADER, vs));
        glAttachShader(stock, shader(GL_FRAGMENT_SHADER, fs));
        for (GLuint a = 0; a < 5; a++) glBindAttribLocation(stock, a, attribs[a]);
        glLinkProgram(stock);
        glGetProgramiv(stock, GL_LINK_STATUS, &ok);
        CHECK(ok);
        glUseProgram(stock);
        glUniform4fv(glGetUniformLocation(stock, "UNIFORM0[0]"), 4, identity);
        const GLint world = glGetUniformLocation(stock, "UNIFORM1[0]");
        CHECK(world >= 0);
        /* One unit per sampler, as the game has: a 2D and a cube sampler on
         * the same unit make every draw invalid. */
        for (int t = 0; t < 16; t++) {
            char name[8];
            snprintf(name, sizeof name, "tex%d", t);
            const GLint at_unit = glGetUniformLocation(stock, name);
            if (at_unit >= 0) glUniform1i(at_unit, t);
        }
        while (glGetError() != GL_NO_ERROR) {}

        static unsigned char one[BIG * BIG * 4], inst[BIG * BIG * 4];
        glClearColor(1, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        for (int i = 0; i < SHIPS; i++) {
            glUniform4fv(world, 4, fleet[i].m);
            glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
        }
        glReadPixels(0, 0, BIG, BIG, GL_RGBA, GL_UNSIGNED_BYTE, one);
        glClear(GL_COLOR_BUFFER_BIT);
        glUniform4fv(world, 4, fleet[0].m);
        bs_inst_begin(fleet, SHIPS);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
        bs_inst_after_draw(GL_TRIANGLES, 6, 0);
        CHECK(bs_inst_end());
        glReadPixels(0, 0, BIG, BIG, GL_RGBA, GL_UNSIGNED_BYTE, inst);
        int drawn = 0, differ = 0;
        for (int i = 0; i < BIG * BIG * 4; i += 4) {
            drawn += !(one[i] == 255 && one[i + 1] == 0 && one[i + 2] == 255);
            for (int c = 0; c < 4; c++)
                if (abs(one[i + c] - inst[i + c]) > 1) { differ++; break; }
        }
        CHECK(drawn > 500 && differ == 0);
        CHECK(glGetError() == GL_NO_ERROR);
        printf("test_inst: prog%d clone links, bs_inst_m0..m3 bound, pixels drawn=%d "
               "differing=%d\n", progs[k], drawn, differ);
        free(out);
        free(vs);
        free(fs);
    }
    bs_inst_stats s;
    bs_inst_get_stats(&s);
    CHECK(s.progs_ok == 3 && !s.progs_fallback && !s.gl_errors && !s.mismatches &&
          s.calls == 3);
    bs_inst_reset();
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(ctx);
    CGLDestroyPixelFormat(format);
}

/* The shape of VertexPdxMeshStandardSkinned: a bone palette in UNIFORM2, blend
 * attributes, WorldMatrix applied after skinning and its [3][3] read back. */
static const char VS_SKIN[] = HEAD
    "uniform vec4 UNIFORM2[200];\n"
    "mat4 bone(int n) { return mat4(UNIFORM2[4 * n], UNIFORM2[1 + 4 * n], "
    "UNIFORM2[2 + 4 * n], UNIFORM2[3 + 4 * n]); }\n"
    "attribute vec3 in_POSITION;\nattribute vec4 in_BLENDINDICES;\n"
    "attribute vec3 in_BLENDWEIGHT;\nvarying vec2 v_uv;\n"
    "void main() {\n"
    "    vec4 w = vec4( in_BLENDWEIGHT, 1.0 - in_BLENDWEIGHT.x - in_BLENDWEIGHT.y"
    " - in_BLENDWEIGHT.z );\n"
    "    vec4 p = vec4( 0.0 );\n"
    "    for( int i = 0; i < 4; ++i )\n"
    "        p += bone( int( in_BLENDINDICES[i] ) ) * vec4( in_POSITION, 1.0 ) * w[i];\n"
    "    vec4 world = WorldMatrix * p;\n"
    "    v_uv = vec2( 0.5 ) + 0.0 * (world / WorldMatrix[3][3]).xy;\n"
    "    gl_Position = ViewProjectionMatrix * world;\n}\n";

/* The program that has the instance attributes. */
static GLuint find_clone(void) {
    for (GLuint p = 1; p < 512; p++)
        if (glIsProgram(p) && glGetAttribLocation(p, "bs_inst_m0") >= 0) return p;
    return 0;
}

static void test_skinned(void) {
    const CGLPixelFormatAttribute attrs[] = {
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_Legacy,
        kCGLPFAColorSize, (CGLPixelFormatAttribute)32, (CGLPixelFormatAttribute)0 };
    CGLPixelFormatObj format = NULL;
    CGLContextObj ctx = NULL;
    GLint count = 0;
    CHECK(!CGLChoosePixelFormat(attrs, &format, &count) && format);
    CHECK(format && !CGLCreateContext(format, NULL, &ctx) && ctx);
    if (!ctx) return;
    CGLSetCurrentContext(ctx);

    GLuint fbo, color, vb, ib, tex;
    glGenFramebuffersEXT(1, &fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glGenRenderbuffersEXT(1, &color);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, color);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_RGBA8, BIG, BIG);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT,
                                 GL_RENDERBUFFER_EXT, color);
    glViewport(0, 0, BIG, BIG);

    /* Four small quads, each moved by its own bone: the last four of 50, so a
     * truncated palette loses them. position, indices, weights */
    static float v[16][10];
    static unsigned short index[24];
    static const float corner[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
    for (int q = 0; q < 4; q++) {
        for (int k = 0; k < 4; k++) {
            float *p = v[4 * q + k];
            p[0] = 0.04f * corner[k][0];
            p[1] = 0.04f * corner[k][1];
            p[3] = (float)(46 + q);
            p[7] = 1.0f;
        }
        static const int tri[] = { 0, 1, 2, 0, 2, 3 };
        for (int k = 0; k < 6; k++) index[6 * q + k] = (unsigned short)(4 * q + tri[k]);
    }
    glGenBuffers(1, &vb);
    glBindBuffer(GL_ARRAY_BUFFER, vb);
    glBufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_STATIC_DRAW);
    glGenBuffers(1, &ib);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof index, index, GL_STATIC_DRAW);
    static const struct { const char *name; GLuint at; int size; size_t offset; } in[] = {
        { "in_POSITION", 0, 3, 0 }, { "in_BLENDINDICES", 5, 4, 12 },
        { "in_BLENDWEIGHT", 6, 3, 28 } };

    static const unsigned char green[4] = { 0, 255, 0, 255 };
    glActiveTexture(GL_TEXTURE3);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, green);

    static const char FS_SKIN[] = HEAD
        "uniform sampler2D Diffuse;\nvarying vec2 v_uv;\n"
        "void main() { gl_FragColor = texture2D( Diffuse, v_uv ); }\n";
    const GLuint ship = glCreateProgram();
    glAttachShader(ship, shader(GL_VERTEX_SHADER, VS_SKIN));
    glAttachShader(ship, shader(GL_FRAGMENT_SHADER, FS_SKIN));
    for (int i = 0; i < 3; i++) {
        glBindAttribLocation(ship, in[i].at, in[i].name);
        glVertexAttribPointer(in[i].at, in[i].size, GL_FLOAT, 0, sizeof v[0],
                              (const void *)in[i].offset);
        glEnableVertexAttribArray(in[i].at);
    }
    glLinkProgram(ship);
    GLint ok = 0;
    glGetProgramiv(ship, GL_LINK_STATUS, &ok);
    CHECK(ok);

    static const float at[SHIPS][2] = {
        { -0.6f, -0.6f }, { 0.6f, -0.6f }, { 0.0f, 0.0f }, { -0.6f, 0.6f }, { 0.6f, 0.6f } };
    static bs_mesh_rec fleet[SHIPS];
    for (int i = 0; i < SHIPS; i++) pose(fleet[i].m, at[i][0], at[i][1], 0.3f * (float)i);
    static float bones[200][4];
    while (glGetError() != GL_NO_ERROR) {}
    bs_inst_reset();

    /* Two animation frames: the second also checks that changes are copied. */
    for (int frame = 0; frame < 2; frame++) {
        for (int b = 0; b < 50; b++) {
            float m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
            const int q = b - 46;
            m[12] = 0.13f * corner[q & 3][0] * (frame ? 1.4f : 1.0f);
            m[13] = 0.13f * corner[q & 3][1];
            memcpy(bones[4 * b], m, sizeof m);
        }
        upload(ship, fleet[0].m);
        glUniform4fv(glGetUniformLocation(ship, "UNIFORM2[0]"), 200, bones[0]);

        static unsigned char one[BIG * BIG * 4], inst[BIG * BIG * 4];
        glClearColor(1, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        const GLint world = glGetUniformLocation(ship, "UNIFORM1[0]");
        for (int i = 0; i < SHIPS; i++) {
            glUniform4fv(world, 4, fleet[i].m);
            glDrawElements(GL_TRIANGLES, 24, GL_UNSIGNED_SHORT, NULL);
        }
        glReadPixels(0, 0, BIG, BIG, GL_RGBA, GL_UNSIGNED_BYTE, one);
        glClear(GL_COLOR_BUFFER_BIT);
        glUniform4fv(world, 4, fleet[0].m);
        bs_inst_begin(fleet, SHIPS);
        bs_inst_anim_group(false);
        glDrawElements(GL_TRIANGLES, 24, GL_UNSIGNED_SHORT, NULL);
        bs_inst_after_draw(GL_TRIANGLES, 24, 0);
        CHECK(bs_inst_end());
        glReadPixels(0, 0, BIG, BIG, GL_RGBA, GL_UNSIGNED_BYTE, inst);
        int drawn = 0, differ = 0;
        for (int i = 0; i < BIG * BIG * 4; i += 4) {
            drawn += !(one[i] == 255 && one[i + 1] == 0 && one[i + 2] == 255);
            differ += memcmp(one + i, inst + i, 4) != 0;
        }
        CHECK(drawn > 300 && differ == 0);

        const GLuint clone = find_clone();
        CHECK(clone && clone != ship);
        int copied = 0;
        for (int e = 0; clone && e < 200; e++) {
            char name[24];
            snprintf(name, sizeof name, "UNIFORM2[%d]", e);
            float got[4] = { 0 };
            const GLint where = glGetUniformLocation(clone, name);
            if (where >= 0) glGetUniformfv(clone, where, got);
            copied += where >= 0 && !memcmp(got, bones[e], sizeof got);
        }
        CHECK(copied == 200);
        CHECK(glGetError() == GL_NO_ERROR);
        printf("test_inst: skinned frame %d pixels drawn=%d differing=%d bone vec4s "
               "copied=%d/200\n", frame, drawn, differ, copied);
    }

    bs_inst_stats s;
    bs_inst_get_stats(&s);
    CHECK(s.progs_ok == 1 && s.anim_progs_ok == 1 && !s.anim_progs_fallback &&
          s.calls == 2 && s.anim_calls == 2 && s.anim_recs == 2 * (SHIPS - 1) &&
          !s.gl_errors && !s.mismatches);
    /* Rigid-only: a skinned program is left to stock draws. */
    upload(ship, fleet[0].m);
    bs_inst_begin(fleet, SHIPS);
    bs_inst_anim_group(true);
    bs_inst_after_draw(GL_TRIANGLES, 24, 0);
    CHECK(!bs_inst_end());
    bs_inst_get_stats(&s);
    CHECK(s.calls == 2 && glGetError() == GL_NO_ERROR);
    bs_inst_reset();
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(ctx);
    CGLDestroyPixelFormat(format);
}

/* ---- W2A: one blended bone matrix ------------------------------------------ */

/* The game's skinning code as dumped, and the little of its shader it needs. */
#define GAME_BLOCK(loop) \
    "\t\t\tfloat4 vSkinnedPosition = float4( 0, 0, 0, 0 );\n" \
    "\t\t\tfloat3 vSkinnedNormal = float3( 0, 0, 0 );\n" \
    "\t\t\tfloat3 vSkinnedTangent = float3( 0, 0, 0 );\n" \
    "\t\t\tfloat3 vSkinnedBitangent = float3( 0, 0, 0 );\n" \
    "\n" \
    "\t\t\tfloat4 vWeight = float4( v.vBoneWeight.xyz, 1.0f - v.vBoneWeight.x - " \
    "v.vBoneWeight.y - v.vBoneWeight.z );\n" \
    "\n" \
    loop
#define GAME_LOOP \
    "\t\t\tfor( int i = 0; i < PDXMESH_MAX_INFLUENCE; ++i )\n" \
    "\t\t    {\n" \
    "\t\t\t\tint nIndex = int( v.vBoneIndex[i] );\n" \
    "\t\t\t\tfloat4x4 mat = GetConstantBufferArrayEntry_matBones(nIndex);\n" \
    "\t\t\t\tvSkinnedPosition += mul( mat, vPosition ) * vWeight[i];\n" \
    "\n" \
    "\t\t\t\tfloat3 vNormal = mul( CastTo3x3(mat), v.vNormal );\n" \
    "\t\t\t\tfloat3 vTangent = mul( CastTo3x3(mat), v.vTangent.xyz );\n" \
    "\t\t\t\tfloat3 vBitangent = cross( vNormal, vTangent ) * v.vTangent.w;\n" \
    "\n" \
    "\t\t\t\tvSkinnedNormal += vNormal * vWeight[i];\n" \
    "\t\t\t\tvSkinnedTangent += vTangent * vWeight[i];\n" \
    "\t\t\t\tvSkinnedBitangent += vBitangent * vWeight[i];\n" \
    "\t\t\t}\n"
#define GAME_VS(influences, block) HEAD \
    "#define static\n#define float4 vec4\n#define float3 vec3\n" \
    "uniform vec4 UNIFORM2[200];\n" \
    "mat4 GetConstantBufferArrayEntry_matBones(int n) { return mat4(UNIFORM2[4 * n], " \
    "UNIFORM2[1 + 4 * n], UNIFORM2[2 + 4 * n], UNIFORM2[3 + 4 * n]); }\n" \
    "vec4 mul( mat4 X, vec4 Y ) { return X * Y; }\n" \
    "vec3 mul( mat3 X, vec3 Y ) { return X * Y; }\n" \
    "mat3 CastTo3x3( in mat4 M ) { return mat3(M); }\n" \
    "static const int PDXMESH_MAX_INFLUENCE = " influences ";\n" \
    "struct V { vec3 vPosition; vec3 vNormal; vec4 vTangent; vec4 vBoneIndex; " \
    "vec3 vBoneWeight; };\n" \
    "attribute vec3 in_POSITION;\nattribute vec3 in_TEXCOORD0;\n" \
    "attribute vec4 in_TEXCOORD1;\nattribute vec4 in_TEXCOORD4;\n" \
    "attribute vec3 in_TEXCOORD5;\n" \
    "varying vec3 v_TEXCOORD0;\nvarying vec3 v_TEXCOORD1;\nvarying vec3 v_TEXCOORD2;\n" \
    "varying vec4 v_TEXCOORD5;\n" \
    "void main() {\n" \
    "\t\t\tV v = V( in_POSITION, in_TEXCOORD0, in_TEXCOORD1, in_TEXCOORD4, in_TEXCOORD5 );\n" \
    "\t\t\tfloat4 vPosition = float4( v.vPosition.xyz, 1.0 );\n" \
    block \
    "    vec4 world = WorldMatrix * vSkinnedPosition;\n" \
    "    v_TEXCOORD5 = world / WorldMatrix[3][3];\n" \
    "    gl_Position = ViewProjectionMatrix * world;\n" \
    "    v_TEXCOORD0 = normalize( mat3(WorldMatrix) * normalize( vSkinnedNormal ) );\n" \
    "    v_TEXCOORD1 = normalize( mat3(WorldMatrix) * normalize( vSkinnedTangent ) );\n" \
    "    v_TEXCOORD2 = normalize( mat3(WorldMatrix) * normalize( vSkinnedBitangent ) );\n}\n"

static const char VS_GAME[] = GAME_VS("4", GAME_BLOCK(GAME_LOOP));
static const char FS_PLAIN[] = HEAD "void main() { gl_FragColor = vec4( 1.0 ); }\n";

static void test_rewrite_skin(void) {
    static const char *const kept[] = {
        GAME_VS("2", GAME_BLOCK(GAME_LOOP)),        /* not four influences */
        /* something else adds to an accumulator before the loop */
        GAME_VS("4", GAME_BLOCK("\t\t\tvSkinnedNormal += v.vNormal;\n" GAME_LOOP)),
        /* the loop does one thing more */
        GAME_VS("4", GAME_BLOCK("\t\t\tfor( int i = 0; i < PDXMESH_MAX_INFLUENCE; ++i )\n"
                                "\t\t    {\n\t\t\t}\n")),
        /* the block twice */
        GAME_VS("4", GAME_BLOCK(GAME_LOOP) "{\n" GAME_BLOCK(GAME_LOOP) "}\n"),
    };
    static char out[16384];
    bs_inst_layout l;
    unsetenv("BS_SKIN_BLEND");                  /* on by default */
    CHECK(bs_inst_rewrite(VS_GAME, FS_PLAIN, out, sizeof out, &l) && l.skin_blended);
    CHECK(!strstr(out, "for( int i") && !strstr(out, "float4x4 mat ="));
    CHECK(strstr(out, "mat4 M_ = GetConstantBufferArrayEntry_matBones(int(v.vBoneIndex.x))"
                      " * vWeight.x"));
    CHECK(strstr(out, "vBoneIndex.w)) * vWeight.w;\n\t\t\tmat3 R_ = mat3(M_);\n"));
    CHECK(strstr(out, "cross(vSkinnedNormal, vSkinnedTangent) * v.vTangent.w;\n"
                      "    vec4 world = WorldMatrix * vSkinnedPosition;\n"));
    CHECK(strstr(out, "#define WorldMatrix mat4(bs_inst_m0"));
    setenv("BS_SKIN_BLEND", "0", 1);
    CHECK(bs_inst_rewrite(VS_GAME, FS_PLAIN, out, sizeof out, &l) && !l.skin_blended);
    CHECK(strstr(out, GAME_BLOCK(GAME_LOOP)) && !strstr(out, "M_"));
    setenv("BS_SKIN_BLEND", "1", 1);
    for (size_t i = 0; i < sizeof kept / sizeof *kept; i++) {
        CHECK(bs_inst_rewrite(kept[i], FS_PLAIN, out, sizeof out, &l) && !l.skin_blended);
        CHECK(!strstr(out, "M_ ="));
    }
    unsetenv("BS_SKIN_BLEND");
}

/* Writes one of the skinned shader's outputs, unrounded. */
static const char FS_PROBE[] =
    "#version 120\nuniform int What;\n"
    "varying vec3 v_TEXCOORD0;\nvarying vec3 v_TEXCOORD1;\nvarying vec3 v_TEXCOORD2;\n"
    "varying vec4 v_TEXCOORD5;\n"
    "void main() {\n"
    "    vec3 c = What == 0 ? v_TEXCOORD0 : What == 1 ? v_TEXCOORD1\n"
    "           : What == 2 ? v_TEXCOORD2 : v_TEXCOORD5.xyz;\n"
    "    gl_FragColor = vec4( 0.5 + 0.5 * c, 1.0 );\n}\n";

typedef struct { int drawn, coverage; float max; } diff;

/* Five stock draws against one stock draw plus four instances. */
static diff compare_fleet(GLint world, const bs_mesh_rec *fleet) {
    static float one[BIG * BIG * 4], inst[BIG * BIG * 4];
    static const float clear[4] = { 1, 0, 1, 0 };
    glClearColor(clear[0], clear[1], clear[2], clear[3]);
    glClear(GL_COLOR_BUFFER_BIT);
    for (int i = 0; i < SHIPS; i++) {
        glUniform4fv(world, 4, fleet[i].m);
        glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
    }
    glReadPixels(0, 0, BIG, BIG, GL_RGBA, GL_FLOAT, one);
    glClear(GL_COLOR_BUFFER_BIT);
    glUniform4fv(world, 4, fleet[0].m);
    bs_inst_begin(fleet, SHIPS);
    bs_inst_anim_group(false);
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, NULL);
    bs_inst_after_draw(GL_TRIANGLES, 6, 0);
    CHECK(bs_inst_end());
    glReadPixels(0, 0, BIG, BIG, GL_RGBA, GL_FLOAT, inst);
    diff d = { 0, 0, 0 };
    for (int i = 0; i < BIG * BIG * 4; i += 4) {
        const bool a = memcmp(one + i, clear, sizeof clear) != 0;
        const bool b = memcmp(inst + i, clear, sizeof clear) != 0;
        d.drawn += a;
        if (a != b) d.coverage++;
        else
            for (int c = 0; c < 4; c++) {
                const float e = fabsf(one[i + c] - inst[i + c]);
                if (e > d.max || isnan(e)) d.max = e;
            }
    }
    return d;
}

static GLuint skinned_program(const char *vs, const char *fs, const float *bones) {
    static const struct { const char *name; GLuint at; } in[] = {
        { "in_POSITION", 0 }, { "in_TEXCOORD0", 1 }, { "in_TEXCOORD1", 2 },
        { "in_TEXCOORD2", 3 }, { "in_TEXCOORD3", 4 }, { "in_TEXCOORD4", 5 },
        { "in_TEXCOORD5", 6 } };
    static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    const GLuint p = glCreateProgram(), v = shader(GL_VERTEX_SHADER, vs),
                 f = shader(GL_FRAGMENT_SHADER, fs);
    glAttachShader(p, v);
    glAttachShader(p, f);
    for (size_t i = 0; i < sizeof in / sizeof *in; i++)
        glBindAttribLocation(p, in[i].at, in[i].name);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    CHECK(ok);
    glUseProgram(p);
    glUniform4fv(glGetUniformLocation(p, "UNIFORM0[0]"), 4, identity);
    glUniform4fv(glGetUniformLocation(p, "UNIFORM2[0]"), 200, bones);
    for (int t = 0; t < 16; t++) {
        char name[8];
        snprintf(name, sizeof name, "tex%d", t);
        const GLint where = glGetUniformLocation(p, name);
        if (where >= 0) glUniform1i(where, t);
    }
    return p;
}

/* A quad whose corners mix four rotated and moved bones, on the synthetic
 * shader and on each dumped skinned ship shader. */
static void test_skin_blend(void) {
    const CGLPixelFormatAttribute attrs[] = {
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_Legacy,
        kCGLPFAColorSize, (CGLPixelFormatAttribute)32, (CGLPixelFormatAttribute)0 };
    CGLPixelFormatObj format = NULL;
    CGLContextObj ctx = NULL;
    GLint count = 0;
    CHECK(!CGLChoosePixelFormat(attrs, &format, &count) && format);
    CHECK(format && !CGLCreateContext(format, NULL, &ctx) && ctx);
    if (!ctx) return;
    CGLSetCurrentContext(ctx);

    GLuint fbo, color, vb, ib;
    glGenTextures(1, &color);
    glBindTexture(GL_TEXTURE_2D, color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F_ARB, BIG, BIG, 0, GL_RGBA, GL_FLOAT, NULL);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffersEXT(1, &fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fbo);
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D,
                              color, 0);
    CHECK(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) == GL_FRAMEBUFFER_COMPLETE_EXT);
    glViewport(0, 0, BIG, BIG);

    /* position, normal, tangent, uv, bone indices, weights (the 4th is 1 - sum) */
    static const float quad[4][19] = {
        { -.15f, -.15f, 0,  0, 0, 1,        1, 0, 0, 1,        0, 0,  46, 47, 48, 49,  .4f, .3f, .2f },
        {  .15f, -.15f, 0,  .6f, 0, .8f,    .8f, 0, -.6f, 1,   1, 0,  49, 48, 46, 47,  .1f, .2f, .3f },
        {  .15f,  .15f, 0,  0, .6f, .8f,    1, 0, 0, -1,       1, 1,  47, 49, 48, 46,  .25f, .25f, .25f },
        { -.15f,  .15f, 0,  .48f, .6f, .64f, .8f, 0, -.6f, -1, 0, 1,  48, 46, 49, 47,  .7f, .1f, .1f } };
    static const unsigned short index[] = { 0, 1, 2, 0, 2, 3 };
    static const struct { GLuint at; int size, offset; } in[] = {
        { 0, 3, 0 }, { 1, 3, 3 }, { 2, 4, 6 }, { 3, 2, 10 }, { 5, 4, 12 }, { 6, 3, 16 } };
    glGenBuffers(1, &vb);
    glBindBuffer(GL_ARRAY_BUFFER, vb);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glGenBuffers(1, &ib);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof index, index, GL_STATIC_DRAW);
    for (size_t i = 0; i < sizeof in / sizeof *in; i++) {
        glVertexAttribPointer(in[i].at, in[i].size, GL_FLOAT, 0, sizeof quad[0],
                              (const void *)(sizeof(float) * (size_t)in[i].offset));
        glEnableVertexAttribArray(in[i].at);
    }

    static const float at[SHIPS][2] = {
        { -0.6f, -0.6f }, { 0.6f, -0.6f }, { 0.0f, 0.0f }, { -0.6f, 0.6f }, { 0.6f, 0.6f } };
    static bs_mesh_rec fleet[SHIPS];
    for (int i = 0; i < SHIPS; i++) pose(fleet[i].m, at[i][0], at[i][1], 0.3f * (float)i);
    /* [0]: the four bones differ only in position; [1]: in rotation too. */
    static float bones[2][50][16];
    for (int k = 0; k < 2; k++)
        for (int b = 0; b < 50; b++) {
            const int q = b - 46;
            pose(bones[k][b], 0.03f * (float)(q & 1), 0.02f * (float)(q & 2),
                 k ? 0.25f * (float)q : 0.4f);
        }

    static const int progs[] = { 0, 412, 430, 799 };    /* 0: the synthetic one */
    for (size_t n = 0; n < sizeof progs / sizeof *progs; n++) {
        char *vs = NULL, *fs = NULL, name[16] = "synthetic";
        if (progs[n]) {
            char path[64];
            snprintf(path, sizeof path, "/tmp/bs_shaders/prog%d.vert", progs[n]);
            vs = slurp(path);
            snprintf(path, sizeof path, "/tmp/bs_shaders/prog%d.frag", progs[n]);
            fs = slurp(path);
            snprintf(name, sizeof name, "prog%d", progs[n]);
            if (!vs || !fs) {
                printf("test_inst: no %s dump, skinned shader not tested\n", name);
                free(vs);
                free(fs);
                continue;
            }
        }
        const char *source = vs ? vs : VS_GAME;
        for (int blend = 0; blend < 2; blend++) {
            setenv("BS_SKIN_BLEND", blend ? "1" : "0", 1);
            while (glGetError() != GL_NO_ERROR) {}
            bs_inst_reset();
            float worst[4] = { 0 }, same_rotation = 0;
            int drawn = 0, coverage = 0;
            const GLuint probe = skinned_program(source, FS_PROBE, bones[0][0]);
            for (int k = 0; k < 2; k++) {
                glUseProgram(probe);
                glUniform4fv(glGetUniformLocation(probe, "UNIFORM2[0]"), 200, bones[k][0]);
                for (int what = 0; what < 4; what++) {
                    glUniform1i(glGetUniformLocation(probe, "What"), what);
                    const diff d = compare_fleet(glGetUniformLocation(probe, "UNIFORM1[0]"),
                                                 fleet);
                    drawn = d.drawn;
                    coverage += d.coverage;
                    if (!k) same_rotation = fmaxf(same_rotation, d.max);
                    else worst[what] = d.max;
                }
            }
            /* The game's own pixel shader, where there is one. */
            diff real = { 0, 0, 0 };
            if (fs) {
                const GLuint p = skinned_program(source, fs, bones[0][0]);
                real = compare_fleet(glGetUniformLocation(p, "UNIFORM1[0]"), fleet);
                CHECK(real.drawn > 500 && !real.coverage && real.max <= 1.0f / 255);
            }
            bs_inst_stats s;
            bs_inst_get_stats(&s);
            const uint64_t programs = fs ? 2 : 1;
            CHECK(s.anim_progs_ok == programs && !s.progs_fallback && !s.gl_errors &&
                  !s.mismatches && s.skin_blend_progs == (blend ? programs : 0));
            CHECK(drawn > 500 && !coverage && same_rotation < 1e-4f);
            /* normal, tangent and world position are the same sums */
            CHECK(worst[0] < 1e-4f && worst[1] < 1e-4f && worst[3] < 1e-4f);
            /* the bitangent is the approximation, and shows the blend ran */
            if (blend) CHECK(worst[2] > 1e-3f && worst[2] < 0.1f);
            else CHECK(worst[2] < 1e-4f);
            CHECK(glGetError() == GL_NO_ERROR);
            printf("test_inst: %s skin_blend=%d blended_progs=%llu drawn=%d coverage_diff=%d "
                   "max_diff same_rotation=%.6f rotated: normal=%.6f tangent=%.6f "
                   "bitangent=%.6f position=%.6f", name, blend,
                   (unsigned long long)s.skin_blend_progs, drawn, coverage, same_rotation,
                   worst[0], worst[1], worst[2], worst[3]);
            if (fs) printf(" game_fs: drawn=%d max=%.6f", real.drawn, real.max);
            printf("\n");
        }
        free(vs);
        free(fs);
    }
    unsetenv("BS_SKIN_BLEND");
    bs_inst_reset();
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(ctx);
    CGLDestroyPixelFormat(format);
}

int main(void) {
    test_rewrite();
    test_real_shaders();
    test_gl();
    test_skinned();
    test_rewrite_skin();
    test_skin_blend();
    printf("test_inst: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
