/* Phase 10B unit tests (gfx_opt.h, bs_hook_install_bl_insn). No game code runs;
 * if the game binary is there, its patch sites are verified on a private copy. */
#include <assert.h>
#include <libkern/OSByteOrder.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/fat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "arm64_hook.h"
#include "gfx_opt.h"

/* ---- stubs for the host ---------------------------------------------------- */

static uint64_t ticks = 1;
static float px_per_ratio = 1000.0f;
uint64_t bs_perf_sim_ticks(void) { return ticks; }
float bs_mesh_px_per_ratio(void) { return px_per_ratio; }

static int failures, checks;
#define CHECK(x) do { checks++; if (!(x)) { failures++; \
    fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

static void quiet(const char *line) { (void)line; }

/* ---- executable scratch code ----------------------------------------------- */

static void *code_page(const void *code, size_t len, uintptr_t hint) {
    void *p = mmap((void *)hint, (size_t)getpagesize(), PROT_READ | PROT_WRITE,
                   MAP_ANON | MAP_PRIVATE, -1, 0);
    assert(p != MAP_FAILED);
    memcpy(p, code, len);
    assert(!mprotect(p, (size_t)getpagesize(), PROT_READ | PROT_EXEC));
    sys_icache_invalidate(p, len);
    return p;
}

/* ---- bs_hook_install_bl_insn ----------------------------------------------- */

static uint64_t forty_two(void) { return 42; }

static void test_bl_insn(void) {
    /* stp x29,x30 ; mov x0,#7 <site> ; ldp ; ret */
    static const uint32_t code[] = { 0xa9bf7bfd, 0xd28000e0, 0xa8c17bfd, 0xd65f03c0 };
    /* One page next to the target (direct BL), one far from it (veneer). */
    const uintptr_t hints[] = { (uintptr_t)forty_two + (8 << 20), 0x300000000ull };
    for (int k = 0; k < 2; k++) {
        uint32_t *p = code_page(code, sizeof code, hints[k]);
        uint64_t (*fn)(void) = (uint64_t (*)(void))(void *)p;
        bs_hook h;
        CHECK(fn() == 7);
        CHECK(bs_hook_install_bl_insn(&h, p + 1, 0xdeadbeef, (void *)forty_two) ==
              BS_HOOK_E_STATE);
        CHECK(p[1] == code[1] && !h.installed);
        CHECK(bs_hook_install_bl_insn(&h, p + 1, code[1], (void *)forty_two) == BS_HOOK_OK);
        CHECK((p[1] & 0xfc000000u) == 0x94000000u);
        CHECK(fn() == 42);
        const int64_t d = (int64_t)((uintptr_t)forty_two - (uintptr_t)(p + 1));
        CHECK((h.stub == NULL) == (d >= -(1 << 27) && d < (1 << 27)));
        CHECK(bs_hook_remove(&h) == BS_HOOK_OK && fn() == 7);
    }
}

/* ---- U1 -------------------------------------------------------------------- */

typedef struct {
    uint64_t x8, x9, x19;
    uint64_t x[14];             /* x0-x7, x10-x15 after the site */
    uint64_t d[8];              /* d0-d7 */
    uint64_t d16[2], sp_delta;
} site_out;

