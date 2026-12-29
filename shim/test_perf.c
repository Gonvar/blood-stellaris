/*
 * Unit tests for the Phase 2B kernels. Where the installed game is found
 * (STELLARIS_BIN, else the Steam default) the replacements are also compared
 * with the game's own instruction bytes, executed from a private copy.
 */
#include <libkern/OSByteOrder.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "perf.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

/* ---- the game binary ---------------------------------------------------- */

static FILE *g_bin;
static long g_slice;

static void open_game(void) {
    char path[1024];
    const char *env = getenv("STELLARIS_BIN"), *home = getenv("HOME");
    if (env && *env) snprintf(path, sizeof path, "%s", env);
    else snprintf(path, sizeof path, "%s/Library/Application Support/Steam/steamapps/"
                  "common/Stellaris/stellaris.app/Contents/MacOS/stellaris", home ? home : "");
    FILE *f = fopen(path, "rb");
    if (!f) return;
    struct fat_header fh;
    if (fread(&fh, sizeof fh, 1, f) != 1 || OSSwapBigToHostInt32(fh.magic) != FAT_MAGIC) {
        fclose(f);
        return;
    }
    for (uint32_t i = 0; i < OSSwapBigToHostInt32(fh.nfat_arch); i++) {
        struct fat_arch a;
        if (fread(&a, sizeof a, 1, f) != 1) break;
        if (OSSwapBigToHostInt32(a.cputype) == CPU_TYPE_ARM64) {
            g_bin = f;
            g_slice = OSSwapBigToHostInt32(a.offset);
            return;
        }
    }
    fclose(f);
}

/* Game bytes at an image offset, only if they are the verified build. */
static bool game_bytes(uint64_t offset, void *out, size_t len, uint64_t want) {
    if (!g_bin || fseek(g_bin, g_slice + (long)offset, SEEK_SET) ||
        fread(out, 1, len, g_bin) != len)
        return false;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < len; i++) h = (h ^ ((uint8_t *)out)[i]) * 0x100000001b3ull;
    return h == want;
}

static void *make_code(const void *code, size_t len) {
    const size_t page = (size_t)getpagesize();
    void *p = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED) exit(2);
    memcpy(p, code, len);
    if (mprotect(p, page, PROT_READ | PROT_EXEC)) exit(2);
    sys_icache_invalidate(p, len);
    return p;
}

/* ---- sine --------------------------------------------------------------- */

/* The game's algorithm at +0x272efa4, overflow guards included. */
static int64_t mulfix_safe(int64_t a, int64_t b) {
    const int64_t hi = a > b ? a : b, lo = a > b ? b : a;
    return hi / 100000 * lo + hi % 100000 * lo / 100000;
}

static bool small(int64_t v) { return v >= -3037000499 && v < 3037000500; }

static uint64_t model_sin(const int64_t *p) {
    const int64_t x = *p;
    const int64_t x2 = small(x)
        ? (int64_t)((uint64_t)(x * x) / 100000) : mulfix_safe(x, x);
    const int64_t x3 = small(x) && small(x2) ? x2 * x / 100000 : mulfix_safe(x2, x);
    const int64_t x4 = small(x) && small(x3) ? x3 * x / 100000 : mulfix_safe(x3, x);
    const int64_t x5 = small(x) && small(x4) ? x4 * x / 100000 : mulfix_safe(x4, x);
    return (uint64_t)(x5 / 120 + (x3 / -6 + x));
}

static void test_sin(void) {
    static uint32_t code[0x150 / 4];
    bs_sin_fn game = NULL;
    if (game_bytes(0x272efa4, code, sizeof code, 0x817dda010dbb5602ull))
        game = (bs_sin_fn)make_code(code, sizeof code);
    bs_sin_orig = game ? game : model_sin;

    uint64_t mismatch = 0, model_mismatch = 0;
    for (int64_t x = 0; x <= 157081; x++) {
        const uint64_t fast = bs_fast_sin(&x);
        mismatch += fast != bs_sin_orig(&x);
        model_mismatch += fast != model_sin(&x);
    }
    CHECK(mismatch == 0 && model_mismatch == 0);
    printf("  sin: 157082 inputs, mismatches vs %s=%llu, vs C model=%llu\n",
           game ? "game bytes" : "C model", mismatch, model_mismatch);

    /* Outside the range the original must be used. */
    uint64_t out = 0;
    for (int i = 0; i < 200000; i++) {
        int64_t x = i < 100000 ? -(int64_t)(rnd() % 400000) - 1
                               : 157082 + (int64_t)(rnd() % 4000000000ull);
        out += bs_fast_sin(&x) != model_sin(&x);
    }
    CHECK(out == 0);
}

