/*
 * RDMA for live rounds. See live_rdma.h.
 */

#define _GNU_SOURCE

#include "live_rdma.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "shmem/dblv_shmem.h"

#include <infiniband/verbs.h>
#include <rdma/rdma_cma.h>

#define QUEUE_DEPTH     256
#define SIGNAL_EVERY    32      /* one write in this many asks for a completion */
#define MAX_INLINE      128
#define SCRATCH_SIZE    64      /* where warm-up reads land; pull reads' slots follow */
#define SCRATCH_ALL     (SCRATCH_SIZE + LIVE_RDMA_PULL_SLOTS * LIVE_RDMA_PULL_SIZE)
#define PULL_ID         0x100   /* a pull read's work id, plus its slot */
#define MAX_READ_DEPTH  16      /* RDMA reads in flight, at most; cards cap it lower */
#define READ_ID         1       /* a read's work id; writes are 0 */
#define TIMED_ID        2       /* a timed write's */
#define RECV_ID         3       /* a receive, for the other side's timed writes */
#define RECV_DEPTH      64

static bool fail(live_rdma_t *rdma, const char *what)
{
    snprintf(rdma->error, sizeof(rdma->error), "%s: %s", what, errno ? strerror(errno) : "failed");
    return false;
}

/* The next event on the connection manager's channel, of the kind expected, within timeout_ms. */
static bool next_event(live_rdma_t *rdma, enum rdma_cm_event_type expected, unsigned timeout_ms,
                       struct rdma_cm_event **event_out)
{
    struct pollfd watch = { rdma->channel->fd, POLLIN, 0 };
    struct rdma_cm_event *event;

    if (poll(&watch, 1, (int)timeout_ms) <= 0) {
        snprintf(rdma->error, sizeof(rdma->error), "no %s in time", rdma_event_str(expected));
        return false;
    }
    if (rdma_get_cm_event(rdma->channel, &event) != 0)
        return fail(rdma, "rdma_get_cm_event");
    if (event->event != expected) {
        snprintf(rdma->error, sizeof(rdma->error), "got %s, not %s (status %d)",
                 rdma_event_str(event->event), rdma_event_str(expected), event->status);
        rdma_ack_cm_event(event);
        return false;
    }
    *event_out = event;
    return true;
}

/* A receive with no buffer: the other side's timed write consumes it, and its completion carries the card time. */
static bool post_receive(live_rdma_t *rdma)
{
    struct ibv_recv_wr work, *bad = NULL;

    memset(&work, 0, sizeof(work));
    work.wr_id = RECV_ID;
    if (ibv_post_recv(rdma->id ? rdma->id->qp : NULL, &work, &bad) != 0) {
        errno = errno ? errno : EIO;
        return fail(rdma, "ibv_post_recv");
    }
    return true;
}

