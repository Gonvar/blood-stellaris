/* Phase 6 / B3: see mesh_inst.h. GL is resolved with dlsym, not linked. */
#include <ctype.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mesh_inst.h"

/* ---- shader rewrite ------------------------------------------------------- */

#define DEFINE_NAME "#define WorldMatrix"
#define DEFINE_PREFIX DEFINE_NAME " mat4("
#define INSTANCE_DEFINE DEFINE_PREFIX "bs_inst_m0, bs_inst_m1, bs_inst_m2, bs_inst_m3)"
#define INSTANCE_DECL \
    "attribute vec4 bs_inst_m0;\nattribute vec4 bs_inst_m1;\n" \
    "attribute vec4 bs_inst_m2;\nattribute vec4 bs_inst_m3;\n"

static bool word_char(char c) { return isalnum((unsigned char)c) || c == '_'; }

/* gfx_glsl_builder emits one define per constant buffer layout, so a shader
 * holds many identical copies of this line. */
static bool define_line(const char *src, const char *p) {
    return (p == src || p[-1] == '\n') && !strncmp(p, DEFINE_NAME, sizeof DEFINE_NAME - 1) &&
           !word_char(p[sizeof DEFINE_NAME - 1]);
}

static size_t line_len(const char *p) { return strcspn(p, "\r\n"); }

/* Is the word `name` here? With layout columns: only as `name[column]`. */
static bool match(const char *src, const char *p, const char *name,
                  const bs_inst_layout *columns) {
    const size_t len = strlen(name);
    if (strncmp(p, name, len) || word_char(p[len]) || (p != src && word_char(p[-1])))
        return false;
    if (!columns) return true;
    if (p[len] != '[') return false;
    char *end;
    const long v = strtol(p + len + 1, &end, 10);
    if (end == p + len + 1 || *end != ']') return false;    /* e.g. [8 + nIndex] */
    for (int i = 0; i < 4; i++)
        if (v == columns->column[i]) return true;
    return false;
}

/* Does `name` appear outside comments and outside the WorldMatrix defines? */
static bool uses_word(const char *src, const char *name, const bs_inst_layout *columns) {
    const char *p = src;
    while (*p) {
        if (p[0] == '/' && p[1] == '/') {
            p += line_len(p);
        } else if (p[0] == '/' && p[1] == '*') {
            const char *e = strstr(p + 2, "*/");
            p = e ? e + 2 : p + strlen(p);
        } else if (define_line(src, p)) {
            p += line_len(p);
        } else if (match(src, p, name, columns)) {
            return true;
        } else {
            p++;
        }
    }
    return false;
}

/* The first define at or after p, else NULL. */
static const char *next_define(const char *src, const char *p) {
    while ((p = strstr(p, DEFINE_NAME)) && !define_line(src, p)) p++;
    return p;
}

/* Every define in src is the same line as `first`. */
static bool same_defines(const char *src, const char *first) {
    const size_t len = line_len(first);
    for (const char *p = next_define(src, src); p; p = next_define(src, p + 1))
        if (line_len(p) != len || memcmp(p, first, len)) return false;
    return true;
}

/* "ARRAY[i], ARRAY[j], ARRAY[k], ARRAY[l])" */
static bool parse_columns(const char *p, bs_inst_layout *layout) {
    for (int i = 0; i < 4; i++) {
        while (*p == ' ') p++;
        size_t n = 0;
        while (word_char(p[n])) n++;
        if (!n || n >= sizeof layout->array || p[n] != '[') return false;
        if (i == 0) {
            memcpy(layout->array, p, n);
            layout->array[n] = 0;
        } else if (strlen(layout->array) != n || memcmp(layout->array, p, n)) {
            return false;
        }
        p += n + 1;
        char *end;
        const long v = strtol(p, &end, 10);
        if (end == p || *end != ']' || v < 0 || v > 4095) return false;
        layout->column[i] = (int)v;
        p = end + 1;
        while (*p == ' ') p++;
        if (*p++ != (i < 3 ? ',' : ')')) return false;
    }
    return true;
}

static bool append(char *out, size_t cap, size_t *at, const char *text, size_t len) {
    if (len >= cap - *at) return false;
    memcpy(out + *at, text, len);
    out[*at += len] = 0;
    return true;
}

