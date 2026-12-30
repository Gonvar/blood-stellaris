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
#include <sched.h>
#include <stddef.h>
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

/* ---- wake one ------------------------------------------------------------ */

/* The game's slot: std::mutex at +0, condition_variable at +0x40, flag +0x70. */
typedef struct {
    _Alignas(8) pthread_mutex_t mutex;
    pthread_cond_t cv;
    uint8_t flag;
} wslot;
_Static_assert(offsetof(wslot, cv) == 0x40 && offsetof(wslot, flag) == 0x70 &&
               sizeof(wslot) == 0x78, "slot layout");
#define NWORKERS 3
static wslot g_slots[NWORKERS];
static struct { wslot *slots; uint8_t pad[0x10]; int32_t count; } g_pool = {
    .slots = g_slots, .count = NWORKERS };
static _Atomic unsigned g_real_parks, g_orig_wakes, g_returns;
static _Atomic int g_pending, g_stop;

/* +0x2795a94 */
static void game_park(uint8_t *p) {
    wslot *s = (wslot *)(void *)p;
    atomic_fetch_add(&g_real_parks, 1);
    pthread_mutex_lock(&s->mutex);
    if (s->flag != 2) {
        __atomic_store_n(&s->flag, 1, __ATOMIC_RELAXED);
        while (s->flag != 2) pthread_cond_wait(&s->cv, &s->mutex);
    }
    __atomic_store_n(&s->flag, 0, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&s->mutex);
}

static bool flag_slot(wslot *s) {
    pthread_mutex_lock(&s->mutex);
    const uint8_t old = s->flag;
    __atomic_store_n(&s->flag, 2, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&s->mutex);
    if (old == 1) pthread_cond_broadcast(&s->cv);
    return old == 1;
}

/* +0x2795c70 */
static void game_wake(uint8_t *pool, uint32_t mode) {
    atomic_fetch_add(&g_orig_wakes, 1);
    CHECK(pool == (uint8_t *)&g_pool);
    if (mode > 1) return;
    if (!mode)
        for (int i = 0; i < NWORKERS; i++)
            if (__atomic_load_n(&g_slots[i].flag, __ATOMIC_SEQ_CST) == 1) {
                flag_slot(&g_slots[i]);
                return;
            }
    for (int i = 0; i < NWORKERS; i++) flag_slot(&g_slots[i]);
}

static void *one_park(void *slot) {
    bs_worker_park(slot);
    atomic_fetch_add(&g_returns, 1);
    return NULL;
}

/* The game's worker: take all work, park, look again. */
static void *worker(void *slot) {
    while (!atomic_load(&g_stop)) {
        for (int n = atomic_load(&g_pending); n > 0;)
            if (atomic_compare_exchange_weak(&g_pending, &n, n - 1)) n = atomic_load(&g_pending);
        bs_worker_park(slot);
    }
    return NULL;
}

static void wait_ticks(uint64_t ticks) {
    const uint64_t end = __builtin_arm_rsr64("cntvct_el0") + ticks;
    while (__builtin_arm_rsr64("cntvct_el0") < end) __builtin_arm_yield();
}

static void test_wake_one(void) {
    uint8_t *const pool = (uint8_t *)&g_pool;
    for (int i = 0; i < NWORKERS; i++) {
        pthread_mutex_init(&g_slots[i].mutex, NULL);
        pthread_cond_init(&g_slots[i].cv, NULL);
    }
    bs_park_orig = game_park;
    bs_wake_orig = game_wake;
    bs_wake_one_opt = true;
    bs_spin_only_in_tick = false;
    bs_spin_ticks = 24000000ull * 5;        /* 5 s: only a wake ends it */
    bs_wake_stats s0, s;
    bs_wake_counts(&s0);

    /* A spinner is woken with no lock, no park and no call to the game. */
    pthread_t t[NWORKERS];
    pthread_create(&t[0], NULL, one_park, &g_slots[1]);
    while (!atomic_load(&bs_spinning_workers)) usleep(100);
    CHECK(!pthread_mutex_lock(&g_slots[1].mutex));      /* held: a lock would hang */
    bs_wake_one(pool, 0);
    pthread_join(t[0], NULL);
    pthread_mutex_unlock(&g_slots[1].mutex);
    bs_wake_counts(&s);
    CHECK(s.spin_wakes - s0.spin_wakes == 1 && !atomic_load(&g_orig_wakes) &&
          !atomic_load(&g_real_parks) && !atomic_load(&bs_spinning_workers) &&
          g_slots[1].flag == 0);

    /* Nobody spinning: the game's path, counted by what it will find. */
    bs_wake_one(pool, 0);                               /* flags all: fallback */
    for (int i = 0; i < NWORKERS; i++) CHECK(g_slots[i].flag == 2);
    g_slots[0].flag = 1;
    bs_wake_one(pool, 0);                               /* a parked one */
    bs_wake_one(pool, 1);                               /* other modes: untouched */
    bs_wake_counts(&s);
    CHECK(atomic_load(&g_orig_wakes) == 3 && s.calls - s0.calls == 3 &&
          s.fallbacks - s0.fallbacks == 1 && s.lock_wakes - s0.lock_wakes == 1);
    for (int i = 0; i < NWORKERS; i++) g_slots[i].flag = 0;

    /* A spinner of another pool is not this pool's to wake. */
    static wslot other;
    pthread_mutex_init(&other.mutex, NULL);
    pthread_cond_init(&other.cv, NULL);
    pthread_create(&t[0], NULL, one_park, &other);
    while (!atomic_load(&bs_spinning_workers)) usleep(100);
    bs_wake_one(pool, 0);
    bs_wake_counts(&s);
    CHECK(s.spin_wakes - s0.spin_wakes == 1 && atomic_load(&g_returns) == 1);
    __atomic_store_n(&other.flag, 2, __ATOMIC_RELEASE); /* the game's own signal */
    pthread_join(t[0], NULL);
    for (int i = 0; i < NWORKERS; i++) g_slots[i].flag = 0;

    /* No lost wake: publish, wake one, and someone has to take it. The spin is
     * short and the gap varies, so wakes land all around the spin's end. */
    bs_spin_ticks = 48;                                 /* 2 us */
    bs_wake_counts(&s0);
    for (int i = 0; i < NWORKERS; i++) pthread_create(&t[i], NULL, worker, &g_slots[i]);
    const unsigned rounds = 100000;
    unsigned lost = 0;
    for (unsigned i = 0; i < rounds && !lost; i++) {
        wait_ticks(rnd() % 200);
        atomic_fetch_add(&g_pending, 1);
        bs_wake_one(pool, 0);
        const uint64_t end = __builtin_arm_rsr64("cntvct_el0") + 24000000ull * 2;
        while (atomic_load(&g_pending) && __builtin_arm_rsr64("cntvct_el0") < end) sched_yield();
        lost += atomic_load(&g_pending) != 0;
    }
    CHECK(!lost);
    atomic_store(&g_stop, 1);
    game_wake(pool, 1);
    for (int i = 0; i < NWORKERS; i++) pthread_join(t[i], NULL);
    bs_wake_counts(&s);
    CHECK(s.spin_wakes > s0.spin_wakes);
    printf("  wake one: %u wakes, %llu lock-free, %llu to a parked worker, %llu fallbacks, "
           "%u lost\n", rounds, s.spin_wakes - s0.spin_wakes, s.lock_wakes - s0.lock_wakes,
           s.fallbacks - s0.fallbacks, lost);
    bs_wake_one_opt = false;
    bs_spin_ticks = 0;
}

