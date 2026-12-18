/*
 * RDMA for live rounds: one reliable connection between the host and the
 * Sentry, each side's memory registered for the other to write, and small
 * writes sent inline. Used by the runner (--live-rdma), by sim_live (--rdma)
 * and by the Sentry (dblv_live --rdma). See live_proto.h.
 *
 * Needs libibverbs and librdmacm, and an RDMA device: a real card, or Linux's
 * software RoCE (rdma_rxe) on any Ethernet interface.
 *
 * In a confidential VM a card cannot write the program's own memory: its
 * writes land in bounce buffers. There, each side's memory comes from
 * live_shared_alloc, shared pages from the dblv_shmem module (shmem/), and is
 * registered by its dma-buf. Software RoCE needs no such thing.
 */

#ifndef LIVE_RDMA_H
#define LIVE_RDMA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "live_proto.h"

struct rdma_event_channel;
struct rdma_cm_id;
struct ibv_pd;
struct ibv_cq;
struct ibv_cq_ex;
struct ibv_mr;

/* Pages from the dblv_shmem module, mapped here, and their dma-buf. */
typedef struct
{
    void *memory;
    size_t size;
    int fd;                         /* the dma-buf; -1 when there is none */
    bool shared;                    /* made shared: memory encryption is on */
} live_shared_t;

/*
 * Whole pages, at least `size` bytes, zeroed, from /dev/dblv_shmem, mapped
 * for reading and writing. On failure, says why in `error`.
 */
bool live_shared_alloc(live_shared_t *shared, size_t size, char *error, size_t error_size);
void live_shared_free(live_shared_t *shared);

typedef struct
{
    struct rdma_event_channel *channel;
    struct rdma_cm_id *listener;    /* the host's, while it waits */
    struct rdma_cm_id *id;          /* the connection */
    struct ibv_pd *pd;
    struct ibv_cq *cq;
    struct ibv_cq_ex *cq_ex;        /* with card times: the completion queue that stamps them */
    struct ibv_mr *mr;              /* this side's memory, for the other to write, or read */
    struct ibv_mr *scratch_mr;      /* where this side's warm-up reads land */
    void *scratch;
    live_rdma_hello_t peer;         /* where this side may write in the other's memory */
    uint32_t posted;                /* writes posted since the last completion seen */
    uint32_t count;                 /* writes posted in all */
    bool read_done;                 /* the warm-up read's completion was seen */
    uint32_t read_depth;            /* the Sentry: RDMA reads it may have in flight, as both cards agree */
    bool stamps_only;               /* the Sentry: its own card's times, asking nothing of the host */
    bool borrowed_channel;          /* the host's second connection: the first's event channel */
    uint64_t pull_card;             /* with stamps: the last pull read's arrival, on the card's clock */

    /* Card times (LIVE_RDMA_CARD_TIMES), in the card's clock. */
    bool card_times;
    uint64_t card_khz;              /* the card's clock */
    uint64_t arrival_card;          /* the other side's last timed write reached this card */
    uint32_t arrival_round;         /* ... with this round number */
    uint64_t ack_card;              /* this side's last timed write was acknowledged */
    uint32_t acks;                  /* timed writes acknowledged */
    char error[160];
} live_rdma_t;

/*
 * The host: listen on address:port, wait up to wait_seconds for one Sentry,
 * register `memory` (the test's mailbox) for it to write, and accept. The
 * Sentry's hello says the number of rounds and where its area is. With
 * dmabuf_fd 0 or more, `memory` is the start of that dma-buf's mapping, and
 * is registered by it.
 */
bool live_rdma_accept(live_rdma_t *rdma, const char *address, uint16_t port, unsigned wait_seconds,
                      void *memory, size_t size, int dmabuf_fd);
/* (The host takes card times if the Sentry's hello asks for them.) */

/*
 * The host, in pull mode with LIVE_RDMA_PULL_TWO: accept the Sentry's second
 * connection on the first's port, for the same memory.
 */
