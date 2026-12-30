/* Minimal inline hooking for macOS ARM64 (non-hardened processes). */
#ifndef BS_ARM64_HOOK_H
#define BS_ARM64_HOOK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    BS_HOOK_OK = 0,
    BS_HOOK_E_ARG,          /* bad / misaligned address */
    BS_HOOK_E_TOO_SHORT,    /* function ends inside the 16-byte patch */
    BS_HOOK_E_BRANCH_IN,    /* something branches into the patched bytes */
    BS_HOOK_E_UNSUPPORTED,  /* PC-relative instruction we cannot relocate */
    BS_HOOK_E_NOMEM,
    BS_HOOK_E_PROTECT,      /* mach_vm_protect / mprotect refused */
    BS_HOOK_E_NOT_BL,       /* call-site hook on a non-BL instruction */
    BS_HOOK_E_STATE,        /* not installed, or bytes changed under us */
} bs_hook_status;

typedef enum { BS_HOOK_ENTRY = 0, BS_HOOK_CALLSITE = 1 } bs_hook_kind;

typedef struct {
    bs_hook_kind kind;
    uint8_t *target;
    uint8_t original[16];
    uint8_t patched[16];
    size_t patch_len;       /* 16 for entry, 4 for call site */
    void *stub;             /* trampoline (entry) or veneer (call site) */
    bool installed;
} bs_hook;

typedef struct {
    const uint8_t *base;    /* runtime address of the Mach-O header */
    intptr_t slide;
    uint8_t uuid[16];
    bool has_uuid;
    uintptr_t text_start;   /* runtime bounds of __TEXT,__text */
    uintptr_t text_end;
} bs_image_info;

/* Test knob: place stubs anywhere and never emit a direct B/BL out of them. */
extern bool bs_hook_force_far;

const char *bs_hook_strerror(bs_hook_status s);
bool bs_hook_main_image(bs_image_info *out);

/*
 * Relocate n instructions from src_pc into out (which will execute at out_pc)
 * and append a jump back to src_pc + 4*n. Writes at most cap words.
 */
bs_hook_status bs_a64_relocate(const uint32_t *in, unsigned n, uint64_t src_pc,
                               uint32_t *out, size_t cap, uint64_t out_pc,
                               size_t *out_words);

/*
 * Redirect a function to `replacement`. *original_out receives a callable
 * pointer to the original and is written BEFORE the target is patched.
 * `code_end` bounds the scan for branches into the patch (0 = no scan).
 * Not safe while another thread may be executing the target page.
 */
bs_hook_status bs_hook_install_entry(bs_hook *h, void *target, void *replacement,
                                     void **original_out, uintptr_t code_end);

/* Redirect a single BL instruction. *original_out receives its old callee. */
bs_hook_status bs_hook_install_call(bs_hook *h, void *bl_site, void *replacement,
                                    void **original_out);

/*
 * Replace the one instruction at `site` with `bl target`, only if it currently
 * equals `expected_word` (else BS_HOOK_E_STATE). The instruction is dropped,
 * not relocated: `target` must do its job. A target out of BL range is reached
 * through a near veneer, which clobbers x16. LR must be dead or saved at `site`.
 */
bs_hook_status bs_hook_install_bl_insn(bs_hook *h, void *site, uint32_t expected_word,
                                       void *target);

/*
 * Overwrite up to 16 instructions in place (the caller has verified the old
 * ones). Refuses if a branch from outside the range lands inside it.
 */
bs_hook_status bs_patch_words(uint32_t *dst, const uint32_t *words, size_t n,
                              uintptr_t code_start, uintptr_t code_end);

/* Restore the original bytes. The stub stays mapped (a thread may be in it). */
bs_hook_status bs_hook_remove(bs_hook *h);

#endif