/* ---- hyperlane rows ------------------------------------------------------- */

#define NSYS 300
typedef struct { uint8_t raw[0x680]; } fsys;
typedef struct { uint8_t raw[0x80]; } fbyp;
typedef struct { uint8_t raw[0x28]; } fdb;
typedef struct { uint64_t pad; void *obj; } fslot;
typedef struct { uint32_t hash; uint8_t probe; uint64_t key; int64_t dist; uint16_t hops; } fentry;
_Static_assert(sizeof(fentry) == 32, "path cache entry");
typedef struct { _Alignas(8) uint8_t raw[0x3950]; } fcountry;

static fsys g_sys[NSYS];
static uint8_t g_lanes[NSYS][16 * 0x20];
static uint32_t g_nlanes[NSYS];
static fbyp g_byp[4];
static uint32_t g_links[4], g_gate[NSYS];
static fslot g_sys_slots[NSYS], g_byp_slots[4];
static fdb g_sys_db, g_byp_db;
static const uint8_t *g_sys_db_ptr, *g_byp_db_ptr;
static fcountry g_country[2];
#define TAB 4096
static fentry g_tab[2][TAB + 64];
static int g_locks, g_vanilla_calls, g_vanilla_off;

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void putptr(uint8_t *p, const void *v) { memcpy(p, &v, 8); }

static void add_lane(uint32_t u, uint32_t v) {
    put32(g_lanes[u] + g_nlanes[u] * 0x20 + 8, v);
    put32(g_sys[u].raw + 0x654, ++g_nlanes[u]);
}

static bool has_gate(const uint8_t *c) {
    uint32_t n;
    memcpy(&n, c + 0x3884, 4);
    return n == 3;
}

/* Reference hop count for this galaxy. */
static uint16_t bfs(const uint8_t *country, uint32_t src, uint32_t dst) {
    static uint16_t dist[NSYS];
    static uint32_t queue[NSYS];
    memset(dist, 0xff, sizeof dist);
    uint32_t head = 0, tail = 0;
    dist[src] = 0;
    queue[tail++] = src;
    while (head < tail) {
        const uint32_t u = queue[head++];
        for (uint32_t i = 0; i <= g_nlanes[u]; i++) {
            uint32_t v;
            if (i < g_nlanes[u]) memcpy(&v, g_lanes[u] + i * 0x20 + 8, 4);
            else if (g_gate[u] && has_gate(country)) v = u == 0 ? 250 : 0;
            else break;
            if (dist[v] == 0xffff) dist[v] = (uint16_t)(dist[u] + 1), queue[tail++] = v;
        }
    }
    return dist[dst];
}

static bs_path_r fake_vanilla(void *country, void *from, void *to, int shard) {
    (void)shard;
    g_vanilla_calls++;
    uint32_t a, b;
    memcpy(&a, (uint8_t *)from + 8, 4);
    memcpy(&b, (uint8_t *)to + 8, 4);
    uint16_t h = bfs(country, a, b);
    h = (uint16_t)(h + (h != 0xffff ? g_vanilla_off : 0));
    return (bs_path_r){ h == 0xffff ? -100000 : (int64_t)h * 100000, h };
}

static void fake_lock(uint32_t *l) { CHECK(!*l); *l = 1; g_locks++; }
static void fake_unlock(uint32_t *l) { CHECK(*l == 1); *l = 0; }

/* Robin Hood insert, as the game's probe expects. */
static bs_inserted fake_insert(void *shard, uint32_t hash, const uint64_t *key,
                               const void *value) {
    fentry *e;
    memcpy(&e, shard, 8);
    size_t i = hash & (TAB - 1);
    unsigned p = 1;
    for (; e[i].probe >= p; i++, p++)
        if (e[i].key == *key) return (bs_inserted){ (uint8_t *)&e[i], 0 };
    fentry cur = { hash, (uint8_t)p, *key, 0, 0 };
    memcpy(&cur.dist, value, 8);
    memcpy(&cur.hops, (const uint8_t *)value + 8, 2);
    fentry *const at = &e[i];
    for (; e[i].probe; i++, cur.probe++)
        if (e[i].probe < cur.probe) {
            const fentry x = e[i];
            e[i] = cur;
            cur = x;
        }
    e[i] = cur;
    return (bs_inserted){ (uint8_t *)at, 1 };
}