/* W2A: the skinning block of the game's skinned ship shaders, byte for byte.
 * Everything from the accumulators' initialisation to the end of the loop, so
 * nothing in between can be adding to them when the loop is replaced. */
#define SKIN_HEAD \
    "float4 vSkinnedPosition = float4( 0, 0, 0, 0 );\n" \
    "\t\t\tfloat3 vSkinnedNormal = float3( 0, 0, 0 );\n" \
    "\t\t\tfloat3 vSkinnedTangent = float3( 0, 0, 0 );\n" \
    "\t\t\tfloat3 vSkinnedBitangent = float3( 0, 0, 0 );\n" \
    "\n" \
    "\t\t\tfloat4 vWeight = float4( v.vBoneWeight.xyz, 1.0f - v.vBoneWeight.x - " \
    "v.vBoneWeight.y - v.vBoneWeight.z );\n" \
    "\n\t\t\t"
#define SKIN_LOOP \
    "for( int i = 0; i < PDXMESH_MAX_INFLUENCE; ++i )\n" \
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
    "\t\t\t}"
#define INFLUENCE_NAME "PDXMESH_MAX_INFLUENCE"
#define INFLUENCE_4 "\nstatic const int " INFLUENCE_NAME " = 4;\n"
#define BONE "GetConstantBufferArrayEntry_matBones(int(v.vBoneIndex."
/* One blended matrix instead of four transforms. Position, normal and tangent
 * are the same sums; the bitangent differs where blended bones rotate apart. */
#define SKIN_BLENDED \
    "mat4 M_ = " BONE "x)) * vWeight.x\n" \
    "\t\t\t        + " BONE "y)) * vWeight.y\n" \
    "\t\t\t        + " BONE "z)) * vWeight.z\n" \
    "\t\t\t        + " BONE "w)) * vWeight.w;\n" \
    "\t\t\tmat3 R_ = mat3(M_);\n" \
    "\t\t\tvSkinnedPosition = M_ * vPosition;\n" \
    "\t\t\tvSkinnedNormal = R_ * v.vNormal;\n" \
    "\t\t\tvSkinnedTangent = R_ * v.vTangent.xyz;\n" \
    "\t\t\tvSkinnedBitangent = cross(vSkinnedNormal, vSkinnedTangent) * v.vTangent.w;"

/* Replace the loop in place. False, and src untouched, unless the block is
 * there exactly once and the loop has exactly four influences. */
static bool blend_skin(char *src, size_t cap) {
    char *block = strstr(src, SKIN_HEAD SKIN_LOOP);
    if (!block || strstr(block + 1, SKIN_HEAD SKIN_LOOP)) return false;
    if (!strstr(src, INFLUENCE_4) || strstr(src, "#define " INFLUENCE_NAME)) return false;
    char *loop = block + sizeof SKIN_HEAD - 1;
    const char *rest = loop + sizeof SKIN_LOOP - 1;
    const size_t tail = strlen(rest) + 1, with = sizeof SKIN_BLENDED - 1;
    if ((size_t)(loop - src) + with + tail > cap) return false;
    memmove(loop + with, rest, tail);
    memcpy(loop, SKIN_BLENDED, with);
    return true;
}

static bool skin_blend_on(void) {
    const char *v = getenv("BS_SKIN_BLEND");
    return !v || strcmp(v, "0");
}

bool bs_inst_rewrite(const char *vs, const char *fs, char *out, size_t cap,
                     bs_inst_layout *layout) {
    if (!vs || !fs || !cap) return false;
    const char *first = next_define(vs, vs);
    if (!first || strncmp(first, DEFINE_PREFIX, sizeof DEFINE_PREFIX - 1)) return false;
    if (!parse_columns(first + sizeof DEFINE_PREFIX - 1, layout)) return false;
    if (!same_defines(vs, first) || !same_defines(fs, first)) return false;
    if (!uses_word(vs, "WorldMatrix", NULL)) return false;
    /* The fragment shader is compiled from the same defines; only a use counts.
     * Neither shader may reach the matrix through the array itself. */
    if (uses_word(fs, "WorldMatrix", NULL) || uses_word(vs, layout->array, layout) ||
        uses_word(fs, layout->array, layout))
        return false;
    size_t at = 0;
    const char *done = vs;
    for (const char *p = first; p; p = next_define(vs, done)) {
        if (!append(out, cap, &at, done, (size_t)(p - done)) ||
            (p == first && !append(out, cap, &at, INSTANCE_DECL, sizeof INSTANCE_DECL - 1)) ||
            !append(out, cap, &at, INSTANCE_DEFINE, sizeof INSTANCE_DEFINE - 1))
            return false;
        done = p + line_len(p);
    }
    if (!append(out, cap, &at, done, strlen(done))) return false;
    layout->skin_blended = skin_blend_on() && blend_skin(out, cap);
    return true;
}