/* The queue pair, its completion queue, and this side's memory registered for the other to write. */
static bool set_up(live_rdma_t *rdma, struct rdma_cm_id *id, void *memory, size_t size, int dmabuf_fd)
{
    struct ibv_qp_init_attr attr;

    rdma->pd = ibv_alloc_pd(id->verbs);
    if (!rdma->pd)
        return fail(rdma, "ibv_alloc_pd");
    if (rdma->card_times || rdma->stamps_only) {
        struct ibv_cq_init_attr_ex cq_attr;
        struct ibv_device_attr_ex device;

        memset(&device, 0, sizeof(device));
        if (ibv_query_device_ex(id->verbs, NULL, &device) != 0 || device.hca_core_clock == 0) {
            snprintf(rdma->error, sizeof(rdma->error), "the card gives no clock for time stamps");
            return false;
        }
        rdma->card_khz = device.hca_core_clock;
        memset(&cq_attr, 0, sizeof(cq_attr));
        cq_attr.cqe = QUEUE_DEPTH + RECV_DEPTH;
        cq_attr.wc_flags = IBV_WC_EX_WITH_COMPLETION_TIMESTAMP | IBV_WC_EX_WITH_IMM;
        rdma->cq_ex = ibv_create_cq_ex(id->verbs, &cq_attr);
        if (!rdma->cq_ex)
            return fail(rdma, "ibv_create_cq_ex (time stamps)");
        rdma->cq = ibv_cq_ex_to_cq(rdma->cq_ex);
    }
    else {
        rdma->cq = ibv_create_cq(id->verbs, QUEUE_DEPTH, NULL, NULL, 0);
        if (!rdma->cq)
            return fail(rdma, "ibv_create_cq");
    }
    memset(&attr, 0, sizeof(attr));
    attr.send_cq = rdma->cq;
    attr.recv_cq = rdma->cq;
    attr.qp_type = IBV_QPT_RC;
    attr.cap.max_send_wr = QUEUE_DEPTH;
    attr.cap.max_recv_wr = rdma->card_times ? RECV_DEPTH : 1;
    attr.cap.max_send_sge = 1;
    attr.cap.max_recv_sge = 1;
    attr.cap.max_inline_data = MAX_INLINE;
    if (rdma_create_qp(id, rdma->pd, &attr) != 0)
        return fail(rdma, "rdma_create_qp");
    if (attr.cap.max_inline_data < MAX_INLINE) {
        snprintf(rdma->error, sizeof(rdma->error), "the device sends only %u bytes inline", attr.cap.max_inline_data);
        return false;
    }
    if (dmabuf_fd >= 0) {
        /* Shared pages: the card reaches them by the dma-buf, not through bounce buffers. */
        rdma->mr = ibv_reg_dmabuf_mr(rdma->pd, 0, size, (uint64_t)(uintptr_t)memory, dmabuf_fd,
                                     IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ);
        if (!rdma->mr)
            return fail(rdma, "ibv_reg_dmabuf_mr (does the device take a dma-buf?)");
    }
    else {
        rdma->mr = ibv_reg_mr(rdma->pd, memory, size,
                              IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ);
        if (!rdma->mr)
            return fail(rdma, "ibv_reg_mr");
    }
    rdma->scratch = aligned_alloc(64, SCRATCH_ALL);
    if (!rdma->scratch)
        return fail(rdma, "out of memory");
    rdma->scratch_mr = ibv_reg_mr(rdma->pd, rdma->scratch, SCRATCH_ALL, IBV_ACCESS_LOCAL_WRITE);
    if (!rdma->scratch_mr)
        return fail(rdma, "ibv_reg_mr (scratch)");
    rdma->id = id;
    if (rdma->card_times)
        for (int i = 0; i < RECV_DEPTH; i++)
            if (!post_receive(rdma))
                return false;
    return true;
}

/* How many RDMA reads the card takes at once: as initiator, or as responder. */
static uint32_t card_read_depth(struct ibv_context *verbs, bool initiator)
{
    struct ibv_device_attr device;
    int depth;

    if (ibv_query_device(verbs, &device) != 0)
        return 1;
    depth = initiator ? device.max_qp_init_rd_atom : device.max_qp_rd_atom;
    return depth < 1 ? 1 : depth > MAX_READ_DEPTH ? MAX_READ_DEPTH : (uint32_t)depth;
}

static bool take_hello(live_rdma_t *rdma, const struct rdma_cm_event *event)
{
    if (event->param.conn.private_data_len < sizeof(live_rdma_hello_t)) {
        snprintf(rdma->error, sizeof(rdma->error), "no hello from the other side");
        return false;
    }
    memcpy(&rdma->peer, event->param.conn.private_data, sizeof(rdma->peer));
    if (rdma->peer.magic != LIVE_RDMA_MAGIC) {
        snprintf(rdma->error, sizeof(rdma->error), "the other side's hello is not one of ours");
        return false;
    }
    return true;
}

static bool address_of(live_rdma_t *rdma, const char *address, uint16_t port, struct sockaddr_in *where)
{
    memset(where, 0, sizeof(*where));
    where->sin_family = AF_INET;
    where->sin_port = htons(port);
    if (inet_pton(AF_INET, address, &where->sin_addr) != 1) {
        snprintf(rdma->error, sizeof(rdma->error), "%s is not an IPv4 address", address);
        return false;
    }
    return true;
}

