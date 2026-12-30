/*
 * Phase 2B: see perf.h. Offsets are from the image base of Stellaris v4.6.2
 * arm64 (UUID 7187791D-5227-3B7C-A4D1-E39760ED1DA2).
 */
#include <pthread.h>
#include <pthread/qos.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "perf.h"

#define COUNT(c) atomic_fetch_add_explicit(&(c), 1, memory_order_relaxed)
#define LOAD(c) ((uint64_t)atomic_load_explicit(&(c), memory_order_relaxed))
/* One M1 cache line each: workers bump these concurrently. */
typedef struct { _Alignas(128) _Atomic uint64_t v; } counter;

/* ---- sine core (+0x272efa4) ---------------------------------------------- */

bs_sin_fn bs_sin_orig;

/* Fixed point 1e5, 0..pi/2: the game's Taylor series without its overflow
 * guards, none of which can trigger in this range. Negative x is huge here. */
uint64_t bs_fast_sin(const int64_t *p) {
    const uint64_t x = (uint64_t)*p;
    if (__builtin_expect(x > 157081, 0)) return bs_sin_orig(p);
    const uint64_t x2 = x * x / 100000, x3 = x2 * x / 100000;
    const uint64_t x4 = x3 * x / 100000, x5 = x4 * x / 100000;
    return x - x3 / 6 + x5 / 120;
}

/* ---- inlined integer square root ----------------------------------------- */

/* Exact for 0 <= Xrn <= INT64_MAX. Clobbers x10, d16, flags. */
void bs_sqrt_words(unsigned rn, unsigned rd, uint32_t out[BS_SQRT_WORDS]) {
    out[0] = 0x9E620000u | (rn << 5) | 16;              /* scvtf  d16, Xn      */
    out[1] = 0x1E61C000u | (16u << 5) | 16;             /* fsqrt  d16, d16     */
    out[2] = 0x9E780000u | (16u << 5) | rd;             /* fcvtzs Xd, d16      */
    out[3] = 0x9B007C00u | (rd << 16) | (rd << 5) | 10; /* mul    x10, Xd, Xd  */
    out[4] = 0xEB00001Fu | (rn << 16) | (10u << 5);     /* cmp    x10, Xn      */
    out[5] = 0x9A9FD7EAu;                               /* cset   x10, gt      */
    out[6] = 0xCB000000u | (10u << 16) | (rd << 5) | rd;/* sub    Xd, Xd, x10  */
    out[7] = out[8] = 0xD503201Fu;                      /* nop                 */
}

/*
 * The five Newton loops in the ship movement kernel +0x12d79b8. Each entry is
 * 13 game words: "mov res,n; cmp n,#2; b.lo end", the 9-word loop, and the
 * instruction after it. Checked at every site: x10 is written before it is
 * read on all paths out, the function never touches d16/v16, and the flags are
 * dead.
 */
#define LOOP_N9_D8 0xd341fd2a, 0xaa0a03e8, 0x9aca0d2a, 0x8b08014a, 0xf100015f, \
                   0x9a8aa54a, 0x9341fd4a, 0xeb08015f, 0x54ffff2b
static const struct sqrt_site {
    uint64_t offset;            /* of the first of the 13 words */
    unsigned rn, rd;
    uint32_t expect[13];
} SQRT_SITES[] = {
    { 0x12d7aa0, 9, 8,
      { 0xaa0903e8, 0xf100093f, 0x54000143, LOOP_N9_D8, 0xb4000fe8 } },
    { 0x12d7be4, 8, 9,
      { 0xaa0803e9, 0xf100091f, 0x54000143,
        0xd341fd0a, 0xaa0a03e9, 0x9aca0d0a, 0x8b09014a, 0xf100015f,
        0x9a8aa54a, 0x9341fd4a, 0xeb09015f, 0x54ffff2b, 0xb4001149 } },
    { 0x12d7c68, 9, 14,
      { 0xaa0903ee, 0xf100093f, 0x54000143,
        0xd341fd2a, 0xaa0a03ee, 0x9aca0d2a, 0x8b0e014a, 0xf100015f,
        0x9a8aa54a, 0x9341fd4a, 0xeb0e015f, 0x54ffff2b, 0xeb0801df } },
    { 0x12d8204, 9, 8,
      { 0xaa0903e8, 0xf100093f, 0x54000143, LOOP_N9_D8, 0xb4000348 } },
    { 0x12d85d8, 9, 8,
      { 0xaa0903e8, 0xf100093f, 0x54000143, LOOP_N9_D8, 0xb40002a8 } },
};

/* ---- worker pool (+0x2795a94, BL at +0x27978a8) -------------------------- */

bs_park_fn bs_park_orig;
uint64_t bs_spin_ticks;
bool bs_spin_only_in_tick;
static counter g_spin_hits, g_spin_parks, g_qos_set, g_qos_failed, g_qos_other;

static inline uint64_t cntvct(void) { return __builtin_arm_rsr64("cntvct_el0"); }

/*
 * Wake one (+0x2795c70, mode 0). A spinning worker has flag 0, so the game's
 * wake-one does not see it and locks every worker's mutex instead. Spinners
 * therefore publish a state of our own. The game's flag is never written
 * without its mutex: a plain store could land between the park's read of the
 * flag and its "parked" store, and the wake would be lost.
 *
 * SPINNING -> SIGNALLED (waker) and SPINNING -> NONE (spinner, before it parks)
 * are both CAS, so exactly one wins. Either the spinner sees the signal and
 * searches again, or the waker takes the game's own path.
 */
enum { SPIN_NONE, SPIN_SPINNING, SPIN_SIGNALLED };
#define SPIN_MAX 64                 /* threads beyond this spin unpublished */
#define SLOT_STRIDE 0x78
#define SLOT_FLAG 0x70
typedef struct {
    _Alignas(128) _Atomic(uint8_t *) slot;
    _Atomic uint32_t state;
} spin_reg;
static spin_reg g_spin[SPIN_MAX];
static _Atomic uint32_t g_spin_ids;
static __thread int t_spin_id;      /* 0 untried, -1 none, else index + 1 */
_Atomic uint64_t bs_spinning_workers;
bool bs_wake_one_opt;
bs_wake_fn bs_wake_orig;
static counter g_wake_calls, g_wake_spin, g_wake_lock, g_wake_fallback;

static int spin_id(void) {
    if (__builtin_expect(!t_spin_id, 0)) {
        const uint32_t i = atomic_fetch_add(&g_spin_ids, 1);
        t_spin_id = i < SPIN_MAX ? (int)i + 1 : -1;
    }
    return t_spin_id - 1;
}