/* ---- GL ------------------------------------------------------------------- */

#define GL_NO_ERROR 0
#define GL_UNSIGNED_SHORT 0x1403
#define GL_INT 0x1404
#define GL_FLOAT 0x1406
#define GL_FLOAT_VEC2 0x8B50
#define GL_FLOAT_VEC3 0x8B51
#define GL_FLOAT_VEC4 0x8B52
#define GL_INT_VEC2 0x8B53
#define GL_INT_VEC3 0x8B54
#define GL_INT_VEC4 0x8B55
#define GL_BOOL 0x8B56
#define GL_BOOL_VEC4 0x8B59
#define GL_FLOAT_MAT2 0x8B5A
#define GL_FLOAT_MAT3 0x8B5B
#define GL_FLOAT_MAT4 0x8B5C
#define GL_SAMPLER_1D 0x8B5D
#define GL_SAMPLER_2D_RECT_SHADOW 0x8B64
#define GL_CURRENT_PROGRAM 0x8B8D
#define GL_ARRAY_BUFFER 0x8892
#define GL_ARRAY_BUFFER_BINDING 0x8894
#define GL_STREAM_DRAW 0x88E0
#define GL_VERTEX_ATTRIB_ARRAY_ENABLED 0x8622
#define GL_MAX_VERTEX_ATTRIBS 0x8869
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_SHADER_TYPE 0x8B4F
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_ACTIVE_UNIFORMS 0x8B86
#define GL_ACTIVE_ATTRIBUTES 0x8B89
#define GL_SHADER_SOURCE_LENGTH 0x8B88

#define GL_FUNCS(X) \
    X(void, GetIntegerv, (uint32_t, int *)) \
    X(uint32_t, GetError, (void)) \
    X(void, GetAttachedShaders, (uint32_t, int, int *, uint32_t *)) \
    X(void, GetShaderiv, (uint32_t, uint32_t, int *)) \
    X(void, GetShaderSource, (uint32_t, int, int *, char *)) \
    X(uint32_t, CreateShader, (uint32_t)) \
    X(void, ShaderSource, (uint32_t, int, const char *const *, const int *)) \
    X(void, CompileShader, (uint32_t)) \
    X(void, DeleteShader, (uint32_t)) \
    X(uint32_t, CreateProgram, (void)) \
    X(void, AttachShader, (uint32_t, uint32_t)) \
    X(void, BindAttribLocation, (uint32_t, uint32_t, const char *)) \
    X(void, LinkProgram, (uint32_t)) \
    X(void, DeleteProgram, (uint32_t)) \
    X(void, GetProgramiv, (uint32_t, uint32_t, int *)) \
    X(void, GetActiveAttrib, (uint32_t, uint32_t, int, int *, int *, uint32_t *, char *)) \
    X(int, GetAttribLocation, (uint32_t, const char *)) \
    X(void, GetActiveUniform, (uint32_t, uint32_t, int, int *, int *, uint32_t *, char *)) \
    X(int, GetUniformLocation, (uint32_t, const char *)) \
    X(void, GetUniformfv, (uint32_t, int, float *)) \
    X(void, GetUniformiv, (uint32_t, int, int *)) \
    X(void, Uniform1fv, (int, int, const float *)) \
    X(void, Uniform2fv, (int, int, const float *)) \
    X(void, Uniform3fv, (int, int, const float *)) \
    X(void, Uniform4fv, (int, int, const float *)) \
    X(void, Uniform1iv, (int, int, const int *)) \
    X(void, Uniform2iv, (int, int, const int *)) \
    X(void, Uniform3iv, (int, int, const int *)) \
    X(void, Uniform4iv, (int, int, const int *)) \
    X(void, UniformMatrix2fv, (int, int, uint8_t, const float *)) \
    X(void, UniformMatrix3fv, (int, int, uint8_t, const float *)) \
    X(void, UniformMatrix4fv, (int, int, uint8_t, const float *)) \
    X(void, UseProgram, (uint32_t)) \
    X(void, GenBuffers, (int, uint32_t *)) \
    X(void, BindBuffer, (uint32_t, uint32_t)) \
    X(void, BufferData, (uint32_t, intptr_t, const void *, uint32_t)) \
    X(void, VertexAttribPointer, (uint32_t, int, uint32_t, uint8_t, int, const void *)) \
    X(void, EnableVertexAttribArray, (uint32_t)) \
    X(void, DisableVertexAttribArray, (uint32_t)) \
    X(void, GetVertexAttribiv, (uint32_t, uint32_t, int *)) \
    X(void, VertexAttribDivisorARB, (uint32_t, uint32_t)) \
    X(void, DrawElementsInstancedARB, (uint32_t, int, uint32_t, const void *, int))

