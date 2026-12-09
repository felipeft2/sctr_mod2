#ifndef PACKETS_H
#define PACKETS_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "common.h"

// One measurement from an IED: the RMS current of each phase.
struct packet_data{
    int32_t mcu_id;             // "id" by default (see packet_fields)
    timestamp ts;               // "ts"
    current x[NPHASES];         // phases A, B, C ("rmsA", "rmsB", "rmsC")
    int64_t rx_ns;              // when the kernel received it (CLOCK_REALTIME);
                                // set by the pcap thread, not by the parser
};

// Where each value is in a measurement packet. A path is a key, or keys
// joined by '.' for nested objects ("rmsJanela.A"). Each value may list up
// to FIELD_ALTS paths: the first one present in the packet is used, and it
// must hold a valid number (so a present "rmsA": null rejects the packet
// instead of falling through to the next path). Set from the config file's
// "fields" block (config.h); default_fields otherwise.
#define FIELD_ALTS 4
#define FIELD_PATH_MAX 64
struct field_spec {
    int n;
    char path[FIELD_ALTS][FIELD_PATH_MAX];
};
struct packet_fields {
    struct field_spec id, ts, phase[NPHASES];
};
extern const struct packet_fields default_fields;
// "rmsA|rmsJanela.A" into out (always NUL-terminated).
void field_spec_str(const struct field_spec* f, char* out, size_t len);

enum prot_function { FUNC_50 = 50, FUNC_51 = 51 };
enum prot_event { EVENT_END = 0, EVENT_START = 1 };

// One protection event: function `function` of IED `mcu_id` started or
// ended at sample `ts`. Sent on each edge (module 2 requirements c and d),
// then repeated EVENT_RETX_COUNT times with the same seq (see common.h).
struct output_packet{
    int mcu_id;
    timestamp ts;
    enum prot_function function;
    enum prot_event event;
    bool tripped50;             // state of both functions after this event
    bool tripped51;
    uint8_t phases50;           // tripped phases of each function, bit 0 = A
    uint8_t phases51;
    current x[NPHASES];         // the measurement that caused the event
    uint32_t seq;               // per-IED event counter, to spot lost events;
                                // every copy of one event has the same seq
    uint8_t retx;               // 0 for the original, k for the k-th copy
};

// Returns the number of bytes written, or -1 if the output did not fit.
int serialize_packet(char* buffer, size_t len, struct output_packet outp);
// Returns false unless the id, ts and every phase current are present and
// valid. rx_ns is left at 0.
bool parse_packet_data(const char *buffer,size_t len,
                       const struct packet_fields* fields,struct packet_data *pkt);

#endif
