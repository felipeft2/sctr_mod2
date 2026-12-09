#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <string.h>
#include <time.h>

#include "dynamic_array.h"
#include "system_context.h"
#include "concurrent_queue.h"
#include "functions.h"
#include "worker_thread.h"
#include "timing.h"

// Weight of the *new* sample in the running average.
#define EMA_ALPHA 0.1

// Timing of one worker. A window covers TIMING_INTERVAL_SEC and ends with a
// TIMING log line; the *_all fields cover the worker's whole life and are
// logged when it exits. All in microseconds.
//   proc:   kernel receive -> packet evaluated, events sent, UI updated.
//           Includes the wait in the socket buffer and in the worker queue.
//   event:  kernel receive -> the event's first sendto (module 2's share of
//           the trip budget).
//   offset: receive time - packet ts. The MCU's clock isn't synchronised
//           with ours, so only differences mean something: offset - (lowest
//           offset in the window) is how much longer a packet took than the
//           fastest one, i.e. time spent queued in the network or the
//           bridge. Over a 10 s window clock drift adds only microseconds.
//   ts_step: ts - previous ts. Shows lost data: 781 us between MED_EVENTO
//           packets, up to 100 ms between MED_PERIODICA, more is a loss.
struct worker_timing {
    double start;               // monotonic second the window began
    double run_start;
    uint64_t pkts, pkts_all;
    struct histo proc, proc_all;
    struct histo event, event_all;
    bool off_init;
    int64_t off_min, off_max;
    double off_sum;
    uint64_t off_n;
    timestamp step_max, step_max_all;
    uint64_t gaps, restarts;
    uint64_t last_net_extra;    // max extra delay of the last full window
};

static void timing_window_reset(struct worker_timing* tm, double now){
    tm->start = now;
    tm->pkts = 0;
    memset(&tm->proc, 0, sizeof(tm->proc));
    memset(&tm->event, 0, sizeof(tm->event));
    tm->off_init = false;
    tm->step_max = 0;
}

static uint64_t us_since(int64_t rx_ns){
    int64_t d = realtime_ns() - rx_ns;
    return d > 0 ? (uint64_t)(d / 1000) : 0;    // the clock may be stepped
}

struct worker * init_worker(
        int id,
        int timeout,
        function_params params,
        systemContext* ctx
    ){
    struct worker *worker = malloc(sizeof(struct worker));
    if(worker == NULL){
        LOGW(id, "malloc failed");
        return NULL;
    }
    *worker = (struct worker){
        .worker_data = (struct worker_data){
            .id = id,
            .timeout = timeout > 0 ? timeout : WORKER_IDLE_TIMEOUT_SEC,
            .ctx = ctx,
            .params = params
        },
        .thread = 0
    };
    atomic_init(&worker->worker_data.status, ALIVE);
    if(queue_init(&worker->worker_data.fila, QUEUE_TAM) != 0){
        LOGW(id, "queue_init failed");
        free(worker);
        return NULL;
    }
    // Joinable on purpose: destroy_worker joins before freeing, so the thread
    // can never touch worker_data after it is freed.
    int rc = pthread_create(
        &worker->thread, NULL,
        worker_loop, (void*)&worker->worker_data
    );
    if(rc != 0){
        LOGW(id, "pthread_create failed: %s", strerror(rc));
        queue_destroy(&worker->worker_data.fila);
        free(worker);
        return NULL;
    }
    atomic_fetch_add(&ctx->active_workers, 1);
    return worker;
}

bool worker_is_dead(struct worker* worker){
    return atomic_load_explicit(&worker->worker_data.status, memory_order_acquire) == DEAD;
}

void destroy_worker(struct worker* worker){
    queue_close(&worker->worker_data.fila);
    pthread_join(worker->thread, NULL);
    queue_destroy(&worker->worker_data.fila);
    atomic_fetch_sub(&worker->worker_data.ctx->active_workers, 1);
    free(worker);
}

static void publish_metrics(
    systemContext* ctx, int id, const state_function* st,
    const double avg[NPHASES], const double mad[NPHASES], timestamp ts,
    const struct worker_timing* tm
){
    pthread_mutex_lock(&ctx->slots_lock);
    workerSlot* slot = hmgetp_null(ctx->slots, id);
    if(slot){
        workerMetrics* m = &slot->value;
        m->alive = true;
        m->packets++;
        m->last_ts = ts;
        m->last_seen = time(NULL);
        memcpy(m->avg_cur, avg, sizeof(m->avg_cur));
        memcpy(m->mad_cur, mad, sizeof(m->mad_cur));
        memcpy(m->acc_51, st->acc, sizeof(m->acc_51));
        m->phases50 = phase_mask(st->tripped50_ph);
        m->phases51 = phase_mask(st->tripped51_ph);
        if(st->tripped50 && !m->tripped50) m->ts_trip50 = ts;
        if(st->tripped51 && !m->tripped51) m->ts_trip51 = ts;
        m->tripped50 = st->tripped50;
        m->tripped51 = st->tripped51;
        m->gaps = tm->gaps;
        m->restarts = tm->restarts;
    }
    pthread_mutex_unlock(&ctx->slots_lock);
}

