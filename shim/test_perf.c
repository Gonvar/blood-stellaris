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
#define GEN_ID 234881042u      /* a real id from the TEST save */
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
    static country a = { .id = 5 }, b = { .id = 9 }, gen = { .id = GEN_ID },
        slot_reused = { .id = GEN_ID + (1u << 24) }, none = { .id = UINT32_MAX };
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
    CHECK(ASK(&a, &gen, NULL) == opinion_of(&a, &gen));     /* generation ids cache */
    CHECK(ASK(&a, &gen, NULL) == opinion_of(&a, &gen));
    CHECK(atomic_load(&g_orig_calls) == n + 4);
    CHECK(ASK(&a, &slot_reused, NULL) == opinion_of(&a, &slot_reused));
    CHECK(ASK(&a, &none, NULL) == opinion_of(&a, &none));   /* invalid id bypass */
    CHECK(atomic_load(&g_orig_calls) == n + 6);
    static country c = { .id = 11 };
    g_bias = 600000;                                        /* > signed 20 bit */
    CHECK(ASK(&a, &c, NULL) == opinion_of(&a, &c));
    CHECK(ASK(&a, &c, NULL) == opinion_of(&a, &c));
    CHECK(atomic_load(&g_orig_calls) == n + 8);
    g_bias = -5000;                                         /* negative survives */
    static country d = { .id = 12 };
    CHECK(ASK(&a, &d, NULL) == opinion_of(&a, &d));
    CHECK(ASK(&a, &d, NULL) == opinion_of(&a, &d));
    CHECK(atomic_load(&g_orig_calls) == n + 9);
    g_bias = 0;
    return 77;
}

static void *hammer(void *unused) {
    country cs[64] = { 0 };
    (void)unused;
    uint64_t seed = (uintptr_t)&seed, bad = 0;
    for (int i = 0; i < 64; i++) cs[i].id = (uint32_t)i * 63 | (uint32_t)(i % 3 * 14) << 24;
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
    uint64_t why[BS_OPINION_BYPASS_KINDS];
    bs_opinion_bypass_counts(why);
    CHECK(why[BS_BYPASS_BREAKDOWN] == 2 && why[BS_BYPASS_NOTICK] == 2);
    CHECK(why[BS_BYPASS_ID] == 2 && why[BS_BYPASS_VAL] == 4);
    printf("  opinion cache: hits=%llu misses=%llu bypasses=%llu\n", hits, misses,
           bypasses);
}

/* ---- per-ship targeting copy patch --------------------------------------- */