/* ---- integer square root ------------------------------------------------- */

typedef uint64_t (*sqrt_fn)(uint64_t);

static sqrt_fn make_sqrt(unsigned rn, unsigned rd) {
    uint32_t code[BS_SQRT_WORDS + 3];
    code[0] = 0xAA0003E0u | rn;                     /* mov Xn, x0 */
    bs_sqrt_words(rn, rd, &code[1]);
    code[BS_SQRT_WORDS + 1] = 0xAA0003E0u | (rd << 16); /* mov x0, Xd */
    code[BS_SQRT_WORDS + 2] = 0xD65F03C0u;          /* ret */
    return (sqrt_fn)make_code(code, sizeof code);
}

static uint64_t isqrt_exact(uint64_t n) {
    uint64_t r = 0;
    for (uint64_t bit = 1ull << 31; bit; bit >>= 1) {
        const uint64_t t = r | bit;
        if ((unsigned __int128)t * t <= n) r = t;
    }
    return r;
}

static void test_sqrt(void) {
    static const unsigned regs[3][2] = { { 9, 8 }, { 8, 9 }, { 9, 14 } };
    const uint64_t kmax = 3037000499ull;            /* isqrt(INT64_MAX) */
    for (int v = 0; v < 3; v++) {
        sqrt_fn f = make_sqrt(regs[v][0], regs[v][1]);
        uint64_t bad = 0, n_tested = 0, r = 0;
#define ONE(n, want) do { bad += f(n) != (want); n_tested++; } while (0)
        for (uint64_t n = 0; n <= 10000000; n++) {
            if ((r + 1) * (r + 1) <= n) r++;
            ONE(n, r);
        }
        /* Both sides of every perfect square that can matter. */
        for (uint64_t i = 0; i < 3000000; i++) {
            const uint64_t k = i < 1000000 ? kmax - i          /* up to ~2^63 */
                             : i < 2000000 ? (1ull << 31) - 500000 + (i - 1000000)
                             : 2 + rnd() % (kmax - 2);
            ONE(k * k - 1, k - 1);
            ONE(k * k, k);
            ONE(k * k + 1, k);
        }
        for (int i = 0; i < 2000000; i++) {
            const uint64_t n = rnd() >> (1 + rnd() % 40);
            ONE(n, isqrt_exact(n));
        }
        const uint64_t edges[] = { 0, 1, 2, 3, 4, 1ull << 62, (1ull << 62) - 1,
                                   INT64_MAX, INT64_MAX - 1 };
        for (size_t i = 0; i < sizeof edges / sizeof *edges; i++)
            ONE(edges[i], isqrt_exact(edges[i]));
#undef ONE
        CHECK(bad == 0);
        printf("  sqrt x%u->x%u: %llu inputs, mismatches=%llu\n", regs[v][0],
               regs[v][1], n_tested, bad);
    }
}

/* ---- modifier id scan ---------------------------------------------------- */

typedef int64_t (*modscan_fn)(const void *, const void *, uint32_t);
typedef struct { uint8_t dist, pad[3]; int32_t key, value; } hslot;

#define ADRP_SPAN (8805ull * 4096)      /* distance of the original's ADRP */

/* Original code at its own page offset, with its global at the ADRP target. */
static modscan_fn load_game_modscan(const uint64_t **global) {
    static uint32_t code[0x1cc / 4];
    if (!game_bytes(0x1344638, code, sizeof code, 0xb150241957bced32ull)) return NULL;
    const size_t page = (size_t)getpagesize();
    uint8_t *region = mmap(NULL, ADRP_SPAN + page, PROT_READ | PROT_WRITE,
                           MAP_ANON | MAP_PRIVATE, -1, 0);
    if (region == MAP_FAILED) return NULL;
    memcpy(region + 0x638, code, sizeof code);
    if (mprotect(region, page, PROT_READ | PROT_EXEC)) return NULL;
    sys_icache_invalidate(region + 0x638, sizeof code);
    *global = (const uint64_t *)(region + ADRP_SPAN + 0xa88);
    return (modscan_fn)(region + 0x638);
}