#define DECLARE(ret, name, args) static ret (*gl##name) args;
GL_FUNCS(DECLARE)

static bool gl_resolve(void) {
    static int state;       /* 0 untried, 1 ok, -1 missing */
    if (state) return state > 0;
    state = 1;
#define RESOLVE(ret, name, args) \
    *(void **)&gl##name = dlsym(RTLD_DEFAULT, "gl" #name); \
    if (!gl##name) state = -1;
    GL_FUNCS(RESOLVE)
    return state > 0;
}

/* ---- program cache -------------------------------------------------------- */

#define PROGRAMS 128
#define BONE_ARRAY "UNIFORM2"       /* constant buffer slot 2: Animation */
#define MAX_SOURCE (256 * 1024)

typedef struct { int from, to, words; uint32_t type; bool set; float last[16]; } uniform;

typedef struct {
    uint32_t prog, vs, fs, inst;    /* inst 0 = fall back for good */
    int matrix[4];                  /* locations in prog of the four columns */
    int attrib[4];                  /* per-instance attribute locations */
    uniform *u;
    uint32_t n_u;
    bool skinned;                   /* reads the bone palette */
    bool blended;                   /* the clone blends one bone matrix */
} program;

static struct {
    program p[PROGRAMS];
    unsigned used, next;
    uint32_t vbo, uploaded;
    bs_inst_stats st;
    void (*log)(const char *line);
} S;

static _Thread_local struct {
    const bs_mesh_rec *recs;
    uint32_t n, draws, failed;
    bool anim, rigid_only;
} G;

__attribute__((format(printf, 1, 2)))
static void say(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (S.log) S.log(buf);
}

static void program_free(program *p) {
    if (p->inst) glDeleteProgram(p->inst);
    free(p->u);
    *p = (program){ 0 };
}

static void dump(uint32_t prog, const char *suffix, const char *text) {
    const char *dir = getenv("BS_DUMP_SHADERS");
    if (!dir || !*dir || !text) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/prog%u.%s", dir, prog, suffix);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static bool attached(uint32_t prog, uint32_t *vs, uint32_t *fs) {
    uint32_t ids[4] = { 0 };
    int n = 0;
    glGetAttachedShaders(prog, 4, &n, ids);
    *vs = *fs = 0;
    for (int i = 0; i < n && i < 4; i++) {
        int type = 0;
        glGetShaderiv(ids[i], GL_SHADER_TYPE, &type);
        uint32_t *slot = type == GL_VERTEX_SHADER ? vs
                         : type == GL_FRAGMENT_SHADER ? fs : NULL;
        if (!slot || *slot) return false;
        *slot = ids[i];
    }
    return n == 2 && *vs && *fs;
}

static char *source_of(uint32_t shader) {
    int len = 0;
    glGetShaderiv(shader, GL_SHADER_SOURCE_LENGTH, &len);
    if (len < 2 || len > MAX_SOURCE) return NULL;
    char *s = calloc(1, (size_t)len + 1);
    if (s) glGetShaderSource(shader, len, NULL, s);
    return s;
}

/* Scalars per array element, or 0 for a type that is not handled. */
static int words_of(uint32_t type) {
    switch (type) {
    case GL_FLOAT: case GL_INT: case GL_BOOL: return 1;
    case GL_FLOAT_VEC2: case GL_INT_VEC2: case GL_BOOL + 1: return 2;
    case GL_FLOAT_VEC3: case GL_INT_VEC3: case GL_BOOL + 2: return 3;
    case GL_FLOAT_VEC4: case GL_INT_VEC4: case GL_BOOL_VEC4: case GL_FLOAT_MAT2: return 4;
    case GL_FLOAT_MAT3: return 9;
    case GL_FLOAT_MAT4: return 16;
    default: return type >= GL_SAMPLER_1D && type <= GL_SAMPLER_2D_RECT_SHADOW ? 1 : 0;
    }
}

static bool is_float(uint32_t type) {
    return type == GL_FLOAT || (type >= GL_FLOAT_VEC2 && type <= GL_FLOAT_VEC4) ||
           (type >= GL_FLOAT_MAT2 && type <= GL_FLOAT_MAT4);
}

/* One entry per array element that both programs have. */
static bool map_uniforms(program *p) {
    int count = 0;
    glGetProgramiv(p->prog, GL_ACTIVE_UNIFORMS, &count);
    uint32_t cap = 0;
    for (int i = 0; i < count; i++) {
        char name[128];
        int len = 0, size = 0;
        uint32_t type = 0;
        glGetActiveUniform(p->prog, (uint32_t)i, sizeof name, &len, &size, &type, name);
        if (len <= 0 || len >= (int)sizeof name - 1 || size < 1 || size > 4096) return false;
        if (!strncmp(name, "gl_", 3)) continue;
        const int words = words_of(type);
        if (!words) return false;
        char *bracket = strchr(name, '[');
        if (bracket) *bracket = 0;
        for (int e = 0; e < size; e++) {
            char el[160];
            if (size > 1 || bracket) snprintf(el, sizeof el, "%s[%d]", name, e);
            else snprintf(el, sizeof el, "%s", name);
            const int from = glGetUniformLocation(p->prog, el);
            const int to = glGetUniformLocation(p->inst, el);
            if (from < 0 || to < 0) continue;
            if (p->n_u == cap) {
                cap = cap ? cap * 2 : 64;
                uniform *grown = realloc(p->u, cap * sizeof *grown);
                if (!grown) return false;
                p->u = grown;
            }
            p->u[p->n_u++] = (uniform){ .from = from, .to = to, .words = words,
                                        .type = type };
        }
    }
    return true;
}

static void copy_uniforms(program *p) {
    for (uint32_t i = 0; i < p->n_u; i++) {
        uniform *u = &p->u[i];
        float f[16] = { 0 };
        int v[16] = { 0 };
        const bool flt = is_float(u->type);
        if (flt) glGetUniformfv(p->prog, u->from, f);
        else glGetUniformiv(p->prog, u->from, v), memcpy(f, v, sizeof v);
        const size_t bytes = (size_t)u->words * sizeof *f;
        if (u->set && !memcmp(u->last, f, bytes)) continue;
        u->set = true;
        memcpy(u->last, f, bytes);
        switch (u->type) {
        case GL_FLOAT_MAT2: glUniformMatrix2fv(u->to, 1, 0, f); continue;
        case GL_FLOAT_MAT3: glUniformMatrix3fv(u->to, 1, 0, f); continue;
        case GL_FLOAT_MAT4: glUniformMatrix4fv(u->to, 1, 0, f); continue;
        default: break;
        }
        switch (u->words) {
        case 1: flt ? glUniform1fv(u->to, 1, f) : glUniform1iv(u->to, 1, v); break;
        case 2: flt ? glUniform2fv(u->to, 1, f) : glUniform2iv(u->to, 1, v); break;
        case 3: flt ? glUniform3fv(u->to, 1, f) : glUniform3iv(u->to, 1, v); break;
        default: flt ? glUniform4fv(u->to, 1, f) : glUniform4iv(u->to, 1, v); break;
        }
    }
}

static uint32_t compile(uint32_t type, const char *source) {
    const uint32_t s = glCreateShader(type);
    if (!s) return 0;
    glShaderSource(s, 1, &source, NULL);
    glCompileShader(s);
    int ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (ok) return s;
    glDeleteShader(s);
    return 0;
}

/* Link the clone with the original's attribute locations plus four free ones. */
static const char *link_clone(program *p, const char *vs) {
    int max = 0, count = 0;
    glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &max);
    if (max > 32) max = 32;
    const uint32_t v = compile(GL_VERTEX_SHADER, vs);
    if (!v) return "vertex shader does not compile";
    const char *why = NULL;
    p->inst = glCreateProgram();
    glAttachShader(p->inst, v);
    glAttachShader(p->inst, p->fs);
    bool used[32] = { false };
    glGetProgramiv(p->prog, GL_ACTIVE_ATTRIBUTES, &count);
    for (int i = 0; i < count && !why; i++) {
        char name[128];
        int len = 0, size = 0;
        uint32_t type = 0;
        glGetActiveAttrib(p->prog, (uint32_t)i, sizeof name, &len, &size, &type, name);
        if (!strncmp(name, "gl_", 3)) continue;
        const int loc = glGetAttribLocation(p->prog, name);
        const int slots = type == GL_FLOAT_MAT4 ? 4 : type == GL_FLOAT_MAT3 ? 3
                          : type == GL_FLOAT_MAT2 ? 2 : 1;
        if (loc < 0 || size != 1 || loc + slots > max) why = "unexpected attribute";
        else {
            for (int k = 0; k < slots; k++) used[loc + k] = true;
            glBindAttribLocation(p->inst, (uint32_t)loc, name);
        }
    }
    int free_loc = max - 1;
    for (int k = 0; k < 4 && !why; k++) {
        while (free_loc > 0 && used[free_loc]) free_loc--;
        if (free_loc <= 0) {
            why = "no free vertex attributes";
            break;
        }
        char name[16];
        snprintf(name, sizeof name, "bs_inst_m%d", k);
        p->attrib[k] = free_loc;
        glBindAttribLocation(p->inst, (uint32_t)free_loc--, name);
    }
    if (!why) {
        glLinkProgram(p->inst);
        int ok = 0;
        glGetProgramiv(p->inst, GL_LINK_STATUS, &ok);
        if (!ok) why = "clone does not link";
    }
    glDeleteShader(v);
    return why;
}

