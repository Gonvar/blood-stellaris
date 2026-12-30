/* See mtl_prof.h. Metal is loaded at run time; only its protocols are used. */
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "mtl_prof.h"

/* ---- GPU side ------------------------------------------------------------ */

#define INTERVALS 64

static _Atomic uint64_t g_commits, g_passes;

/* Disjoint busy intervals in ascending order, in seconds. The oldest is folded
 * into `folded` when the table is full; nothing before `floor` counts again. */
static struct {
    os_unfair_lock lock;
    double folded, floor;
    struct { double start, end; } iv[INTERVALS + 1];
    int n;
} B = { .lock = OS_UNFAIR_LOCK_INIT };

void bs_prof_add_busy(double start, double end) {
    os_unfair_lock_lock(&B.lock);
    if (start < B.floor) start = B.floor;
    if (start > 0 && end > start) {
        int i = 0;
        while (i < B.n && B.iv[i].end < start) i++;
        int j = i;                      /* [i, j) overlap the new one */
        while (j < B.n && B.iv[j].start <= end) {
            if (B.iv[j].start < start) start = B.iv[j].start;
            if (B.iv[j].end > end) end = B.iv[j].end;
            j++;
        }
        memmove(&B.iv[i + 1], &B.iv[j], (size_t)(B.n - j) * sizeof *B.iv);
        B.iv[i].start = start;
        B.iv[i].end = end;
        B.n += 1 - (j - i);
        if (B.n > INTERVALS) {
            B.folded += B.iv[0].end - B.iv[0].start;
            B.floor = B.iv[0].end;
            memmove(&B.iv[0], &B.iv[1], (size_t)--B.n * sizeof *B.iv);
        }
    }
    os_unfair_lock_unlock(&B.lock);
}

void bs_prof_gpu_read(bs_prof_gpu *out) {
    os_unfair_lock_lock(&B.lock);
    double s = B.folded;
    for (int i = 0; i < B.n; i++) s += B.iv[i].end - B.iv[i].start;
    os_unfair_lock_unlock(&B.lock);
    *out = (bs_prof_gpu){ atomic_load_explicit(&g_commits, memory_order_relaxed),
                          atomic_load_explicit(&g_passes, memory_order_relaxed), s * 1e3 };
}

static void (*orig_commit)(id, SEL);
static id (*orig_render)(id, SEL, id);

static void hk_commit(id<MTLCommandBuffer> b, SEL cmd) {
    atomic_fetch_add_explicit(&g_commits, 1, memory_order_relaxed);
    /* Must be added before the commit. */
    [b addCompletedHandler:^(id<MTLCommandBuffer> c) {
        bs_prof_add_busy(c.GPUStartTime, c.GPUEndTime);
    }];
    orig_commit(b, cmd);
}

static id hk_render(id self, SEL cmd, id descriptor) {
    atomic_fetch_add_explicit(&g_passes, 1, memory_order_relaxed);
    return orig_render(self, cmd, descriptor);
}

/* The method of the first class, from `cls` up, that implements `sel` itself.
 * Swizzling a superclass as well would recurse through [super ...]. */
static Method owned_method(Class cls, SEL sel) {
    for (; cls; cls = class_getSuperclass(cls)) {
        unsigned n = 0;
        Method *list = class_copyMethodList(cls, &n), found = NULL;
        for (unsigned i = 0; i < n && !found; i++)
            if (sel_isEqual(method_getName(list[i]), sel)) found = list[i];
        free(list);
        if (found) return found;
    }
    return NULL;
}

bool bs_prof_gpu_install(const char **why) {
    static bool live;
    if (live) return true;
    void *lib = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY);
    id<MTLDevice> (*create)(void) = NULL;
    if (lib) *(void **)&create = dlsym(lib, "MTLCreateSystemDefaultDevice");
    if (!create) {
        *why = "Metal not available";
        return false;
    }
    Method commit = NULL, render = NULL;
    @autoreleasepool {
        id<MTLDevice> device = create();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> buffer = [queue commandBuffer];    /* never committed */
        if (buffer) {
            Class cls = object_getClass(buffer);
            /* commitAndWaitUntilSubmitted, GL's path, calls commit itself. */
            commit = owned_method(cls, sel_registerName("commit"));
            render = owned_method(cls, sel_registerName("renderCommandEncoderWithDescriptor:"));
        }
        [queue release];
        [device release];
    }
    if (!commit || !render) {
        *why = "command buffer selectors not found";
        return false;
    }
    /* Set before the swap: another thread may call in right after it. */
    orig_commit = (void (*)(id, SEL))method_getImplementation(commit);
    orig_render = (id (*)(id, SEL, id))method_getImplementation(render);
    method_setImplementation(commit, (IMP)hk_commit);
    method_setImplementation(render, (IMP)hk_render);
    live = true;
    return true;
}

