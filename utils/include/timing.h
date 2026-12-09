#ifndef TIMING_H
#define TIMING_H

#include <stdint.h>

// Clocks. Latencies are measured on CLOCK_REALTIME because that is the clock
// of the kernel's receive timestamp (SO_TIMESTAMPNS); intervals between
// samples use the packet ts (the MCU's own clock).
int64_t realtime_ns(void);
double monotonic_sec(void);

// Log-linear histogram of non-negative integers (microseconds here): exact
// below 16, then 8 buckets per power of two, so a percentile is off by at
// most 12.5 %. Covers up to 2^34 us (4.7 h); larger values go in the last
// bucket. 1 KB, no allocation: a worker keeps a few on its stack.
#define HISTO_BUCKETS 256
struct histo {
    uint64_t n;
    uint64_t sum;
    uint64_t max;
    uint32_t bucket[HISTO_BUCKETS];
};

void histo_add(struct histo* h, uint64_t v);
// Upper bound of the bucket that holds quantile q (0..1), capped at max.
// 0 for an empty histogram.
uint64_t histo_pct(const struct histo* h, double q);
// Adds every sample of src to dst.
void histo_merge(struct histo* dst, const struct histo* src);

#endif