static void test_modscan(void) {
    enum { NIDS = 700, MAXN = 64, MASK = 15 };
    static uint8_t defs[NIDS * 0x98];
    static uint8_t obj[0x9e0], table[0x40];
    static int32_t ids[MAXN];
    static struct { int64_t v, pad; } values[MAXN];
    static hslot slots[MASK + 600];
    const uint64_t *global;
    modscan_fn game = load_game_modscan(&global);
    if (!game) {
        printf("  modscan: game binary not available, SKIPPED\n");
        return;
    }
    static const uint64_t *defs_ptr;
    defs_ptr = (const uint64_t *)(const void *)defs;
    memcpy((void *)global, &defs_ptr, 8);
    bs_modscan_defs_slot = global;

    void *p;
    p = ids;    memcpy(table + 0x10, &p, 8);
    p = values; memcpy(table + 0x38, &p, 8);
    p = slots;  memcpy(obj + 0x9c8, &p, 8);
    const uint32_t mask = MASK;
    memcpy(obj + 0x9d4, &mask, 4);

    uint64_t bad = 0, cases = 0;
    for (int round = 0; round < 40000; round++) {
        const int32_t n = (int32_t)(rnd() % (MAXN + 2)) - 1;
        memcpy(table + 0x1c, &n, 4);
        /* A small id pool gives hits, misses and duplicates; 607 is the
         * game's default companion id. */
        const uint32_t pool = 8 + rnd() % 90;
        for (int i = 0; i < MAXN; i++) {
            ids[i] = rnd() % 16 == 0 ? 607 : (int32_t)(rnd() % pool);
            values[i].v = (int64_t)(rnd() % 400000) - 200000;
            if (rnd() % 8 == 0) values[i].v = (int64_t)rnd() >> 2;
        }
        for (int i = 0; i < NIDS; i++) defs[i * 0x98 + 0x90] = (uint8_t)rnd();
        for (size_t i = 0; i < sizeof slots / sizeof *slots; i++) {
            slots[i].dist = i >= MASK + 400 ? 0 : (uint8_t)(rnd() % 6);
            slots[i].key = (int32_t)(rnd() % pool);
            slots[i].value = rnd() % 4 == 0 ? 607 : (int32_t)(rnd() % pool);
        }
        obj[0x9d8] = (uint8_t)(rnd() % 8);
        for (int q = 0; q < 16; q++, cases++) {
            const uint32_t id = rnd() % 32 == 0 ? 607 : (uint32_t)(rnd() % pool);
            bad += bs_fast_modscan(obj, table, id) != game(obj, table, id);
        }
    }
    CHECK(bad == 0);
    printf("  modscan: %llu randomized lookups vs game bytes, mismatches=%llu\n",
           cases, bad);
}

/* ---- opinion cache ------------------------------------------------------- */

typedef struct { uint8_t pad[0x20]; uint32_t id; } country;
static _Atomic uint64_t g_orig_calls;
static int g_bias;

static int32_t opinion_of(const country *a, const country *b) {
    return (int32_t)(a->id * 7 + b->id * 3) % 2001 - 1000 + g_bias;
}

static uint64_t fake_opinion(void *a, void *b, void *breakdown) {
    (void)breakdown;
    atomic_fetch_add(&g_orig_calls, 1);
    return (uint32_t)opinion_of(a, b);
}

static uint64_t tick_body(void *state, void *cmd) {
    static country a = { .id = 5 }, b = { .id = 9 }, big = { .id = 4096 };
    (void)state;
    (void)cmd;
#define ASK(x, y, bd) ((int32_t)bs_get_opinion(x, y, bd))
    uint64_t n = atomic_load(&g_orig_calls);
    CHECK(ASK(&a, &b, NULL) == opinion_of(&a, &b));
    CHECK(ASK(&a, &b, NULL) == opinion_of(&a, &b));
    CHECK(atomic_load(&g_orig_calls) == n + 1);             /* one miss, one hit */
    CHECK(ASK(&b, &a, NULL) == opinion_of(&b, &a));         /* direction matters */
    CHECK(atomic_load(&g_orig_calls) == n + 2);
    CHECK(ASK(&a, &b, &n) == opinion_of(&a, &b));           /* tooltip bypass */
    CHECK(ASK(&a, &big, NULL) == opinion_of(&a, &big));
    CHECK(ASK(&a, &big, NULL) == opinion_of(&a, &big));
    CHECK(atomic_load(&g_orig_calls) == n + 5);
    static country c = { .id = 11 };
    g_bias = 600000;                                        /* > signed 20 bit */
    CHECK(ASK(&a, &c, NULL) == opinion_of(&a, &c));
    CHECK(ASK(&a, &c, NULL) == opinion_of(&a, &c));
    CHECK(atomic_load(&g_orig_calls) == n + 7);
    g_bias = -5000;                                         /* negative survives */
    static country d = { .id = 12 };
    CHECK(ASK(&a, &d, NULL) == opinion_of(&a, &d));
    CHECK(ASK(&a, &d, NULL) == opinion_of(&a, &d));
    CHECK(atomic_load(&g_orig_calls) == n + 8);
    g_bias = 0;
    return 77;
}