/* The host: answer the Sentry's hello with this side's, accept, and wait for the connection. */
static bool reply_hello(live_rdma_t *rdma, struct rdma_cm_id *id, void *memory, size_t size, uint32_t rounds)
{
    struct rdma_cm_event *event;
    struct rdma_conn_param param;
    live_rdma_hello_t hello;

    memset(&hello, 0, sizeof(hello));
    hello.magic = LIVE_RDMA_MAGIC;
    hello.rounds = rounds;
    hello.address = (uint64_t)(uintptr_t)memory;
    hello.rkey = rdma->mr->rkey;
    hello.size = (uint32_t)size;
    hello.flags = rdma->peer.flags & (LIVE_RDMA_CARD_TIMES | LIVE_RDMA_PULL | LIVE_RDMA_PULL_TWO);
    hello.read_depth = card_read_depth(id->verbs, false);
    if (rdma->peer.read_depth >= 1 && hello.read_depth > rdma->peer.read_depth)
        hello.read_depth = rdma->peer.read_depth;
    memset(&param, 0, sizeof(param));
    param.private_data = &hello;
    param.private_data_len = sizeof(hello);
    param.responder_resources = (uint8_t)hello.read_depth;
    param.initiator_depth = 1;
    param.rnr_retry_count = 7;
    if (rdma_accept(id, &param) != 0)
        return fail(rdma, "rdma_accept");
    if (!next_event(rdma, RDMA_CM_EVENT_ESTABLISHED, 5000, &event))
        return false;
    rdma_ack_cm_event(event);
    return true;
}

bool live_rdma_accept_next(live_rdma_t *first, live_rdma_t *next, unsigned wait_seconds,
                           void *memory, size_t size, int dmabuf_fd)
{
    struct rdma_cm_event *event;
    struct rdma_cm_id *id;

    memset(next, 0, sizeof(*next));
    errno = 0;
    next->channel = first->channel;
    next->borrowed_channel = true;
    if (!next_event(next, RDMA_CM_EVENT_CONNECT_REQUEST, wait_seconds * 1000u, &event))
        return false;
    id = event->id;
    if (!take_hello(next, event)) {
        rdma_ack_cm_event(event);
        rdma_reject(id, NULL, 0);
        return false;
    }
    rdma_ack_cm_event(event);
    if (!(next->peer.flags & LIVE_RDMA_PULL) || next->peer.rounds != first->peer.rounds) {
        snprintf(next->error, sizeof(next->error), "the second connection is not a pull connection of the same run");
        rdma_reject(id, NULL, 0);
        return false;
    }
    if (!set_up(next, id, memory, size, dmabuf_fd) || !reply_hello(next, id, memory, size, first->peer.rounds))
        return false;
    printf("live: the Sentry's second connection, for more reads in flight\n");
    return true;
}

bool live_rdma_accept(live_rdma_t *rdma, const char *address, uint16_t port, unsigned wait_seconds,
                      void *memory, size_t size, int dmabuf_fd)
{
    struct sockaddr_in where;
    struct rdma_cm_event *event;
    struct rdma_cm_id *id;

    memset(rdma, 0, sizeof(*rdma));
    errno = 0;
    if (!address_of(rdma, address, port, &where))
        return false;
    rdma->channel = rdma_create_event_channel();
    if (!rdma->channel || rdma_create_id(rdma->channel, &rdma->listener, NULL, RDMA_PS_TCP) != 0 ||
        rdma_bind_addr(rdma->listener, (struct sockaddr *)&where) != 0 || rdma_listen(rdma->listener, 1) != 0)
        return fail(rdma, "cannot listen for RDMA there (is an RDMA device set up on that address?)");

    printf("live: waiting for the Sentry on %s port %u (RDMA)\n", address, port);
    fflush(stdout);
    if (!next_event(rdma, RDMA_CM_EVENT_CONNECT_REQUEST, wait_seconds * 1000u, &event))
        return false;
    id = event->id;
    if (!take_hello(rdma, event)) {
        rdma_ack_cm_event(event);
        rdma_reject(id, NULL, 0);
        return false;
    }
    rdma_ack_cm_event(event);
    rdma->card_times = (rdma->peer.flags & LIVE_RDMA_CARD_TIMES) != 0;
    if (rdma->peer.rounds == 0 || !set_up(rdma, id, memory, size, dmabuf_fd))
        return false;

    if (!reply_hello(rdma, id, memory, size, rdma->peer.rounds))
        return false;
    printf("live: a Sentry connected over RDMA and asks for %u rounds%s%s\n", rdma->peer.rounds,
           rdma->card_times ? ", with card time stamps" : "",
           (rdma->peer.flags & LIVE_RDMA_PULL) ? "; it pulls, so this side sends nothing" : "");
    return true;
}

