#include "arm64_hook.h"

#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define INSN_NOP 0xD503201Fu
#define INSN_LDR_X16_8 0x58000050u
#define INSN_BR_X16 0xD61F0200u
#define BRANCH_RANGE (1LL << 27)    /* B/BL reach +/-128MB */
#define SCAN_LIMIT 1024             /* instructions scanned for back-branches */

bool bs_hook_force_far = false;

const char *bs_hook_strerror(bs_hook_status s) {
    switch (s) {
    case BS_HOOK_OK: return "ok";
    case BS_HOOK_E_ARG: return "bad or misaligned address";
    case BS_HOOK_E_TOO_SHORT: return "function ends inside the 16-byte patch";
    case BS_HOOK_E_BRANCH_IN: return "a branch targets the patched bytes";
    case BS_HOOK_E_UNSUPPORTED: return "unrelocatable PC-relative instruction";
    case BS_HOOK_E_NOMEM: return "stub allocation failed";
    case BS_HOOK_E_PROTECT: return "memory protection change refused";
    case BS_HOOK_E_NOT_BL: return "call site is not a BL instruction";
    case BS_HOOK_E_STATE: return "hook not installed or bytes changed";
    }
    return "unknown";
}

bool bs_hook_main_image(bs_image_info *out) {
    memset(out, 0, sizeof *out);
    /* Do NOT assume image 0: with DYLD_INSERT_LIBRARIES on macOS 27 the
     * inserted dylib comes first. Find the MH_EXECUTE image. */
    const struct mach_header_64 *mh = NULL;
    for (uint32_t i = 0; i < _dyld_image_count() && !mh; i++) {
        const struct mach_header_64 *h = (const void *)_dyld_get_image_header(i);
        if (h && h->magic == MH_MAGIC_64 && h->filetype == MH_EXECUTE) {
            mh = h;
            out->slide = _dyld_get_image_vmaddr_slide(i);
        }
    }
    if (!mh) return false;
    out->base = (const uint8_t *)mh;

    const struct load_command *lc = (const void *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++) {
        if (lc->cmd == LC_UUID) {
            memcpy(out->uuid, ((const struct uuid_command *)lc)->uuid, 16);
            out->has_uuid = true;
        } else if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const void *)lc;
            if (strncmp(seg->segname, SEG_TEXT, 16) == 0) {
                const struct section_64 *sec = (const void *)(seg + 1);
                for (uint32_t j = 0; j < seg->nsects; j++) {
                    if (strncmp(sec[j].sectname, SECT_TEXT, 16) == 0) {
                        out->text_start = (uintptr_t)(sec[j].addr + out->slide);
                        out->text_end = out->text_start + sec[j].size;
                    }
                }
            }
        }
        lc = (const void *)((const uint8_t *)lc + lc->cmdsize);
    }
    return out->text_end != 0;
}

/* ---- instruction helpers ------------------------------------------------ */

static int64_t sext(uint64_t v, unsigned bits) {
    return (int64_t)(v << (64 - bits)) >> (64 - bits);
}

static bool reachable(uint64_t from, uint64_t to) {
    int64_t d = (int64_t)(to - from);
    return !bs_hook_force_far && d >= -BRANCH_RANGE && d < BRANCH_RANGE;
}

static uint32_t enc_b(uint64_t from, uint64_t to, bool link) {
    return (link ? 0x94000000u : 0x14000000u) | (((to - from) >> 2) & 0x03FFFFFFu);
}

/* B, B.cond, CBZ/CBNZ, TBZ/TBNZ (not BL): returns true and the destination. */
static bool local_branch_target(uint32_t i, uint64_t pc, uint64_t *dst) {
    if ((i & 0xFC000000u) == 0x14000000u)
        *dst = pc + sext(i & 0x03FFFFFFu, 26) * 4;
    else if ((i & 0xFF000000u) == 0x54000000u || (i & 0x7E000000u) == 0x34000000u)
        *dst = pc + sext((i >> 5) & 0x7FFFFu, 19) * 4;
    else if ((i & 0x7E000000u) == 0x36000000u)
        *dst = pc + sext((i >> 5) & 0x3FFFu, 14) * 4;
    else
        return false;
    return true;
}