/*
 * slot+0x70: 0 running, 1 parked, 2 signalled. Spinning first is inside the
 * game's own protocol: the waker stores 2 and only broadcasts if it saw 1, and
 * the original park returns at once when it finds 2.
 */
void bs_worker_park(uint8_t *slot) {
    if (bs_spin_ticks &&
        (!bs_spin_only_in_tick ||
         atomic_load_explicit(&bs_tick_depth, memory_order_relaxed) > 0)) {
        const int id = bs_wake_one_opt ? spin_id() : -2;
        spin_reg *const r = id >= 0 ? &g_spin[id] : NULL;
        if (r) {
            atomic_store_explicit(&r->slot, slot, memory_order_release);
            atomic_store(&r->state, SPIN_SPINNING);
            atomic_fetch_or(&bs_spinning_workers, 1ull << id);
        }
        const uint64_t end = cntvct() + bs_spin_ticks;
        bool hit;
        while (!(hit = __atomic_load_n(slot + SLOT_FLAG, __ATOMIC_ACQUIRE) == 2 ||
                       (r && atomic_load_explicit(&r->state, memory_order_acquire) ==
                                 SPIN_SIGNALLED)) &&
               cntvct() < end)
            __builtin_arm_yield();
        if (r) {
            atomic_fetch_and(&bs_spinning_workers, ~(1ull << id));
            uint32_t want = SPIN_SPINNING;
            if (!atomic_compare_exchange_strong(&r->state, &want, SPIN_NONE)) {
                /* A wake was handed to us, maybe after the loop gave up. */
                atomic_store(&r->state, SPIN_NONE);
                COUNT(g_spin_hits.v);
                return;
            }
        }
        if (hit) COUNT(g_spin_hits.v);
        else COUNT(g_spin_parks.v);
    }
    bs_park_orig(slot);
}

/* pool: +0 slot array, +0x18 int32 worker count. */
void bs_wake_one(uint8_t *pool, uint32_t mode) {
    if (mode != 0) {
        bs_wake_orig(pool, mode);
        return;
    }
    COUNT(g_wake_calls.v);
    uint8_t *const slots = *(uint8_t *const *)(const void *)pool;
    const int32_t n = __atomic_load_n((const int32_t *)(const void *)(pool + 0x18),
                                      __ATOMIC_ACQUIRE);
    if (n > 0) {
        /* The job was published before this call. */
        atomic_thread_fence(memory_order_seq_cst);
        for (uint64_t mask = atomic_load(&bs_spinning_workers); mask; mask &= mask - 1) {
            spin_reg *const r = &g_spin[__builtin_ctzll(mask)];
            const uint8_t *s = atomic_load_explicit(&r->slot, memory_order_acquire);
            if (s < slots || s >= slots + (size_t)n * SLOT_STRIDE) continue;
            /* Already leaving on the game's flag: wake someone else. */
            if (__atomic_load_n(s + SLOT_FLAG, __ATOMIC_RELAXED) == 2) continue;
            uint32_t want = SPIN_SPINNING;
            if (atomic_compare_exchange_strong(&r->state, &want, SPIN_SIGNALLED)) {
                COUNT(g_wake_spin.v);
                return;
            }
        }
        bool parked = false;                /* only to label the count */
        for (int32_t i = 0; i < n && !parked; i++)
            parked = __atomic_load_n(slots + (size_t)i * SLOT_STRIDE + SLOT_FLAG,
                                     __ATOMIC_RELAXED) == 1;
        if (parked) COUNT(g_wake_lock.v);
        else COUNT(g_wake_fallback.v);
    }
    bs_wake_orig(pool, mode);
}

void bs_wake_counts(bs_wake_stats *o) {
    *o = (bs_wake_stats){ LOAD(g_wake_calls.v), LOAD(g_wake_spin.v), LOAD(g_wake_lock.v),
                          LOAD(g_wake_fallback.v) };
}

void bs_worker_counts(uint64_t *spin_hits, uint64_t *spin_parks) {
    *spin_hits = LOAD(g_spin_hits.v);
    *spin_parks = LOAD(g_spin_parks.v);
}

/* Replaces the call to an empty per-thread setup function; x0 passes through. */
static uint64_t worker_init_hook(uint64_t arg) {
    char name[64] = "";
    pthread_getname_np(pthread_self(), name, sizeof name);
    if (strncmp(name, "Task_", 5) != 0) COUNT(g_qos_other.v);
    else if (pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0)
        COUNT(g_qos_set.v);
    else COUNT(g_qos_failed.v);
    return arg;
}

/* ---- tick epoch (+0x7c6a5c) and GetOpinion (+0x27f374) ------------------- */

bs_tick_fn bs_tick_orig;
_Atomic uint64_t bs_sim_tick;
_Atomic int bs_tick_depth;
_Atomic uint64_t bs_tick_time;
void (*bs_tick_enter_hook)(void);
void (*bs_tick_exit_hook)(uint64_t elapsed);

uint64_t bs_tick(void *state, void *cmd) {
    atomic_fetch_add_explicit(&bs_sim_tick, 1, memory_order_acq_rel);
    const uint64_t t0 = cntvct();
    const int outer = atomic_fetch_add_explicit(&bs_tick_depth, 1, memory_order_acq_rel);
    if (!outer && bs_tick_enter_hook) bs_tick_enter_hook();
    const uint64_t r = bs_tick_orig(state, cmd);
    if (!outer) {
        const uint64_t elapsed = cntvct() - t0;
        atomic_fetch_add_explicit(&bs_tick_time, elapsed, memory_order_relaxed);
        if (bs_tick_exit_hook) bs_tick_exit_hook(elapsed);
    }
    atomic_fetch_sub_explicit(&bs_tick_depth, 1, memory_order_acq_rel);
    return r;
}

#define OPINION_BITS 16
#define COUNTRY_ID_OFFSET 0x20
bs_opinion_fn bs_opinion_orig;
/*
 * Country ids carry a generation in the top byte (16777218, 234881042, ...), so
 * the key holds both ids whole and an entry is 128 bits: {a:32 | b:32,
 * tick:32 | opinion:32}. An aligned LDP/STP is single-copy atomic on every
 * Apple Silicon core (FEAT_LSE2), so an entry is never read half written.
 */
typedef struct { _Alignas(16) uint64_t key, val; } opinion_slot;
static opinion_slot g_opinion[1u << OPINION_BITS];
static counter g_op_hits, g_op_misses, g_op_bypass[BS_OPINION_BYPASS_KINDS];

