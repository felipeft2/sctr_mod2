#ifndef COMMON_H
#define COMMON_H

#include <stdint.h>
#include <stdio.h>

// Single home for constants and types shared by more than one module.

#define MAXWORKERS 128

// Network defaults. Each can be overridden at build time, e.g.
//   make CC="gcc -DBROADCAST_ADDR=\\\"192.168.0.255\\\""
// so the relay can be pointed at the substation VLAN's broadcast address.
#ifndef LISTEN_PORT
#define LISTEN_PORT 5000            // measurements from module 1 (IEDs)
#endif
#ifndef BROADCAST_PORT
#define BROADCAST_PORT 8080         // protection events to modules 3 and 6
#endif
#ifndef BROADCAST_ADDR
#define BROADCAST_ADDR "255.255.255.255"
#endif

// Each protection event is sent once at the edge, then repeated
// EVENT_RETX_COUNT times with the same seq, so one lost datagram can't hide a
// trip. The gaps double, starting at EVENT_RETX_FIRST_US: with the defaults
// the copies go out about 1, 3, 7 and 15 ms after the original. Spacing them
// out matters: losses come in bursts (a full switch or socket buffer), and
// back-to-back copies tend to be lost together. 0 disables the copies.
#ifndef EVENT_RETX_COUNT
#define EVENT_RETX_COUNT 4
#endif
#ifndef EVENT_RETX_FIRST_US
#define EVENT_RETX_FIRST_US 1000
#endif

#define NPHASES 3

// Timestamps are integer microseconds (see TIMESTAMP_TO_SEC in functions.h).
// 64 bits so an epoch-in-us value from an IED fits; a JSON number holds any
// integer up to 2^53 exactly, which is the parser's limit.
typedef int64_t timestamp;
typedef double current;

// Seconds between two TIMING lines of a worker (see worker_thread.c).
#ifndef TIMING_INTERVAL_SEC
#define TIMING_INTERVAL_SEC 10
#endif

// "HH:MM:SS.mmm", local wall clock, so the relay's log lines up with the
// logs of the other modules. The buffer is per thread (timing.c).
const char* log_clock(void);

// One fprintf per line: lines from different threads don't interleave.
#define LOGW(id, fmt, ...) \
    fprintf(stderr, "%s [worker %d] " fmt "\n", log_clock(), (id), ##__VA_ARGS__)
#define LOGP(fmt, ...) \
    fprintf(stderr, "%s [pcap] " fmt "\n", log_clock(), ##__VA_ARGS__)
#define LOGC(fmt, ...) \
    fprintf(stderr, "%s [config] " fmt "\n", log_clock(), ##__VA_ARGS__)

// Per-packet logs. stderr is unbuffered, so one line per packet is one
// write() per packet on the protection path; at 100 packets/s per IED this
// costs latency. Off by default; build with `make VERBOSE=1` to see them.
#ifdef SCTR_VERBOSE
#define LOGWV(id, fmt, ...) LOGW(id, fmt, ##__VA_ARGS__)
#define LOGPV(fmt, ...)     LOGP(fmt, ##__VA_ARGS__)
#else
#define LOGWV(id, fmt, ...) ((void)(id))
#define LOGPV(fmt, ...)     ((void)0)
#endif

#endif
