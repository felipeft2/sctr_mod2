#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdbool.h>
#include <sys/socket.h>
#include <string.h>
#include <errno.h>
#include <inttypes.h>
#include <time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#include "pcap_thread.h"
#include "concurrent_queue.h"
#include "worker_thread.h"
#include "dynamic_array.h"
#include "functions.h"
#include "system_context.h"
#include "timing.h"

// The workers map is touched only by this thread, so it needs no lock.

static struct worker* find_id(workers_array *workers, int target_id){
    return hmget(*workers, target_id);
}

static void reap_worker(workers_array* workers, int target_id){
    struct worker* worker = find_id(workers, target_id);
    if(worker == NULL)
        return;
    destroy_worker(worker);     // closes queue, joins thread, frees
    (void)hmdel(*workers, target_id);
}

static void reap_dead_workers(workers_array* workers){
    // hmdel moves the last entry into the freed position, so walk backwards:
    // the moved entry has already been checked.
    for(ptrdiff_t i = hmlen(*workers) - 1; i >= 0; --i){
        if(worker_is_dead((*workers)[i].value))
            reap_worker(workers, (*workers)[i].key);
    }
}

static void reap_all_workers(workers_array* workers){
    while(hmlen(*workers) > 0)
        reap_worker(workers, (*workers)[0].key);
    hmfree(*workers);
}

static struct worker* get_or_spawn(
    workers_array *workers,
    int target_id,
    systemContext* ctx
) {
    struct worker* worker = find_id(workers, target_id);
    if(worker != NULL && !worker_is_dead(worker))
        return worker;
    if(worker != NULL)
        reap_worker(workers, target_id);

    // The limit applies only to *new* workers; existing ones are found above.
    if(hmlen(*workers) >= MAXWORKERS){
        reap_dead_workers(workers);
        if(hmlen(*workers) >= MAXWORKERS){
            LOGP("Worker limit (%d) reached, rejecting mcu %d", MAXWORKERS, target_id);
            return NULL;
        }
    }

    function_params params = get_params(ctx, target_id);
    worker = init_worker(target_id, WORKER_IDLE_TIMEOUT_SEC, params, ctx);
    if(worker == NULL)
        return NULL;
    hmput(*workers, target_id, worker);

    pthread_mutex_lock(&ctx->slots_lock);
    workerSlot* slot = hmgetp_null(ctx->slots, target_id);
    if(slot == NULL)
        hmput(ctx->slots, target_id, ((workerMetrics){.alive = true}));
    else
        slot->value.alive = true;   // keep history from the previous worker
    pthread_mutex_unlock(&ctx->slots_lock);

    return worker;
}

static bool dispatch(workers_array* workers, struct packet_data pkt, systemContext* ctx){
    // Two attempts: a worker may close its queue (idle timeout) between the
    // lookup and the enqueue. Then it is reaped and a fresh one is spawned.
    for(int attempt = 0; attempt < 2; ++attempt){
        struct worker* worker = get_or_spawn(workers, pkt.mcu_id, ctx);
        if(worker == NULL)
            return false;
        bool overwrote = false;
        if(enqueue(&worker->worker_data.fila, pkt, &overwrote)){
            if(overwrote)
                atomic_fetch_add(&ctx->queue_drops, 1);
            return true;
        }
        reap_worker(workers, pkt.mcu_id);
    }
    return false;
}

// Malformed packets are logged at most once per second, with how many were
// left out since. A source sending nothing but bad packets (an MCU in its
// error state sends "rmsA": null at 20 packets/s) would otherwise fill the
// log and spend the receive thread on unbuffered stderr writes.
struct log_limit {
    double last;                // monotonic second of the last line
    uint64_t skipped;
};

static void log_malformed(struct log_limit* lim, const char* buffer, ssize_t n){
    double now = monotonic_sec();
    if(lim->last != 0.0 && now - lim->last < 1.0){
        lim->skipped++;
        return;
    }
    int shown = (int)(n > 80 ? 80 : n);
    if(lim->skipped > 0)
        LOGP("Rejected malformed packet (%" PRIu64 " more not shown in the last %.1f s): %.*s",
             lim->skipped, now - lim->last, shown, buffer);
    else
        LOGP("Rejected malformed packet: %.*s", shown, buffer);
    lim->last = now;
    lim->skipped = 0;
}

