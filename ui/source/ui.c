#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "dynamic_array.h"
#include "microui.h"
#include "system_context.h"
#include "functions.h"
#include "ui.h"

// Panes are pinned: no close button, no resize handle, and their rect is
// set again every frame (pane()), so dragging a title bar does nothing.
#define PANE_FLAGS (MU_OPT_NOCLOSE | MU_OPT_NORESIZE)

// Tiling, in pixels: a fixed-width left column (System on top, Details
// below) and the Workers table over the rest of the window.
#define PAD      8
#define LEFT_W   330
#define SYSTEM_H 370
#define MIN_H    160

static const mu_Color COLOR_OK   = {  40, 140,  60, 255 };
static const mu_Color COLOR_WARN = { 200, 150,  30, 255 };
static const mu_Color COLOR_TRIP = { 200,  40,  40, 255 };
static const mu_Color COLOR_IDLE = {  70,  70,  70, 255 };

typedef struct {
    int id;
    workerMetrics m;
} metrics_row;

static int selected_id = -1;

static mu_Rect pane_rect[3];
enum { PANE_SYSTEM, PANE_WORKERS, PANE_DETAILS };

static void layout(int width, int height){
    int right_w = width - LEFT_W - 3 * PAD;
    int full_h = height - 2 * PAD;
    int details_h = height - SYSTEM_H - 3 * PAD;
    pane_rect[PANE_SYSTEM]  = mu_rect(PAD, PAD, LEFT_W, SYSTEM_H);
    pane_rect[PANE_DETAILS] = mu_rect(PAD, 2 * PAD + SYSTEM_H, LEFT_W,
                                      details_h > MIN_H ? details_h : MIN_H);
    pane_rect[PANE_WORKERS] = mu_rect(LEFT_W + 2 * PAD, PAD,
                                      right_w > 2 * LEFT_W ? right_w : 2 * LEFT_W,
                                      full_h > MIN_H ? full_h : MIN_H);
}

// mu_begin_window_ex, with the pane put back in its tile first. microui
// moves a window while its title is dragged; resetting the rect each frame
// undoes that before it is ever drawn.
static int pane(mu_Context* ui, const char* title, int which){
    mu_Container* c = mu_get_container(ui, title);
    if(c != NULL)
        c->rect = pane_rect[which];
    return mu_begin_window_ex(ui, title, pane_rect[which], PANE_FLAGS);
}

// Copy the slots out under the lock, so drawing never holds it.
static int snapshot(systemContext* ctx, metrics_row* out, int max){
    pthread_mutex_lock(&ctx->slots_lock);
    int n = (int)hmlen(ctx->slots);
    if(n > max) n = max;
    for(int i = 0; i < n; ++i){
        out[i].id = ctx->slots[i].key;
        out[i].m = ctx->slots[i].value;
    }
    pthread_mutex_unlock(&ctx->slots_lock);
    return n;
}

static int cmp_row(const void* a, const void* b){
    const metrics_row *x = a, *y = b;
    return (x->id > y->id) - (x->id < y->id);
}

// A coloured cell with centred text.
static void lamp(mu_Context* ui, const char* label, mu_Color color){
    mu_Rect r = mu_layout_next(ui);
    mu_draw_rect(ui, r, color);
    mu_draw_control_text(ui, label, r, MU_COLOR_TEXT, MU_OPT_ALIGNCENTER);
}

// microui has no progress bar; draw one from two rects and a label.
static void progress(mu_Context* ui, double frac){
    if(frac < 0.0) frac = 0.0;
    if(frac > 1.0) frac = 1.0;
    mu_Rect r = mu_layout_next(ui);
    mu_draw_rect(ui, r, ui->style->colors[MU_COLOR_BASE]);
    mu_Rect fill = r;
    fill.w = (int)(r.w * frac);
    mu_draw_rect(ui, fill, frac >= 1.0 - EPS ? COLOR_TRIP : COLOR_WARN);
    char buf[16];
    snprintf(buf, sizeof(buf), "%3.0f%%", frac * 100.0);
    mu_draw_control_text(ui, buf, r, MU_COLOR_TEXT, MU_OPT_ALIGNCENTER);
}