/* x0 = viewed system, x1 = game state, x2 = site_out. Copied to its own page. */
__attribute__((naked, noinline)) static void scan_site(void) {
    __asm__("stp x29, x30, [sp, #-48]!\n"
            "stp x19, x20, [sp, #16]\n"
            "str x21, [sp, #32]\n"
            "mov x19, x0\n"
            "mov x20, x2\n"
            "mov x9, x1\n"
            "mov x21, sp\n"
            "mov x0, #100\n mov x1, #101\n mov x2, #102\n mov x3, #103\n"
            "mov x4, #104\n mov x5, #105\n mov x6, #106\n mov x7, #107\n"
            "mov x10, #110\n mov x11, #111\n mov x12, #112\n mov x13, #113\n"
            "mov x14, #114\n mov x15, #115\n"
            "fmov d0, x0\n fmov d1, x1\n fmov d2, x2\n fmov d3, x3\n"
            "fmov d4, x4\n fmov d5, x5\n fmov d6, x6\n fmov d7, x7\n"
            "fmov d16, x10\n fmov d31, x11\n"
            ".inst 0xb9832528\n"            /* ldrsw x8, [x9, #0x324] */
            "stp x8, x9, [x20, #0]\n"
            "stp x19, x0, [x20, #16]\n"
            "stp x1, x2, [x20, #32]\n"
            "stp x3, x4, [x20, #48]\n"
            "stp x5, x6, [x20, #64]\n"
            "stp x7, x10, [x20, #80]\n"
            "stp x11, x12, [x20, #96]\n"
            "stp x13, x14, [x20, #112]\n"
            "str x15, [x20, #128]\n"
            "stp d0, d1, [x20, #136]\n"
            "stp d2, d3, [x20, #152]\n"
            "stp d4, d5, [x20, #168]\n"
            "stp d6, d7, [x20, #184]\n"
            "stp d16, d31, [x20, #200]\n"
            "mov x10, sp\n sub x10, x10, x21\n"
            "str x10, [x20, #216]\n"
            "ldr x21, [sp, #32]\n"
            "ldp x19, x20, [sp, #16]\n"
            "ldp x29, x30, [sp], #48\n"
            "ret\n"
            ".inst 0\n");
}

typedef void (*scan_site_fn)(const void *, const uint8_t *, site_out *);

static int64_t run_site(scan_site_fn fn, const void *system, const uint8_t *gs) {
    site_out o;
    memset(&o, 0xee, sizeof o);
    fn(system, gs, &o);
    CHECK(o.x9 == (uint64_t)gs && o.x19 == (uint64_t)system && !o.sp_delta);
    for (int i = 0; i < 14; i++) CHECK(o.x[i] == (uint64_t)(i < 8 ? 100 + i : 102 + i));
    for (int i = 0; i < 8; i++) CHECK(o.d[i] == (uint64_t)(100 + i));
    CHECK(o.d16[0] == 110 && o.d16[1] == 111);
    return (int64_t)o.x8;
}

static void test_scan(void) {
    const uint32_t *src = (const void *)scan_site;
    size_t words = 0;
    while (src[words]) words++;
    uint32_t *p = code_page(src, words * 4, 0x300000000ull);
    size_t site = 0;
    while (p[site] != 0xb9832528u) site++;
    bs_hook h;
    CHECK(bs_hook_install_bl_insn(&h, p + site, 0xb9832528u, (void *)bs_gfx_scan_thunk) ==
          BS_HOOK_OK);
    scan_site_fn fn = (scan_site_fn)(void *)p;

    static uint8_t gs[0x400];
    int list = 0, list2 = 0, sys_a = 0, sys_b = 0;
    void *lp = &list;
    int32_t n = 3200;
    memcpy(gs + 0x318, &lp, 8);
    memcpy(gs + 0x324, &n, 4);
    bs_gfx_test_reset(NULL, 0);
    ticks = 5;
    CHECK(run_site(fn, &sys_a, gs) == 3200);
    CHECK(run_site(fn, &sys_a, gs) == 0);
    ticks = 6;                                  /* a new tick */
    CHECK(run_site(fn, &sys_a, gs) == 3200);
    CHECK(run_site(fn, &sys_b, gs) == 3200);    /* another system */
    n = 3201;
    memcpy(gs + 0x324, &n, 4);
    CHECK(run_site(fn, &sys_b, gs) == 3201);    /* another count */
    lp = &list2;
    memcpy(gs + 0x318, &lp, 8);
    CHECK(run_site(fn, &sys_b, gs) == 3201);    /* another array */
    CHECK(run_site(fn, &sys_b, gs) == 0);
    usleep(110000);                             /* paused: expires */
    CHECK(run_site(fn, &sys_b, gs) == 3201);
    n = -1;                                     /* sign extension, as ldrsw */
    memcpy(gs + 0x324, &n, 4);
    CHECK(run_site(fn, &sys_b, gs) == -1);
    bs_gfx_stats s;
    bs_gfx_get_stats(&s);
    CHECK(s.scan_calls == 9 && s.scan_skips == 2);
}