bool live_rdma_connect(live_rdma_t *rdma, const char *address, uint16_t port, unsigned timeout_ms,
                       void *memory, size_t size, uint32_t rounds, int dmabuf_fd, uint32_t flags)
{
    struct sockaddr_in where;
    struct rdma_cm_event *event;
    struct rdma_conn_param param;
    live_rdma_hello_t hello;
    struct rdma_cm_id *id;

    memset(rdma, 0, sizeof(*rdma));
    errno = 0;
    if (!address_of(rdma, address, port, &where))
        return false;
    rdma->channel = rdma_create_event_channel();
    if (!rdma->channel || rdma_create_id(rdma->channel, &id, NULL, RDMA_PS_TCP) != 0)
        return fail(rdma, "rdma_create_id");
    if (rdma_resolve_addr(id, NULL, (struct sockaddr *)&where, (int)timeout_ms) != 0)
        return fail(rdma, "rdma_resolve_addr");
    if (!next_event(rdma, RDMA_CM_EVENT_ADDR_RESOLVED, timeout_ms, &event))
        return false;
    rdma_ack_cm_event(event);
    if (rdma_resolve_route(id, (int)timeout_ms) != 0)
        return fail(rdma, "rdma_resolve_route");
    if (!next_event(rdma, RDMA_CM_EVENT_ROUTE_RESOLVED, timeout_ms, &event))
        return false;
    rdma_ack_cm_event(event);
    rdma->card_times = (flags & LIVE_RDMA_CARD_TIMES) != 0;
    rdma->stamps_only = (flags & LIVE_RDMA_SENTRY_STAMPS) != 0 && !rdma->card_times;
    flags &= ~LIVE_RDMA_SENTRY_STAMPS;
    if (!set_up(rdma, id, memory, size, dmabuf_fd))
        return false;

    memset(&hello, 0, sizeof(hello));
    hello.magic = LIVE_RDMA_MAGIC;
    hello.rounds = rounds;
    hello.address = (uint64_t)(uintptr_t)memory;
    hello.rkey = rdma->mr->rkey;
    hello.size = (uint32_t)size;
    hello.flags = flags;
    hello.read_depth = card_read_depth(id->verbs, true);
    memset(&param, 0, sizeof(param));
    param.private_data = &hello;
    param.private_data_len = sizeof(hello);
    param.responder_resources = 1;
    param.initiator_depth = (uint8_t)hello.read_depth;
    param.retry_count = 7;
    param.rnr_retry_count = 7;
    if (rdma_connect(id, &param) != 0)
        return fail(rdma, "rdma_connect");
    if (!next_event(rdma, RDMA_CM_EVENT_ESTABLISHED, timeout_ms, &event))
        return false;
    if (!take_hello(rdma, event)) {
        rdma_ack_cm_event(event);
        return false;
    }
    rdma_ack_cm_event(event);
    if (rdma->peer.rounds != rounds) {
        snprintf(rdma->error, sizeof(rdma->error), "the host agreed %u rounds, not %u", rdma->peer.rounds, rounds);
        return false;
    }
    if ((rdma->peer.flags & LIVE_RDMA_CARD_TIMES) != (flags & LIVE_RDMA_CARD_TIMES)) {
        snprintf(rdma->error, sizeof(rdma->error), "the host does not take card time stamps: an older runner?");
        return false;
    }
    if ((rdma->peer.flags & (LIVE_RDMA_PULL | LIVE_RDMA_PULL_TWO)) != (flags & (LIVE_RDMA_PULL | LIVE_RDMA_PULL_TWO))) {
        snprintf(rdma->error, sizeof(rdma->error), "the host does not take pull mode: an older runner?");
        return false;
    }
    rdma->read_depth = hello.read_depth;
    if (rdma->peer.read_depth < rdma->read_depth)
        rdma->read_depth = rdma->peer.read_depth >= 1 ? rdma->peer.read_depth : 1;
    return true;
}

