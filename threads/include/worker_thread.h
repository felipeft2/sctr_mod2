#ifndef WORKER_THREAD
#define WORKER_THREAD

#include <pthread.h>
#include <stdatomic.h>

#include "common.h"
#include "system_context.h"
#include "concurrent_queue.h"
#include "functions.h"

// Seconds a worker waits for a packet before it exits. It must be longer than
// the largest sample gap the 51 function integrates over (DT_LIM), otherwise
// the inverse-time accumulator is thrown away between valid samples.
// Override with -DWORKER_IDLE_TIMEOUT_SEC=n (e.g. to test the reap path).
#ifndef WORKER_IDLE_TIMEOUT_SEC
#define WORKER_IDLE_TIMEOUT_SEC ((int)(DT_LIM * TIMESTAMP_TO_SEC) + 30)
#endif

#define QUEUE_TAM 1024
#define TAM 1024

enum isAlive{
    DEAD = 0,
    ALIVE = 1
};
struct worker_data{
    int id;
    int timeout;
    atomic_int status;          // enum isAlive; the worker stores DEAD last
    struct queue fila;
    systemContext *ctx;
    function_params params;
};
// Owned by the pcap thread: created with init_worker, freed only with
// destroy_worker. The worker thread never frees anything it does not own.
struct worker{
    struct worker_data worker_data;
    pthread_t thread;
};

void *worker_loop(void* args);
// Returns NULL on failure.
struct worker * init_worker(int id,int timeout,function_params params,systemContext* ctx);
bool worker_is_dead(struct worker* worker);
// Closes the queue, joins the thread and frees everything.
void destroy_worker(struct worker* worker);

#endif