/* ---- U2 -------------------------------------------------------------------- */

static int orig_calls, orig_shift;

static const char *str_of(const uint8_t *p) {
    const char *h;
    memcpy(&h, p, 8);
    return (int8_t)p[0x17] < 0 ? h : (const char *)p;
}

static uint32_t fake_locator(uint8_t *mesh, const char *name, int32_t *bone, int32_t *loc) {
    uint8_t *names;
    int32_t count;
    memcpy(&names, mesh + 0xf0, 8);
    memcpy(&count, mesh + 0xfc, 4);
    orig_calls++;
    *bone = *loc = -1;
    for (int32_t i = 0; i < count; i++)
        if (!strcmp(str_of(names + 0x70 * i), name)) {
            *loc = i + orig_shift;
            return 1;
        }
    if (!strcmp(name, "bone")) { *bone = 9; return 1; }
    return 0;
}

static void set_inline(uint8_t *rec, const char *s) {
    memset(rec, 0, 0x70);
    strcpy((char *)rec, s);
    rec[0x17] = (uint8_t)strlen(s);
}

static void set_heap(uint8_t *rec, const char *s) {
    memset(rec, 0, 0x70);
    memcpy(rec, &s, 8);
    rec[0x17] = 0x80;
}

static bool lookup(uint8_t *mesh, const char *name, uint32_t r, int32_t bone, int32_t loc) {
    int32_t b = 77, l = 77;
    return bs_gfx_locator(mesh, name, &b, &l) == r && b == bone && l == loc;
}

static void test_locator(void) {
    static uint8_t mesh[0x100], names[3 * 0x70];
    static char heap[] = "a_locator_name_longer_than_twenty_two_bytes";
    set_inline(names, "trail_locator");
    set_heap(names + 0x70, heap);
    set_inline(names + 2 * 0x70, "gun");
    uint8_t *np = names;
    int32_t count = 3;
    memcpy(mesh + 0xf0, &np, 8);
    memcpy(mesh + 0xfc, &count, 4);
    bs_gfx_locator_orig = fake_locator;
    bs_gfx_test_reset(NULL, 0);
    orig_calls = 0;

    CHECK(lookup(mesh, "trail_locator", 1, -1, 0));
    CHECK(lookup(mesh, "trail_locator", 1, -1, 0));     /* inline hit */
    CHECK(lookup(mesh, heap, 1, -1, 1));
    CHECK(lookup(mesh, heap, 1, -1, 1));                /* heap hit */
    CHECK(orig_calls == 2);
    CHECK(lookup(mesh, "bone", 1, 9, -1));              /* bones are not cached */
    CHECK(lookup(mesh, "bone", 1, 9, -1));
    CHECK(lookup(mesh, "none", 0, -1, -1));
    CHECK(lookup(mesh, "none", 0, -1, -1));
    CHECK(orig_calls == 6);

    char name[16] = "gun";                              /* same pointer, new text */
    CHECK(lookup(mesh, name, 1, -1, 2));
    strcpy(name, "trail_locator");
    CHECK(lookup(mesh, name, 1, -1, 0));
    set_inline(names, "renamed");                       /* stale entry */
    CHECK(lookup(mesh, name, 0, -1, -1));
    set_inline(names, "trail_locator");
    count = 2;                                          /* count is part of the key */
    memcpy(mesh + 0xfc, &count, 4);
    const int before = orig_calls;
    CHECK(lookup(mesh, heap, 1, -1, 1) && orig_calls == before + 1);
    bs_gfx_stats s;
    bs_gfx_get_stats(&s);
    CHECK(s.memo_hits == 2 && s.memo_calls == s.memo_hits + s.memo_misses);

    bs_gfx_test_reset(NULL, 1);
    orig_calls = 0;
    CHECK(lookup(mesh, heap, 1, -1, 1));
    CHECK(lookup(mesh, heap, 1, -1, 1) && orig_calls == 2);
    orig_shift = 1;                                     /* the game disagrees */
    CHECK(lookup(mesh, heap, 1, -1, 2));                /* and wins */
    orig_shift = 0;
    bs_gfx_get_stats(&s);
    CHECK(s.shadow_ok == 1 && s.shadow_mismatches == 1);
}

