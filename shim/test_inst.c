/* B3: the shader rewrite, and an end-to-end instanced draw on a real OpenGL
 * 2.1 (legacy profile) context, rendered off screen and read back. */
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mesh_inst.h"

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; \
    printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

/* The shape gfx_glsl_builder emits: #version 120, vec4 arrays per constant
 * buffer and a define per member. */
#define HEAD \
    "#version 120\n#define PDX_OPENGL 1\n#define float4x4 mat4\n" \
    "uniform vec4 UNIFORM0[4];\nuniform vec4 UNIFORM1[28];\n" \
    "#define ViewProjectionMatrix mat4(UNIFORM0[0], UNIFORM0[1], UNIFORM0[2], UNIFORM0[3])\n" \
    "#define WorldMatrix mat4(UNIFORM1[0], UNIFORM1[1], UNIFORM1[2], UNIFORM1[3])\n" \
    "#define Erosion UNIFORM1[4]\n"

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
    CHECK(strstr(out, "attribute vec4 bs_im3;\n#define WorldMatrix mat4(bs_im0, bs_im1, "
                      "bs_im2, bs_im3)\n#define Erosion"));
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

int main(void) {
    test_rewrite();
    test_gl();
    printf("test_inst: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