/* ---- per frame ----------------------------------------------------------- */

#define BIN_NS 10000u               /* 0.01 ms */
#define BINS 20000                  /* 200 ms; longer lands in the last one */
#define GAP_NS 1000000000ull        /* loading, menus: not a frame */

typedef struct { uint64_t n, sum_ns; uint32_t bin[BINS]; } hist;

static struct {
    hist present, tex_notick, tex_tick;
    uint64_t frames, wall_ns, commits, passes, gui, gui_pass;
    double busy_ms;
    uint64_t tex_calls, tex_ns, frame_tex_ns, frame_tex_calls;
    /* the last present */
    uint64_t prev_now, prev_gui, prev_gui_pass;
    bs_prof_gpu prev_gpu;
} F;

static void hist_add(hist *h, uint64_t ns) {
    const uint64_t b = ns / BIN_NS;
    h->bin[b < BINS ? b : BINS - 1]++;
    h->n++;
    h->sum_ns += ns;
}

static double hist_percentile(const hist *h, unsigned percent) {
    if (!h->n) return 0;
    const uint64_t rank = (h->n * percent + 99) / 100;
    uint64_t seen = 0;
    int i = 0;
    while (i < BINS - 1 && (seen += h->bin[i]) < rank) i++;
    return (i + 0.5) * (BIN_NS / 1e6);
}

static double hist_avg(const hist *h) {
    return h->n ? (double)h->sum_ns / (double)h->n / 1e6 : 0;
}

void bs_prof_tex(uint64_t ns) {
    F.tex_calls++;
    F.tex_ns += ns;
    F.frame_tex_calls++;
    F.frame_tex_ns += ns;
}

void bs_prof_frame(uint64_t now_ns, uint64_t present_ns, bool tick, uint64_t gui_draws,
                   uint64_t gui_pass_draws) {
    bs_prof_gpu gpu;
    bs_prof_gpu_read(&gpu);
    if (F.prev_now && now_ns >= F.prev_now && now_ns - F.prev_now <= GAP_NS) {
        F.frames++;
        F.wall_ns += now_ns - F.prev_now;
        F.commits += gpu.commits - F.prev_gpu.commits;
        F.passes += gpu.passes - F.prev_gpu.passes;
        F.busy_ms += gpu.busy_ms - F.prev_gpu.busy_ms;
        F.gui += gui_draws - F.prev_gui;
        F.gui_pass += gui_pass_draws - F.prev_gui_pass;
        hist_add(&F.present, present_ns);
        if (F.frame_tex_calls) hist_add(tick ? &F.tex_tick : &F.tex_notick, F.frame_tex_ns);
    }
    F.prev_now = now_ns;
    F.prev_gpu = gpu;
    F.prev_gui = gui_draws;
    F.prev_gui_pass = gui_pass_draws;
    F.frame_tex_calls = F.frame_tex_ns = 0;
}

void bs_prof_reset(void) { memset(&F, 0, sizeof F); }

void bs_prof_summarize(bs_prof_summary *out) {
    *out = (bs_prof_summary){
        .frames = F.frames, .commits = F.commits, .passes = F.passes,
        .gui_draws = F.gui, .gui_pass_draws = F.gui_pass, .tex_calls = F.tex_calls,
        .wall_ms = (double)F.wall_ns / 1e6, .gpu_busy_ms = F.busy_ms,
        .present_avg_ms = hist_avg(&F.present),
        .present_p50_ms = hist_percentile(&F.present, 50),
        .present_p95_ms = hist_percentile(&F.present, 95),
        .tex_notick_avg_ms = hist_avg(&F.tex_notick),
        .tex_notick_p50_ms = hist_percentile(&F.tex_notick, 50),
        .tex_tick_p50_ms = hist_percentile(&F.tex_tick, 50),
        .tex_total_ms = (double)F.tex_ns / 1e6,
    };
}