static inline opinion_slot slot_load(const opinion_slot *p) {
    opinion_slot v;
    __asm__ volatile("ldp %0, %1, [%2]" : "=&r"(v.key), "=&r"(v.val) : "r"(p) : "memory");
    return v;
}

static inline void slot_store(opinion_slot *p, uint64_t key, uint64_t val) {
    __asm__ volatile("stp %0, %1, [%2]" :: "r"(key), "r"(val), "r"(p) : "memory");
}

/*
 * Entries are only used while a tick runs and only within that tick, so a
 * paused game, a freshly loaded save and commands between ticks never see one.
 * Changes to an opinion within one tick are not noticed.
 */
uint64_t bs_get_opinion(void *self, void *other, void *breakdown) {
    bs_opinion_bypass why;
    if (breakdown) {
        why = BS_BYPASS_BREAKDOWN;
        goto bypass;
    }
    if (atomic_load_explicit(&bs_tick_depth, memory_order_acquire) <= 0) {
        why = BS_BYPASS_NOTICK;
        goto bypass;
    }
    const uint32_t tick = (uint32_t)atomic_load_explicit(&bs_sim_tick, memory_order_acquire);
    uint32_t a = UINT32_MAX, b = UINT32_MAX;
    if (self && other) {
        memcpy(&a, (const uint8_t *)self + COUNTRY_ID_OFFSET, 4);
        memcpy(&b, (const uint8_t *)other + COUNTRY_ID_OFFSET, 4);
    }
    if (!tick || a == UINT32_MAX || b == UINT32_MAX) {
        why = BS_BYPASS_ID;
        goto bypass;
    }

    const uint64_t key = (uint64_t)a << 32 | b;
    opinion_slot *slot = &g_opinion[(key * 0x9E3779B97F4A7C15ull) >> (64 - OPINION_BITS)];
    const opinion_slot e = slot_load(slot);
    if (e.key == key && e.val >> 32 == tick) {
        COUNT(g_op_hits.v);
        return (uint32_t)e.val;
    }
    const uint64_t r = bs_opinion_orig(self, other, breakdown);
    const int32_t v = (int32_t)r;           /* the game returns an int in w0 */
    if (v < -(1 << 19) || v >= (1 << 19)) { /* implausible: don't keep it */
        COUNT(g_op_bypass[BS_BYPASS_VAL].v);
        return r;
    }
    slot_store(slot, key, (uint64_t)tick << 32 | (uint32_t)v);
    COUNT(g_op_misses.v);
    return r;
bypass:
    COUNT(g_op_bypass[why].v);
    return bs_opinion_orig(self, other, breakdown);
}

void bs_opinion_bypass_counts(uint64_t out[BS_OPINION_BYPASS_KINDS]) {
    for (int i = 0; i < BS_OPINION_BYPASS_KINDS; i++) out[i] = LOAD(g_op_bypass[i].v);
}

void bs_opinion_counts(uint64_t *hits, uint64_t *misses, uint64_t *bypasses) {
    *hits = LOAD(g_op_hits.v);
    *misses = LOAD(g_op_misses.v);
    *bypasses = 0;
    for (int i = 0; i < BS_OPINION_BYPASS_KINDS; i++) *bypasses += LOAD(g_op_bypass[i].v);
}

/* ---- per-ship targeting copy (+0x844c14) --------------------------------- */

/*
 * CShipUpdateParallelFunc deep-copies the fleet's target lists for every ship
 * and only reads the copy. Pass the map entry itself, and skip the destructor.
 * `site` is +0x844c14; docs/research/re_armada_combat_sim.md section 1.
 */
#define TC_TAIL ((0x844c90 - 0x844c14) / 4)
static const uint32_t TC_OLD[4] = { 0x91004101, 0x910123E0, 0x9400066E, 0x14000018 };
static const uint32_t TC_NEW[4] = { 0x91004102, 0xAA1603E0, 0xAA1703E1, 0x1400001B };
#define TC_TAIL_OLD 0xF00157C8u             /* adrp x8, destructor start */
#define TC_TAIL_NEW 0x17FFFFABu             /* b +0x844b3c, next ship */

bs_hook_status bs_no_target_copy(uint32_t *site, uintptr_t code_start,
                                 uintptr_t code_end) {
    if ((uintptr_t)site < code_start || (uintptr_t)(site + TC_TAIL + 1) > code_end)
        return BS_HOOK_E_ARG;
    if (memcmp(site, TC_OLD, sizeof TC_OLD) || site[TC_TAIL] != TC_TAIL_OLD)
        return BS_HOOK_E_STATE;             /* all five, or nothing */
    bs_hook_status rc = bs_patch_words(site, TC_NEW, 4, code_start, code_end);
    if (rc != BS_HOOK_OK) return rc;
    const uint32_t tail = TC_TAIL_NEW;
    rc = bs_patch_words(site + TC_TAIL, &tail, 1, code_start, code_end);
    /* The head alone would destroy a struct that was never built. */
    if (rc != BS_HOOK_OK && bs_patch_words(site, TC_OLD, 4, code_start, code_end)) abort();
    return rc;
}

/* ---- per-fleet targeting copy before the missile update (+0x7c89dc) ------ */

/*
 * CGameState::MicroUpdate copies each fleet's target lists for +0x1168758, whose
 * callees (+0xa62e30, +0xa60830, +0xa617c0, +0xd99ac0) only read them, and the
 * map holding them is written only by the function doing the copy. So the map
 * entry itself is passed. The destructor being skipped also reloaded the loop
 * count into x21, which the new code must do; one more word comes from turning
 * the end() compare, whose branch is always taken on the fall-through path,
 * into a plain branch. `site` is +0x7c89cc.
 */
static const uint32_t TC2_OLD[14] = {
    0xEB08013F, 0x540001A0, 0x91004121, 0x910223E0, 0x9401F6FE, 0x1400001E, 0xD001730B,
    0x395B216B, 0x0B0B014A, 0x1100054A, 0x93407D4A, 0x9B192148, 0xEB08013F, 0x54FFFEA1 };
static const uint32_t TC2_NEW[14] = {
    0x1400000E, 0x91004121, 0xAA1503E0, 0x94267F60, 0xF9401FF5, 0x17FFFFBB, 0xD001730B,
    0x395B216B, 0x0B0B014A, 0x1100054A, 0x93407D4A, 0x9B192148, 0xEB08013F, 0x54FFFE81 };
/* The empty-map path: add x1,sp,#0x88; mov x0,x21; bl +0x1168758 ... and the
 * destructor's "ldr x21, [sp, #0x38]". */