static bool reads_bones(uint32_t prog) {
    int count = 0;
    glGetProgramiv(prog, GL_ACTIVE_UNIFORMS, &count);
    for (int i = 0; i < count; i++) {
        char name[128] = "";
        int len = 0, size = 0;
        uint32_t type = 0;
        glGetActiveUniform(prog, (uint32_t)i, sizeof name, &len, &size, &type, name);
        name[strcspn(name, "[")] = 0;
        if (!strcmp(name, BONE_ARRAY)) return true;
    }
    return false;
}

static const char *build(program *p) {
    if (!attached(p->prog, &p->vs, &p->fs)) return "shaders not attached";
    char *vs = source_of(p->vs), *fs = source_of(p->fs);
    const size_t cap = vs ? 2 * strlen(vs) + sizeof INSTANCE_DECL : 0;
    char *out = vs ? malloc(cap) : NULL;
    const char *why = NULL;
    bs_inst_layout layout;
    dump(p->prog, "vert", vs);
    dump(p->prog, "frag", fs);
    if (!vs || !fs || !out) why = "no shader source";
    else if (!bs_inst_rewrite(vs, fs, out, cap, &layout))
        why = "not a rigid WorldMatrix shader";
    if (!why) {
        dump(p->prog, "inst.vert", out);
        for (int i = 0; i < 4 && !why; i++) {
            char el[96];
            snprintf(el, sizeof el, "%s[%d]", layout.array, layout.column[i]);
            p->matrix[i] = glGetUniformLocation(p->prog, el);
            if (p->matrix[i] < 0) why = "matrix uniform missing";
        }
    }
    if (!why) why = link_clone(p, out);
    if (!why && !map_uniforms(p)) why = "unsupported uniform";
    p->blended = !why && layout.skin_blended;
    free(vs);
    free(fs);
    free(out);
    return why;
}

