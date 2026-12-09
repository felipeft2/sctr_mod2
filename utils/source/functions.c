#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include <string.h>

#include "functions.h"

function_params default_params = {
    .params50 = {.pickup_current = 50, .dropout_ratio = 0.95},
    .params51 = {
        .pickup_current=10,
        .alpha=0.02,
        .k=0.14,
        .k_reset=13.5,
        .tmsetting=0.5
    }
};

bool process_func50(
    current rms,
    function_params pr,
    bool was_tripped
) {
    current pickup = pr.params50.pickup_current;
    if (rms >= pickup)
        return true;
    double ratio = pr.params50.dropout_ratio;
    if (!(ratio > 0.0 && ratio <= 1.0))
        ratio = 1.0;                    // unset or bad config: no hysteresis
    return was_tripped && rms >= ratio * pickup;
}

bool process_func51(
    current rms,
    function_params pr,
    double dt_sec,
    accumulator* acc
) {
    current pickup_current = pr.params51.pickup_current;
    tms tmsetting = pr.params51.tmsetting;
    double k_reset = pr.params51.k_reset;
    double k = pr.params51.k;
    double alpha = pr.params51.alpha;

    if (pickup_current <= 0.0) {
        *acc = 0.0;
        return false;
    }

    double m = rms / pickup_current;

    if (m - 1.0 <= EPS) {
        if (k_reset > 0.0 && *acc > 0.0) {
            double denom = 1.0 - (m * m);
            if (denom < EPS) denom = EPS;
            double t_reset = (k_reset * tmsetting) / denom;

            *acc -= dt_sec / t_reset;
            if (*acc < 0.0) *acc = 0.0;
        } else {
            *acc = 0.0;
        }
        return false;
    }

    double t = (k * tmsetting) / (pow(m, alpha) - 1.0);
    *acc += dt_sec / t;

    if (*acc >= 1.0 - EPS) {
        *acc = 1.0;
        return true;
    }
    return false;
}

void statefn_init(
    state_function* st,
    function_params params
) {
    // A compound literal zeroes every member not named: per-phase
    // accumulators and trip flags all start at 0 / false.
    *st = (state_function){ .params = params };
}

enum ts_class classify_ts(state_function* st, timestamp ts) {
    if (!st->initialized || ts > st->last_ts) {
        st->back_count = 0;
        return TS_NEXT;
    }
    // A duplicate or a slightly late packet: not part of a restart chain.
    if (st->last_ts - ts <= RESTART_BACKSTEP)
        return TS_STALE;
    if (st->back_count > 0 && ts > st->back_last_ts)
        st->back_count++;
    else
        st->back_count = 1;
    st->back_last_ts = ts;
    if (st->back_count < RESTART_CONFIRM)
        return TS_STALE;
    st->back_count = 0;
    st->last_ts = ts;           // evaluate then sees dt = 0: nothing integrated
    return TS_RESTART;
}

// Each phase has its own 50 hysteresis state and its own 51 accumulator: a
// fault on phase A must not charge (or hold) the 51 timer of phase B. A
// function is tripped when any phase is (single-pole pickup, three-pole trip).
void evaluate_overcurrent_protection(
    state_function* st,
    const current rms[NPHASES],
    timestamp now
) {
    bool any = false;
    for (int i = 0; i < NPHASES; ++i) {
        st->tripped50_ph[i] = process_func50(rms[i], st->params, st->tripped50_ph[i]);
        any |= st->tripped50_ph[i];
    }
    st->tripped50 = any;

    if (!st->initialized) {
        st->last_ts = now;
        st->initialized = true;
        return;
    }

    // dt <= 0 only after a restart (classify_ts re-anchored last_ts) or if
    // the caller skipped classify_ts. A gap over DT_LIM is lost data. In all
    // three cases the elapsed time is unknown, so nothing is integrated, but
    // this sample is still evaluated with dt = 0: above pickup a full
    // accumulator stays tripped, below pickup the trip clears and the
    // accumulator keeps its value until real time passes.
    timestamp dt = now - st->last_ts;
    st->last_ts = now;
    double dt_sec = (dt > 0 && dt <= DT_LIM) ? (double)dt * TIMESTAMP_TO_SEC : 0.0;

    any = false;
    for (int i = 0; i < NPHASES; ++i) {
        st->tripped51_ph[i] = process_func51(rms[i], st->params, dt_sec, &st->acc[i]);
        any |= st->tripped51_ph[i];
    }
    st->tripped51 = any;
}

uint8_t phase_mask(const bool tripped[NPHASES]) {
    uint8_t mask = 0;
    for (int i = 0; i < NPHASES; ++i)
        if (tripped[i])
            mask |= (uint8_t)(1u << i);
    return mask;
}