/* With card times: take completions through the extended queue, recording their card times. */
static bool reap_timed(live_rdma_t *rdma, bool must_wait)
{
    struct ibv_poll_cq_attr attr;

    for (;;) {
        unsigned receives = 0;
        int status;

        memset(&attr, 0, sizeof(attr));
        status = ibv_start_poll(rdma->cq_ex, &attr);
        if (status == ENOENT) {
            if (!must_wait)
                return true;
            continue;
        }
        if (status != 0) {
            snprintf(rdma->error, sizeof(rdma->error), "ibv_start_poll failed");
            return false;
        }
        do {
            const uint64_t id = rdma->cq_ex->wr_id;

            if (rdma->cq_ex->status != IBV_WC_SUCCESS) {
                snprintf(rdma->error, sizeof(rdma->error), "a work request failed: %s",
                         ibv_wc_status_str(rdma->cq_ex->status));
                ibv_end_poll(rdma->cq_ex);
                return false;
            }
            if (id == RECV_ID) {
                rdma->arrival_card = ibv_wc_read_completion_ts(rdma->cq_ex);
                rdma->arrival_round = ntohl(ibv_wc_read_imm_data(rdma->cq_ex));
                receives++;
            }
            else {
                rdma->posted = 0;
                if (id == READ_ID)
                    rdma->read_done = true;
                else
                    must_wait = false;
                if (id == TIMED_ID) {
                    rdma->ack_card = ibv_wc_read_completion_ts(rdma->cq_ex);
                    rdma->acks++;
                }
            }
            status = ibv_next_poll(rdma->cq_ex);
        } while (status == 0);
        ibv_end_poll(rdma->cq_ex);
        while (receives-- > 0)
            if (!post_receive(rdma))
                return false;
        if (!must_wait)
            return true;
    }
}

/* Take completions as they come; wait only when the queue is nearly full. */
static bool reap(live_rdma_t *rdma, bool must_wait)
{
    struct ibv_wc completion;

    if (rdma->cq_ex)
        return reap_timed(rdma, must_wait);

    for (;;) {
        int got = ibv_poll_cq(rdma->cq, 1, &completion);

        if (got < 0) {
            snprintf(rdma->error, sizeof(rdma->error), "ibv_poll_cq failed");
            return false;
        }
        if (got == 1) {
            if (completion.status != IBV_WC_SUCCESS) {
                snprintf(rdma->error, sizeof(rdma->error), "a write failed: %s",
                         ibv_wc_status_str(completion.status));
                return false;
            }
            rdma->posted = 0;
            if (completion.wr_id != READ_ID)
                must_wait = false;
            else
                rdma->read_done = true;
            continue;
        }
        if (!must_wait)
            return true;
    }
}

bool live_rdma_write(live_rdma_t *rdma, uint64_t offset, const void *data, uint32_t size)
{
    struct ibv_send_wr work, *bad = NULL;
    struct ibv_sge piece;

    if (size > MAX_INLINE || offset + size > rdma->peer.size) {
        snprintf(rdma->error, sizeof(rdma->error), "a write of %u bytes at %llu does not fit", size,
                 (unsigned long long)offset);
        return false;
    }
    if (!reap(rdma, rdma->posted >= QUEUE_DEPTH - 2 * SIGNAL_EVERY))
        return false;

    piece.addr = (uint64_t)(uintptr_t)data;
    piece.length = size;
    piece.lkey = 0;             /* inline: the data is copied as the write is posted */
    memset(&work, 0, sizeof(work));
    work.opcode = IBV_WR_RDMA_WRITE;
    work.sg_list = &piece;
    work.num_sge = 1;
    work.send_flags = IBV_SEND_INLINE | ((rdma->count % SIGNAL_EVERY) == SIGNAL_EVERY - 1 ? IBV_SEND_SIGNALED : 0);
    work.wr.rdma.remote_addr = rdma->peer.address + offset;
    work.wr.rdma.rkey = rdma->peer.rkey;
    if (ibv_post_send(rdma->id->qp, &work, &bad) != 0) {
        errno = errno ? errno : EIO;
        return fail(rdma, "ibv_post_send");
    }
    rdma->posted++;
    rdma->count++;
    return true;
}