// Reads the UI's commands for this MCU (system_context.h). A reset is
// consumed here and shown at once (the UI's accumulators go to 0); a paused
// packet is counted. Returns whether this packet must be ignored.
static bool take_commands(systemContext* ctx, int id, bool* reset51){
    bool paused = false;
    *reset51 = false;
    pthread_mutex_lock(&ctx->slots_lock);
    workerSlot* slot = hmgetp_null(ctx->slots, id);
    if(slot){
        workerMetrics* m = &slot->value;
        if(m->reset51_pending){
            *reset51 = true;
            m->reset51_pending = false;
            memset(m->acc_51, 0, sizeof(m->acc_51));
        }
        paused = m->paused;
        if(paused){
            m->paused_drops++;
            m->rate = 0.0;          // no window closes while paused
        }
    }
    pthread_mutex_unlock(&ctx->slots_lock);
    return paused;
}

// Ends a timing window: one log line, the UI's copy, and the totals.
static void timing_window_close(
    systemContext* ctx, int id, struct worker_timing* tm, double now
){
    double span = now - tm->start;
    uint64_t extra_max = 0;
    double extra_avg = 0.0;
    if(tm->off_init && tm->off_n > 0){
        extra_max = (uint64_t)(tm->off_max - tm->off_min);
        extra_avg = tm->off_sum / (double)tm->off_n - (double)tm->off_min;
    }
    tm->last_net_extra = extra_max;
    LOGW(id, "TIMING %.1fs pkts=%" PRIu64 " (%.1f/s) proc_us p50=%" PRIu64
         " p99=%" PRIu64 " max=%" PRIu64 " | events=%" PRIu64 " event_us max=%" PRIu64
         " | net_extra_ms avg=%.2f max=%.2f | ts_step_ms max=%.2f",
         span, tm->pkts, span > 0 ? (double)tm->pkts / span : 0.0,
         histo_pct(&tm->proc, 0.5), histo_pct(&tm->proc, 0.99), tm->proc.max,
         tm->event.n, tm->event.max,
         extra_avg / 1000.0, (double)extra_max / 1000.0, (double)tm->step_max / 1000.0);

    histo_merge(&tm->proc_all, &tm->proc);
    histo_merge(&tm->event_all, &tm->event);
    tm->pkts_all += tm->pkts;
    if(tm->step_max > tm->step_max_all)
        tm->step_max_all = tm->step_max;

    pthread_mutex_lock(&ctx->slots_lock);
    workerSlot* slot = hmgetp_null(ctx->slots, id);
    if(slot){
        workerMetrics* m = &slot->value;
        m->rate = span > 0 ? (double)tm->pkts / span : 0.0;
        m->proc_p50_us = histo_pct(&tm->proc, 0.5);
        m->proc_p99_us = histo_pct(&tm->proc, 0.99);
        m->proc_max_us = tm->proc.max;
        m->event_max_us = tm->event_all.max;
        m->net_extra_us = extra_max;
        m->gap_max_us = (uint64_t)tm->step_max;
    }
    pthread_mutex_unlock(&ctx->slots_lock);
    timing_window_reset(tm, now);
}

// Whole-life summary, when the worker exits (idle timeout or shutdown).
static void timing_total(systemContext* ctx, int id, struct worker_timing* tm){
    double now = monotonic_sec();
    if(tm->pkts > 0)
        timing_window_close(ctx, id, tm, now);
    if(tm->pkts_all == 0)
        return;
    LOGW(id, "TIMING total %.1fs pkts=%" PRIu64 " proc_us p50=%" PRIu64 " p99=%" PRIu64
         " max=%" PRIu64 " | events=%" PRIu64 " event_us p50=%" PRIu64 " p99=%" PRIu64
         " max=%" PRIu64 " | ts_step_ms max=%.2f | gaps=%" PRIu64 " restarts=%" PRIu64,
         now - tm->run_start, tm->pkts_all,
         histo_pct(&tm->proc_all, 0.5), histo_pct(&tm->proc_all, 0.99), tm->proc_all.max,
         tm->event_all.n, histo_pct(&tm->event_all, 0.5), histo_pct(&tm->event_all, 0.99),
         tm->event_all.max, (double)tm->step_max_all / 1000.0, tm->gaps, tm->restarts);
}