static void build_galaxy(void) {
    memset(g_sys, 0, sizeof g_sys);
    memset(g_nlanes, 0, sizeof g_nlanes);
    for (uint32_t i = 0; i < NSYS; i++) {
        put32(g_sys[i].raw + 8, i);
        putptr(g_sys[i].raw + 0x648, g_lanes[i]);
        g_sys_slots[i].obj = &g_sys[i];
    }
    /* A chain with shortcuts; 290.. is an island. */
    for (uint32_t i = 1; i < NSYS; i++)
        if (i != 290) add_lane(i - 1, i), add_lane(i, i - 1);
    for (int i = 0; i < 80; i++) {
        const uint32_t u = (uint32_t)(rnd() % 280), v = u + (uint32_t)(rnd() % 10);
        if (g_nlanes[u] < 12 && g_nlanes[v] < 12) add_lane(u, v), add_lane(v, u);
    }
    /* Gateways at 0 and 250: bypasses 1 and 2. */
    static const uint32_t ids[2] = { 1, 2 };
    for (uint32_t k = 1; k <= 3; k++) {
        put32(g_byp[k].raw + 8, k);
        putptr(g_byp[k].raw + 0x40, &g_links[k]);
        put32(g_byp[k].raw + 0x4c, k < 3);
        put32(g_byp[k].raw + 0x78, k == 1 ? 0 : 250);
        g_byp_slots[k].obj = &g_byp[k];
    }
    g_links[1] = 2;
    g_links[2] = 1;
    g_gate[0] = g_gate[250] = 1;
    putptr(g_sys[0].raw + 0x668, &ids[0]);
    putptr(g_sys[250].raw + 0x668, &ids[1]);
    put32(g_sys[0].raw + 0x674, 1);
    put32(g_sys[250].raw + 0x674, 1);
    putptr(g_sys_db.raw + 0x18, g_sys_slots);
    put32(g_sys_db.raw + 0x20, NSYS);
    put32(g_sys_db.raw + 0x24, NSYS - 1);
    putptr(g_byp_db.raw + 0x18, g_byp_slots);
    put32(g_byp_db.raw + 0x20, 4);
    g_sys_db_ptr = g_sys_db.raw;
    g_byp_db_ptr = g_byp_db.raw;
}

static void new_tick(void) {
    atomic_fetch_add(&bs_sim_tick, 1);
    atomic_store(&bs_tick_depth, 1);
}

static uint64_t fake_clear(void *a, void *b, void *c, void *d) {
    (void)b; (void)c; (void)d;
    return (uint64_t)a;
}

static char g_hyper_line[256];
static void keep_line(const char *l) { snprintf(g_hyper_line, sizeof g_hyper_line, "%s", l); }

static const char *blood_path(void) {
    static const char *const at[] = { "build/libblood_stellaris.dylib",
                                      "../build/libblood_stellaris.dylib" };
    const char *env = getenv("BS_BLOOD_LIB");
    if (env && *env) return env;
    for (int i = 0; i < 2; i++)
        if (!access(at[i], R_OK)) return at[i];
    return NULL;
}

/* Rows only, on the second country: no shared cache, no shared BFS. */
static uint16_t g_want0;
static void *hyper_worker(void *arg) {
    const uint8_t *country = g_country[1].raw;
    uintptr_t bad = 0;
    for (int k = 0; k < 20; k++) {
        uint32_t n = 0;
        const uint16_t *row = bs_hyper_row(country, 5, &n);
        bad += !row || n != NSYS || row[0] != g_want0 || row[295] != 0xffff;
    }
    (void)arg;
    return (void *)bad;
}

/* Look every pair up in turn and check it against the reference. */
static void lookup_pairs(int c, int n, uint32_t src, uint32_t stride) {
    for (int i = 0; i < n; i++) {
        const uint32_t dst = (src + 1 + (uint32_t)i * stride) % NSYS;
        const bs_path_r r =
            bs_hyper_lookup(g_country[c].raw, g_sys[src].raw, g_sys[dst].raw, 1);
        const uint16_t want = bfs(g_country[c].raw, src, dst);
        CHECK((uint16_t)r.hops == want &&
              r.dist == (want == 0xffff ? -100000 : (int64_t)want * 100000));
    }
}