#define TC2_CALL ((0x7c8a58 - 0x7c89cc) / 4)
#define TC2_RELOAD ((0x7c8b3c - 0x7c89cc) / 4)
static const uint32_t TC2_CALL_WORDS[3] = { 0x910223E1, 0xAA1503E0, 0x94267F3E };
#define TC2_RELOAD_WORD 0xF9401FF5u

bs_hook_status bs_no_target_copy2(uint32_t *site, uintptr_t code_start,
                                  uintptr_t code_end) {
    if ((uintptr_t)site < code_start || (uintptr_t)(site + TC2_RELOAD + 1) > code_end)
        return BS_HOOK_E_ARG;
    if (memcmp(site, TC2_OLD, sizeof TC2_OLD) ||
        memcmp(site + TC2_CALL, TC2_CALL_WORDS, sizeof TC2_CALL_WORDS) ||
        site[TC2_RELOAD] != TC2_RELOAD_WORD)
        return BS_HOOK_E_STATE;
    /*
     * Three writes: the probe loop branches to word 6 (+0x7c89e4, unchanged),
     * which the patcher refuses inside a range. So take the branch at word 13
     * away, write words 0..5, then put the retargeted branch back.
     */
    const uint32_t nop = 0xD503201F;
    bs_hook_status rc = bs_patch_words(site + 13, &nop, 1, code_start, code_end);
    if (rc != BS_HOOK_OK) return rc;
    rc = bs_patch_words(site, TC2_NEW, 6, code_start, code_end);
    if (rc != BS_HOOK_OK) {
        if (bs_patch_words(site + 13, &TC2_OLD[13], 1, code_start, code_end)) abort();
        return rc;
    }
    /* A head without the branch would skip the copy path: never leave it. */
    if (bs_patch_words(site + 13, &TC2_NEW[13], 1, code_start, code_end)) abort();
    return BS_HOOK_OK;
}

/* ---- globals used by perf_thunks.S --------------------------------------- */

#define MODSCAN_DEFS_OFFSET 0x35a9a88ull
const uint64_t *bs_modscan_defs_slot;
void *bs_weapon_orig;
uint64_t bs_prefetch_calls;
uint32_t (*bs_deadline_is_last)(uint32_t index);
void *bs_deadline_next;
uint64_t bs_prefetch_all_calls[BS_PF_KINDS];
void *bs_prefetch_next[BS_PF_NEXTS];

/* ---- installation -------------------------------------------------------- */

static struct {
    bs_perf_log_fn log;
    const bs_image_info *img;
    unsigned requested, installed;
    bool worker, fast_sin, fast_sqrt, modscan, prefetch, opinion, tick;
    bool chunk, target, pair, damage;
    bool prefetch_all, range, wake, move_chunk;
    bool hyper;
} P;

__attribute__((format(printf, 1, 2)))
static void say(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (P.log) P.log(buf);
}

static uint8_t *at(uint64_t offset) { return (uint8_t *)P.img->base + offset; }

/* FNV-1a of the game bytes, so no game code has to be stored here. */
static bool bytes_match(uint64_t offset, size_t len, uint64_t want) {
    const uintptr_t a = (uintptr_t)at(offset);
    if (a < P.img->text_start || a + len > P.img->text_end) return false;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < len; i++) h = (h ^ ((const uint8_t *)a)[i]) * 0x100000001b3ull;
    return h == want;
}

static bool report(const char *name, uint64_t offset, bs_hook_status rc) {
    if (rc != BS_HOOK_OK) {
        say("perf %s@0x%llx NOT installed: %s", name, (unsigned long long)offset,
            bs_hook_strerror(rc));
        return false;
    }
    P.installed++;
    say("perf %s@0x%llx verified and installed", name, (unsigned long long)offset);
    return true;
}

static bool refuse(const char *name, uint64_t offset) {
    say("perf %s@0x%llx refused: game bytes differ from the verified build", name,
        (unsigned long long)offset);
    return false;
}

static bool entry_patch(const char *name, uint64_t offset, size_t len, uint64_t hash,
                        void *replacement, void **orig) {
    static bs_hook hooks[24];
    static unsigned n;
    P.requested++;
    if (n == 24 || !bytes_match(offset, len, hash)) return refuse(name, offset);
    return report(name, offset,
                  bs_hook_install_entry(&hooks[n++], at(offset), replacement, orig,
                                        P.img->text_end));
}

static bool call_patch(const char *name, uint64_t offset, void *replacement,
                       void **orig) {
    static bs_hook hooks[32];
    static unsigned n;
    if (n == 32) return refuse(name, offset);
    return report(name, offset,
                  bs_hook_install_call(&hooks[n++], at(offset), replacement, orig));
}

static void install_sqrt(const struct sqrt_site *s) {
    P.requested++;
    const uint64_t loop = s->offset + 12;
    const uintptr_t a = (uintptr_t)at(s->offset);
    if (a < P.img->text_start || a + sizeof s->expect > P.img->text_end ||
        memcmp((const void *)a, s->expect, sizeof s->expect)) {
        refuse("fast_sqrt", loop);
        return;
    }
    uint32_t words[BS_SQRT_WORDS];
    bs_sqrt_words(s->rn, s->rd, words);
    if (report("fast_sqrt", loop,
               bs_patch_words((uint32_t *)at(loop), words, BS_SQRT_WORDS,
                              P.img->text_start, P.img->text_end)))
        P.fast_sqrt = true;
}

static bool on(const char *name, bool fallback) {
    const char *v = getenv(name);
    return v && *v ? strcmp(v, "1") == 0 : fallback;
}

/* ---- Phase 4B: A1-A4 ----------------------------------------------------- */

/* +0x2795748: the job splitter both A1 and A2 wrap. */
static bool scheduler_matches(void) {
    return bytes_match(0x2795748, 0x138, 0x22585e0733d4f964ull);
}