// A "key: value" row in a two-column layout.
__attribute__((format(printf, 3, 4)))
static void kv(mu_Context* ui, const char* key, const char* fmt, ...){
    char buf[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    mu_label(ui, key);
    mu_label(ui, buf);
}

// "AC" for mask 0b101, "ok" for 0.
static const char* phase_label(uint8_t mask, char out[NPHASES + 1]){
    static const char names[NPHASES] = { 'A', 'B', 'C' };
    int n = 0;
    for(int i = 0; i < NPHASES; ++i)
        if(mask & (1u << i))
            out[n++] = names[i];
    out[n] = '\0';
    return n ? out : "ok";
}

static double max_acc(const workerMetrics* m){
    double v = m->acc_51[0];
    for(int i = 1; i < NPHASES; ++i)
        if(m->acc_51[i] > v) v = m->acc_51[i];
    return v;
}

static unsigned long long ld(atomic_uint_fast64_t* v){
    return (unsigned long long)atomic_load(v);
}

static void system_window(mu_Context* ui, systemContext* ctx){
    if(!pane(ui, "System", PANE_SYSTEM))
        return;
    long up = (long)(time(NULL) - ctx->start_time);
    mu_layout_row(ui, 2, (int[]){ 130, -1 }, 0);
    kv(ui, "Uptime", "%02ld:%02ld:%02ld", up / 3600, (up / 60) % 60, up % 60);
    kv(ui, "Listen / bcast", "%d / %d", LISTEN_PORT, BROADCAST_PORT);
    kv(ui, "Workers", "%d / %d", atomic_load(&ctx->active_workers), MAXWORKERS);
    kv(ui, "Packets rx", "%llu", ld(&ctx->pkts_rx));
    kv(ui, "Parse errors", "%llu", ld(&ctx->parse_err));
    kv(ui, "Old (dropped)", "%llu", ld(&ctx->pkts_old));
    kv(ui, "Rejected", "%llu", ld(&ctx->pkts_rejected));
    kv(ui, "Queue overwrites", "%llu", ld(&ctx->queue_drops));
    kv(ui, "50 trips", "%llu", ld(&ctx->trips50));
    kv(ui, "51 trips", "%llu", ld(&ctx->trips51));
    kv(ui, "Data gaps (51 held)", "%llu", ld(&ctx->ts_gaps));
    kv(ui, "MCU restarts", "%llu", ld(&ctx->mcu_restarts));
    kv(ui, "Ignored (paused)", "%llu", ld(&ctx->pkts_paused));
    mu_layout_row(ui, 2, (int[]){ 150, -1 }, 0);
    if(mu_button(ui, "Pause all"))
        ui_set_paused_all(ctx, true);
    if(mu_button(ui, "Resume all"))
        ui_set_paused_all(ctx, false);
    mu_end_window(ui);
}

static void workers_window(mu_Context* ui, const metrics_row* rows, int n){
    if(!pane(ui, "Workers", PANE_WORKERS))
        return;
    static const int widths[] = { 60, 70, 70, 70, 120, 50, 50, 80, 80, -1 };
    enum { NCOLS = sizeof(widths) / sizeof(widths[0]) };
    mu_layout_row(ui, NCOLS, widths, 0);
    const char* headers[NCOLS] = { "ID", "Avg IA", "Avg IB", "Avg IC", "51 acc max",
                                   "50", "51", "Rate /s", "Capture", "Last ts" };
    for(int i = 0; i < NCOLS; ++i)
        mu_label(ui, headers[i]);

    if(n == 0){
        mu_layout_row(ui, 1, (int[]){ -1 }, 0);
        mu_label(ui, "No MCU has sent data yet.");
    }
    time_t now = time(NULL);
    for(int i = 0; i < n; ++i){
        const metrics_row* r = &rows[i];
        char buf[32];
        mu_push_id(ui, &r->id, sizeof(r->id));
        // Brackets mark the MCU the Details pane and its buttons act on.
        snprintf(buf, sizeof(buf), r->id == selected_id ? "[%d]" : "%d", r->id);
        if(mu_button(ui, buf))
            selected_id = r->id;
        for(int ph = 0; ph < NPHASES; ++ph){
            snprintf(buf, sizeof(buf), "%.1f", r->m.avg_cur[ph]);
            mu_label(ui, buf);
        }
        progress(ui, max_acc(&r->m));
        // The lamp names the tripped phases, e.g. "AB".
        char ph[NPHASES + 1];
        lamp(ui, phase_label(r->m.phases50, ph), r->m.tripped50 ? COLOR_TRIP : COLOR_OK);
        lamp(ui, phase_label(r->m.phases51, ph), r->m.tripped51 ? COLOR_TRIP : COLOR_OK);
        snprintf(buf, sizeof(buf), "%.0f", r->m.rate);
        mu_label(ui, buf);
        if(r->m.paused)
            lamp(ui, "PAUSED", COLOR_WARN);
        else
            mu_label(ui, "running");
        if(r->m.alive)
            snprintf(buf, sizeof(buf), "%" PRId64 " (%lds)", r->m.last_ts, (long)(now - r->m.last_seen));
        else
            snprintf(buf, sizeof(buf), "%" PRId64 " idle", r->m.last_ts);
        if(r->m.alive)
            mu_label(ui, buf);
        else
            lamp(ui, buf, COLOR_IDLE);
        mu_pop_id(ui);
    }
    mu_end_window(ui);
}

// Pause/resume and 51 reset for the selected MCU. They take effect on the
// MCU's next packet (see take_commands in worker_thread.c).
static void controls(mu_Context* ui, systemContext* ctx, const metrics_row* r){
    mu_layout_row(ui, 2, (int[]){ 150, -1 }, 0);
    if(mu_button(ui, r->m.paused ? "Resume capture" : "Pause capture"))
        ui_set_paused(ctx, r->id, !r->m.paused);
    if(mu_button(ui, "Reset 51 acc"))
        ui_request_reset51(ctx, r->id);
    mu_layout_row(ui, 2, (int[]){ 130, -1 }, 0);
    if(r->m.paused)
        kv(ui, "Capture", "PAUSED, %llu ignored", (unsigned long long)r->m.paused_drops);
    else
        kv(ui, "Capture", "running");
    if(r->m.reset51_pending)
        kv(ui, "51 reset", "waiting for a packet");
}

static void details_window(mu_Context* ui, systemContext* ctx, const metrics_row* rows, int n){
    if(!pane(ui, "Details", PANE_DETAILS))
        return;
    const metrics_row* r = NULL;
    for(int i = 0; i < n; ++i)
        if(rows[i].id == selected_id) r = &rows[i];

    mu_layout_row(ui, 2, (int[]){ 130, -1 }, 0);
    if(r == NULL){
        mu_label(ui, "Select a worker ID");
        mu_label(ui, "");
        mu_end_window(ui);
        return;
    }
    controls(ui, ctx, r);
    function_params p = get_params(ctx, r->id);
    kv(ui, "MCU", "%d (%s)", r->id, r->m.alive ? "worker running" : "worker idle");
    kv(ui, "Packets", "%llu", (unsigned long long)r->m.packets);
    kv(ui, "50 pickup", "%.2f A", p.params50.pickup_current);
    kv(ui, "51 pickup", "%.2f A", p.params51.pickup_current);
    kv(ui, "51 TMS", "%.3f", p.params51.tmsetting);
    kv(ui, "51 k / alpha", "%.3f / %.3f", p.params51.k, p.params51.alpha);
    kv(ui, "51 k_reset", "%.2f", p.params51.k_reset);
    static const char* const phase_rows[NPHASES] = { "Phase A", "Phase B", "Phase C" };
    kv(ui, "", "avg / MAD / 51 acc");
    for(int i = 0; i < NPHASES; ++i)
        kv(ui, phase_rows[i], "%.1f / %.2f / %3.0f%%",
           r->m.avg_cur[i], r->m.mad_cur[i], r->m.acc_51[i] * 100.0);
    char ph50[NPHASES + 1], ph51[NPHASES + 1];
    kv(ui, "50 / 51 phases", "%s / %s",
       phase_label(r->m.phases50, ph50), phase_label(r->m.phases51, ph51));
    if(r->m.ts_trip50) kv(ui, "Last 50 trip ts", "%" PRId64, r->m.ts_trip50);
    else               kv(ui, "Last 50 trip ts", "-");
    if(r->m.ts_trip51) kv(ui, "Last 51 trip ts", "%" PRId64, r->m.ts_trip51);
    else               kv(ui, "Last 51 trip ts", "-");
    // Last TIMING window (TIMING_INTERVAL_SEC); see worker_thread.c.
    kv(ui, "Rate", "%.1f packets/s", r->m.rate);
    kv(ui, "Latency p50/p99/max", "%llu/%llu/%llu us",
       (unsigned long long)r->m.proc_p50_us, (unsigned long long)r->m.proc_p99_us,
       (unsigned long long)r->m.proc_max_us);
    kv(ui, "Event latency max", "%llu us", (unsigned long long)r->m.event_max_us);
    kv(ui, "Net extra delay max", "%.2f ms", (double)r->m.net_extra_us / 1000.0);
    kv(ui, "Largest ts step", "%.2f ms", (double)r->m.gap_max_us / 1000.0);
    kv(ui, "Gaps / restarts", "%llu / %llu",
       (unsigned long long)r->m.gaps, (unsigned long long)r->m.restarts);
    mu_end_window(ui);
}

void sctr_ui(mu_Context* ui, systemContext* ctx, int width, int height){
    static metrics_row rows[MAXWORKERS];
    layout(width, height);
    int n = snapshot(ctx, rows, MAXWORKERS);
    qsort(rows, (size_t)n, sizeof(rows[0]), cmp_row);

    system_window(ui, ctx);
    workers_window(ui, rows, n);
    details_window(ui, ctx, rows, n);
}