/* ---- U3 and U4 -------------------------------------------------------------- */

typedef struct {
    uint8_t g[0x270], sections[2 * 0x28], entity[0x200], entity2[0x200], def[0x200];
} ship;

static void put_i32(uint8_t *p, int32_t v) { memcpy(p, &v, 4); }
static void put_f32(uint8_t *p, float v) { memcpy(p, &v, 4); }
static void put_ptr(uint8_t *p, const void *v) { memcpy(p, &v, 8); }

static void make_ship(ship *s, uint32_t id) {
    memset(s, 0, sizeof *s);
    put_i32(s->g + 0x1c, (int32_t)id);
    put_ptr(s->g + 0x48, s->sections);
    put_i32(s->g + 0x54, 2);
    put_ptr(s->sections + 8, s->entity);
    put_ptr(s->sections + 0x28 + 8, s->entity2);
    put_ptr(s->entity, s->def);
    put_ptr(s->entity2, s->def);
    put_f32(s->def + 0x1a0, 2.0f);
    put_f32(s->g + 0x228, 1.0f);            /* R = 2 */
    put_f32(s->g + 0x118, 1000.0f);         /* 2 px at 1000 px/ratio */
}

static int ensure_runs;
static ship *creating;
static uint64_t fake_ensure(uint8_t *g, void *sh, void *fleet, uint32_t w3) {
    (void)g; (void)sh; (void)fleet; (void)w3;
    ensure_runs++;
    if (creating) put_ptr(creating->sections + 8, creating->entity);
    return 1;
}

static void ensure(ship *s) { bs_gfx_ensure(s->g, NULL, NULL, 2); }

static void test_ensure(void) {
    static ship a, b;
    make_ship(&a, 100);
    make_ship(&b, 100 + 16384);
    bs_gfx_ensure_orig = fake_ensure;
    bs_gfx_test_reset(NULL, 0);
    ticks = 10;
    ensure_runs = 0;

    put_ptr(a.sections + 8, NULL);
    ensure(&a);
    ensure(&a);                             /* no entity: never skipped */
    CHECK(ensure_runs == 2);
    creating = &a;
    ensure(&a);                             /* creates it: key read again */
    creating = NULL;
    ensure(&a);
    CHECK(ensure_runs == 3);
    ticks = 11;
    ensure(&a);
    ensure(&a);
    CHECK(ensure_runs == 4);
    a.g[0xa8] = 1;
    ensure(&a);
    CHECK(ensure_runs == 5);
    a.g[0xa8] = 0;
    put_i32(a.g + 0x38, 99);                /* clamped to section 1 */
    ensure(&a);
    ensure(&a);
    CHECK(ensure_runs == 6);
    put_i32(a.g + 0x38, -3);                /* clamped to 0 */
    ensure(&a);
    CHECK(ensure_runs == 7);
    ensure(&b);                             /* a colliding id gets its own slot */
    ensure(&a);
    ensure(&b);
    CHECK(ensure_runs == 8);
    usleep(260000);                         /* paused: expires */
    ensure(&a);
    CHECK(ensure_runs == 9);
    bs_gfx_stats s;
    bs_gfx_get_stats(&s);
    CHECK(s.ensure_calls == s.ensure_skips + 9 && s.ensure_skips == 5);
}