bool live_rdma_write_marked(live_rdma_t *rdma, uint64_t offset, const void *data, uint32_t size)
{
    struct ibv_send_wr work, *bad = NULL;
    struct ibv_sge piece;

    if (!rdma->cq_ex || size > MAX_INLINE || offset + size > rdma->peer.size) {
        snprintf(rdma->error, sizeof(rdma->error), "a marked write of %u bytes at %llu does not fit, or no stamps",
                 size, (unsigned long long)offset);
        return false;
    }
    piece.addr = (uint64_t)(uintptr_t)data;
    piece.length = size;
    piece.lkey = 0;
    memset(&work, 0, sizeof(work));
    work.wr_id = TIMED_ID;
    work.opcode = IBV_WR_RDMA_WRITE;
    work.sg_list = &piece;
    work.num_sge = 1;
    work.send_flags = IBV_SEND_INLINE | IBV_SEND_SIGNALED;
    work.wr.rdma.remote_addr = rdma->peer.address + offset;
    work.wr.rdma.rkey = rdma->peer.rkey;
    if (ibv_post_send(rdma->id->qp, &work, &bad) != 0) {
        errno = errno ? errno : EIO;
        return fail(rdma, "ibv_post_send (marked)");
    }
    rdma->posted++;
    return true;
}

bool live_rdma_write_timed(live_rdma_t *rdma, uint64_t offset, const void *data, uint32_t size, uint32_t round)
{
    struct ibv_send_wr work, *bad = NULL;
    struct ibv_sge piece;

    if (!rdma->card_times || size > MAX_INLINE || offset + size > rdma->peer.size) {
        snprintf(rdma->error, sizeof(rdma->error), "a timed write of %u bytes at %llu: no card times, or does not fit",
                 size, (unsigned long long)offset);
        return false;
    }
    if (!reap(rdma, rdma->posted >= QUEUE_DEPTH - 2 * SIGNAL_EVERY))
        return false;
    piece.addr = (uint64_t)(uintptr_t)data;
    piece.length = size;
    piece.lkey = 0;
    memset(&work, 0, sizeof(work));
    work.wr_id = TIMED_ID;
    work.opcode = IBV_WR_RDMA_WRITE_WITH_IMM;
    work.imm_data = htonl(round);
    work.sg_list = &piece;
    work.num_sge = 1;
    work.send_flags = IBV_SEND_INLINE | IBV_SEND_SIGNALED;
    work.wr.rdma.remote_addr = rdma->peer.address + offset;
    work.wr.rdma.rkey = rdma->peer.rkey;
    if (ibv_post_send(rdma->id->qp, &work, &bad) != 0) {
        errno = errno ? errno : EIO;
        return fail(rdma, "ibv_post_send (timed)");
    }
    rdma->posted++;
    rdma->count++;
    return true;
}

bool live_rdma_poll(live_rdma_t *rdma)
{
    return reap(rdma, false);
}

static uint64_t cpu_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC_RAW, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

bool live_rdma_card_clock(live_rdma_t *rdma, live_card_clock_t *reading)
{
    struct ibv_values_ex values;
    uint64_t before, after;

    memset(&values, 0, sizeof(values));
    values.comp_mask = IBV_VALUES_MASK_RAW_CLOCK;
    before = cpu_ns();
    if (ibv_query_rt_values_ex(rdma->id->verbs, &values) != 0 || !(values.comp_mask & IBV_VALUES_MASK_RAW_CLOCK)) {
        snprintf(rdma->error, sizeof(rdma->error), "cannot read the card's clock");
        return false;
    }
    after = cpu_ns();
    /* The card's raw clock, in the form its completions are stamped in. */
    reading->card = (uint64_t)values.raw_clock.tv_sec * 1000000000ull + (uint64_t)values.raw_clock.tv_nsec;
    reading->cpu_ns = before + (after - before) / 2;
    reading->spread_ns = after - before;
    return true;
}

