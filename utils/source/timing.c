#include <stdio.h>
#include <string.h>
#include <time.h>

#include "common.h"
#include "timing.h"

int64_t realtime_ns(void){
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

double monotonic_sec(void){
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

const char* log_clock(void){
    static _Thread_local char buf[32];
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    struct tm tm;
    localtime_r(&t.tv_sec, &tm);
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d",
             tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(t.tv_nsec / 1000000));
    return buf;
}

// Values below 16 have a bucket each; from 16 on, bucket = 16 + 8*(e-4) + s,
// where e is the position of the top bit and s the next three bits.
static int bucket_of(uint64_t v){
    if(v < 16)
        return (int)v;
    int e = 63 - __builtin_clzll(v);
    int s = (int)((v >> (e - 3)) & 7);
    int i = 16 + 8 * (e - 4) + s;
    return i < HISTO_BUCKETS ? i : HISTO_BUCKETS - 1;
}

static uint64_t bucket_top(int i){
    if(i < 16)
        return (uint64_t)i;
    int e = 4 + (i - 16) / 8;
    uint64_t s = (uint64_t)((i - 16) % 8);
    return ((8 + s) << (e - 3)) + (1ull << (e - 3)) - 1;
}

void histo_add(struct histo* h, uint64_t v){
    h->n++;
    h->sum += v;
    if(v > h->max)
        h->max = v;
    h->bucket[bucket_of(v)]++;
}

uint64_t histo_pct(const struct histo* h, double q){
    if(h->n == 0)
        return 0;
    uint64_t rank = (uint64_t)(q * (double)(h->n - 1)) + 1;   // 1-based
    uint64_t seen = 0;
    for(int i = 0; i < HISTO_BUCKETS; ++i){
        seen += h->bucket[i];
        if(seen >= rank){
            uint64_t top = bucket_top(i);
            return top < h->max ? top : h->max;
        }
    }
    return h->max;
}

void histo_merge(struct histo* dst, const struct histo* src){
    dst->n += src->n;
    dst->sum += src->sum;
    if(src->max > dst->max)
        dst->max = src->max;
    for(int i = 0; i < HISTO_BUCKETS; ++i)
        dst->bucket[i] += src->bucket[i];
}
