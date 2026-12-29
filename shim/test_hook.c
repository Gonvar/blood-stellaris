/* Engine unit test: relocation correctness (near and far) and unhooking. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arm64_hook.h"

uint64_t g_value = 41, g_hot_runs;
extern uint64_t t_adrp(uint64_t), t_adr(uint64_t), t_ldrlit(void), t_ldrsimd(void);
extern uint64_t t_cbz(uint64_t), t_tbz(uint64_t), t_bcond(uint64_t), t_bl(uint64_t);
extern uint64_t t_btail(uint64_t), t_ip_live(void), t_ip17_live(void), t_caller(uint64_t);
extern void t_callsite(void), t_bad_short(void), t_bad_loop(void), t_bad_pcrel(void);

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static void *g_orig;
static unsigned g_entered;

/* Every case takes at most one integer argument. */
static uint64_t detour(uint64_t a) {
    g_entered++;
    return ((uint64_t (*)(uint64_t))g_orig)(a);
}

static void roundtrip(const char *name, void *fn, uint64_t arg, uint64_t expect,
                      uintptr_t code_end) {
    bs_hook h;
    uint64_t (*volatile f)(uint64_t) = (uint64_t (*)(uint64_t))fn;
    CHECK(f(arg) == expect);
    bs_hook_status rc = bs_hook_install_entry(&h, fn, (void *)detour, &g_orig, code_end);
    if (rc != BS_HOOK_OK) {
        printf("FAIL %s: install: %s\n", name, bs_hook_strerror(rc));
        failures++;
        return;
    }
    const unsigned before = g_entered;
    const uint64_t got = f(arg);
    if (got != expect || g_entered != before + 1) {
        printf("FAIL %s(%llu): got %llu want %llu\n", name, (unsigned long long)arg,
               (unsigned long long)got, (unsigned long long)expect);
        failures++;
    }
    CHECK(bs_hook_remove(&h) == BS_HOOK_OK);
    CHECK(f(arg) == expect && g_entered == before + 1);
    CHECK(memcmp(fn, h.original, 16) == 0);
}

static unsigned g_call_entered;
static uint64_t call_detour(uint64_t a) {
    g_call_entered++;
    return ((uint64_t (*)(uint64_t))g_orig)(a) + 1000;
}

int main(void) {
    bs_image_info img;
    CHECK(bs_hook_main_image(&img) && img.has_uuid);
    const uintptr_t end = img.text_end;

    for (int far = 0; far <= 1; far++) {
        bs_hook_force_far = far;
        roundtrip("adrp", (void *)t_adrp, 1, 42, end);
        roundtrip("adr", (void *)t_adr, 1, 1001, end);
        roundtrip("ldrlit", (void *)t_ldrlit, 0, 0x100000002ull, end);
        roundtrip("ldrsimd", (void *)t_ldrsimd, 0, 33, end);
        roundtrip("cbz-taken", (void *)t_cbz, 0, 100, end);
        roundtrip("cbnz-taken", (void *)t_cbz, 5, 205, end);
        roundtrip("tbz", (void *)t_tbz, 4, 2, end);
        roundtrip("tbnz", (void *)t_tbz, 3, 3, end);
        roundtrip("tb-fall", (void *)t_tbz, 1, 1, end);
        roundtrip("blt", (void *)t_bcond, 3, 10, end);
        roundtrip("beq", (void *)t_bcond, 10, 20, end);
        roundtrip("bfall", (void *)t_bcond, 11, 30, end);
        roundtrip("bl", (void *)t_bl, 21, 43, end);
        roundtrip("btail", (void *)t_btail, 4, 14, end);
        roundtrip("ip16", (void *)t_ip_live, 0, 12, end);
        roundtrip("ip17", (void *)t_ip17_live, 0, 12, end);
        printf("relocation pass done (%s jumps)\n", far ? "far" : "near");
    }
    bs_hook_force_far = false;

    bs_hook h;
    CHECK(bs_hook_install_call(&h, (void *)t_callsite, (void *)call_detour, &g_orig) == BS_HOOK_OK);
    CHECK(t_caller(5) == 1011 && g_call_entered == 1);
    CHECK(bs_hook_remove(&h) == BS_HOOK_OK);
    CHECK(t_caller(5) == 11 && g_call_entered == 1);
    CHECK(bs_hook_remove(&h) == BS_HOOK_E_STATE);

    uint8_t snap[16];
    memcpy(snap, (void *)t_bad_short, 16);
    CHECK(bs_hook_install_entry(&h, (void *)t_bad_short, (void *)detour, &g_orig, end) == BS_HOOK_E_TOO_SHORT);
    CHECK(memcmp(snap, (void *)t_bad_short, 16) == 0);
    CHECK(bs_hook_install_entry(&h, (void *)t_bad_loop, (void *)detour, &g_orig, end) == BS_HOOK_E_BRANCH_IN);
    CHECK(bs_hook_install_entry(&h, (void *)t_bad_pcrel, (void *)detour, &g_orig, end) == BS_HOOK_E_UNSUPPORTED);
    CHECK(bs_hook_install_call(&h, (void *)t_adrp, (void *)detour, &g_orig) == BS_HOOK_E_NOT_BL);
    CHECK(bs_hook_install_entry(&h, (char *)t_adrp + 2, (void *)detour, &g_orig, end) == BS_HOOK_E_ARG);

    printf("test_hook: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