bool live_rdma_accept_next(live_rdma_t *first, live_rdma_t *next, unsigned wait_seconds,
                           void *memory, size_t size, int dmabuf_fd);

/*
 * A flag for live_rdma_connect alone, never sent: the Sentry's card stamps
 * its own completions (pull reads' arrivals, the nonce's acknowledgement),
 * with no card times asked of the host. Goes with pull mode.
 */
#define LIVE_RDMA_SENTRY_STAMPS 0x100u

/*
 * The Sentry: connect to the host at address:port, register `memory` (its
 * area) for the host to write, and say how many rounds. dmabuf_fd as above.
 */
bool live_rdma_connect(live_rdma_t *rdma, const char *address, uint16_t port, unsigned timeout_ms,
                       void *memory, size_t size, uint32_t rounds, int dmabuf_fd, uint32_t flags);

/*
 * With LIVE_RDMA_SENTRY_STAMPS: a write like live_rdma_write, signaled, so
 * that the card logs its acknowledgement (ack_card, acks). No immediate
 * value, so nothing is asked of the other side.
 */
bool live_rdma_write_marked(live_rdma_t *rdma, uint64_t offset, const void *data, uint32_t size);

/* Write `size` bytes, inline, at `offset` in the other side's memory. At most 128 bytes. */
bool live_rdma_write(live_rdma_t *rdma, uint64_t offset, const void *data, uint32_t size);

/*
 * Read `size` bytes (at most 64) at `offset` in the other side's memory, and
 * wait for them. A warm-up: it takes the path both ways through both cards,
 * with no CPU at the other end, and changes nothing there.
 */
bool live_rdma_read_wait(live_rdma_t *rdma, uint64_t offset, uint32_t size);

/*
 * With card times: a write like live_rdma_write, but with the round number as
 * its immediate value, so the other card logs its arrival; and signaled, so
 * this card logs its acknowledgement (ack_card).
 */
bool live_rdma_write_timed(live_rdma_t *rdma, uint64_t offset, const void *data, uint32_t size, uint32_t round);

/*
 * Pull mode (LIVE_RDMA_PULL), the Sentry's side. Post a signaled RDMA read of
 * `size` bytes (at most LIVE_RDMA_PULL_SIZE) at `offset` in the other side's
 * memory into slot `slot`, and return at once. Reads finish in the order
 * posted. At most read_depth in flight; reuse a slot only once its read is
 * done. Not with card times; with LIVE_RDMA_SENTRY_STAMPS, each finished
 * read's arrival at the card is in pull_card when live_rdma_pull_poll
 * returns it.
 */
#define LIVE_RDMA_PULL_SLOTS 16
#define LIVE_RDMA_PULL_SIZE  128
bool live_rdma_pull_post(live_rdma_t *rdma, uint64_t offset, uint32_t size, unsigned slot);

/* Take one completion if any: 1 with *slot for a finished pull read, 0 if none is waiting, -1 on error. */
int live_rdma_pull_poll(live_rdma_t *rdma, unsigned *slot);

/* Where slot `slot`'s read landed. */
const void *live_rdma_pull_data(const live_rdma_t *rdma, unsigned slot);

/* Take any completions waiting, recording card times. Never waits. */
bool live_rdma_poll(live_rdma_t *rdma);

/* A reading of the card's clock and the CPU's (CLOCK_MONOTONIC_RAW), taken together. */
typedef struct
{
    uint64_t card;
    uint64_t cpu_ns;
    uint64_t spread_ns;             /* how long the reading took: its uncertainty */
} live_card_clock_t;

bool live_rdma_card_clock(live_rdma_t *rdma, live_card_clock_t *reading);

/* A card time on the CPU's clock, by a reading taken shortly before. */
uint64_t live_rdma_card_to_cpu(const live_rdma_t *rdma, const live_card_clock_t *reading, uint64_t card);

void live_rdma_close(live_rdma_t *rdma);

#endif /* LIVE_RDMA_H */
