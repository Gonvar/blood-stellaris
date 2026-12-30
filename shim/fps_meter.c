#include "fps_meter.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 60 FPS is 16.67 ms; allow for the jitter of a 60 Hz present. */
#define SIXTY_LIMIT_US 17000u
#define MAX_GAP_S 30u

void bs_fps_init(bs_fps *m, uint64_t hz) {
    memset(m, 0, sizeof *m);
    m->hz = hz ? hz : 1;
}

void bs_fps_reset(bs_fps *m) { bs_fps_init(m, m->hz); }

static void note_hitch(bs_fps *m, double ms, const bs_hitch *ctx) {
    if (ms > m->max_ms) m->max_ms = ms;
    if (ms <= BS_HITCH_MS) return;
    m->over25++;
    m->over50 += ms > 50.0;
    uint32_t i = m->n_top;
    if (i == BS_HITCH_TOP) {
        if (ms <= m->top[i - 1].frame_ms) return;
        i--;
    } else {
        m->n_top++;
    }
    for (; i && m->top[i - 1].frame_ms < ms; i--) m->top[i] = m->top[i - 1];
    m->top[i] = ctx ? *ctx : (bs_hitch){ 0 };
    m->top[i].frame_ms = ms;
}

void bs_fps_frame(bs_fps *m, uint64_t now) { bs_fps_frame_ctx(m, now, NULL); }

void bs_fps_frame_ctx(bs_fps *m, uint64_t now, const bs_hitch *ctx) {
    const uint64_t last = m->last;
    m->last = now;
    if (!last || now <= last || now - last > MAX_GAP_S * m->hz) return;
    const uint64_t d = now - last;
    m->ring[m->frames % BS_FPS_RING] = d;
    m->frames++;
    m->total += d;
    m->at_60 += d * 1000000u <= (uint64_t)SIXTY_LIMIT_US * m->hz;
    note_hitch(m, (double)d * 1000.0 / (double)m->hz, ctx);
}

static int by_value(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

bool bs_fps_summarize(const bs_fps *m, bs_fps_summary *out) {
    memset(out, 0, sizeof *out);
    if (!m->frames) return false;
    static uint64_t sorted[BS_FPS_RING];
    const size_t n = m->frames < BS_FPS_RING ? (size_t)m->frames : BS_FPS_RING;
    memcpy(sorted, m->ring, n * sizeof *sorted);
    qsort(sorted, n, sizeof *sorted, by_value);
    const double ms = 1000.0 / (double)m->hz;
    const size_t worst = (n + 99) / 100;
    uint64_t slow = 0;
    for (size_t i = n - worst; i < n; i++) slow += sorted[i];

    out->frames = m->frames;
    out->duration_s = (double)m->total / (double)m->hz;
    out->avg_fps = (double)m->frames / out->duration_s;
    out->avg_ms = 1000.0 * out->duration_s / (double)m->frames;
    out->p50_fps = 1000.0 / ((double)sorted[(n * 50 + 99) / 100 - 1] * ms);
    out->p95_ms = (double)sorted[(n * 95 + 99) / 100 - 1] * ms;
    out->p99_ms = (double)sorted[(n * 99 + 99) / 100 - 1] * ms;
    out->p1_low_fps = 1000.0 / ((double)slow / (double)worst * ms);
    out->pct_60fps = 100.0 * (double)m->at_60 / (double)m->frames;
    return true;
}

bool bs_fps_window_p90(const bs_fps *m, uint64_t window, double *ms) {
    static uint64_t sorted[BS_FPS_RING];
    const size_t have = m->frames < BS_FPS_RING ? (size_t)m->frames : BS_FPS_RING;
    uint64_t sum = 0;
    size_t n = 0;
    while (n < have && sum < window) {
        sorted[n] = m->ring[(m->frames - 1 - n) % BS_FPS_RING];
        sum += sorted[n++];
    }
    if (!n || sum < window) return false;
    qsort(sorted, n, sizeof *sorted, by_value);
    *ms = (double)sorted[(n * 90 + 99) / 100 - 1] * 1000.0 / (double)m->hz;
    return true;
}

void bs_fps_format(const bs_fps_summary *s, const char *why, char *buf, size_t len) {
    snprintf(buf, len, "fps(%s) frames=%llu duration_s=%.2f avg_fps=%.1f p50_fps=%.1f "
             "p1_low_fps=%.1f avg_ms=%.2f p95_ms=%.2f p99_ms=%.2f pct_60fps=%.1f%%",
             why, (unsigned long long)s->frames, s->duration_s, s->avg_fps, s->p50_fps,
             s->p1_low_fps, s->avg_ms, s->p95_ms, s->p99_ms, s->pct_60fps);
}

static const char *hitch_kind(const bs_hitch *h) {
    return h->had_autosave ? "save" : h->had_monthly ? "monthly"
           : h->had_daily ? "daily" : h->ticks_run ? "micro" : "idle";
}

void bs_fps_format_hitches(const bs_fps *m, const char *why, char *buf, size_t len) {
    int at = snprintf(buf, len, "hitch(%s) over25ms=%llu over50ms=%llu max_ms=%.1f worst=[",
                      why, (unsigned long long)m->over25, (unsigned long long)m->over50,
                      m->max_ms);
    for (uint32_t i = 0; i < m->n_top && i < 8 && at >= 0 && (size_t)at < len; i++)
        at += snprintf(buf + at, len - (size_t)at, "%s%.1f/%s/%u", i ? ", " : "",
                       m->top[i].frame_ms, hitch_kind(&m->top[i]), m->top[i].ticks_run);
    if (at >= 0 && (size_t)at < len) snprintf(buf + at, len - (size_t)at, "]");
}

void bs_fps_format_hitch_detail(const bs_fps *m, const char *why, char *buf, size_t len) {
    int at = snprintf(buf, len, "hitch_detail(%s) render_ms/mid/holds/tick=[", why);
    for (uint32_t i = 0; i < m->n_top && i < 8 && at >= 0 && (size_t)at < len; i++)
        at += snprintf(buf + at, len - (size_t)at, "%s%.1f/%u/%u/%llu", i ? ", " : "",
                       m->top[i].render_ms, m->top[i].mid_renders, m->top[i].vblank_holds,
                       (unsigned long long)m->top[i].sim_tick);
    if (at >= 0 && (size_t)at < len) snprintf(buf + at, len - (size_t)at, "]");
}