static void install_chunk_opt(void) {
    static const struct { uint64_t call, site; size_t len; uint64_t hash; } S[2] = {
        { 0x7de72c, 0x7de710, 0x24, 0x1ce1b01f3d247105ull },    /* ticks_per_turn 1 */
        { 0x7de87c, 0x7de864, 0x34, 0x6df374899474db44ull },    /* warp */
    };
    const char *v = getenv("BS_SHIP_CHUNK");
    const long chunk = v && *v ? strtol(v, NULL, 10) : 16;
    bs_ship_chunk = chunk < 1 ? 0 : chunk > 100000 ? 100000 : (int32_t)chunk;
    /* Verify everything first: a patched call would change the site's hash. */
    bool ok[2];
    for (int i = 0; i < 2; i++)
        ok[i] = scheduler_matches() && bytes_match(S[i].site, S[i].len, S[i].hash);
    for (int i = 0; i < 2; i++) {
        P.requested++;
        if (!ok[i]) refuse("chunk_opt", S[i].call);
        else P.chunk |= call_patch("chunk_opt", S[i].call, (void *)bs_ship_sched,
                                   (void **)&bs_sched_orig);
    }
    /* +0x11ab26c: the movement parallel-for, mode 0 = one chunk per worker. */
    P.requested++;
    if (!scheduler_matches() || !bytes_match(0x11ab250, 0x3c, 0x596062bd98e10215ull) ||
        !bytes_match(0x11b6c80, 0x150, 0xe2de22e2f88202cdull))
        refuse("chunk_opt_move", 0x11ab26c);
    else
        P.chunk |= P.move_chunk = call_patch("chunk_opt_move", 0x11ab26c,
                                             (void *)bs_ship_sched, (void **)&bs_sched_orig);
    say("perf chunk_opt target_chunk=%d movement=%d", bs_ship_chunk, P.move_chunk);
}

static void install_target_memo(bool shadow) {
    const bool ok = scheduler_matches() &&
        bytes_match(0xd993e8, 0x44, 0xff44b1dc52028e7bull) &&
        bytes_match(0x2795880, 0x38, 0x78b6ef0db89271b8ull) &&  /* +0x14 = job count */
        bytes_match(0x2745dd8, 0x140, 0x9a24d166c001b7cfull) && /* job index setter */
        bytes_match(0xd9cc48, 0x214, 0x978b132b94f1b482ull);
    if (!ok) {
        P.requested += 2;
        refuse("target_memo", 0xd9cc48);
        return;
    }
    bs_fill_index = (bs_index_fn)(void *)at(0x2745dd8);
    bs_target_memo_mode = shadow ? BS_TARGET_SHADOW : BS_TARGET_LIVE;
    P.target = entry_patch("target_memo", 0xd9cc48, 0x214, 0x978b132b94f1b482ull,
                           (void *)bs_target_fill, (void **)&bs_fill_orig);
    P.requested++;
    /* Never serial without the memo. In shadow mode the wrapper only passes. */
    if (P.target)
        call_patch("target_fill_sched", 0xd99408, (void *)bs_fill_sched,
                   (void **)&bs_sched_orig);
    else
        bs_target_memo_mode = BS_TARGET_OFF;
    say("perf target_memo mode=%s", !P.target ? "off" : shadow ? "shadow" : "live");
}

static void install_damage_memo(bool shadow) {
    P.requested++;
    if (!bytes_match(0xd9c3ac, 0x18, 0xb33be713ee28fdfdull) ||
        !bytes_match(0x12deb2c, 0x4ec, 0x107673b2cb27f782ull)) {
        refuse("damage_memo", 0xd9c3bc);
        return;
    }
    bs_damage_shadow = shadow;
    P.damage = call_patch("damage_memo", 0xd9c3bc, (void *)bs_damage,
                          (void **)&bs_damage_orig);
    say("perf damage_memo shadow=%d", shadow);
}

/* ---- serial entity loop prefetches ---------------------------------------- */

static const struct pf_site {
    const char *name;
    uint64_t call;              /* the BL that is redirected */
    bs_pf_next next;
    void (*thunk)(void);
    bool handles;               /* an id array: needs BS_PREFETCH_HANDLES */
    struct { uint64_t off; uint32_t len; uint64_t hash; } code[2];  /* loop, callee */
} PF_SITES[] = {
    { "prefetch_countries", 0x7d0b9c, BS_PF_NEXT_COUNTRIES, bs_pf_countries_thunk, false,
      { { 0x7d0b94, 0x1c, 0xb3a0360a44d3e3ecull }, { 0x265480, 0x40, 0xa78336e3b3409d05ull } } },
    { "prefetch_planets", 0x12b3948, BS_PF_NEXT_PLANET_A, bs_pf_planet_a_thunk, false,
      { { 0x12b3890, 0x134, 0xc59b8872a64f873aull }, { 0x1295984, 0x40, 0x1160031a21ed8306ull } } },
    { "prefetch_planets", 0x12b38ec, BS_PF_NEXT_PLANET_C, bs_pf_planet_c_thunk, false,
      { { 0x12b3890, 0x134, 0xc59b8872a64f873aull }, { 0x12b3fc8, 0x40, 0xebe11a69a1cf1368ull } } },
    { "prefetch_planets", 0x12b3a7c, BS_PF_NEXT_PLANET_B, bs_pf_planet_b_thunk, false,
      { { 0x12b39c4, 0x134, 0x1bd05bd6eb84523dull }, { 0x12972b0, 0x40, 0x6737290f83d3fd0eull } } },
    { "prefetch_planets", 0x12b3a20, BS_PF_NEXT_PLANET_C, bs_pf_planet_c_thunk, false,
      { { 0x12b39c4, 0x134, 0x1bd05bd6eb84523dull }, { 0x12b3fc8, 0x40, 0xebe11a69a1cf1368ull } } },
    { "prefetch_ships", 0x7d4244, BS_PF_NEXT_SHIPS, bs_pf_ships_thunk, true,
      { { 0x7d41e0, 0x68, 0xcecb45739c44c494ull }, { 0x12ce9a0, 0x40, 0x478ee2842d663d32ull } } },
    { "prefetch_fleets", 0x7d5e1c, BS_PF_NEXT_FLEETS, bs_pf_fleets_thunk, true,
      { { 0x7d5d9c, 0x84, 0xd4e59fb6086c2735ull }, { 0x1147520, 0x40, 0x66fd59d53f620a5eull } } },
    { "prefetch_rebuild", 0x7c8704, BS_PF_NEXT_REBUILD, bs_pf_rebuild_thunk, true,
      { { 0x7c8680, 0x88, 0xd1a3eade65f99abaull }, { 0x8568e8, 0x40, 0x761600ad02e77994ull } } },
};
#define PF_COUNT_SITES (sizeof PF_SITES / sizeof *PF_SITES)
/* The countries loop head, which holds the index and bound the thunk reads. */
#define PF_COUNTRY_HEAD 0x7d0a10, 0x24, 0x66d119b03f338704ull