static program *lookup(uint32_t prog) {
    program *p = NULL;
    for (unsigned i = 0; i < S.used && !p; i++)
        if (S.p[i].prog == prog) p = &S.p[i];
    if (p) {
        uint32_t vs, fs;
        /* The game may delete a program and get the same name again. */
        attached(prog, &vs, &fs);
        if (vs == p->vs && fs == p->fs) return p;
        program_free(p);
    } else if (S.used < PROGRAMS) {
        p = &S.p[S.used++];
    } else {
        program_free(p = &S.p[S.next++ % PROGRAMS]);
    }
    p->prog = prog;
    const char *why = build(p);
    p->skinned = reads_bones(prog);
    if (why) {
        if (p->inst) glDeleteProgram(p->inst);
        p->inst = 0;
        S.st.progs_fallback++;
        S.st.anim_progs_fallback += p->skinned;
        say("mesh_instance program %u%s: stock draws (%s)", prog,
            p->skinned ? " (skinned)" : "", why);
    } else {
        S.st.progs_ok++;
        S.st.anim_progs_ok += p->skinned;
        say("mesh_instance program %u%s: instanced clone %u (%u uniforms, attribs "
            "%d,%d,%d,%d)", prog, p->skinned ? " (skinned)" : "", p->inst, p->n_u,
            p->attrib[0], p->attrib[1], p->attrib[2], p->attrib[3]);
        /* Logged as it changes: the exit summary takes the last line. */
        if (p->blended)
            say("mesh_batch b3_skin_blend_progs=%llu (program %u blends one bone matrix)",
                (unsigned long long)++S.st.skin_blend_progs, prog);
    }
    while (glGetError() != GL_NO_ERROR) {}
    return p;
}