/* Instructions after which execution never falls through. */
static bool is_terminator(uint32_t i) {
    if ((i & 0xFC000000u) == 0x14000000u) return true;               /* B */
    if ((i & 0xFE000000u) == 0xD6000000u && ((i >> 21) & 7) != 1)    /* BR/RET */
        return true;
    return (i & 0xFFFF0000u) == 0;                                   /* UDF */
}

/* PC-relative classes newer than the M1; refuse rather than mis-relocate. */
static bool is_unsupported_pcrel(uint32_t i) {
    if ((i & 0x7E000000u) == 0x74000000u) return true;   /* FEAT_CMPBR CB<cc> */
    if ((i & 0xFFC0001Fu) == 0xF380001Fu) return true;   /* AUTI[AB]SPPC imm */
    if ((i & 0xFFC0001Fu) == 0x5500001Fu) return true;   /* RETA[AB]SPPC imm */
    return false;
}

typedef struct {
    uint32_t *out;
    size_t cap, n;
    uint64_t pc;
    bool overflow;
} emitter;

static uint64_t here(const emitter *e) { return e->pc + e->n * 4; }

static void emit(emitter *e, uint32_t w) {
    if (e->n < e->cap) e->out[e->n++] = w;
    else e->overflow = true;
}

static void emit_quad(emitter *e, uint64_t v) {
    emit(e, (uint32_t)v);
    emit(e, (uint32_t)(v >> 32));
}

/* ldr xR, #8 ; b #12 ; .quad v */
static void emit_load_imm(emitter *e, unsigned reg, uint64_t v) {
    emit(e, 0x58000040u | reg);
    emit(e, 0x14000003u);
    emit_quad(e, v);
}

/* Unconditional jump; `scratch` is only clobbered when out of B range. */
static void emit_jump(emitter *e, uint64_t dst, unsigned scratch) {
    if (reachable(here(e), dst)) {
        emit(e, enc_b(here(e), dst, false));
        return;
    }
    emit(e, 0x58000040u | scratch);          /* ldr xS, #8 */
    emit(e, 0xD61F0000u | (scratch << 5));   /* br xS */
    emit_quad(e, dst);
}