uint64_t live_rdma_card_to_cpu(const live_rdma_t *rdma, const live_card_clock_t *reading, uint64_t card)
{
    const int64_t ticks = (int64_t)(card - reading->card);

    return reading->cpu_ns + (uint64_t)(ticks * 1000000 / (int64_t)rdma->card_khz);
}

bool live_rdma_read_wait(live_rdma_t *rdma, uint64_t offset, uint32_t size)
{
    struct ibv_send_wr work, *bad = NULL;
    struct ibv_sge piece;

    if (size > SCRATCH_SIZE || offset + size > rdma->peer.size) {
        snprintf(rdma->error, sizeof(rdma->error), "a read of %u bytes at %llu does not fit", size,
                 (unsigned long long)offset);
        return false;
    }
    if (!reap(rdma, rdma->posted >= QUEUE_DEPTH - 2 * SIGNAL_EVERY))
        return false;
    piece.addr = (uint64_t)(uintptr_t)rdma->scratch;
    piece.length = size;
    piece.lkey = rdma->scratch_mr->lkey;
    memset(&work, 0, sizeof(work));
    work.wr_id = READ_ID;
    work.opcode = IBV_WR_RDMA_READ;
    work.sg_list = &piece;
    work.num_sge = 1;
    work.send_flags = IBV_SEND_SIGNALED;
    work.wr.rdma.remote_addr = rdma->peer.address + offset;
    work.wr.rdma.rkey = rdma->peer.rkey;
    rdma->read_done = false;
    if (ibv_post_send(rdma->id->qp, &work, &bad) != 0) {
        errno = errno ? errno : EIO;
        return fail(rdma, "ibv_post_send (read)");
    }
    rdma->posted++;
    while (!rdma->read_done)
        if (!reap(rdma, false))
            return false;
    return true;
}

bool live_rdma_pull_post(live_rdma_t *rdma, uint64_t offset, uint32_t size, unsigned slot)
{
    struct ibv_send_wr work, *bad = NULL;
    struct ibv_sge piece;

    if (rdma->card_times || slot >= LIVE_RDMA_PULL_SLOTS || size > LIVE_RDMA_PULL_SIZE || offset + size > rdma->peer.size) {
        snprintf(rdma->error, sizeof(rdma->error), "a pull read of %u bytes at %llu into slot %u does not fit", size,
                 (unsigned long long)offset, slot);
        return false;
    }
    piece.addr = (uint64_t)(uintptr_t)live_rdma_pull_data(rdma, slot);
    piece.length = size;
    piece.lkey = rdma->scratch_mr->lkey;
    memset(&work, 0, sizeof(work));
    work.wr_id = PULL_ID + slot;
    work.opcode = IBV_WR_RDMA_READ;
    work.sg_list = &piece;
    work.num_sge = 1;
    work.send_flags = IBV_SEND_SIGNALED;
    work.wr.rdma.remote_addr = rdma->peer.address + offset;
    work.wr.rdma.rkey = rdma->peer.rkey;
    if (ibv_post_send(rdma->id->qp, &work, &bad) != 0) {
        errno = errno ? errno : EIO;
        return fail(rdma, "ibv_post_send (pull read)");
    }
    rdma->posted++;
    return true;
}