static int open_broadcast_socket(struct sockaddr_in* sin){
    int sd = socket(AF_INET, SOCK_DGRAM, 0);
    if(sd < 0)
        return -1;
    int broadcast = 1;
    setsockopt(sd, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));
    *sin = (struct sockaddr_in){
        .sin_family = AF_INET,
        .sin_port = htons(BROADCAST_PORT),
    };
    if(inet_pton(AF_INET, BROADCAST_ADDR, &sin->sin_addr) != 1){
        fprintf(stderr, "Bad BROADCAST_ADDR \"%s\"\n", BROADCAST_ADDR);
        close(sd);
        return -1;
    }
    return sd;
}

// Events whose copies can be pending at once. Copies take ~15 ms, so this
// only fills up if 50 and 51 chatter faster than that.
#define RETX_SLOTS 8

// Copies still to send for one event.
struct retx_slot {
    bool active;
    struct output_packet pkt;   // the event; pkt.retx counts the copies sent
    struct timespec next;       // when the next copy is due (CLOCK_MONOTONIC)
    int64_t gap_us;             // gap before that copy; doubles each time
};

static void ts_add_us(struct timespec* t, int64_t us){
    int64_t ns = t->tv_nsec + us * 1000;
    t->tv_sec += ns / 1000000000;
    t->tv_nsec = ns % 1000000000;
}

static bool ts_before(const struct timespec* a, const struct timespec* b){
    return a->tv_sec != b->tv_sec ? a->tv_sec < b->tv_sec : a->tv_nsec < b->tv_nsec;
}

// Returns false if the packet could not be serialized (nothing to repeat).
// A sendto error is only logged: the copies may still get through. With
// `event` set (originals only), the time from the measurement's receipt to
// the sendto goes into that histogram, before the log line adds its own.
static bool send_packet(
    int sd, const struct sockaddr_in* sin, int id, const struct output_packet* outp,
    int64_t rx_ns, struct histo* event
){
    char buffer[TAM];
    int n = serialize_packet(buffer, sizeof(buffer), *outp);
    if(n < 0){
        LOGW(id, "Output packet too large, not sent");
        return false;
    }
    if(sendto(sd, buffer, (size_t)n, 0, (const struct sockaddr*)sin, sizeof(*sin)) < 0){
        LOGW(id, "sendto: %s", strerror(errno));
        return true;
    }
    uint64_t lat = 0;
    if(event != NULL){
        lat = us_since(rx_ns);
        histo_add(event, lat);
    }
    // One log line for the original; a line per copy would add stderr
    // writes on the worker for little information.
    if(outp->retx == 0)
        LOGW(id, "Sent (%" PRIu64 " us after receipt) %s", lat, buffer);
    else
        LOGWV(id, "Sent copy %u of seq %" PRIu32, (unsigned)outp->retx, outp->seq);
    return true;
}

// One event per edge: "start" when a function trips, "end" when it clears
// (module 2 requirements c and d). It goes out at once, and a slot in `rs`
// is armed to repeat it. Each event keeps its own copies even when the next
// edge comes first: a short trip is exactly when a lost "start" matters most.
// So copies of an older event can arrive after a newer event; receivers must
// order by seq or ts. If every slot is busy, the one closest to done is reused.
static void send_event(
    int sd, const struct sockaddr_in* sin, int id,
    const state_function* st, enum prot_function function,
    struct packet_data data, uint32_t* seq, struct retx_slot rs[RETX_SLOTS],
    struct histo* event
){
    bool now = function == FUNC_50 ? st->tripped50 : st->tripped51;
    struct output_packet outp = {
        .mcu_id = data.mcu_id,
        .ts = data.ts,
        .function = function,
        .event = now ? EVENT_START : EVENT_END,
        .tripped50 = st->tripped50,
        .tripped51 = st->tripped51,
        .phases50 = phase_mask(st->tripped50_ph),
        .phases51 = phase_mask(st->tripped51_ph),
        .seq = (*seq)++,
        .retx = 0
    };
    memcpy(outp.x, data.x, sizeof(outp.x));
    if(!send_packet(sd, sin, id, &outp, data.rx_ns, event) || EVENT_RETX_COUNT <= 0)
        return;
    int pick = 0;
    for(int i = 0; i < RETX_SLOTS; ++i){
        if(!rs[i].active){
            pick = i;
            break;
        }
        if(rs[i].pkt.retx > rs[pick].pkt.retx)
            pick = i;
    }
    rs += pick;
    *rs = (struct retx_slot){ .active = true, .pkt = outp, .gap_us = EVENT_RETX_FIRST_US };
    clock_gettime(CLOCK_MONOTONIC, &rs->next);
    ts_add_us(&rs->next, rs->gap_us);
}

