#ifndef SYSTEM_CONTEXT_H
#define SYSTEM_CONTEXT_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "common.h"
#include "functions.h"
#include "packets.h"

#define EMPTY_SLOT_ID -1

// Per-worker values published by the worker for the UI.
// Read and written only under systemContext.slots_lock.
typedef struct wmetrics{
    bool alive;
    uint64_t packets;
    timestamp last_ts;
    time_t last_seen;       // wall clock, for "seconds since last packet"
    // Per phase, index 0..2 = A..C.
    double avg_cur[NPHASES];
    double mad_cur[NPHASES];        // mean absolute deviation around avg_cur
    double acc_51[NPHASES];
    uint8_t phases50;               // tripped phases, bit 0 = A
    uint8_t phases51;
    bool tripped50;
    timestamp ts_trip50;
    bool tripped51;
    timestamp ts_trip51;
    // Timing of the last full TIMING_INTERVAL_SEC window (worker_thread.c).
    double rate;                    // accepted packets per second
    uint64_t proc_p50_us;           // kernel receive -> evaluated
    uint64_t proc_p99_us;
    uint64_t proc_max_us;
    uint64_t event_max_us;          // kernel receive -> event sent, whole run
    uint64_t net_extra_us;          // largest extra network delay in the window
    uint64_t gap_max_us;            // largest ts step in the window
    uint64_t gaps;                  // ts steps over DT_LIM, whole run
    uint64_t restarts;              // MCU restarts seen, whole run
    // Operator commands. The UI sets them (ui_* below); the worker reads them
    // on its next packet (take_commands in worker_thread.c), so a command for
    // an MCU that sends nothing waits until it sends again.
    bool paused;                    // the worker ignores this MCU's packets
    bool reset51_pending;           // zero the 51 accumulators, then cleared
    uint64_t paused_drops;          // packets ignored while paused
} workerMetrics;

typedef struct wslot {
    int key;
    workerMetrics value;
} workerSlot;

typedef struct sctx{
    atomic_bool running;
    time_t start_time;

    // Global counters, updated lock-free.
    atomic_uint_fast64_t pkts_rx;
    atomic_uint_fast64_t parse_err;
    atomic_uint_fast64_t pkts_old;      // dropped by a worker: ts not newer
    atomic_uint_fast64_t pkts_rejected; // no worker could take it
    atomic_uint_fast64_t queue_drops;   // overwritten in a full queue
    atomic_uint_fast64_t trips50;       // rising edges
    atomic_uint_fast64_t trips51;
    atomic_uint_fast64_t ts_gaps;       // ts steps over DT_LIM (51 held)
    atomic_uint_fast64_t mcu_restarts;  // ts went back: MCU restarted
    atomic_uint_fast64_t pkts_paused;   // ignored: MCU paused from the UI
    atomic_int active_workers;

    // Where the id, ts and currents are in a measurement packet. Written
    // once by load_config before the pcap thread starts, then only read by
    // that thread: no lock.
    struct packet_fields fields;

    workerSlot* slots;                  // stb_ds hashmap, keyed by MCU id
    // Params for MCUs with no entry in predefined_worker_params: the
    // config file's defaults, or default_params without one. Both guarded
    // by params_lock; filled by load_config before the pcap thread starts.
    function_params fallback_params;
    struct params_aray{
        int id;
        function_params params;
    } predefined_worker_params[MAXWORKERS];
    pthread_mutex_t params_lock;
    pthread_mutex_t slots_lock;
} systemContext;

void system_context_init(systemContext* ctx);
void system_context_destroy(systemContext* ctx);
function_params get_params(systemContext* ctx, int wid);

// Operator commands from the UI, applied by the MCU's worker on its next
// packet. Unknown ids are ignored. Each takes slots_lock.
void ui_set_paused(systemContext* ctx, int id, bool paused);
void ui_set_paused_all(systemContext* ctx, bool paused);
void ui_request_reset51(systemContext* ctx, int id);

#endif
