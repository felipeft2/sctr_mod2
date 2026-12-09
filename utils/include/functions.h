#ifndef FUNCTIONS_H
#define FUNCTIONS_H

#include <stdint.h>
#include <stdbool.h>
#include <math.h>

#include "common.h"

#define EPS 1e-6
// Packet timestamps are microseconds, the unit module 1 (the merging unit)
// sends. Keeping that resolution end to end means two packets less than 1 ms
// apart still have different timestamps, so neither is dropped as "not newer".
#define TIMESTAMP_TO_SEC 1e-6
// Largest gap between two samples (in timestamp units, so us) that the 51
// function integrates over. A longer gap means data was lost (a stalled
// bridge, a saturated network): the gap is not integrated, but the 51
// accumulators and trip states are *held*, so a fault that is still there
// stays tripped and no false "end" is sent. Only a worker restart (no data
// for WORKER_IDLE_TIMEOUT_SEC) starts 51 from zero.
#define DT_LIM 2000000

// MCU restart: its monotonic clock starts again near 0, so its ts jumps
// back. RESTART_CONFIRM packets in a row, each more than RESTART_BACKSTEP
// older than the last accepted one (and newer than each other), mean the
// MCU restarted: the timeline is re-anchored at the new ts and the state is
// held, as for a gap. One late packet is still just dropped as old. 100 ms is
// module 1's own rule for spotting a restart.
#define RESTART_BACKSTEP 100000
#define RESTART_CONFIRM 3

typedef double tms;
typedef double accumulator;

typedef struct fparams {
    struct params50 {
        current pickup_current;
        // A tripped 50 clears only once rms < dropout_ratio * pickup.
        // Without this hysteresis a current hovering at the pickup value
        // would raise a start/end event pair on almost every sample.
        double dropout_ratio;
    } params50;
    struct params51{
        tms tmsetting;
        current pickup_current;
        double k, alpha, k_reset;
    } params51;
} function_params;

extern function_params default_params;

// Protection state of one IED. Phases are indexed 0, 1, 2 = A, B, C.
typedef struct stfunc {
    function_params params;
    accumulator acc[NPHASES];       // 51 accumulator, one per phase
    timestamp last_ts;
    bool initialized;
    int back_count;                 // packets in a row far behind last_ts
    timestamp back_last_ts;         // the latest of them
    bool tripped50_ph[NPHASES];     // per-phase pickup (50 hysteresis state)
    bool tripped51_ph[NPHASES];
    bool tripped50;                 // any phase tripped
    bool tripped51;
} state_function;

// What a packet's ts means for one MCU's timeline.
enum ts_class {
    TS_NEXT,        // newer than the last one: evaluate it
    TS_STALE,       // not newer: drop it
    TS_RESTART      // the MCU restarted: last_ts was re-anchored, evaluate it
};

void statefn_init(state_function* st,function_params params);
// Call once per packet, before evaluate_overcurrent_protection.
enum ts_class classify_ts(state_function* st,timestamp ts);
void evaluate_overcurrent_protection(state_function* st,const current rms[NPHASES],timestamp now);
// Bit i set when phase i is tripped (bit 0 = A).
uint8_t phase_mask(const bool tripped[NPHASES]);
bool process_func50(current rms,function_params pr,bool was_tripped);
bool process_func51(current rms,function_params pr,double dt_sec,accumulator* acc);

#endif