static int ship_runs;
static float got_a, got_b, got_s0, got_s1;
static uint32_t fake_ship(uint8_t *g, void *list, void *system, float a, float b) {
    (void)g; (void)list; (void)system;
    ship_runs++;
    got_a = a;
    got_b = b;
    return 0x100;
}
static uint64_t fake_scene(void *scene, float s0, float s1) {
    (void)scene;
    got_s0 = s0;
    got_s1 = s1;
    return 5;
}

/* Frame n passes outer s0 = n, s1 = 100 n; the manager hands them down swapped. */
static uint32_t frame(ship *s, int n) {
    CHECK(bs_gfx_scene(NULL, (float)n, 100.0f * n) == 5);
    CHECK(got_s0 == (float)n && got_s1 == 100.0f * n);
    return bs_gfx_ship(s->g, NULL, NULL, 100.0f * n, (float)n);
}

static void test_half_rate(void) {
    static ship a;
    uint8_t *base = calloc(1, 0x35f8200);
    static uint8_t view[0x400];
    put_ptr(base + 0x35f81e0, view);
    bs_gfx_scene_orig = fake_scene;
    bs_gfx_ship_orig = fake_ship;
    bs_gfx_test_reset(base, 0);
    make_ship(&a, 2);                       /* even: runs on even frames */

    ship_runs = 0;
    CHECK(frame(&a, 1) == 0x100 && got_a == 100.0f && got_b == 1.0f);   /* first seen */
    CHECK(frame(&a, 2) == 0x100 && got_a == 200.0f && got_b == 2.0f);   /* second */
    CHECK(frame(&a, 3) == 1 && ship_runs == 2);                         /* skipped */
    CHECK(frame(&a, 4) == 0x100 && got_a == 400.0f + 300.0f && got_b == 4.0f + 3.0f);
    CHECK(frame(&a, 5) == 1 && ship_runs == 3);
    CHECK(frame(&a, 6) == 0x100 && got_a == 600.0f + 500.0f && got_b == 6.0f + 5.0f);
    bs_gfx_stats s;
    bs_gfx_get_stats(&s);
    CHECK(s.half_calls == 6 && s.half_skips == 2 && s.half_inelig == 2);

    int n = 7;                              /* odd frames skip while eligible */
    struct { int off; int size; } flags[] = { { 0x1e8, 4 }, { 0x1ec, 1 }, { 0x20, 1 },
                                              { 0xa8, 1 }, { 0x21, 1 }, { 0x1b4, 4 } };
    for (unsigned k = 0; k < sizeof flags / sizeof *flags; k++, n += 2) {
        a.g[flags[k].off] = 1;
        CHECK(frame(&a, n) == 0x100 && got_a == 100.0f * n && got_b == (float)n);
        a.g[flags[k].off] = 0;
        frame(&a, n + 1);
    }
    for (int k = 0; k < 2; k++) frame(&a, n++);
    if (!(n & 1)) frame(&a, n++);
    CHECK(frame(&a, n) == 1);               /* eligible again */
    n += 2;
    put_f32(a.g + 0x118, 300.0f);           /* 6.7 px: too big */
    CHECK(frame(&a, n) == 0x100);
    put_f32(a.g + 0x118, 1000.0f);
    n += 2;
    px_per_ratio = 0.0f;                    /* no camera measured yet */
    CHECK(frame(&a, n) == 0x100);
    px_per_ratio = 1000.0f;
    n += 2;
    put_f32(a.def + 0x1a0, 0.0f);
    CHECK(frame(&a, n) == 0x100);
    put_f32(a.def + 0x1a0, 2.0f);
    n += 2;
    put_f32(a.g + 0x228, 0.0f);
    CHECK(frame(&a, n) == 0x100);
    put_f32(a.g + 0x228, 1.0f);
    n += 2;
    put_ptr(base + 0x35f81e0, NULL);
    CHECK(frame(&a, n) == 0x100);
    put_ptr(base + 0x35f81e0, view);
    n += 2;
    CHECK(frame(&a, n) == 1);
    put_ptr(a.sections + 8, a.entity2);     /* new entity: two frames again */
    n += 2;
    CHECK(frame(&a, n) == 0x100);
    n += 10;                                /* a gap (system switch) too */
    if (!(n & 1)) n++;
    CHECK(frame(&a, n) == 0x100);
    put_ptr(a.sections + 8, NULL);
    n += 2;
    CHECK(frame(&a, n) == 0x100);
    free(base);
}