static void *hammer(void *unused) {
    country cs[64] = { 0 };
    (void)unused;
    uint64_t seed = (uintptr_t)&seed, bad = 0;
    for (int i = 0; i < 64; i++) cs[i].id = (uint32_t)i * 63;
    for (int i = 0; i < 300000; i++) {
        seed = seed * 6364136223846793005ull + 1;
        country *a = &cs[seed >> 58], *b = &cs[(seed >> 40) & 63];
        bad += (int32_t)bs_get_opinion(a, b, NULL) != opinion_of(a, b);
    }
    return (void *)(uintptr_t)bad;
}

static uint64_t tick_threads(void *state, void *cmd) {
    (void)state;
    (void)cmd;
    pthread_t t[8];
    for (int i = 0; i < 8; i++) pthread_create(&t[i], NULL, hammer, NULL);
    for (int i = 0; i < 8; i++) {
        void *bad;
        pthread_join(t[i], &bad);
        CHECK(bad == NULL);
    }
    return 0;
}

static void test_opinion(void) {
    static country a = { .id = 5 }, b = { .id = 9 };
    bs_opinion_orig = fake_opinion;
    bs_tick_orig = tick_body;

    uint64_t n = atomic_load(&g_orig_calls);
    bs_get_opinion(&a, &b, NULL);
    bs_get_opinion(&a, &b, NULL);
    CHECK(atomic_load(&g_orig_calls) == n + 2);     /* no caching outside a tick */

    CHECK(bs_tick(NULL, NULL) == 77 && atomic_load(&bs_tick_depth) == 0);
    CHECK(bs_tick(NULL, NULL) == 77);               /* new tick: misses again */

    bs_tick_orig = tick_threads;
    bs_tick(NULL, NULL);
    uint64_t hits, misses, bypasses;
    bs_opinion_counts(&hits, &misses, &bypasses);
    CHECK(hits > 0 && misses > 0 && bypasses > 0);
    printf("  opinion cache: hits=%llu misses=%llu bypasses=%llu\n", hits, misses,
           bypasses);
}

/* ---- worker park and prefetch thunk -------------------------------------- */

static unsigned g_parks;
static void fake_park(uint8_t *slot) { g_parks++; slot[0x70] = 0; }

static void test_park(void) {
    static uint8_t slot[0x78];
    uint64_t hits, misses;
    bs_park_orig = fake_park;
    bs_spin_ticks = 24 * 50;
    bs_spin_only_in_tick = false;
    slot[0x70] = 2;
    bs_worker_park(slot);
    slot[0x70] = 0;
    bs_worker_park(slot);
    bs_worker_counts(&hits, &misses);
    CHECK(g_parks == 2 && hits == 1 && misses == 1);   /* original always runs */
    bs_spin_only_in_tick = true;                       /* idle: no spin */
    bs_worker_park(slot);
    bs_worker_counts(&hits, &misses);
    CHECK(g_parks == 3 && hits == 1 && misses == 1);
}

static uint64_t g_seen;
static void fake_weapon(uint64_t ship) { g_seen = ship; }

/* Call the thunk the way the game's loop does: x8, x20, x22 live. */
static void call_weapon(void *const *array, uint64_t off, uint64_t end, uint64_t ship) {
    register uint64_t x0 __asm__("x0") = ship;
    register void *const *x8 __asm__("x8") = array;
    register uint64_t x20 __asm__("x20") = end;
    register uint64_t x22 __asm__("x22") = off;
    __asm__ volatile("bl _bs_weapon_prefetch_thunk"
                     : "+r"(x0), "+r"(x8), "+r"(x20), "+r"(x22) :
                     : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x9", "x10", "x11",
                       "x12", "x13", "x14", "x15", "x16", "x17", "x30", "memory", "cc");
}

static void test_prefetch(void) {
    static void *ships[16];
    static uint8_t ship[0x1000];
    for (int i = 0; i < 16; i++) ships[i] = i == 9 ? NULL : ship;
    bs_weapon_orig = (void *)fake_weapon;
    for (uint64_t i = 0; i < 16; i++) {
        call_weapon(ships, i * 8, sizeof ships, 1000 + i);
        CHECK(g_seen == 1000 + i);
    }
    CHECK(bs_prefetch_calls == 16);
}

int main(void) {
    open_game();
    test_sin();
    test_sqrt();
    test_modscan();
    test_opinion();
    test_park();
    test_prefetch();
    printf("test_perf: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