static void test_hyperlane(void) {
    const char *lib = blood_path();
    if (!lib) {
        printf("  hyperlane: Blood library not built, SKIPPED\n");
        return;
    }
    setenv("BS_BLOOD_LIB", lib, 1);
    CHECK(bs_hyper_load_blood());
    build_galaxy();
    static const uint32_t usable_a[3] = { 1, 2, 3 }, usable_b[1] = { 3 };
    for (int c = 0; c < 2; c++) {
        /* +0x08 is a vtable pointer in the game: the same for every country. */
        put32(g_country[c].raw + 8, 0x08241c28u);
        put32(g_country[c].raw + 0x20, 100 + (uint32_t)c);
        putptr(g_country[c].raw + 0x3878, c ? usable_b : usable_a);
        put32(g_country[c].raw + 0x3884, c ? 1 : 3);
        for (int s = 0; s < 3; s++) {
            uint8_t *shard = g_country[c].raw + 0x38f8 + 0x18 * s;
            putptr(shard, g_tab[c]);
            put32(shard + 0xc, TAB - 1);
        }
    }
    bs_hyper_game = (bs_hyper_game_t){ &g_sys_db_ptr, &g_byp_db_ptr, fake_lock, fake_unlock,
                                       fake_lock, fake_unlock, fake_insert };
    bs_hyper_orig = fake_vanilla;
    bs_hyper_clear_orig = fake_clear;
    bs_hyper_log = keep_line;
    bs_hyper_stats s;

    /* The row itself, with and without the gateway. */
    new_tick();
    for (int c = 0; c < 2; c++) {
        uint32_t n = 0, bad = 0;
        const uint16_t *row = bs_hyper_row(g_country[c].raw, 5, &n);
        CHECK(row && n == NSYS);
        for (uint32_t v = 0; row && v < n; v++) bad += row[v] != bfs(g_country[c].raw, 5, v);
        CHECK(!bad);
        if (row) CHECK(row[295] == 0xffff && (c ? row[250] > 10 : row[250] < 10));
    }

    /* Live: misses come from the row and are cached; hits go to the game. */
    bs_hyper_mode_set(BS_HYPER_LIVE);
    g_vanilla_calls = 0;
    lookup_pairs(0, 40, 7, 7);
    CHECK(!g_vanilla_calls);
    bs_hyper_counts(&s);
    CHECK(s.calls == 40 && s.misses == 40 && s.blood_hits == 40 && !s.fallbacks);
    const uint64_t rows = s.rows;
    lookup_pairs(0, 40, 7, 7);
    CHECK(g_vanilla_calls == 40);
    bs_hyper_counts(&s);
    CHECK(s.calls == 80 && s.misses == 40 && s.rows == rows);
    /* A cleared cache drops the rows as well. */
    lookup_pairs(0, 1, 9, 1);
    bs_hyper_counts(&s);
    const uint64_t before = s.rows;
    lookup_pairs(0, 1, 9, 2 + 1);
    CHECK(bs_hyper_clear((void *)7, NULL, NULL, NULL) == 7);
    lookup_pairs(0, 1, 9, 5);
    lookup_pairs(0, 2, 9, 11);
    bs_hyper_counts(&s);
    CHECK(s.rows >= before && s.rows <= before + 2);

    /* Left alone: other shards, no usable bypass, outside a tick. */
    bs_hyper_counts(&s);
    const uint64_t calls = s.calls;
    g_vanilla_calls = 0;
    bs_hyper_lookup(g_country[0].raw, g_sys[1].raw, g_sys[2].raw, 0);
    put32(g_country[1].raw + 0x3884, 0);
    bs_hyper_lookup(g_country[1].raw, g_sys[1].raw, g_sys[2].raw, 1);
    put32(g_country[1].raw + 0x3884, 1);
    bs_hyper_counts(&s);
    CHECK(s.calls == calls && g_vanilla_calls == 2);
    atomic_store(&bs_tick_depth, 0);
    g_vanilla_calls = 0;
    lookup_pairs(0, 3, 40, 3);
    bs_hyper_counts(&s);
    CHECK(g_vanilla_calls == 3 && s.fallbacks == 3);

    /* Shadow: the game's answer is returned, differences are counted. */
    bs_hyper_mode_set(BS_HYPER_SHADOW);
    new_tick();
    lookup_pairs(1, 20, 3, 13);
    bs_hyper_counts(&s);
    CHECK(s.shadow_ok == 20 && !s.shadow_mismatches);
    g_vanilla_off = 1;
    const bs_path_r off = bs_hyper_lookup(g_country[1].raw, g_sys[4].raw, g_sys[20].raw, 1);
    CHECK(off.hops == bfs(g_country[1].raw, 4, 20) + 1u);
    g_vanilla_off = 0;
    bs_hyper_counts(&s);
    CHECK(s.shadow_mismatches == 1 && strstr(g_hyper_line, "mismatch country=101 src=4 dst=20"));

    /* A one-way link: the whole country is left to the game. */
    bs_hyper_mode_set(BS_HYPER_LIVE);
    add_lane(100, 200);
    new_tick();
    g_vanilla_calls = 0;
    lookup_pairs(0, 5, 101, 17);
    bs_hyper_counts(&s);
    CHECK(g_vanilla_calls == 5 && s.asymmetric == 1 && s.fallbacks == 8 && !s.traps);
    add_lane(200, 100);

    /* Each thread has its own graph and rows. */
    new_tick();
    g_want0 = bfs(g_country[1].raw, 5, 0);
    pthread_t t[4];
    for (uintptr_t i = 0; i < 4; i++) pthread_create(&t[i], NULL, hyper_worker, (void *)i);
    for (int i = 0; i < 4; i++) {
        void *r;
        pthread_join(t[i], &r);
        CHECK(!r);
    }
    atomic_store(&bs_tick_depth, 0);
    bs_hyper_mode_set(BS_HYPER_OFF);
    bs_hyper_counts(&s);
    printf("  hyperlane: %llu rows from %s, %llu shadow ok, %llu planted mismatch\n",
           (unsigned long long)s.rows, lib, (unsigned long long)s.shadow_ok,
           (unsigned long long)s.shadow_mismatches);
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

/* ---- no_target_copy2 ------------------------------------------------------ */

static uintptr_t branch_to(const uint32_t *p) {
    const uint32_t w = *p;
    const int64_t d = (w >> 24 == 0x54) ? (int64_t)((int32_t)(w << 8) >> 13)
                                        : (int64_t)((int32_t)(w << 6) >> 6);
    return (uintptr_t)p + (uintptr_t)(d * 4);
}

static void test_target_copy2(void) {
    enum { SITE = 200, WORDS = 512, NCHECKED = 18 };
    static const uint32_t old[14] = {
        0xEB08013F, 0x540001A0, 0x91004121, 0x910223E0, 0x9401F6FE, 0x1400001E, 0xD001730B,
        0x395B216B, 0x0B0B014A, 0x1100054A, 0x93407D4A, 0x9B192148, 0xEB08013F, 0x54FFFEA1 };
    unsigned where[NCHECKED];
    uint32_t words[NCHECKED];
    for (unsigned i = 0; i < 14; i++) where[i] = i, words[i] = old[i];
    where[14] = 35, words[14] = 0x910223E1;
    where[15] = 36, words[15] = 0xAA1503E0;
    where[16] = 37, words[16] = 0x94267F3E;
    where[17] = 92, words[17] = 0xF9401FF5;
    uint32_t image[WORDS];
    for (int i = 0; i < WORDS; i++) image[i] = 0xD503201F;
    for (int i = 0; i < NCHECKED; i++) image[SITE + where[i]] = words[i];
    image[SITE - 13] = 0x54000000u | (19u << 5);    /* b.eq +0x7c89e4, as in the game */

    for (int bad = 0; bad <= NCHECKED; bad++) {     /* NCHECKED = no mismatch */
        uint32_t code[WORDS];
        memcpy(code, image, sizeof code);
        if (bad < NCHECKED) code[SITE + where[bad]] ^= 1;
        uint32_t *p = make_code(code, sizeof code);
        const bs_hook_status rc =
            bs_no_target_copy2(p + SITE, (uintptr_t)p, (uintptr_t)(p + WORDS));
        if (bad < NCHECKED) {
            CHECK(rc == BS_HOOK_E_STATE && !memcmp(p, code, sizeof code));
            continue;
        }
        CHECK(rc == BS_HOOK_OK);
        const uint32_t *s = p + SITE;
        CHECK(branch_to(s + 0) == (uintptr_t)(s + 14));        /* empty-map path */
        CHECK(s[1] == old[2] && s[2] == 0xAA1503E0);           /* x1 = entry, x0 = fleet */
        CHECK(branch_to(s + 3) == branch_to(s + 37));          /* same callee */
        CHECK(s[4] == 0xF9401FF5);                             /* loop count back */
        CHECK(branch_to(s + 5) == (uintptr_t)s - 0x100);       /* next fleet */
        CHECK(!memcmp(s + 6, old + 6, 7 * 4));
        CHECK(branch_to(s + 13) == (uintptr_t)(s + 1));        /* found -> new call */
        for (int i = 0; i < WORDS; i++)
            if (i < SITE || i >= SITE + 14) CHECK(p[i] == code[i]);
    }
}

/* ---- serial loop prefetch thunks ------------------------------------------ */

/* regs: x0 x1 x2 x19..x27, as the game's loop has them at its BL. */
__attribute__((naked)) static void call_with(void (*thunk)(void), const uint64_t *regs) {
    __asm__("stp x29, x30, [sp, #-96]!\n"
            "stp x19, x20, [sp, #16]\n"
            "stp x21, x22, [sp, #32]\n"
            "stp x23, x24, [sp, #48]\n"
            "stp x25, x26, [sp, #64]\n"
            "stp x27, x28, [sp, #80]\n"
            "mov x16, x0\n"
            "mov x17, x1\n"
            "ldp x0, x1, [x17]\n"
            "ldr x2, [x17, #16]\n"
            "ldp x19, x20, [x17, #24]\n"
            "ldp x21, x22, [x17, #40]\n"
            "ldp x23, x24, [x17, #56]\n"
            "ldp x25, x26, [x17, #72]\n"
            "ldr x27, [x17, #88]\n"
            "blr x16\n"
            "ldp x19, x20, [sp, #16]\n"
            "ldp x21, x22, [sp, #32]\n"
            "ldp x23, x24, [sp, #48]\n"
            "ldp x25, x26, [sp, #64]\n"
            "ldp x27, x28, [sp, #80]\n"
            "ldp x29, x30, [sp], #96\n"
            "ret\n");
}
#define R(n) regs[(n) - 16]     /* x19 is regs[3] */

static uint64_t g_pf_args[3], g_pf_calls;
static void fake_entity(uint64_t a, uint64_t b, uint64_t c) {
    g_pf_args[0] = a, g_pf_args[1] = b, g_pf_args[2] = c;
    g_pf_calls++;
}

/* `len` bytes ending at an unmapped page: any over-read crashes the test. */
static void *guarded(size_t len) {
    const size_t page = (size_t)getpagesize();
    uint8_t *p = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED || mprotect(p + page, page, PROT_NONE)) exit(2);
    return p + page - len;
}