int live_rdma_pull_poll(live_rdma_t *rdma, unsigned *slot)
{
    struct ibv_wc completion;

    while (rdma->cq_ex) {
        /* With the Sentry's stamps: one completion at a time, through the extended queue. */
        struct ibv_poll_cq_attr attr;
        uint64_t id, when;
        int status;

        memset(&attr, 0, sizeof(attr));
        status = ibv_start_poll(rdma->cq_ex, &attr);
        if (status == ENOENT)
            return 0;
        if (status != 0) {
            snprintf(rdma->error, sizeof(rdma->error), "ibv_start_poll failed");
            return -1;
        }
        id = rdma->cq_ex->wr_id;
        if (rdma->cq_ex->status != IBV_WC_SUCCESS) {
            snprintf(rdma->error, sizeof(rdma->error), "a %s failed: %s", id >= PULL_ID ? "pull read" : "write",
                     ibv_wc_status_str(rdma->cq_ex->status));
            ibv_end_poll(rdma->cq_ex);
            return -1;
        }
        when = ibv_wc_read_completion_ts(rdma->cq_ex);
        ibv_end_poll(rdma->cq_ex);
        rdma->posted = 0;
        if (id >= PULL_ID) {
            rdma->pull_card = when;
            *slot = (unsigned)(id - PULL_ID);
            return 1;
        }
        if (id == TIMED_ID) {
            rdma->ack_card = when;
            rdma->acks++;
        }
        else if (id == READ_ID) {
            rdma->read_done = true;
        }
    }

    for (;;) {
        int got = ibv_poll_cq(rdma->cq, 1, &completion);

        if (got < 0) {
            snprintf(rdma->error, sizeof(rdma->error), "ibv_poll_cq failed");
            return -1;
        }
        if (got == 0)
            return 0;
        if (completion.status != IBV_WC_SUCCESS) {
            snprintf(rdma->error, sizeof(rdma->error), "a %s failed: %s",
                     completion.wr_id >= PULL_ID ? "pull read" : "write", ibv_wc_status_str(completion.status));
            return -1;
        }
        rdma->posted = 0;       /* a signaled completion: everything posted before it is done too */
        if (completion.wr_id >= PULL_ID) {
            *slot = (unsigned)(completion.wr_id - PULL_ID);
            return 1;
        }
        if (completion.wr_id == READ_ID)
            rdma->read_done = true;
    }
}

const void *live_rdma_pull_data(const live_rdma_t *rdma, unsigned slot)
{
    return (const uint8_t *)rdma->scratch + SCRATCH_SIZE + (size_t)slot * LIVE_RDMA_PULL_SIZE;
}

bool live_shared_alloc(live_shared_t *shared, size_t size, char *error, size_t error_size)
{
    struct dblv_shmem_alloc request;
    int device;
    void *memory;

    memset(shared, 0, sizeof(*shared));
    shared->fd = -1;
    device = open(DBLV_SHMEM_DEVICE, O_RDWR | O_CLOEXEC);
    if (device < 0) {
        snprintf(error, error_size, "cannot open %s (%s): load shmem/dblv_shmem.ko, as root",
                 DBLV_SHMEM_DEVICE, strerror(errno));
        return false;
    }
    memset(&request, 0, sizeof(request));
    request.size = size;
    if (ioctl(device, DBLV_SHMEM_IOCTL_ALLOC, &request) != 0) {
        snprintf(error, error_size, "dblv_shmem would not give %zu bytes: %s", size, strerror(errno));
        close(device);
        return false;
    }
    close(device);
    memory = mmap(NULL, request.size, PROT_READ | PROT_WRITE, MAP_SHARED, request.fd, 0);
    if (memory == MAP_FAILED) {
        snprintf(error, error_size, "cannot map the shared pages: %s", strerror(errno));
        close(request.fd);
        return false;
    }
    shared->memory = memory;
    shared->size = request.size;
    shared->fd = request.fd;
    shared->shared = (request.flags & DBLV_SHMEM_SHARED) != 0;
    return true;
}

void live_shared_free(live_shared_t *shared)
{
    if (shared->memory)
        munmap(shared->memory, shared->size);
    if (shared->fd >= 0)
        close(shared->fd);
    memset(shared, 0, sizeof(*shared));
    shared->fd = -1;
}

void live_rdma_close(live_rdma_t *rdma)
{
    if (rdma->id) {
        rdma_disconnect(rdma->id);
        if (rdma->id->qp)
            rdma_destroy_qp(rdma->id);
    }
    if (rdma->mr)
        ibv_dereg_mr(rdma->mr);
    if (rdma->scratch_mr)
        ibv_dereg_mr(rdma->scratch_mr);
    free(rdma->scratch);
    if (rdma->cq)
        ibv_destroy_cq(rdma->cq);     /* also the extended queue, when there is one */
    if (rdma->pd)
        ibv_dealloc_pd(rdma->pd);
    if (rdma->id)
        rdma_destroy_id(rdma->id);
    if (rdma->listener)
        rdma_destroy_id(rdma->listener);
    if (rdma->channel && !rdma->borrowed_channel)
        rdma_destroy_event_channel(rdma->channel);
    memset(rdma, 0, sizeof(*rdma));
}
