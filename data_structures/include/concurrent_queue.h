#ifndef QUEUE_H
#define QUEUE_H

#include <stdbool.h>
#include <pthread.h>
#include <time.h>

#include "packets.h"

#define INCMOD(x, mod) (((x)+1) >= (mod) ? 0 : (x)+1)

// Can change this to whatever you need
typedef struct packet_data in_type;

// Bounded single-consumer queue. When full, enqueue overwrites the oldest
// entry. Once closed (by queue_close or by a dequeue timeout) it accepts
// nothing more, so a producer can never race a consumer that is quitting.
struct queue {
    in_type *buffer;
    int head, tail, sz;
    bool closed;
    pthread_mutex_t lock;
    pthread_cond_t cond;
};

// Returns 0 on success, -1 on failure (nothing to destroy in that case).
int queue_init(struct queue *fila, int sz);
void queue_destroy(struct queue *fila);
// Returns false if the queue is closed. *overwrote is set when the oldest
// entry was dropped to make room (may be NULL).
bool enqueue(struct queue *fila, in_type x, bool *overwrote);
// Wakes a blocked consumer and makes later dequeues fail once empty.
void queue_close(struct queue *fila);
// On timeout, or when closed and empty, closes the queue and sets *err.
in_type dequeue(struct queue *fila, int timeout_sec, bool* err);

enum dq_status { DQ_OK, DQ_TIMEOUT, DQ_CLOSED };
// Waits for an entry until `deadline` (absolute, CLOCK_MONOTONIC).
// DQ_OK: *out is set. DQ_TIMEOUT: the deadline passed and the queue stays
// open (only with close_on_timeout false). DQ_CLOSED: the queue is closed and
// empty; with close_on_timeout true, a timeout closes it and returns this.
enum dq_status dequeue_until(
    struct queue *fila, const struct timespec *deadline,
    bool close_on_timeout, in_type *out
);

#endif