// Sends every copy that is due. The next gap counts from now, not from when
// the copy was due, so a late worker spaces its copies out instead of
// sending them in a burst.
static void send_due_copies(
    int sd, const struct sockaddr_in* sin, int id, struct retx_slot rs[], int n
){
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    for(int i = 0; i < n; ++i){
        if(!rs[i].active || ts_before(&now, &rs[i].next))
            continue;
        rs[i].pkt.retx++;
        send_packet(sd, sin, id, &rs[i].pkt, 0, NULL);
        if(rs[i].pkt.retx >= EVENT_RETX_COUNT){
            rs[i].active = false;
            continue;
        }
        rs[i].gap_us *= 2;
        rs[i].next = now;
        ts_add_us(&rs[i].next, rs[i].gap_us);
    }
}

void *worker_loop(void* args){
    struct worker_data *wdata = (struct worker_data*)args;
    struct queue *fila = &wdata->fila;
    systemContext* ctx = wdata->ctx;
    state_function st;
    double avg_cur[NPHASES] = {0.0}, mad_cur[NPHASES] = {0.0};
    bool first = true;
    uint32_t seq = 0;
    struct sockaddr_in sin;
    struct retx_slot retx[RETX_SLOTS] = {0};
    struct timespec idle_deadline;
    struct worker_timing tm = { 0 };
    bool paused = false;
    bool resync = false;        // next packet starts a fresh timeline (after a pause)

    statefn_init(&st, wdata->params);
    tm.run_start = monotonic_sec();
    timing_window_reset(&tm, tm.run_start);
    LOGW(wdata->id, "Started worker");

    int sd = open_broadcast_socket(&sin);
    if(sd < 0){
        // Don't take the whole relay down: this worker exits and the pcap
        // thread reaps it and tries again on the next packet.
        perror("worker socket");
        queue_close(fila);
        goto out;
    }

    clock_gettime(CLOCK_MONOTONIC, &idle_deadline);
    idle_deadline.tv_sec += wdata->timeout;
    for(;;){
        send_due_copies(sd, &sin, wdata->id, retx, RETX_SLOTS);

        // Wake for the next packet, the next copy due, or the idle timeout,
        // whichever comes first. Only the idle timeout closes the queue.
        struct timespec deadline = idle_deadline;
        bool idle = true;
        for(int i = 0; i < RETX_SLOTS; ++i)
            if(retx[i].active && ts_before(&retx[i].next, &deadline)){
                deadline = retx[i].next;
                idle = false;
            }
        struct packet_data data;
        enum dq_status q = dequeue_until(fila, &deadline, idle, &data);
        if(q == DQ_CLOSED){
            LOGW(wdata->id, "Idle for %ds or closed, exiting", wdata->timeout);
            break;
        }
        if(q == DQ_TIMEOUT)
            continue;
        clock_gettime(CLOCK_MONOTONIC, &idle_deadline);
        idle_deadline.tv_sec += wdata->timeout;

        LOGWV(wdata->id, "Got mcu=%d, ts=%" PRId64 ", A=%lf B=%lf C=%lf",
              data.mcu_id, data.ts, data.x[0], data.x[1], data.x[2]);
        // Operator commands from the UI. A reset only zeroes the
        // accumulators: the trip flags change on the next evaluation, so a
        // tripped 51 sends its "end" like any other edge.
        bool reset51;
        bool now_paused = take_commands(ctx, wdata->id, &reset51);
        if(reset51){
            LOGW(wdata->id, "51 accumulators reset from the UI (were %.2f/%.2f/%.2f)",
                 st.acc[0], st.acc[1], st.acc[2]);
            memset(st.acc, 0, sizeof(st.acc));
        }
        if(now_paused != paused){
            paused = now_paused;
            LOGW(wdata->id, "%s", paused
                 ? "Paused from the UI: packets are ignored, 50/51 state held"
                 : "Resumed from the UI: the pause is not integrated");
            if(!paused)
                resync = true;
        }
        if(paused){
            atomic_fetch_add(&ctx->pkts_paused, 1);
            continue;
        }

        // Out-of-order packets are dropped, not reordered: a reorder buffer
        // would delay every packet to save the rare late one.
        timestamp prev_ts = st.last_ts;
        switch(classify_ts(&st, data.ts)){
        case TS_STALE:
            LOGWV(wdata->id, "Data is older, dropping packet");
            atomic_fetch_add(&ctx->pkts_old, 1);
            continue;
        case TS_RESTART:
            // Its clock started again: the MCU rebooted. The packets that
            // confirmed it were dropped; the state is held, as for a gap.
            tm.restarts++;
            atomic_fetch_add(&ctx->mcu_restarts, 1);
            tm.off_init = false;        // the clock offset changed
            LOGW(wdata->id, "ts went back %.3f s (to %" PRId64 ") over %d packets: "
                 "MCU restarted. Timeline re-anchored; 50/51 state held "
                 "(51 acc %.2f/%.2f/%.2f)", (double)(prev_ts - data.ts) * TIMESTAMP_TO_SEC,
                 data.ts, RESTART_CONFIRM, st.acc[0], st.acc[1], st.acc[2]);
            break;
        case TS_NEXT:
            if(resync && st.initialized){
                // Nothing was evaluated during the pause: restart the
                // timeline here (dt = 0) instead of integrating it as a gap.
                st.last_ts = data.ts;
                tm.off_init = false;
            }
            else if(st.initialized){
                timestamp step = data.ts - prev_ts;
                if(step > tm.step_max)
                    tm.step_max = step;
                if(step > DT_LIM){
                    tm.gaps++;
                    atomic_fetch_add(&ctx->ts_gaps, 1);
                    LOGW(wdata->id, "No data for %.3f s of MCU time (ts %" PRId64 " -> %" PRId64
                         "): gap not integrated, 51 held (acc %.2f/%.2f/%.2f)",
                         (double)step * TIMESTAMP_TO_SEC, prev_ts, data.ts,
                         st.acc[0], st.acc[1], st.acc[2]);
                }
            }
            break;
        }
        resync = false;

        if(first){
            memcpy(avg_cur, data.x, sizeof(avg_cur));
            first = false;
        }
        for(int i = 0; i<NPHASES; ++i){
            avg_cur[i] += EMA_ALPHA * (data.x[i] - avg_cur[i]);
            mad_cur[i] += EMA_ALPHA * (fabs(data.x[i] - avg_cur[i]) - mad_cur[i]);
        }

        // Events are sent on edges of the any-phase state. A second phase
        // picking up while the function is already tripped is not an edge;
        // the next event (or the UI) shows the phase set.
        bool was50 = st.tripped50, was51 = st.tripped51;
        evaluate_overcurrent_protection(&st, data.x, data.ts);
        if(st.tripped50 && !was50) atomic_fetch_add(&ctx->trips50, 1);
        if(st.tripped51 && !was51) atomic_fetch_add(&ctx->trips51, 1);

        // Send before publishing metrics: the event is the time-critical
        // output (module 6 has a 10 ms budget), the UI can wait.
        if(st.tripped50 != was50)
            send_event(sd, &sin, wdata->id, &st, FUNC_50, data, &seq, retx, &tm.event);
        if(st.tripped51 != was51)
            send_event(sd, &sin, wdata->id, &st, FUNC_51, data, &seq, retx, &tm.event);

        publish_metrics(ctx, wdata->id, &st, avg_cur, mad_cur, data.ts, &tm);

        histo_add(&tm.proc, us_since(data.rx_ns));
        tm.pkts++;
        int64_t off = data.rx_ns / 1000 - data.ts;
        if(!tm.off_init || off < tm.off_min) tm.off_min = off;
        if(!tm.off_init || off > tm.off_max) tm.off_max = off;
        if(!tm.off_init){
            // New window, or the MCU restarted and its clock offset changed.
            tm.off_sum = 0.0;
            tm.off_n = 0;
            tm.off_init = true;
        }
        tm.off_sum += (double)off;
        tm.off_n++;
        double now = monotonic_sec();
        if(now - tm.start >= TIMING_INTERVAL_SEC)
            timing_window_close(ctx, wdata->id, &tm, now);
    }
    timing_total(ctx, wdata->id, &tm);
    close(sd);

out:
    pthread_mutex_lock(&ctx->slots_lock);
    workerSlot* slot = hmgetp_null(ctx->slots, wdata->id);
    if(slot) slot->value.alive = false;
    pthread_mutex_unlock(&ctx->slots_lock);

    // Last access to wdata. The pcap thread joins before freeing it.
    atomic_store_explicit(&wdata->status, DEAD, memory_order_release);
    return NULL;
}
