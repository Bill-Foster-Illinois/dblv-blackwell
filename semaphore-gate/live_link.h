/*
 * The runner's link for live rounds: a thread that carries the Sentry's
 * nonces from the network into the test's mailbox, and the GPU's answers
 * back. See live_proto.h for the messages and uvm_dblv_gate_ioctl.h for the
 * mailbox.
 *
 * Used by dblv_gate (--live) and by the simulator's sim_live.
 */

#ifndef LIVE_LINK_H
#define LIVE_LINK_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/socket.h>

#include "live_proto.h"
#include "uvm_dblv_gate_ioctl.h"

typedef struct
{
    int socket;
    struct sockaddr_storage peer;   /* the Sentry, from its HELLO */
    socklen_t peer_size;
    UVM_TEST_DBLV_GATE_MAILBOX *box;
    uint32_t rounds;                /* from the Sentry's HELLO */
    unsigned timeout_ms;            /* for each wait */
    bool busy_poll;                 /* spin on the socket rather than sleep in it */
    int cpu;                        /* pin the thread here; -1 for no pin */
    volatile bool stop;             /* set by the runner when the test has returned */
    void *rdma;                     /* a live_rdma_t, for --live-rdma; NULL for UDP */
    void *rdma2;                    /* pull mode: the Sentry's second connection, or NULL */
    const char *hw_stamps;          /* UDP: the interface whose card stamps packets in hardware, or NULL */
    uint32_t served;                /* rounds whose answer went back */
    char error[160];                /* why the thread stopped early, or empty */
} live_link_t;

/*
 * Listen on address:port (UDP) and wait up to wait_seconds for the Sentry's
 * HELLO. Sets the peer and the number of rounds, and answers HELLO. False,
 * with link->error, if no good HELLO came.
 */
bool live_link_open(live_link_t *link, const char *address, uint16_t port, unsigned wait_seconds);

/* The thread: serve link->rounds rounds, or until link->stop. Then say BYE. */
void *live_link_serve(void *link);

#ifdef WITH_RDMA
/*
 * Over RDMA in place of UDP: listen on address:port, register link->box
 * (which must be set) for the Sentry to write, and accept one Sentry.
 * live_link_serve then forwards each ready and each answer by RDMA writes.
 */
bool live_link_open_rdma(live_link_t *link, const char *address, uint16_t port, unsigned wait_seconds,
                         int dmabuf_fd);
void live_link_close_rdma(live_link_t *link);
#endif

/* The raw monotonic clock, as the test reads it, in nanoseconds. */
uint64_t live_now_ns(void);

#endif /* LIVE_LINK_H */