static void install_prefetch_all(bool handles) {
    /* Verify everything first: a patched call changes its loop's hash. */
    bool ok[PF_COUNT_SITES];
    for (size_t i = 0; i < PF_COUNT_SITES; i++) {
        const struct pf_site *s = &PF_SITES[i];
        ok[i] = bytes_match(s->code[0].off, s->code[0].len, s->code[0].hash) &&
                bytes_match(s->code[1].off, s->code[1].len, s->code[1].hash) &&
                (s->next != BS_PF_NEXT_COUNTRIES || bytes_match(PF_COUNTRY_HEAD));
    }
    for (size_t i = 0; i < PF_COUNT_SITES; i++) {
        const struct pf_site *s = &PF_SITES[i];
        if (s->handles && !handles) continue;
        P.requested++;
        if (!ok[i]) refuse(s->name, s->call);
        else P.prefetch_all |= call_patch(s->name, s->call, (void *)s->thunk,
                                          &bs_prefetch_next[s->next]);
    }
    if (!handles)
        say("perf prefetch ships/fleets/rebuild skipped: id arrays, set "
            "BS_PREFETCH_HANDLES=1");
}

/* ---- per-fleet targeting copy, per-weapon range prefilter ----------------- */

static void install_target_copy2(void) {
    P.requested++;
    /* The functions the read-only proof covers. */
    if (!bytes_match(0x1168758, 0x30, 0xd527572fd4551643ull) ||
        !bytes_match(0xa62e30, 0x124, 0x8dda27d6973526e7ull) ||
        !bytes_match(0xa60830, 0xf90, 0xd68623f79babf666ull) ||
        !bytes_match(0xa617c0, 0x2b8, 0xcfabab4f37df2edcull) ||
        !bytes_match(0xd99ac0, 0x94, 0x8a204ebfea6ca2acull)) {
        refuse("no_target_copy2", 0x7c89cc);
        return;
    }
    const bs_hook_status rc = bs_no_target_copy2((uint32_t *)at(0x7c89cc),
                                                 P.img->text_start, P.img->text_end);
    if (rc == BS_HOOK_E_STATE) refuse("no_target_copy2", 0x7c89cc);
    else report("no_target_copy2", 0x7c89cc, rc);
}

/* A __const value +0x111a78 and its callers use. */
static bool const_is(uint64_t offset, int64_t want) {
    int64_t v;
    memcpy(&v, at(offset), 8);
    return v == want;
}

static void install_range_prefilter(bool shadow) {
    if (!bytes_match(0xd9be84, 0x424, 0xa02dc402a71d7ed1ull) ||
        !bytes_match(0x204548, 4, 0xad0ddcc4057e985bull) ||
        !bytes_match(0x20437c, 0x13c, 0xa31151ff72aa098eull) ||
        !bytes_match(0x20454c, 0xd0, 0xbcc5d556f4b9693eull) ||
        !bytes_match(0x111a78, 0xe0, 0xbfad75803c37f02aull) ||
        !const_is(0x30247c0, 10000) || !const_is(0x3024788, 0)) {
        P.requested++;
        refuse("range_prefilter", 0xd9be84);
        return;
    }
    bs_range_limits = (bs_limits_fn)(void *)at(0x204548);
    bs_range_ship_table = (const uint8_t *const *)(const void *)at(0x35aa480);
    bs_range_null_ship = (const uint8_t *const *)(const void *)at(0x35aa488);
    bs_range_shadow = shadow;
    P.range = entry_patch("range_prefilter", 0xd9be84, 0x424, 0xa02dc402a71d7ed1ull,
                          (void *)bs_range_filter_thunk, &bs_range_orig);
    say("perf range_prefilter shadow=%d min_cands=%d", shadow, BS_RANGE_MIN_CANDS);
}

/* ---- 8.5: hop-count lookup +0x2c53e8, docs/research/re_hyperlane_wire.md ----------- */

static void install_hyperlane(bs_hyper_mode mode) {
    bool ok = bytes_match(0x2c53e8, 0x2ac, 0x392c10d3ab65d41aull) &&
              bytes_match(0x5bd1a4, 0x1c, 0xfd1f081c0ac23a30ull) &&   /* cache key */
              bytes_match(0x279542c, 0x44, 0x9d8e46f0203d02c8ull) &&
              bytes_match(0x2795470, 0x0c, 0x6910987f043243fbull);
    if (ok && mode != BS_HYPER_PROBE)
        ok = bytes_match(0x310fe0, 0x804, 0x99aa96f611a92e3bull) &&   /* the search */
             bytes_match(0x3117e4, 0x21c, 0x0447033968427bd0ull) &&   /* its edge rule */
             bytes_match(0x30f350, 0x21c, 0x704ec3a4c609fca0ull) &&
             bytes_match(0x1007e4, 0x9c, 0x7645aa970e175b54ull) &&
             bytes_match(0x100880, 0x40, 0xbce441f89e1c4c45ull) &&
             bytes_match(0x1057bc, 0x254, 0xa6c7cb572aa24397ull) &&
             bytes_match(0x310490, 0x35c, 0x1f1af5c7cba92425ull) &&
             bytes_match(0x279549c, 0x38, 0xaeac17e6f6605903ull) &&
             bytes_match(0x27954d4, 0x0c, 0x2d7c6f623c69666bull) &&
             bytes_match(0x2be27c, 0x124, 0xa4107b7b51cb82ebull) &&   /* cache clear */
             const_is(0x3024868, -100000) && const_is(0x3024860, 100000) &&
             const_is(0x3024788, 0);
    if (!ok) {
        P.requested++;
        refuse("blood_hyperlane", 0x2c53e8);
        return;
    }
    if (mode != BS_HYPER_PROBE) {
        if (!P.tick) {
            P.requested++;
            say("perf blood_hyperlane refused: needs the sim_tick hook");
            return;
        }
        if (!bs_hyper_load_blood()) {
            P.requested++;
            say("perf blood_hyperlane refused: Blood library or bs_graph_* missing");
            return;
        }
    }
    bs_hyper_game.systems = (const uint8_t *const *)(const void *)at(0x35aa848);
    bs_hyper_game.bypasses = (const uint8_t *const *)(const void *)at(0x35aafc0);
    bs_hyper_game.lock_shared = (bs_lock_fn)(void *)at(0x279542c);
    bs_hyper_game.unlock_shared = (bs_lock_fn)(void *)at(0x2795470);
    bs_hyper_game.lock = (bs_lock_fn)(void *)at(0x279549c);
    bs_hyper_game.unlock = (bs_lock_fn)(void *)at(0x27954d4);
    bs_hyper_game.insert = (bs_insert_fn)(void *)at(0x310490);
    bs_hyper_log = P.log;
    bs_hyper_mode_set(mode);
    /* The clear hook first: rows must never outlive a change it reports. */
    if (mode != BS_HYPER_PROBE &&
        !entry_patch("blood_hyperlane_clear", 0x2be27c, 0x124, 0xa4107b7b51cb82ebull,
                     (void *)bs_hyper_clear, (void **)&bs_hyper_clear_orig))
        return;
    P.hyper = entry_patch("blood_hyperlane", 0x2c53e8, 0x2ac, 0x392c10d3ab65d41aull,
                          (void *)bs_hyper_lookup, (void **)&bs_hyper_orig);
    say("perf blood_hyperlane mode=%s", !P.hyper ? "off" : mode == BS_HYPER_PROBE ? "probe"
        : mode == BS_HYPER_SHADOW ? "shadow" : "live");
}