static void run_thunk(void (*thunk)(void), uint64_t *regs) {
    const uint64_t n = g_pf_calls;
    regs[0] = rnd(), regs[1] = rnd(), regs[2] = rnd();
    call_with(thunk, regs);
    CHECK(g_pf_calls == n + 1 && g_pf_args[0] == regs[0] && g_pf_args[1] == regs[1] &&
          g_pf_args[2] == regs[2]);
}

static void test_prefetch_all(void) {
    enum { N = 40, TABLE = 16 };
    for (int i = 0; i < BS_PF_NEXTS; i++) bs_prefetch_next[i] = (void *)fake_entity;
    static uint8_t object[0x4000], frame[0x1500];
    void **ptrs = guarded(N * 8);
    for (int i = 0; i < N; i++) ptrs[i] = i % 11 == 10 ? NULL : object;
    /* Ids: valid, past the table, null entry, in no particular order. */
    int32_t *ids = guarded(N * 4);
    for (int i = 0; i < N; i++) ids[i] = (int32_t)(rnd() % (TABLE * 2)) | 0x01000000;
    void **entries = guarded(TABLE * 16);
    for (int i = 0; i < TABLE; i++) entries[2 * i + 1] = i % 5 == 4 ? NULL : object;
    static uint8_t table[0x28];
    const uint32_t count = TABLE;
    memcpy(table + 0x18, &entries, 8);
    memcpy(table + 0x20, &count, 4);
    static void *table_slot, *no_table;
    table_slot = table;

    uint64_t regs[12] = { 0 };
    uint8_t *f = frame;
    void *p;
    R(19) = (uint64_t)f;

    /* countries: pointer array, index x26, count [x19+0x18] */
    p = ptrs; memcpy(f + 0x1010, &p, 8);
    const uint64_t n = N;
    memcpy(f + 0x18, &n, 8);
    for (R(26) = 0; R(26) < N; R(26)++) run_thunk(bs_pf_countries_thunk, regs);

    /* planets: vector x21 {+8 data}, byte offset x27, end x24 */
    static uint8_t vec[0x18];
    p = ptrs; memcpy(vec + 8, &p, 8);
    R(21) = (uint64_t)vec, R(24) = N * 8;
    void (*const planet[3])(void) = { bs_pf_planet_a_thunk, bs_pf_planet_b_thunk,
                                      bs_pf_planet_c_thunk };
    for (int t = 0; t < 3; t++)
        for (R(27) = 0; R(27) < N * 8; R(27) += 8) run_thunk(planet[t], regs);

    p = ids;
    memcpy(f + 0x1300, &p, 8);
    memcpy(f + 0x1428, &p, 8);
    for (int round = 0; round < 2; round++) {       /* with and without a table */
        const uint64_t slot = (uint64_t)(round ? &no_table : &table_slot);
        /* ships: index x24, count x22, table [x25] */
        R(22) = N, R(25) = slot;
        for (R(24) = 0; R(24) < N; R(24)++) run_thunk(bs_pf_ships_thunk, regs);
        /* fleets: byte offset x23, end x22, table [x27] */
        R(22) = N * 4, R(27) = slot;
        for (R(23) = 0; R(23) < N * 4; R(23) += 4) run_thunk(bs_pf_fleets_thunk, regs);
        /* rebuild: cursor x24, x25 bytes left, table [x26] */
        R(26) = slot;
        for (int i = 0; i < N; i++) {
            R(24) = (uint64_t)(ids + i), R(25) = (uint64_t)(N - i) * 4;
            run_thunk(bs_pf_rebuild_thunk, regs);
        }
    }
    CHECK(bs_prefetch_all_calls[BS_PF_COUNTRIES] == N);
    CHECK(bs_prefetch_all_calls[BS_PF_PLANETS] == 3 * N);
    CHECK(bs_prefetch_all_calls[BS_PF_SHIPS] == 2 * N);
    CHECK(bs_prefetch_all_calls[BS_PF_FLEETS] == 2 * N);
    CHECK(bs_prefetch_all_calls[BS_PF_REBUILD] == 2 * N);
}
#undef R