bool bs_inst_gl_draw(uint32_t mode, int32_t count, const bs_mesh_rec *recs, uint32_t n) {
    if (!gl_resolve() || n < 2) return false;
    int cur = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &cur);
    if (!cur) return false;
    for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; i++) {}
    program *p = lookup((uint32_t)cur);
    if (!p->inst || (G.anim && G.rigid_only && p->skinned)) return false;
    /* The layout assumption, checked on every draw: the array the engine just
     * uploaded holds the representative's matrix, column by column. */
    for (int i = 0; i < 4; i++) {
        float v[4];
        glGetUniformfv(p->prog, p->matrix[i], v);
        if (memcmp(v, &recs[0].m[4 * i], sizeof v)) {
            if (!S.st.mismatches++)
                say("mesh_instance program %u: column %d does not hold the record's "
                    "matrix, stock draws", p->prog, i);
            return false;
        }
    }
    for (int i = 0; i < 4; i++) {
        int on = 0;
        glGetVertexAttribiv((uint32_t)p->attrib[i], GL_VERTEX_ATTRIB_ARRAY_ENABLED, &on);
        if (on) {
            static bool told;
            if (!told) say("mesh_instance program %u: attribute %d already in use, stock "
                           "draws", p->prog, p->attrib[i]);
            told = true;
            return false;
        }
    }
    int array_buffer = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array_buffer);
    if (!S.vbo) glGenBuffers(1, &S.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, S.vbo);
    if (!S.uploaded) {          /* once per group: the draws share it */
        static float m[BS_MESH_MAX_RECS][16];
        for (uint32_t i = 1; i < n; i++) memcpy(m[i - 1], recs[i].m, sizeof m[0]);
        glBufferData(GL_ARRAY_BUFFER, (intptr_t)((n - 1) * sizeof m[0]), m, GL_STREAM_DRAW);
        S.uploaded = 1;
    }
    glUseProgram(p->inst);
    copy_uniforms(p);
    for (int i = 0; i < 4; i++) {
        const uint32_t a = (uint32_t)p->attrib[i];
        glVertexAttribPointer(a, 4, GL_FLOAT, 0, 64, (const void *)(uintptr_t)(16 * i));
        glEnableVertexAttribArray(a);
        glVertexAttribDivisorARB(a, 1);
    }
    glDrawElementsInstancedARB(mode, count, GL_UNSIGNED_SHORT, NULL, (int)(n - 1));
    for (int i = 0; i < 4; i++) {
        const uint32_t a = (uint32_t)p->attrib[i];
        glVertexAttribDivisorARB(a, 0);
        glDisableVertexAttribArray(a);
    }
    glBindBuffer(GL_ARRAY_BUFFER, (uint32_t)array_buffer);
    glUseProgram((uint32_t)cur);
    if (glGetError() != GL_NO_ERROR) {
        S.st.gl_errors++;
        say("mesh_instance program %u: GL error, stock draws from now on", p->prog);
        glDeleteProgram(p->inst);
        p->inst = 0;
        return false;
    }
    S.st.calls++;
    S.st.recs += n - 1;
    if (G.anim) {
        S.st.anim_calls++;
        S.st.anim_recs += n - 1;
    }
    return true;
}