void bs_perf_setup(const bs_image_info *img, bs_perf_log_fn log) {
    P.img = img;
    P.log = log;
    const bool worker = on("BS_WORKER_OPT", false), math = on("BS_FAST_MATH", false);
    const bool prefetch = on("BS_PREFETCH", false), opinion = on("BS_OPINION_CACHE", false);

    const char *fps = getenv("BS_TARGET_FPS");
    const bool warp = fps && strtol(fps, NULL, 10) > 0;
    const bool target_shadow = on("BS_TARGET_MEMO_SHADOW", false);
    const bool target = target_shadow || on("BS_TARGET_MEMO", false);
    const bool pair = on("BS_COUNTRY_PAIR_MEMO", false);
    const bool damage_shadow = on("BS_DAMAGE_MEMO_SHADOW", false);
    const bool damage = damage_shadow || on("BS_DAMAGE_MEMO", false);
    const bs_hyper_mode hyper = on("BS_BLOOD_HYPERLANE_SHADOW", false) ? BS_HYPER_SHADOW
        : on("BS_BLOOD_HYPERLANE", false) ? BS_HYPER_LIVE
        : on("BS_HYPERLANE_PROBE", false) ? BS_HYPER_PROBE : BS_HYPER_OFF;
    if (worker || opinion || warp || target || pair || damage || hyper > BS_HYPER_PROBE)
        P.tick = entry_patch("sim_tick", 0x7c6a5c, 0x40, 0x7dc67c38fc3004b6ull,
                             (void *)bs_tick, (void **)&bs_tick_orig);

    if (worker) {
        const char *us_env = getenv("BS_WORKER_SPIN_US");
        long us = us_env && *us_env ? strtol(us_env, NULL, 10) : 50;
        if (us < 0 || us > 1000) us = 50;
        bs_spin_ticks = (uint64_t)us * __builtin_arm_rsr64("cntfrq_el0") / 1000000u;
        bs_spin_only_in_tick = P.tick;
        P.worker = entry_patch("worker_park", 0x2795a94, 0x80, 0x21a37ddebfea3542ull,
                               (void *)bs_worker_park, (void **)&bs_park_orig);
        /* Without the spin there is nothing to wake lock-free. */
        if (P.worker && bs_spin_ticks && on("BS_WAKE_ONE_OPT", true)) {
            P.wake = entry_patch("wake_one", 0x2795c70, 0x180, 0x644f11afc8bc31ebull,
                                 (void *)bs_wake_one, (void **)&bs_wake_orig);
            bs_wake_one_opt = P.wake;
        }
        static void *init_orig;
        P.requested++;
        if (!bytes_match(0x2797888, 0x78, 0xff8124420109256aull) ||
            !bytes_match(0x279c6b4, 4, 0x2fe42bc03800fb45ull))   /* a lone RET */
            refuse("worker_qos", 0x27978a8);
        else
            P.worker |= call_patch("worker_qos", 0x27978a8, (void *)worker_init_hook,
                                   &init_orig);
        say("perf worker spin_us=%ld only_in_tick=%d", us, bs_spin_only_in_tick);
    }

    if (math && on("BS_FAST_SIN", true))
        P.fast_sin = entry_patch("fast_sin", 0x272efa4, 0x150, 0x817dda010dbb5602ull,
                                 (void *)bs_fast_sin, (void **)&bs_sin_orig);
    if (math && on("BS_FAST_SQRT", true))
        for (size_t i = 0; i < sizeof SQRT_SITES / sizeof *SQRT_SITES; i++)
            install_sqrt(&SQRT_SITES[i]);
    if (math && on("BS_FAST_MODSCAN", true)) {
        static void *unused;
        bs_modscan_defs_slot = (const uint64_t *)(const void *)at(MODSCAN_DEFS_OFFSET);
        P.modscan = entry_patch("fast_modscan", 0x1344638, 0x1cc, 0xb150241957bced32ull,
                                (void *)bs_fast_modscan, &unused);
    }

    if (on("BS_NO_TARGET_COPY", false)) {
        P.requested++;
        const bs_hook_status rc = bs_no_target_copy(
            (uint32_t *)at(0x844c14), P.img->text_start, P.img->text_end);
        if (rc == BS_HOOK_E_STATE) refuse("no_target_copy", 0x844c14);
        else report("no_target_copy", 0x844c14, rc);
    }

    if (on("BS_NO_TARGET_COPY2", on("BS_NO_TARGET_COPY", false))) install_target_copy2();

    const bool range_shadow = on("BS_RANGE_PREFILTER_SHADOW", false);
    if (range_shadow || on("BS_RANGE_PREFILTER", false))
        install_range_prefilter(range_shadow);

    /* Opinion caching and phase 2 also ask for this one, which cannot be done. */
    if (on("BS_TRIGGER_SCOPE_CACHE", opinion || on("BS_PERF_PHASE2", false)) ||
        on("BS_TRIGGER_SCOPE_SHADOW", false))
        say("perf trigger_scope_cache not installed: +0xe34b90 also depends on the "
            "scope instance and logs errors");

    if (on("BS_PREFETCH_ALL", prefetch))
        install_prefetch_all(on("BS_PREFETCH_HANDLES", false));

    if (prefetch) {
        P.requested++;
        if (!bytes_match(0x7c8770, 0x1c, 0x4acbe653d4d83ee1ull) ||
            !bytes_match(0x12d8ce8, 0x40, 0x5ef7ea6f294c36fbull))
            refuse("weapon_prefetch", 0x7c8784);
        else
            P.prefetch = call_patch("weapon_prefetch", 0x7c8784,
                                    (void *)bs_weapon_prefetch_thunk, &bs_weapon_orig);
    }

    if (opinion) {
        if (!P.tick) {
            P.requested++;
            say("perf opinion_cache refused: needs the sim_tick hook");
        } else {
            P.opinion = entry_patch("opinion_cache", 0x27f374, 0xbc,
                                    0x61d8cb5eaefa827full, (void *)bs_get_opinion,
                                    (void **)&bs_opinion_orig);
        }
    }
    if (on("BS_CHUNK_OPT", false)) install_chunk_opt();
    if (hyper != BS_HYPER_OFF) install_hyperlane(hyper);
    if ((target || pair || damage) && !P.tick) {
        P.requested++;
        say("perf battle memos refused: need the sim_tick hook");
    } else {
        if (target) install_target_memo(target_shadow);
        if (pair)
            P.pair = entry_patch("country_pair_memo", 0x13fd20, 0x264, 0x24ca1fe876bb6becull,
                                 (void *)bs_country_flags, (void **)&bs_pair_orig);
        if (damage) install_damage_memo(damage_shadow);
    }
    if (P.requested)
        say("perf: %u/%u patches installed", P.installed, P.requested);
}