bs_hook_status bs_a64_relocate(const uint32_t *in, unsigned n, uint64_t src_pc,
                               uint32_t *out, size_t cap, uint64_t out_pc,
                               size_t *out_words) {
    emitter e = { .out = out, .cap = cap, .pc = out_pc };
    const uint64_t src_end = src_pc + 4ull * n;

    /* Far jumps need a register; pick IP0/IP1 not written by moved code. */
    bool uses16 = false, uses17 = false;
    for (unsigned k = 0; k < n; k++) {
        unsigned rd = in[k] & 0x1F, rt2 = (in[k] >> 10) & 0x1F;
        uses16 |= rd == 16 || rt2 == 16;
        uses17 |= rd == 17 || rt2 == 17;
    }
    const unsigned scratch = !uses17 ? 17 : 16;
    const bool scratch_ok = !(uses16 && uses17);

    for (unsigned k = 0; k < n; k++) {
        const uint32_t i = in[k];
        const uint64_t pc = src_pc + 4ull * k;
        uint64_t dst;

        if (is_unsupported_pcrel(i)) return BS_HOOK_E_UNSUPPORTED;

        if ((i & 0xFC000000u) == 0x94000000u) {                 /* BL */
            dst = pc + sext(i & 0x03FFFFFFu, 26) * 4;
            if (dst >= src_pc && dst < src_end) return BS_HOOK_E_BRANCH_IN;
            if (reachable(here(&e), dst)) {
                emit(&e, enc_b(here(&e), dst, true));
            } else {                        /* BL may clobber x16 per the ABI */
                emit(&e, 0x58000070u);      /* ldr x16, #12 */
                emit(&e, 0xD63F0200u);      /* blr x16 */
                emit(&e, 0x14000003u);      /* b #12 */
                emit_quad(&e, dst);
            }
        } else if (local_branch_target(i, pc, &dst)) {
            if (dst >= src_pc && dst < src_end) return BS_HOOK_E_BRANCH_IN;
            if ((i & 0xFC000000u) == 0x14000000u) {             /* B */
                if (!reachable(here(&e), dst) && !scratch_ok)
                    return BS_HOOK_E_UNSUPPORTED;
                emit_jump(&e, dst, scratch);
            } else {                 /* cond +8 ; b over ; <jump to target> */
                if (!reachable(here(&e) + 8, dst) && !scratch_ok)
                    return BS_HOOK_E_UNSUPPORTED;
                uint32_t field = (i & 0x7E000000u) == 0x36000000u ? 0x3FFFu : 0x7FFFFu;
                emit(&e, (i & ~(field << 5)) | (2u << 5));
                const uint32_t stub_words = reachable(here(&e) + 4, dst) ? 1 : 4;
                emit(&e, 0x14000000u | (stub_words + 1));
                emit_jump(&e, dst, scratch);
            }
        } else if ((i & 0x1F000000u) == 0x10000000u) {          /* ADR/ADRP */
            const unsigned rd = i & 0x1F;
            const int64_t imm = sext((((i >> 5) & 0x7FFFFu) << 2) | ((i >> 29) & 3), 21);
            dst = (i & 0x80000000u) ? (pc & ~0xFFFull) + (uint64_t)(imm * 4096)
                                    : pc + (uint64_t)imm;
            if (rd == 31) emit(&e, INSN_NOP);
            else emit_load_imm(&e, rd, dst);
        } else if ((i & 0x3B000000u) == 0x18000000u) {          /* LDR literal */
            const unsigned rt = i & 0x1F, opc = i >> 30, v = (i >> 26) & 1;
            dst = pc + sext((i >> 5) & 0x7FFFFu, 19) * 4;
            if (dst >= src_pc && dst < src_end) return BS_HOOK_E_UNSUPPORTED;
            if (!v) {
                static const uint32_t ldr[3] = { 0xB9400000u, 0xF9400000u, 0xB9800000u };
                if (opc == 3 || rt == 31) {                     /* PRFM / zr */
                    emit(&e, INSN_NOP);
                } else {                    /* Rt doubles as the address reg */
                    emit_load_imm(&e, rt, dst);
                    emit(&e, ldr[opc] | (rt << 5) | rt);
                }
            } else {
                static const uint32_t ldr[3] = { 0xBD400000u, 0xFD400000u, 0x3DC00000u };
                if (opc == 3) return BS_HOOK_E_UNSUPPORTED;
                emit(&e, 0xF81F0FF1u);                  /* str x17, [sp, #-16]! */
                emit_load_imm(&e, 17, dst);
                emit(&e, ldr[opc] | (17u << 5) | rt);
                emit(&e, 0xF84107F1u);                  /* ldr x17, [sp], #16 */
            }
        } else {
            emit(&e, i);
        }
    }

    if (n && !is_terminator(in[n - 1])) {
        if (!reachable(here(&e), src_end) && !scratch_ok) return BS_HOOK_E_UNSUPPORTED;
        emit_jump(&e, src_end, scratch);
    }
    if (e.overflow) return BS_HOOK_E_NOMEM;
    *out_words = e.n;
    return BS_HOOK_OK;
}

/* ---- memory ------------------------------------------------------------- */