// recvmsg with the kernel's receive timestamp (SO_TIMESTAMPNS, wall clock):
// latencies then include the time a packet waited in the socket buffer.
// Falls back to the time recvmsg returned if the kernel gave none.
static ssize_t receive(int sd, char* buf, size_t len, int64_t* rx_ns){
    char control[CMSG_SPACE(sizeof(struct timespec))];
    struct iovec iov = { .iov_base = buf, .iov_len = len };
    struct msghdr msg = {
        .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control, .msg_controllen = sizeof(control)
    };
    ssize_t n = recvmsg(sd, &msg, 0);
    if(n < 0)
        return n;
    *rx_ns = 0;
    for(struct cmsghdr* c = CMSG_FIRSTHDR(&msg); c != NULL; c = CMSG_NXTHDR(&msg, c)){
        if(c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPNS){
            struct timespec t;
            memcpy(&t, CMSG_DATA(c), sizeof(t));
            *rx_ns = (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
        }
    }
    if(*rx_ns == 0)
        *rx_ns = realtime_ns();
    return n;
}

static int open_listen_socket(void){
    int sd = socket(AF_INET, SOCK_DGRAM, 0);
    if(sd < 0){
        perror("socket");
        return -1;
    }
    int opt = 1;
    // Lets modules 3 and 4 bind the same port on the same host and receive
    // module 1's broadcast measurements too.
    setsockopt(sd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    // Merging units are time-synchronised, so every IED sends in the same
    // instant: a burst of up to MAXWORKERS packets every period. A larger
    // buffer absorbs it; the kernel caps the request at net.core.rmem_max.
    int rcvbuf = RECV_BUFFER_BYTES;
    if(setsockopt(sd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf)) < 0)
        perror("setsockopt SO_RCVBUF");
    socklen_t optlen = sizeof(rcvbuf);
    if(getsockopt(sd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, &optlen) == 0)
        LOGP("Receive buffer %d bytes", rcvbuf);
    // A receive timeout lets the loop notice shutdown and reap idle workers.
    struct timeval tv = {
        .tv_sec = RECV_TIMEOUT_MS / 1000,
        .tv_usec = (RECV_TIMEOUT_MS % 1000) * 1000
    };
    setsockopt(sd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if(setsockopt(sd, SOL_SOCKET, SO_TIMESTAMPNS, &opt, sizeof(opt)) < 0)
        perror("setsockopt SO_TIMESTAMPNS");   // latencies then start at recvmsg

    struct sockaddr_in server_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(LISTEN_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY)
    };
    if(bind(sd, (struct sockaddr*)&server_addr, sizeof(server_addr)) < 0){
        perror("bind");
        close(sd);
        return -1;
    }
    return sd;
}

void *pcap_thread(void *args){
    systemContext* ctx = (systemContext*)args;
    workers_array vec = NULL;

    int sd = open_listen_socket();
    if(sd < 0){
        atomic_store(&ctx->running, false);
        return (void*)1;
    }
    LOGP("Listening on UDP port %d", LISTEN_PORT);

    char buffer[BUF_SIZE];
    double last_reap = monotonic_sec();
    struct log_limit bad_log = { 0 };

    while(atomic_load(&ctx->running)){
        if(monotonic_sec() - last_reap >= REAP_INTERVAL_SEC){
            reap_dead_workers(&vec);
            last_reap = monotonic_sec();
        }

        int64_t rx_ns;
        ssize_t n = receive(sd, buffer, sizeof(buffer) - 1, &rx_ns);
        if(n < 0){
            if(errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                perror("recvmsg");
            continue;
        }
        buffer[n] = '\0';
        atomic_fetch_add(&ctx->pkts_rx, 1);

        struct packet_data pkt;
        if(!parse_packet_data(buffer, (size_t)n, &ctx->fields, &pkt)){
            atomic_fetch_add(&ctx->parse_err, 1);
            log_malformed(&bad_log, buffer, n);
            continue;
        }
        pkt.rx_ns = rx_ns;
        LOGPV("Parsed mcu=%d ts=%" PRId64 " A=%lf B=%lf C=%lf",
              pkt.mcu_id, pkt.ts, pkt.x[0], pkt.x[1], pkt.x[2]);
        if(!dispatch(&vec, pkt, ctx))
            atomic_fetch_add(&ctx->pkts_rejected, 1);
    }

    LOGP("Shutting down, stopping %d workers", (int)hmlen(vec));
    reap_all_workers(&vec);
    // One machine-readable line; the integration tests parse it.
    LOGP("STATS rx=%" PRIuFAST64 " parse_err=%" PRIuFAST64 " old=%" PRIuFAST64
         " rejected=%" PRIuFAST64 " queue_drops=%" PRIuFAST64
         " trips50=%" PRIuFAST64 " trips51=%" PRIuFAST64
         " ts_gaps=%" PRIuFAST64 " restarts=%" PRIuFAST64 " paused=%" PRIuFAST64,
         atomic_load(&ctx->pkts_rx), atomic_load(&ctx->parse_err),
         atomic_load(&ctx->pkts_old), atomic_load(&ctx->pkts_rejected),
         atomic_load(&ctx->queue_drops), atomic_load(&ctx->trips50),
         atomic_load(&ctx->trips51), atomic_load(&ctx->ts_gaps),
         atomic_load(&ctx->mcu_restarts), atomic_load(&ctx->pkts_paused));
    close(sd);
    return NULL;
}