/* ---- the game's __TEXT, private copy -------------------------------------- */

static uint8_t *g_text;
static size_t g_text_len;

static void map_game_text(void) {
    struct mach_header_64 mh;
    if (!g_bin || fseek(g_bin, g_slice, SEEK_SET) || fread(&mh, sizeof mh, 1, g_bin) != 1)
        return;
    long at = g_slice + (long)sizeof mh;
    for (uint32_t i = 0; i < mh.ncmds; i++) {
        struct segment_command_64 sc;
        if (fseek(g_bin, at, SEEK_SET) || fread(&sc, sizeof sc, 1, g_bin) != 1) return;
        if (sc.cmd == LC_SEGMENT_64 && !strcmp(sc.segname, "__TEXT")) {
            /* Free space on both sides, as the game has, for call veneers. */
            const size_t slack = 96u << 20, span = sc.filesize + 2 * slack;
            uint8_t *hole = mmap(NULL, span, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
            if (hole == MAP_FAILED) return;
            uint8_t *p = hole + slack;
            if (mprotect(p, sc.filesize, PROT_READ | PROT_WRITE) || munmap(hole, slack) ||
                munmap(p + sc.filesize, slack) || fseek(g_bin, g_slice + (long)sc.fileoff, SEEK_SET) ||
                fread(p, 1, sc.filesize, g_bin) != sc.filesize ||
                mprotect(p, sc.filesize, PROT_READ | PROT_EXEC))
                return;
            sys_icache_invalidate(p, sc.filesize);
            g_text = p;
            g_text_len = sc.filesize;
            return;
        }
        at += sc.cmdsize;
    }
}

/* ---- range prefilter ------------------------------------------------------ */

typedef struct { int64_t dist; uint64_t near; } game_dist;
typedef game_dist (*dist_fn)(const void *from, const void *to);
static dist_fn g_dist;          /* the game's +0x111a78, else a model of it */

static game_dist model_dist(const void *from, const void *to) {
    int64_t a[2], b[2];
    memcpy(a, (const uint8_t *)from + 8, 16);
    memcpy(b, (const uint8_t *)to + 8, 16);
    int64_t dx = b[0] - a[0], dy = b[1] - a[1];
    const bool near = llabs(dx) < 10000 && llabs(dy) < 10000;
    if (near) dx *= 100, dy *= 100;
    return (game_dist){ (int64_t)((__int128)dx * dx / 100000 + (__int128)dy * dy / 100000),
                        near };
}

typedef struct { void **vt; uint8_t body[0x80]; } object;
static struct { void **vt; int64_t x, y; } g_pos;
static int64_t g_limits[2];
static uint32_t g_ship_ok = 1, g_weapon_ok = 1;
static uint64_t vt_ship_ok(const void *o) { (void)o; return g_ship_ok; }
static uint64_t vt_weapon_ok(const void *o) { (void)o; return g_weapon_ok; }
static uint64_t vt_position(const void *o) { (void)o; return (uint64_t)&g_pos; }
static void fake_limits(int64_t out[2], const void *ship, const void *weapon) {
    (void)ship; (void)weapon;
    out[0] = g_limits[0], out[1] = g_limits[1];
}

enum { NCAND = 600 };
static uint8_t g_rec[NCAND * 64];
static int32_t g_accepted[NCAND];
static size_t g_naccepted, g_nscanned;
static const int32_t *g_scanned;
static bool g_count_dependent;

/* The loop of +0xd9be84: in range order, the strictly best score wins. */
static void fake_scan(void *self, void *weapon, void *ctx, const bs_ranges *r, uint64_t *out) {
    (void)self; (void)weapon; (void)ctx;
    out[0] = 0x1234, out[1] = 0;
    int64_t best = -1;
    g_naccepted = 0;
    g_scanned = r->idx;
    g_nscanned = (size_t)(r->idx_end - r->idx);
    for (const int32_t *i = r->idx; i != r->idx_end; i++) {
        const uint8_t *rec = r->ship + *i * 64;
        const game_dist d = g_dist(&g_pos, rec + 8);
        const int64_t dist = d.near ? 0 : d.dist;
        if (dist < g_limits[0] || dist > g_limits[1]) continue;
        g_accepted[g_naccepted++] = *i;
        uint32_t id;
        memcpy(&id, rec + 0x38, 4);
        const int64_t score = id % 7;          /* many ties: order decides */
        if (score > best) best = score, out[1] = (uint64_t)id << 32;
    }
    if (g_count_dependent) out[1] += g_nscanned;
}

/* fake_scan as the game function: result through x8. */
__attribute__((naked)) static void fake_scan_x8(void) {
    __asm__("mov x4, x8\n"
            "b _fake_scan_entry\n");
}
__attribute__((used)) void fake_scan_entry(void *s, void *w, void *c, const bs_ranges *r,
                                           uint64_t *out) __asm__("_fake_scan_entry");
void fake_scan_entry(void *s, void *w, void *c, const bs_ranges *r, uint64_t *out) {
    fake_scan(s, w, c, r, out);
}

typedef struct { uint64_t a, b, c; } result;      /* > 16 bytes: passed in x8 */
typedef result (*hook_fn)(void *, void *, void *, const bs_ranges *);

static void test_range(void) {
    g_dist = g_text ? (dist_fn)(void *)(g_text + 0x111a78) : model_dist;
    static void *ship_vt[32], *weapon_vt[32], *null_vt[32];
    ship_vt[0x20 / 8] = (void *)vt_ship_ok;
    ship_vt[0x90 / 8] = (void *)vt_position;
    weapon_vt[0x40 / 8] = (void *)vt_weapon_ok;
    static object ship, weapon, mount;
    ship.vt = ship_vt;
    weapon.vt = weapon_vt;
    void *p = &mount;
    memcpy((uint8_t *)&weapon + 0x60, &p, 8);
    const uint32_t id = 0x02000003;
    memcpy((uint8_t *)&mount + 0x78, &id, 4);
    memcpy((uint8_t *)&ship + 0x18, &id, 4);
    static uint8_t table[0x28], entries[8 * 16], ctx[0x70];
    p = entries; memcpy(table + 0x18, &p, 8);
    const uint32_t count = 8;
    memcpy(table + 0x20, &count, 4);
    p = &ship; memcpy(entries + 3 * 16 + 8, &p, 8);
    memcpy(ctx + 0x68, &p, 8);
    static const uint8_t *table_slot, *null_slot;
    table_slot = table;
    static object null_ship;
    null_ship.vt = null_vt;                      /* must not be reached */
    null_slot = (const uint8_t *)&null_ship;
    (void)null_vt;

    bs_range_ship_table = &table_slot;
    bs_range_null_ship = &null_slot;
    bs_range_limits = fake_limits;
    bs_range_orig = (void *)fake_scan_x8;
    const hook_fn hook = (hook_fn)(void *)bs_range_filter_thunk;

    static int32_t idx[NCAND];
    bs_ranges r = { idx, idx, g_rec, g_rec + sizeof g_rec, NULL, NULL };
    uint64_t diffs = 0, order = 0, rounds = 3000;
    for (uint64_t round = 0; round < rounds; round++) {
        const int64_t max = round % 10 == 0 ? (int64_t)(rnd() % 20000)
                                            : (int64_t)(rnd() % 40000000);
        g_limits[0] = round % 3 == 0 ? (int64_t)((__int128)max * max / 400000) : 0;
        g_limits[1] = (int64_t)((__int128)max * max / 100000);
        g_pos.x = (int64_t)(rnd() % 100000000) - 50000000;
        g_pos.y = (int64_t)(rnd() % 100000000) - 50000000;
        const size_t n = 65 + rnd() % (NCAND - 65);
        for (size_t i = 0; i < n; i++) {
            idx[i] = (int32_t)(rnd() % NCAND);
            int64_t d[2];
            for (int k = 0; k < 2; k++) {
                switch (rnd() % 6) {
                case 0: d[k] = max + (int64_t)(rnd() % 41) - 20; break;     /* edge */
                case 1: d[k] = (int64_t)(rnd() % 20001) - 10000; break;     /* "near" */
                case 2: d[k] = (int64_t)(rnd() % (uint64_t)(max + 1)); break;
                case 3: d[k] = rnd() % 20 ? 0 : (int64_t)1 << (30 + rnd() % 8); break;
                default: d[k] = (int64_t)(rnd() % 100000000);
                }
                if (rnd() & 1) d[k] = -d[k];
            }
            const int64_t x = g_pos.x + d[0], y = g_pos.y + d[1];
            const uint32_t cid = 100 + (uint32_t)idx[i];
            memcpy(g_rec + idx[i] * 64 + 0x10, &x, 8);
            memcpy(g_rec + idx[i] * 64 + 0x18, &y, 8);
            memcpy(g_rec + idx[i] * 64 + 0x38, &cid, 4);
        }
        r.idx_end = idx + n;
        uint64_t want[2];
        static int32_t want_accepted[NCAND];
        fake_scan(NULL, &weapon, ctx, &r, want);
        const size_t nwant = g_naccepted;
        memcpy(want_accepted, g_accepted, nwant * 4);
        const result got = hook(NULL, &weapon, ctx, &r);
        diffs += got.a != want[0] || got.b != want[1];
        /* Exactly the same candidates accepted, in the same order. */
        order += g_naccepted != nwant || memcmp(g_accepted, want_accepted, nwant * 4);
        CHECK(g_scanned != idx && g_nscanned <= n);
    }
    CHECK(diffs == 0 && order == 0);
    bs_range_stats s;
    bs_range_counts(&s);
    CHECK(s.calls == rounds && s.cands_kept < s.cands_in && s.passed == 0);
    printf("  range prefilter vs %s: %llu scans, %llu candidates, %llu kept, diffs=%llu\n",
           g_text ? "game distance" : "C model", s.calls, s.cands_in, s.cands_kept, diffs);

    /* Untouched: small lists, failed checks, unusable ranges. */
    r.idx_end = idx + BS_RANGE_MIN_CANDS;
    hook(NULL, &weapon, ctx, &r);
    CHECK(g_scanned == idx && g_nscanned == BS_RANGE_MIN_CANDS);
    r.idx_end = idx + 200;
    g_ship_ok = 0; hook(NULL, &weapon, ctx, &r); CHECK(g_scanned == idx); g_ship_ok = 1;
    g_weapon_ok = 2; hook(NULL, &weapon, ctx, &r); CHECK(g_scanned == idx); g_weapon_ok = 1;
    g_limits[1] = -1; hook(NULL, &weapon, ctx, &r); CHECK(g_scanned == idx);
    g_limits[1] = INT64_MAX; hook(NULL, &weapon, ctx, &r); CHECK(g_scanned == idx);

    bs_range_shadow = true;
    g_limits[0] = 0, g_limits[1] = 1000000;
    hook(NULL, &weapon, ctx, &r);
    CHECK(g_scanned == idx && g_nscanned == 200);       /* the original ran last */
    bs_range_counts(&s);
    CHECK(s.shadow_mismatches == 0 && s.passed == 5);
    g_count_dependent = true;                           /* a difference is seen */
    const result got = hook(NULL, &weapon, ctx, &r);
    uint64_t want[2];
    fake_scan(NULL, &weapon, ctx, &r, want);
    CHECK(got.b == want[1]);                            /* and the original returned */
    bs_range_counts(&s);
    CHECK(s.shadow_mismatches == 1);
    g_count_dependent = false;
    bs_range_shadow = false;
}

/* ---- installation: refusal, then a dry run on the real code --------------- */

static char g_log[16384];
static void keep_log(const char *line) {
    const size_t n = strlen(g_log);
    snprintf(g_log + n, sizeof g_log - n, "%s\n", line);
}

static void test_install(void) {
    static const char *const on[] = {
        "BS_PREFETCH", "BS_PREFETCH_HANDLES", "BS_NO_TARGET_COPY", "BS_RANGE_PREFILTER",
        "BS_OPINION_CACHE", "BS_WORKER_OPT", "BS_CHUNK_OPT" };
    for (size_t i = 0; i < sizeof on / sizeof *on; i++) setenv(on[i], "1", 1);
    const bool blood = blood_path() != NULL;
    if (blood) {
        setenv("BS_BLOOD_LIB", blood_path(), 1);
        setenv("BS_BLOOD_HYPERLANE_SHADOW", "1", 1);
    }

    /* Not the verified build: everything refuses and nothing is written. */
    const size_t len = 0x3700000;
    uint8_t *zero = mmap(NULL, len, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(zero != MAP_FAILED);
    bs_image_info img = { .base = zero, .text_start = (uintptr_t)zero,
                          .text_end = (uintptr_t)zero + len };
    bs_perf_setup(&img, keep_log);              /* a write would fault: read-only */
    unsigned requested, installed;
    bs_perf_counts(&requested, &installed);
    CHECK(requested >= 12 && installed == 0);
    CHECK(strstr(g_log, "no_target_copy2@0x7c89cc refused") &&
          strstr(g_log, "range_prefilter@0xd9be84 refused") &&
          strstr(g_log, "prefetch_countries@0x7d0b9c refused") &&
          strstr(g_log, "trigger_scope_cache not installed"));

    if (!g_text) {
        printf("  install: game binary not available, dry run SKIPPED\n");
        return;
    }
    g_log[0] = 0;
    img.base = g_text;
    img.text_start = (uintptr_t)g_text;
    img.text_end = (uintptr_t)g_text + g_text_len;
    const unsigned before = requested;
    bs_perf_setup(&img, keep_log);
    bs_perf_counts(&requested, &installed);
    CHECK(installed > 0 && installed == requested - before);
    /* The rewritten found path lands where it should in the real function. */
    const uint32_t *tc2 = (const uint32_t *)(const void *)(g_text + 0x7c89cc);
    CHECK(branch_to(tc2 + 3) == (uintptr_t)g_text + 0x1168758);
    CHECK(branch_to(tc2 + 5) == (uintptr_t)g_text + 0x7c88cc);
    CHECK(branch_to(tc2 + 13) == (uintptr_t)g_text + 0x7c89d0);
    bs_perf_log_stats("exit");
    CHECK(strstr(g_log, "no_target_copy2@0x7c89cc verified") &&
          strstr(g_log, "range_prefilter@0xd9be84 verified") &&
          strstr(g_log, "prefetch_rebuild@0x7c8704 verified") &&
          strstr(g_log, "prefetch_all(exit) ships=") &&
          strstr(g_log, "range_prefilter(exit) calls="));
    CHECK(strstr(g_log, "wake_one@0x2795c70 verified") &&
          strstr(g_log, "wake_one(exit) calls=") &&
          strstr(g_log, "chunk_opt_move@0x11ab26c verified") &&
          branch_to((const uint32_t *)(const void *)(g_text + 0x11ab26c)) != 0);
    if (blood)
        CHECK(strstr(g_log, "blood_hyperlane_clear@0x2be27c verified") &&
              strstr(g_log, "blood_hyperlane@0x2c53e8 verified") &&
              strstr(g_log, "blood_hyperlane mode=shadow") &&
              strstr(g_log, "blood_hyperlane(exit) calls="));
    printf("  install: %u/%u patches verified and applied to a copy of the game code\n",
           installed, requested - before);
    if (installed != requested - before) printf("%s", g_log);
}

int main(void) {
    open_game();
    map_game_text();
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
    test_target_copy2();
    test_prefetch_all();
    test_range();
    test_wake_one();
    test_hyperlane();
    test_install();             /* last: it repoints the originals */
    printf("test_perf: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