bool bs_perf_has_tick(void) { return P.tick; }

void bs_perf_counts(unsigned *requested, unsigned *installed) {
    *requested = P.requested;
    *installed = P.installed;
}

void bs_perf_log_stats(const char *why) {
    if (!P.installed) return;
    if (P.tick)
        say("stats(%s) perf sim_ticks=%llu", why, (unsigned long long)LOAD(bs_sim_tick));
    if (P.worker)
        say("stats(%s) perf worker spin_hits=%llu spin_parks=%llu qos_threads_set=%llu "
            "qos_failed=%llu qos_not_task=%llu", why,
            (unsigned long long)LOAD(g_spin_hits.v),
            (unsigned long long)LOAD(g_spin_parks.v),
            (unsigned long long)LOAD(g_qos_set.v),
            (unsigned long long)LOAD(g_qos_failed.v),
            (unsigned long long)LOAD(g_qos_other.v));
    if (P.wake) {
        bs_wake_stats w;
        bs_wake_counts(&w);
        say("wake_one(%s) calls=%llu spin_wakes=%llu lock_wakes=%llu fallbacks=%llu", why,
            (unsigned long long)w.calls, (unsigned long long)w.spin_wakes,
            (unsigned long long)w.lock_wakes, (unsigned long long)w.fallbacks);
    }
    if (P.hyper) {
        bs_hyper_stats h;
        bs_hyper_counts(&h);
        say("blood_hyperlane(%s) calls=%llu misses=%llu blood_rows=%llu blood_hits=%llu "
            "fallbacks=%llu miss_ms=%.1f shadow_ok=%llu shadow_mismatches=%llu "
            "asymmetric=%llu traps=%llu", why, (unsigned long long)h.calls,
            (unsigned long long)h.misses, (unsigned long long)h.rows,
            (unsigned long long)h.blood_hits, (unsigned long long)h.fallbacks,
            1e3 * (double)h.miss_ticks / (double)__builtin_arm_rsr64("cntfrq_el0"),
            (unsigned long long)h.shadow_ok, (unsigned long long)h.shadow_mismatches,
            (unsigned long long)h.asymmetric, (unsigned long long)h.traps);
    }
    if (P.prefetch)
        say("stats(%s) perf prefetch calls=%llu", why,
            (unsigned long long)bs_prefetch_calls);
    if (P.prefetch_all)
        say("prefetch_all(%s) ships=%llu countries=%llu fleets=%llu rebuild=%llu "
            "planets=%llu", why, (unsigned long long)bs_prefetch_all_calls[BS_PF_SHIPS],
            (unsigned long long)bs_prefetch_all_calls[BS_PF_COUNTRIES],
            (unsigned long long)bs_prefetch_all_calls[BS_PF_FLEETS],
            (unsigned long long)bs_prefetch_all_calls[BS_PF_REBUILD],
            (unsigned long long)bs_prefetch_all_calls[BS_PF_PLANETS]);
    if (P.range) {
        bs_range_stats r;
        bs_range_counts(&r);
        say("range_prefilter(%s) calls=%llu cands_in=%llu cands_kept=%llu "
            "shadow_mismatches=%llu passed_through=%llu", why, (unsigned long long)r.calls,
            (unsigned long long)r.cands_in, (unsigned long long)r.cands_kept,
            (unsigned long long)r.shadow_mismatches, (unsigned long long)r.passed);
    }
    if (P.chunk) {
        uint64_t calls, clamped;
        bs_chunk_counts(&calls, &clamped);
        say("chunk_opt(%s) calls=%llu clamped=%llu target_chunk=%d", why,
            (unsigned long long)calls, (unsigned long long)clamped, bs_ship_chunk);
    }
    if (P.target) {
        bs_memo_counts c;
        bs_target_counts(&c);
        say("target_memo(%s) hits=%llu misses=%llu shadow_ok=%llu shadow_mismatches=%llu "
            "first_diff_off=%lld", why, (unsigned long long)c.hits,
            (unsigned long long)c.misses, (unsigned long long)c.shadow_ok,
            (unsigned long long)c.shadow_mismatches, (long long)c.first_diff_off);
    }
    if (P.pair) {
        uint64_t h, m, b;
        bs_pair_counts(&h, &m, &b);
        say("country_pair_memo(%s) hits=%llu misses=%llu hit_rate=%.1f%% bypasses=%llu", why,
            (unsigned long long)h, (unsigned long long)m,
            h + m ? 100.0 * (double)h / (double)(h + m) : 0.0, (unsigned long long)b);
    }
    if (P.damage) {
        uint64_t h, m, bad;
        bs_damage_counts(&h, &m, &bad);
        say("damage_memo(%s) hits=%llu misses=%llu hit_rate=%.1f%% shadow_mismatches=%llu",
            why, (unsigned long long)h, (unsigned long long)m,
            h + m ? 100.0 * (double)h / (double)(h + m) : 0.0, (unsigned long long)bad);
    }
    if (P.opinion) {
        uint64_t h, m, b;
        bs_opinion_counts(&h, &m, &b);
        say("stats(%s) perf opinion_cache hits=%llu misses=%llu bypasses=%llu "
            "hit_rate=%.1f%%", why, (unsigned long long)h, (unsigned long long)m,
            (unsigned long long)b, h + m ? 100.0 * (double)h / (double)(h + m) : 0.0);
        uint64_t why_b[BS_OPINION_BYPASS_KINDS];
        bs_opinion_bypass_counts(why_b);
        say("stats(%s) perf opinion_cache bypass_breakdown=%llu bypass_notick=%llu "
            "bypass_id=%llu bypass_val=%llu", why,
            (unsigned long long)why_b[BS_BYPASS_BREAKDOWN],
            (unsigned long long)why_b[BS_BYPASS_NOTICK],
            (unsigned long long)why_b[BS_BYPASS_ID],
            (unsigned long long)why_b[BS_BYPASS_VAL]);
    }
}