static void test_target_copy(void) {
    enum { SITE = 100, TAIL = 31, WORDS = 256 };
    static const uint32_t old[5] = { 0x91004101, 0x910123E0, 0x9400066E, 0x14000018,
                                     0xF00157C8 };
    static const uint32_t want[5] = { 0x91004102, 0xAA1603E0, 0xAA1703E1, 0x1400001B,
                                      0x17FFFFAB };
    static const unsigned where[5] = { 0, 1, 2, 3, TAIL };
    uint32_t image[WORDS];
    for (int i = 0; i < WORDS; i++) image[i] = 0xD503201F;
    for (int i = 0; i < 5; i++) image[SITE + where[i]] = old[i];

    for (int bad = 0; bad <= 5; bad++) {        /* 5 = no mismatch */
        uint32_t code[WORDS];
        memcpy(code, image, sizeof code);
        if (bad < 5) code[SITE + where[bad]] ^= 1;
        uint32_t *p = make_code(code, sizeof code);
        const bs_hook_status rc =
            bs_no_target_copy(p + SITE, (uintptr_t)p, (uintptr_t)(p + WORDS));
        if (bad < 5) {
            CHECK(rc == BS_HOOK_E_STATE && !memcmp(p, code, sizeof code));
        } else {
            CHECK(rc == BS_HOOK_OK);
            for (int i = 0; i < 5; i++) code[SITE + where[i]] = want[i];
            CHECK(!memcmp(p, code, sizeof code));
        }
    }

    /* The original words are what the installed game really has. */
    uint32_t real[TAIL + 1];
    if (g_bin && !fseek(g_bin, g_slice + 0x844c14, SEEK_SET) &&
        fread(real, sizeof real, 1, g_bin) == 1) {
        for (int i = 0; i < 5; i++) CHECK(real[where[i]] == old[i]);
    } else {
        printf("  no_target_copy: game binary not available, words not checked\n");
    }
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

/* ---- Phase 4B kernels ---------------------------------------------------- */

static uint8_t g_sched_out[0x20];
static int32_t g_fake_chunk;
static void *fake_sched(void *out, uint64_t begin, uint64_t end, uint64_t mode,
                        uint64_t max_jobs, const void *pool) {
    (void)begin; (void)end; (void)mode; (void)max_jobs; (void)pool;
    const int32_t jobs = 11;
    memcpy((uint8_t *)out + 0x14, &jobs, 4);
    memcpy((uint8_t *)out + 0x18, &g_fake_chunk, 4);
    return out;
}

static int32_t word_at(int off) {
    int32_t v;
    memcpy(&v, g_sched_out + off, 4);
    return v;
}

static int32_t clamp_one(int32_t chunk, int32_t limit) {
    g_fake_chunk = chunk;
    bs_ship_chunk = limit;
    CHECK(bs_ship_sched(g_sched_out, 0, 100, 1, ~0ull, NULL) == g_sched_out);
    return word_at(0x18);
}

static uint64_t sched_in_tick(void *state, void *cmd) {
    (void)cmd;
    bs_fill_sched(g_sched_out, 0, 100, 1, ~0ull, NULL);
    *(int32_t *)state = word_at(0x14);
    return 0;
}

static void test_chunk(void) {
    bs_sched_orig = fake_sched;
    CHECK(clamp_one(452, 16) == 16 && clamp_one(16, 16) == 16 && clamp_one(3, 16) == 3);
    CHECK(clamp_one(-1, 16) == -1 && clamp_one(452, 0) == 452);
    uint64_t calls, clamped;
    bs_chunk_counts(&calls, &clamped);
    CHECK(calls == 5 && clamped == 1);
    /* Serial only with the live memo, never in shadow mode or without it. */
    bs_tick_orig = sched_in_tick;
    static const int32_t want[3] = { 11, 1, 11 };
    for (int mode = BS_TARGET_OFF; mode <= BS_TARGET_SHADOW; mode++) {
        bs_target_memo_mode = (bs_target_mode)mode;
        int32_t jobs = 0;
        bs_tick(&jobs, NULL);
        CHECK(jobs == want[mode]);
    }
    bs_target_memo_mode = BS_TARGET_OFF;
}

/* A stand-in for +0xd9cc48: same inputs, same written bytes. */
enum { NSHIPS = 300 };
static uint8_t t_ship[NSHIPS * 64], t_tgt[NSHIPS * 64], t_struct[0xa0];
static int64_t t_pos[2];
static uint64_t t_closure[3];
static _Atomic uint64_t t_filled;
static uint64_t t_drift;                    /* a value changing within a tick */

static void fake_fill(const void *closure, int32_t begin, int32_t end) {
    const uint64_t *cl = closure;
    const int64_t *pos = (const int64_t *)cl[2];
    const uint8_t *target = (const uint8_t *)cl[1];
    uint8_t *ships, *tgts;
    memcpy(&ships, target + 0x80, 8);
    memcpy(&tgts, target + 0x98, 8);
    for (int32_t i = begin; i < end; i++) {
        uint8_t *s = ships + i * 64, *t = tgts + i * 64;
        uint32_t id;
        memcpy(&id, s + 0x38, 4);
        const uint64_t h = id * 0x9E3779B97F4A7C15ull;
        const int64_t x = (int64_t)(h % 100000) - 50000, y = (int64_t)(h >> 40) - 8000000;
        const uint64_t dist = (uint64_t)llabs(pos[0] - x) + (uint64_t)llabs(pos[1] - y);
        uint8_t a[64], b[64];
        for (int k = 0; k < 64; k++) a[k] = (uint8_t)(h >> (k % 57)), b[k] = (uint8_t)(a[k] + 3);
        memcpy(a + 0x10, &x, 8);
        memcpy(a + 0x18, &y, 8);
        memcpy(s, a, 8);
        memcpy(s + 0x10, a + 0x10, 0x1e);
        memcpy(s + 0x30, &dist, 8);
        memcpy(s + 0x38, &id, 4);
        memcpy(b + 8, &t_drift, 8);
        memcpy(t, b, 0x38);
        uint16_t flags;
        memcpy(&flags, t + 0x3c, 2);
        flags |= (uint16_t)(h >> 7 & 0x0ff0);
        memcpy(t + 0x3c, &flags, 2);
        atomic_fetch_add(&t_filled, 1);
    }
}

/* Junk in the records, ids and earlier flags as the serial code leaves them. */
static void seed_records(void) {
    for (size_t i = 0; i < sizeof t_ship; i++) t_ship[i] = (uint8_t)rnd(), t_tgt[i] = (uint8_t)rnd();
    for (int i = 0; i < NSHIPS; i++) {
        const uint32_t id = 0x01000000u + (uint32_t)i;
        memcpy(t_ship + i * 64 + 0x38, &id, 4);
    }
    t_pos[0] = (int64_t)(rnd() % 200000) - 100000;
    t_pos[1] = (int64_t)(rnd() % 200000) - 100000;
}

static void *fill_part(void *arg) {
    const int k = (int)(intptr_t)arg;
    bs_target_fill(t_closure, k * NSHIPS / 4, (k + 1) * NSHIPS / 4);
    return NULL;
}

/* Fill once per "attacking fleet"; the memo's result must equal the original's. */
static uint64_t fleets(void *state, void *cmd) {
    (void)cmd;
    static uint8_t ship0[sizeof t_ship], tgt0[sizeof t_tgt], ship1[sizeof t_ship],
        tgt1[sizeof t_tgt];
    for (int fleet = 0; fleet < 6; fleet++) {
        seed_records();
        memcpy(ship0, t_ship, sizeof t_ship);
        memcpy(tgt0, t_tgt, sizeof t_tgt);
        fake_fill(t_closure, 0, NSHIPS);
        memcpy(ship1, t_ship, sizeof t_ship);
        memcpy(tgt1, t_tgt, sizeof t_tgt);
        memcpy(t_ship, ship0, sizeof t_ship);
        memcpy(t_tgt, tgt0, sizeof t_tgt);
        if (*(int *)state) t_drift++;
        const uint64_t before = atomic_load(&t_filled);
        pthread_t t[4];
        for (int k = 0; k < 4; k++) pthread_create(&t[k], NULL, fill_part, (void *)(intptr_t)k);
        for (int k = 0; k < 4; k++) pthread_join(t[k], NULL);
        if (!*(int *)state) {
            CHECK(!memcmp(t_ship, ship1, sizeof t_ship) && !memcmp(t_tgt, tgt1, sizeof t_tgt));
            if (bs_target_memo_mode == BS_TARGET_LIVE && fleet)
                CHECK(atomic_load(&t_filled) - before < NSHIPS / 10);
        }
    }
    return 0;
}

static void test_target_memo(void) {
    bs_fill_orig = fake_fill;
    const uint8_t *ships = t_ship, *tgts = t_tgt;
    memcpy(t_struct + 0x80, &ships, 8);
    memcpy(t_struct + 0x98, &tgts, 8);
    t_closure[1] = (uint64_t)t_struct;
    t_closure[2] = (uint64_t)t_pos;
    bs_tick_orig = fleets;
    int drift = 0;
    bs_memo_counts c;
    bs_target_memo_mode = BS_TARGET_LIVE;
    bs_tick(&drift, NULL);
    bs_target_counts(&c);
    CHECK(c.hits > 1000 && c.shadow_ok == 0 && c.shadow_mismatches == 0);
    bs_target_memo_mode = BS_TARGET_SHADOW;
    const uint64_t before = atomic_load(&t_filled);
    bs_tick(&drift, NULL);
    CHECK(atomic_load(&t_filled) - before == 2 * 6 * NSHIPS);   /* always recomputes */
    bs_target_counts(&c);
    CHECK(c.shadow_ok > 1000 && c.shadow_mismatches == 0 && c.first_diff_off == -1);
    drift = 1;                                              /* staleness is seen */
    bs_tick(&drift, NULL);
    bs_target_counts(&c);
    CHECK(c.shadow_mismatches > 0 && c.first_diff_off == 64 + 8);
    printf("  target memo: hits=%llu misses=%llu shadow_ok=%llu injected_mismatches=%llu\n",
           c.hits, c.misses, c.shadow_ok, c.shadow_mismatches);
    bs_target_memo_mode = BS_TARGET_OFF;
}

static uint64_t g_pair_calls, g_pair_bias;
static uint64_t fake_pair(void *a, void *b) {
    g_pair_calls++;
    return ((uint64_t)a * 3 + (uint64_t)b + g_pair_bias) >> 3 & 0xffff;
}

static uint64_t pair_body(void *state, void *cmd) {
    (void)state; (void)cmd;
    static uint64_t a[1], b[1];
    const uint64_t n = g_pair_calls, ab = fake_pair(a, b), ba = fake_pair(b, a);
    CHECK(bs_country_flags(a, b) == ab && bs_country_flags(a, b) == ab);
    CHECK(bs_country_flags(b, a) == ba);                    /* direction matters */
    CHECK(g_pair_calls == n + 4);
    CHECK(bs_country_flags(NULL, b) == fake_pair(NULL, b)); /* odd input bypasses */
    CHECK(g_pair_calls == n + 6);
    return 0;
}

static void test_pair(void) {
    static uint64_t a[1], b[1];
    bs_pair_orig = fake_pair;
    const uint64_t n = g_pair_calls;
    bs_country_flags(a, b);
    bs_country_flags(a, b);
    CHECK(g_pair_calls == n + 2);                   /* nothing outside a tick */
    bs_tick_orig = pair_body;
    bs_tick(NULL, NULL);
    g_pair_bias = 800;
    bs_tick(NULL, NULL);                            /* new tick: fresh values */
    uint64_t hits, misses, bypasses;
    bs_pair_counts(&hits, &misses, &bypasses);
    CHECK(hits == 2 && misses == 4 && bypasses == 4);
}

static uint64_t g_damage_calls, g_damage_bias;
static void fake_damage(void *ship, uint64_t *io, const uint64_t *ctx, uint64_t key,
                        void *weapon) {
    g_damage_calls++;
    const uint64_t *a = (const uint64_t *)ctx[11];
    for (int i = 0; i < 7; i++)
        io[i] = io[i] * 3 + ctx[i] + key + (uint64_t)ship + (uint64_t)weapon + g_damage_bias +
                (a && key >> 32 & 1 ? a[0] : 0);
}

static uint64_t g_table[6], g_ctx[14];
static void damage_case(uint64_t key, uint64_t seed, bool expect_call) {
    uint64_t got[14], want[14];
    for (int i = 0; i < 14; i++) got[i] = want[i] = seed + (uint64_t)i;
    fake_damage((void *)8, want, g_ctx, key, (void *)16);
    const uint64_t n = g_damage_calls;
    bs_damage((void *)8, got, g_ctx, key, (void *)16);
    CHECK(!memcmp(got, want, sizeof got));          /* 0x38..0x6f untouched */
    CHECK((g_damage_calls != n) == expect_call);
}

static uint64_t damage_body(void *state, void *cmd) {
    (void)state; (void)cmd;
    const uint64_t key = 1ull << 32 | 77;
    g_ctx[11] = (uint64_t)g_table;
    damage_case(key, 100, true);
    damage_case(key, 100, false);
    damage_case(key, 200, true);                    /* other input values */
    g_ctx[2]++;
    damage_case(key, 200, true);                    /* context rebuilt in place */
    g_table[0]++;
    damage_case(key, 200, true);                    /* a selected table word */
    g_table[5]++;
    damage_case(key, 200, false);                   /* an unselected one */
    damage_case(key + 1, 200, true);
    return 0;
}

static uint64_t damage_shadowed(void *state, void *cmd) {
    (void)state; (void)cmd;
    g_ctx[11] = 0;
    damage_case(5, 1, true);
    damage_case(5, 1, true);
    uint64_t io[14] = { 1, 2, 3, 4, 5, 6, 7 };      /* the inputs of the hit */
    g_damage_bias = 1;                              /* same key, new answer */
    bs_damage((void *)8, io, g_ctx, 5, (void *)16);
    g_damage_bias = 0;
    return 0;
}

static void test_damage(void) {
    bs_damage_orig = fake_damage;
    damage_case(5, 1, true);
    damage_case(5, 1, true);                        /* nothing outside a tick */
    bs_tick_orig = damage_body;
    bs_tick(NULL, NULL);
    bs_tick(NULL, NULL);                            /* new tick: misses again */
    uint64_t hits, misses, bad;
    bs_damage_counts(&hits, &misses, &bad);
    CHECK(hits == 4 && misses == 10 && bad == 0);
    bs_damage_shadow = true;
    bs_tick_orig = damage_shadowed;
    bs_tick(NULL, NULL);
    bs_damage_counts(&hits, &misses, &bad);
    CHECK(bad > 0);
    bs_damage_shadow = false;
}

static uint32_t g_cut_index;
static uint32_t fake_is_last(uint32_t i) { g_cut_index = i; return i == 3; }
static uint64_t g_poll_args;
static uint64_t fake_poll(uint64_t a, uint64_t b) { g_poll_args = a * 100 + b; return 9; }

static void test_poll_cut(void) {
    bs_deadline_is_last = fake_is_last;
    bs_deadline_next = (void *)fake_poll;
    for (uint64_t i = 0; i < 6; i++) {
        register uint64_t x0 __asm__("x0") = 7;
        register uint64_t x1 __asm__("x1") = i;
        register uint64_t x20 __asm__("x20") = i;
        register uint64_t x21 __asm__("x21") = 16;
        __asm__ volatile("bl _bs_poll_cut_thunk"
                         : "+r"(x0), "+r"(x1), "+r"(x20), "+r"(x21) :
                         : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                           "x12", "x13", "x14", "x15", "x16", "x17", "x30", "memory", "cc");
        CHECK(x0 == 9 && g_poll_args == 700 + i && g_cut_index == i);
        CHECK(x21 == (i == 3 ? 4u : 16u) && x20 == i);
    }
}

int main(void) {
    open_game();
    test_sin();
    test_sqrt();
    test_modscan();
    test_opinion();
    test_target_copy();
    test_park();
    test_prefetch();
    test_chunk();
    test_target_memo();
    test_pair();
    test_damage();
    test_poll_cut();
    printf("test_perf: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