bs_inst_backend_fn bs_inst_backend = bs_inst_gl_draw;

/* ---- group bracket -------------------------------------------------------- */

void bs_inst_begin(const bs_mesh_rec *recs, uint32_t n) {
    G.recs = recs;
    G.n = n;
    G.draws = G.failed = 0;
    G.anim = G.rigid_only = false;
    S.uploaded = 0;
}

void bs_inst_anim_group(bool rigid_only) {
    G.anim = true;
    G.rigid_only = rigid_only;
}

bool bs_inst_end(void) {
    const bool ok = G.draws && !G.failed;
    G.recs = NULL;
    return ok;
}

void bs_inst_after_draw(uint32_t mode, int32_t count, uint32_t base_vertex) {
    if (!G.recs) return;
    G.draws++;
    if (count <= 0 || base_vertex || !bs_inst_backend(mode, count, G.recs, G.n))
        G.failed++;
}

void bs_inst_get_stats(bs_inst_stats *out) { *out = S.st; }

void bs_inst_reset(void) {
    for (unsigned i = 0; i < S.used; i++) program_free(&S.p[i]);
    S.used = S.next = S.vbo = S.uploaded = 0;
    S.st = (bs_inst_stats){ 0 };
}

/* ---- the game's draw call ------------------------------------------------- */

/* +0x29e806c(ctx, index_count, _, base_vertex): flushes constants and draws
 * *ctx's mode with USHORT indices at offset 0; a count <= 0 means the bound
 * index buffer's size. */
#define DRAW_OFFSET 0x29e806cull
#define DRAW_LEN 0x3f4
#define DRAW_HASH 0x6e76d6fc15374928ull
#define DEV_MODE 0x8
#define DEV_COUNT 0x68

typedef void (*draw_fn)(void *ctx, int64_t count, uint64_t unused, uint64_t base_vertex);
static draw_fn draw_orig;

static void draw_detour(void *ctx, int64_t count, uint64_t unused, uint64_t base_vertex) {
    draw_orig(ctx, count, unused, base_vertex);
    if (!G.recs) return;
    const uint8_t *dev;
    memcpy(&dev, ctx, sizeof dev);
    uint32_t mode;
    int32_t n = (int32_t)count;
    memcpy(&mode, dev + DEV_MODE, sizeof mode);
    if (n <= 0) memcpy(&n, dev + DEV_COUNT, sizeof n);
    bs_inst_after_draw(mode, n, (uint32_t)base_vertex);
}

bool bs_inst_install(const bs_image_info *img, void (*log)(const char *line)) {
    static bs_hook hook;
    S.log = log;
    const uintptr_t at = (uintptr_t)img->base + DRAW_OFFSET;
    uint64_t h = 0xcbf29ce484222325ull;
    if (at >= img->text_start && at + DRAW_LEN <= img->text_end)
        for (size_t i = 0; i < DRAW_LEN; i++)
            h = (h ^ ((const uint8_t *)at)[i]) * 0x100000001b3ull;
    if (h != DRAW_HASH) {
        say("mesh_instance draw@0x%llx refused: game bytes differ from the verified build",
            DRAW_OFFSET);
        return false;
    }
    const bs_hook_status rc = bs_hook_install_entry(&hook, (void *)at, (void *)draw_detour,
                                                    (void **)&draw_orig, img->text_end);
    if (rc != BS_HOOK_OK) {
        say("mesh_instance draw@0x%llx NOT installed: %s", DRAW_OFFSET, bs_hook_strerror(rc));
        return false;
    }
    say("mesh_instance draw@0x%llx verified and installed", DRAW_OFFSET);
    return true;
}