/* ---- installation: foreign bytes, then the real game's ----------------------- */

static uint8_t *image_copy(size_t size) {
    uint8_t *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    assert(m != MAP_FAILED);
    return m;
}

static void test_install(void) {
    const size_t size = 0x2600000;
    setenv("BS_GFX_SCAN_TICK", "1", 1);
    setenv("BS_LOCATOR_MEMO", "1", 1);
    setenv("BS_ENTITY_ENSURE_TICK", "1", 1);
    setenv("BS_SHIP_HALF_RATE", "1", 1);
    bs_gfx_opt_set_log(quiet);
    unsigned requested, installed;
    uint8_t *empty = image_copy(size);
    bs_gfx_opt_init(empty);
    bs_gfx_opt_counts(&requested, &installed);
    CHECK(requested == 4 && installed == 0);

    char path[1024];
    const char *dir = getenv("STELLARIS_DIR"), *home = getenv("HOME");
    if (dir) snprintf(path, sizeof path, "%s/stellaris.app/Contents/MacOS/stellaris", dir);
    else snprintf(path, sizeof path, "%s/Library/Application Support/Steam/steamapps/common/"
                  "Stellaris/stellaris.app/Contents/MacOS/stellaris", home ? home : "");
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("(game binary not found: patch sites not verified)\n");
        return;
    }
    struct fat_header fh;
    struct fat_arch fa;
    long off = -1;
    if (fread(&fh, sizeof fh, 1, f) == 1 && fh.magic == FAT_CIGAM)
        for (uint32_t i = 0; i < OSSwapInt32(fh.nfat_arch); i++)
            if (fread(&fa, sizeof fa, 1, f) == 1 &&
                (cpu_type_t)OSSwapInt32((uint32_t)fa.cputype) == CPU_TYPE_ARM64)
                off = (long)OSSwapInt32(fa.offset);
    uint8_t *game = image_copy(size);
    CHECK(off >= 0 && !fseek(f, off, SEEK_SET) && fread(game, 1, size, f) == size);
    fclose(f);
    bs_gfx_opt_set_log(NULL);               /* print the verified lines */
    bs_gfx_opt_init(game);
    bs_gfx_opt_counts(&requested, &installed);
    CHECK(requested == 4 && installed == 4);
    bs_gfx_opt_print_stats("test");
    CHECK((uintptr_t)bs_gfx_ensure_orig == (uintptr_t)game + 0x1b3aec4);
    CHECK((uintptr_t)bs_gfx_scene_orig == (uintptr_t)game + 0x17f74f8);
    CHECK((uintptr_t)bs_gfx_ship_orig == (uintptr_t)game + 0x1b3cbbc);
}

int main(void) {
    test_bl_insn();
    printf("bl_insn: done (%d failures)\n", failures);
    test_scan();
    printf("U1 scan_tick: done (%d failures)\n", failures);
    test_locator();
    printf("U2 locator_memo: done (%d failures)\n", failures);
    test_ensure();
    printf("U3 entity_ensure: done (%d failures)\n", failures);
    test_half_rate();
    printf("U4 ship_half_rate: done (%d failures)\n", failures);
    fflush(stdout);
    test_install();
    printf("test_gfx: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
