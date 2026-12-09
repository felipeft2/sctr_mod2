#ifndef PCAP_THREAD
#define PCAP_THREAD

// Despite the name this is a plain UDP socket reader, not libpcap.

#include "common.h"
#include "functions.h"
#include "system_context.h"
#include "packets.h"

#define BUF_SIZE 2048
#define RECV_TIMEOUT_MS 500     // how often the loop checks ctx->running
#define REAP_INTERVAL_SEC 1
#define RECV_BUFFER_BYTES (1 << 20)   // asked for; see open_listen_socket

struct warray {
    int key;
    struct worker* value;
};
typedef struct warray* workers_array;

// Runs until ctx->running is false. On a fatal setup error it clears
// ctx->running itself and returns (void*)1.
void *pcap_thread(void *args);

#endif