/* One RW page, preferably within B range of `near`. */
static void *alloc_stub(uintptr_t near) {
    const size_t page = (size_t)getpagesize();
    const int prot = PROT_READ | PROT_WRITE, flags = MAP_ANON | MAP_PRIVATE;

    if (!bs_hook_force_far) {
        const int64_t limit = BRANCH_RANGE - (2 << 20);
        for (int64_t off = 1 << 20; off < limit; off += 1 << 20) {
            for (int sign = 1; sign >= -1; sign -= 2) {
                uintptr_t hint = (near + (uintptr_t)(sign * off)) & ~(page - 1);
                void *p = mmap((void *)hint, page, prot, flags, -1, 0);
                if (p == MAP_FAILED) continue;
                int64_t d = (int64_t)((uintptr_t)p - near);
                if (d > -limit && d < limit) return p;
                munmap(p, page);
            }
        }
    }
    void *p = mmap(NULL, page, prot, flags, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

static bool seal_stub(void *stub, size_t len) {
    if (mprotect(stub, (size_t)getpagesize(), PROT_READ | PROT_EXEC) != 0) return false;
    sys_icache_invalidate(stub, len);
    return true;
}

static void free_stub(void *stub) { munmap(stub, (size_t)getpagesize()); }

#define PATCH_MAX_BYTES 64

static bs_hook_status patch_code(uint8_t *dst, const uint8_t *bytes, size_t len) {
    const uintptr_t page = (uintptr_t)getpagesize();
    const mach_vm_address_t start = (uintptr_t)dst & ~(page - 1);
    const mach_vm_size_t size = (((uintptr_t)dst + len + page - 1) & ~(page - 1)) - start;
    uint8_t saved[PATCH_MAX_BYTES];
    if (len > sizeof saved) return BS_HOOK_E_ARG;
    memcpy(saved, dst, len);

    /* The page loses execute permission while writable: it must not be ours. */
    const uintptr_t self = (uintptr_t)&patch_code & ~(page - 1);
    if (self >= start && self < start + size) return BS_HOOK_E_PROTECT;

    /* VM_PROT_COPY gives us a private copy-on-write page of the signed text. */
    if (mach_vm_protect(mach_task_self(), start, size, FALSE,
                        VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS)
        return BS_HOOK_E_PROTECT;
    memcpy(dst, bytes, len);
    bs_hook_status rc = BS_HOOK_OK;
    if (mach_vm_protect(mach_task_self(), start, size, FALSE,
                        VM_PROT_READ | VM_PROT_EXECUTE) != KERN_SUCCESS) {
        memcpy(dst, saved, len);
        mach_vm_protect(mach_task_self(), start, size, FALSE,
                        VM_PROT_READ | VM_PROT_EXECUTE);
        rc = BS_HOOK_E_PROTECT;
    }
    sys_icache_invalidate(dst, len);
    return rc;
}

static bs_hook_status commit(bs_hook *h, const uint32_t *patch, size_t len) {
    h->patch_len = len;
    memcpy(h->original, h->target, len);
    memcpy(h->patched, patch, len);
    bs_hook_status rc = patch_code(h->target, h->patched, len);
    if (rc != BS_HOOK_OK) {
        if (h->stub) free_stub(h->stub);
        h->stub = NULL;
        return rc;
    }
    h->installed = true;
    return BS_HOOK_OK;
}

static void quad_jump(uint32_t out[4], const void *dst) {
    const uint64_t v = (uint64_t)(uintptr_t)dst;
    out[0] = INSN_LDR_X16_8;
    out[1] = INSN_BR_X16;
    memcpy(&out[2], &v, 8);
}

/* ---- public install/remove --------------------------------------------- */

bs_hook_status bs_hook_install_entry(bs_hook *h, void *target, void *replacement,
                                     void **original_out, uintptr_t code_end) {
    memset(h, 0, sizeof *h);
    if (!target || !replacement || !original_out || ((uintptr_t)target & 3))
        return BS_HOOK_E_ARG;

    const uint32_t *code = target;
    uint32_t insns[4];
    for (unsigned k = 0; k < 4; k++) {
        insns[k] = code[k];
        if (k < 3 && is_terminator(insns[k])) return BS_HOOK_E_TOO_SHORT;
    }

    const uintptr_t lo = (uintptr_t)target, hi = lo + 16;
    for (uintptr_t pc = hi, k = 0; k < SCAN_LIMIT && pc + 4 <= code_end; pc += 4, k++) {
        uint64_t dst;
        if (local_branch_target(*(const uint32_t *)pc, pc, &dst) && dst > lo && dst < hi)
            return BS_HOOK_E_BRANCH_IN;
    }

    uint32_t *stub = alloc_stub(lo);
    if (!stub) return BS_HOOK_E_NOMEM;
    size_t words = 0;
    bs_hook_status rc = bs_a64_relocate(insns, 4, lo, stub, 128,
                                        (uint64_t)(uintptr_t)stub, &words);
    if (rc == BS_HOOK_OK && !seal_stub(stub, words * 4)) rc = BS_HOOK_E_PROTECT;
    if (rc != BS_HOOK_OK) {
        free_stub(stub);
        return rc;
    }

    h->kind = BS_HOOK_ENTRY;
    h->target = target;
    h->stub = stub;
    *original_out = stub;

    uint32_t patch[4];
    quad_jump(patch, replacement);
    return commit(h, patch, 16);
}

bs_hook_status bs_hook_install_call(bs_hook *h, void *bl_site, void *replacement,
                                    void **original_out) {
    memset(h, 0, sizeof *h);
    if (!bl_site || !replacement || !original_out || ((uintptr_t)bl_site & 3))
        return BS_HOOK_E_ARG;
    const uint32_t insn = *(const uint32_t *)bl_site;
    if ((insn & 0xFC000000u) != 0x94000000u) return BS_HOOK_E_NOT_BL;

    const uintptr_t site = (uintptr_t)bl_site;
    uint32_t *veneer = alloc_stub(site);
    if (!veneer) return BS_HOOK_E_NOMEM;
    const int64_t d = (int64_t)((uintptr_t)veneer - site);
    if (d < -BRANCH_RANGE || d >= BRANCH_RANGE) {
        free_stub(veneer);
        return BS_HOOK_E_NOMEM;     /* a BL cannot reach any free page */
    }
    quad_jump(veneer, replacement);
    if (!seal_stub(veneer, 16)) {
        free_stub(veneer);
        return BS_HOOK_E_PROTECT;
    }

    h->kind = BS_HOOK_CALLSITE;
    h->target = bl_site;
    h->stub = veneer;
    *original_out = (void *)(uintptr_t)(site + (uint64_t)(sext(insn & 0x03FFFFFFu, 26) * 4));

    const uint32_t patch = enc_b(site, (uintptr_t)veneer, true);
    return commit(h, &patch, 4);
}

bs_hook_status bs_hook_install_bl_insn(bs_hook *h, void *site, uint32_t expected_word,
                                       void *target) {
    memset(h, 0, sizeof *h);
    if (!site || !target || ((uintptr_t)site & 3) || ((uintptr_t)target & 3))
        return BS_HOOK_E_ARG;
    if (*(const uint32_t *)site != expected_word) return BS_HOOK_E_STATE;

    const uintptr_t at = (uintptr_t)site;
    uintptr_t dst = (uintptr_t)target;
    if (!reachable(at, dst)) {
        uint32_t *veneer = alloc_stub(at);
        if (!veneer) return BS_HOOK_E_NOMEM;
        const int64_t d = (int64_t)((uintptr_t)veneer - at);
        if (d < -BRANCH_RANGE || d >= BRANCH_RANGE) {
            free_stub(veneer);
            return BS_HOOK_E_NOMEM;
        }
        quad_jump(veneer, target);
        if (!seal_stub(veneer, 16)) {
            free_stub(veneer);
            return BS_HOOK_E_PROTECT;
        }
        h->stub = veneer;
        dst = (uintptr_t)veneer;
    }

    h->kind = BS_HOOK_CALLSITE;
    h->target = site;
    const uint32_t patch = enc_b(at, dst, true);
    return commit(h, &patch, 4);
}

bs_hook_status bs_patch_words(uint32_t *dst,const uint32_t *words, size_t n,
                              uintptr_t code_start, uintptr_t code_end) {
    if (!dst || !words || !n || n * 4 > PATCH_MAX_BYTES || ((uintptr_t)dst & 3))
        return BS_HOOK_E_ARG;
    const uintptr_t lo = (uintptr_t)dst, hi = lo + n * 4;
    const uintptr_t window = 8192 * 4;
    const uintptr_t from = lo - code_start > window ? lo - window : code_start;
    const uintptr_t to = code_end - hi > window ? hi + window : code_end;
    for (uintptr_t pc = from; pc + 4 <= to; pc += 4) {
        uint64_t target;
        if (pc >= lo && pc < hi) continue;
        if (local_branch_target(*(const uint32_t *)pc, pc, &target) &&
            target > lo && target < hi)
            return BS_HOOK_E_BRANCH_IN;
    }
    return patch_code((uint8_t *)dst, (const uint8_t *)words, n * 4);
}

bs_hook_status bs_hook_remove(bs_hook *h) {
    if (!h->installed || memcmp(h->target, h->patched, h->patch_len) != 0)
        return BS_HOOK_E_STATE;
    bs_hook_status rc = patch_code(h->target, h->original, h->patch_len);
    if (rc == BS_HOOK_OK) h->installed = false;
    return rc;
}
