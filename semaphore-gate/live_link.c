/*
 * The runner's link for live rounds. See live_link.h.
 */

#define _GNU_SOURCE

#include "live_link.h"
#include "live_hwstamp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <stddef.h>
#include <stdlib.h>

#ifdef WITH_RDMA
#include "live_rdma.h"
#endif

_Static_assert(sizeof(UVM_TEST_DBLV_GATE_MAILBOX) == UVM_TEST_DBLV_GATE_MAILBOX_SIZE,
               "UVM_TEST_DBLV_GATE_MAILBOX has an unexpected size");

uint64_t live_now_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC_RAW, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

/* Read a 32-bit word of the mailbox that the test writes. */
static uint32_t box_read(const volatile uint32_t *word)
{
    uint32_t value = *word;

    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return value;
}

static bool send_message(live_link_t *link, const live_message_t *message)
{
    return sendto(link->socket, message, sizeof(*message), 0, (const struct sockaddr *)&link->peer,
                  link->peer_size) == (ssize_t)sizeof(*message);
}

/*
 * The next message of a type and round from the Sentry, within the time
 * allowed. Others (stale ones, or from elsewhere) are dropped.
 */
static bool receive_message(live_link_t *link, uint32_t type, uint32_t seq, live_message_t *message, uint64_t *t_rx,
                            uint64_t *port_rx)
{
    const uint64_t deadline = live_now_ns() + (uint64_t)link->timeout_ms * 1000000ull;

    for (;;) {
        struct sockaddr_storage from;
        socklen_t from_size = sizeof(from);
        uint64_t stamp = 0;
        ssize_t got = link->hw_stamps
                          ? live_hwstamp_recv(link->socket, message, sizeof(*message), link->busy_poll ? MSG_DONTWAIT : 0,
                                              (struct sockaddr *)&from, &from_size, &stamp)
                          : recvfrom(link->socket, message, sizeof(*message), link->busy_poll ? MSG_DONTWAIT : 0,
                                     (struct sockaddr *)&from, &from_size);
        uint64_t now = live_now_ns();

        if (got == (ssize_t)sizeof(*message) && message->magic == LIVE_MAGIC && message->type == type &&
            message->seq == seq && from_size == link->peer_size && memcmp(&from, &link->peer, from_size) == 0) {
            *t_rx = now;
            *port_rx = stamp;
            return true;
        }
        if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            snprintf(link->error, sizeof(link->error), "receive failed: %s", strerror(errno));
            return false;
        }
        if (now > deadline || link->stop)
            return false;
    }
}

bool live_link_open(live_link_t *link, const char *address, uint16_t port, unsigned wait_seconds)
{
    struct sockaddr_in where;
    struct timeval tick = { 0, 100000 };    /* blocking receives wake every 0.1 s to check the time */
    const uint64_t deadline = live_now_ns() + (uint64_t)wait_seconds * 1000000000ull;
    live_message_t hello;

    link->error[0] = '\0';
    link->socket = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    memset(&where, 0, sizeof(where));
    where.sin_family = AF_INET;
    where.sin_port = htons(port);
    if (link->socket < 0 || inet_pton(AF_INET, address, &where.sin_addr) != 1 ||
        bind(link->socket, (struct sockaddr *)&where, sizeof(where)) != 0) {
        snprintf(link->error, sizeof(link->error), "cannot listen on %s port %u: %s", address, port, strerror(errno));
        return false;
    }
    if (link->hw_stamps && !live_hwstamp_enable(link->socket, link->hw_stamps, link->error, sizeof(link->error)))
        return false;
    setsockopt(link->socket, SOL_SOCKET, SO_RCVTIMEO, &tick, sizeof(tick));

    printf("live: waiting for the Sentry on %s port %u (UDP)\n", address, port);
    fflush(stdout);

    /* The first good HELLO, from anyone, sets the peer. */
    for (;;) {
        socklen_t size = sizeof(link->peer);
        ssize_t got = recvfrom(link->socket, &hello, sizeof(hello), 0, (struct sockaddr *)&link->peer, &size);

        if (got == (ssize_t)sizeof(hello) && hello.magic == LIVE_MAGIC && hello.type == LIVE_HELLO &&
            hello.value >= 1 && hello.value <= UVM_TEST_DBLV_GATE_MAX_ROUNDS) {
            link->peer_size = size;
            break;
        }
        if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            snprintf(link->error, sizeof(link->error), "receive failed: %s", strerror(errno));
            return false;
        }
        if (live_now_ns() > deadline) {
            snprintf(link->error, sizeof(link->error), "no HELLO from a Sentry in %u s", wait_seconds);
            return false;
        }
    }
    link->rounds = hello.value;
    if (!send_message(link, &hello)) {
        snprintf(link->error, sizeof(link->error), "cannot answer the Sentry: %s", strerror(errno));
        return false;
    }
    printf("live: a Sentry says hello and asks for %u rounds%s\n", link->rounds,
           link->hw_stamps ? "; hardware port stamps on" : "");
    return true;
}

#ifdef WITH_RDMA
bool live_link_open_rdma(live_link_t *link, const char *address, uint16_t port, unsigned wait_seconds,
                         int dmabuf_fd)
{
    live_rdma_t *rdma = calloc(1, sizeof(*rdma));

    link->error[0] = '\0';
    if (!rdma || !link->box) {
        snprintf(link->error, sizeof(link->error), "out of memory, or no mailbox");
        free(rdma);
        return false;
    }
    if (!live_rdma_accept(rdma, address, port, wait_seconds, (void *)link->box, sizeof(*link->box), dmabuf_fd)) {
        snprintf(link->error, sizeof(link->error), "%.150s", rdma->error);
        live_rdma_close(rdma);
        free(rdma);
        return false;
    }
    if (rdma->peer.size < sizeof(live_rdma_area_t) || rdma->peer.rounds > UVM_TEST_DBLV_GATE_MAX_ROUNDS) {
        snprintf(link->error, sizeof(link->error), "the Sentry's area is too small, or it asks for too many rounds");
        live_rdma_close(rdma);
        free(rdma);
        return false;
    }
    link->rounds = rdma->peer.rounds;
    link->rdma = rdma;
    if ((rdma->peer.flags & LIVE_RDMA_PULL) && (rdma->peer.flags & LIVE_RDMA_PULL_TWO)) {
        live_rdma_t *second = calloc(1, sizeof(*second));

        if (!second || !live_rdma_accept_next(rdma, second, 10, (void *)link->box, sizeof(*link->box), dmabuf_fd)) {
            snprintf(link->error, sizeof(link->error), "%.150s", second ? second->error : "out of memory");
            if (second)
                live_rdma_close(second);
            free(second);
            live_link_close_rdma(link);
            return false;
        }
        link->rdma2 = second;
    }
    return true;
}

void live_link_close_rdma(live_link_t *link)
{
    if (link->rdma2) {
        live_rdma_close(link->rdma2);
        free(link->rdma2);
        link->rdma2 = NULL;
    }
    if (link->rdma) {
        live_rdma_close(link->rdma);
        free(link->rdma);
        link->rdma = NULL;
    }
}

/*
 * Pull mode: the Sentry reads the mailbox itself, so this side sends
 * nothing. Wait for the test to finish, and count the rounds it answered.
 */
static void serve_pull(live_link_t *link)
{
    volatile UVM_TEST_DBLV_GATE_MAILBOX *box = link->box;

    while (!link->stop) {
        link->served = box_read(&box->answer_seq);
        usleep(1000);
    }
    link->served = box_read(&box->answer_seq);
}

/* Over RDMA: each ready and each answer goes straight into the Sentry's area, its round number last. */
static void serve_rdma(live_link_t *link)
{
    live_rdma_t *rdma = link->rdma;
    volatile UVM_TEST_DBLV_GATE_MAILBOX *box = link->box;
    live_rdma_area_t out;
    live_card_clock_t clock_reading;
    uint64_t last_arrival = 0;
    uint32_t k;

    memset(&out, 0, sizeof(out));
    memset(&clock_reading, 0, sizeof(clock_reading));
    for (k = 1; k <= link->rounds && !link->stop; k++) {
        uint64_t deadline = live_now_ns() + (uint64_t)link->timeout_ms * 1000000ull;

        while (box_read(&box->ready_seq) != k) {
            if (link->stop || live_now_ns() > deadline) {
                snprintf(link->error, sizeof(link->error), "round %u was never posted", k);
                return;
            }
        }
        memcpy(out.ready_iv, (const void *)box->ready_iv, sizeof(out.ready_iv));
        out.t_ready = box->t_ready_ns;
        out.ready_seq = k;
        out.ready_card_ns = 0;
        if (rdma->card_times && k > 1) {
            /* The last answer's acknowledgement, on this card's clock: nonce in to answer acknowledged. */
            while (rdma->acks < k - 1) {
                if (!live_rdma_poll(rdma) || link->stop || live_now_ns() > deadline) {
                    snprintf(link->error, sizeof(link->error), "round %u: the card logged no acknowledgement", k - 1);
                    return;
                }
            }
            out.ready_card_ns = (uint32_t)((rdma->ack_card - last_arrival) * 1000000ull / rdma->card_khz);
        }
        /* One write: the ready, its round number last. */
        if (!live_rdma_write(rdma, offsetof(live_rdma_area_t, ready_iv), out.ready_iv,
                             offsetof(live_rdma_area_t, ready_seq) + sizeof(out.ready_seq) -
                             offsetof(live_rdma_area_t, ready_iv))) {
            snprintf(link->error, sizeof(link->error), "round %u: %.120s", k, rdma->error);
            return;
        }
        /* With card times: read the card's clock now, to map its receipt of the nonce onto ours. */
        if (rdma->card_times && !live_rdma_card_clock(rdma, &clock_reading)) {
            snprintf(link->error, sizeof(link->error), "round %u: %.120s", k, rdma->error);
            return;
        }

        /* The Sentry writes the nonce straight into the mailbox; the test is already watching for it. */
        deadline = live_now_ns() + (uint64_t)link->timeout_ms * 1000000ull;
        while (box_read(&box->answer_seq) != k) {
            if (rdma->card_times && !live_rdma_poll(rdma)) {
                snprintf(link->error, sizeof(link->error), "round %u: %.120s", k, rdma->error);
                return;
            }
            if (link->stop || live_now_ns() > deadline) {
                snprintf(link->error, sizeof(link->error), "no answer for round %u", k);
                return;
            }
        }
        if (rdma->card_times) {
            while (rdma->arrival_round != k) {
                if (!live_rdma_poll(rdma) || live_now_ns() > deadline) {
                    snprintf(link->error, sizeof(link->error), "round %u: the card logged no nonce", k);
                    return;
                }
            }
        }
        memcpy(out.answer_iv, (const void *)box->up.iv, sizeof(out.answer_iv));
        memcpy(out.answer_cipher, (const void *)box->up.cipher, sizeof(out.answer_cipher));
        memcpy(out.answer_tag, (const void *)box->up.tag, sizeof(out.answer_tag));
        out.answer_flags = box->answer_flags;
        out.stamps[LIVE_T_READY] = out.t_ready;
        out.stamps[LIVE_T_RX] = rdma->card_times ? live_rdma_card_to_cpu(rdma, &clock_reading, rdma->arrival_card) : 0;
        last_arrival = rdma->arrival_card;
        out.stamps[LIVE_T_SEEN] = box->t_seen_ns;
        out.stamps[LIVE_T_RING] = box->t_ring_ns;
        out.stamps[LIVE_T_ANSWER] = box->t_answer_ns;
        out.stamps[LIVE_T_TX] = live_now_ns();
        out.answer_seq = k;
        /* One write: the answer and its stamps, its round number last. Timed, with card times. */
        if (!(rdma->card_times
                  ? live_rdma_write_timed(rdma, offsetof(live_rdma_area_t, answer_iv), out.answer_iv,
                                          offsetof(live_rdma_area_t, answer_seq) + sizeof(out.answer_seq) -
                                          offsetof(live_rdma_area_t, answer_iv), k)
                  : live_rdma_write(rdma, offsetof(live_rdma_area_t, answer_iv), out.answer_iv,
                                    offsetof(live_rdma_area_t, answer_seq) + sizeof(out.answer_seq) -
                                    offsetof(live_rdma_area_t, answer_iv)))) {
            snprintf(link->error, sizeof(link->error), "round %u: %.120s", k, rdma->error);
            return;
        }
        link->served = k;
    }
}
#endif

void *live_link_serve(void *argument)
{
    live_link_t *link = argument;
    volatile UVM_TEST_DBLV_GATE_MAILBOX *box = link->box;
    live_message_t message;
    uint32_t k, port_ns = 0;

    if (link->cpu >= 0) {
        cpu_set_t set;

        CPU_ZERO(&set);
        CPU_SET(link->cpu, &set);
        pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
    }

#ifdef WITH_RDMA
    if (link->rdma) {
        if (((live_rdma_t *)link->rdma)->peer.flags & LIVE_RDMA_PULL)
            serve_pull(link);
        else
            serve_rdma(link);
        return NULL;
    }
#endif

    for (k = 1; k <= link->rounds && !link->stop; k++) {
        uint64_t deadline = live_now_ns() + (uint64_t)link->timeout_ms * 1000000ull;
        uint64_t t_rx = 0, t_ready, port_rx = 0, port_tx = 0;
        uint64_t stamps[3];

        /* The test posts round k. Its IV and time are read at once: the next round overwrites them. */
        while (box_read(&box->ready_seq) != k) {
            if (link->stop || live_now_ns() > deadline) {
                snprintf(link->error, sizeof(link->error), "round %u was never posted", k);
                goto out;
            }
        }
        memset(&message, 0, sizeof(message));
        message.magic = LIVE_MAGIC;
        message.type = LIVE_READY;
        message.seq = k;
        message.port_ns = port_ns;          /* the last round's, from the card's port stamps; 0 if none */
        memcpy(message.iv, (const void *)box->ready_iv, sizeof(message.iv));
        t_ready = box->t_ready_ns;
        if (!send_message(link, &message)) {
            snprintf(link->error, sizeof(link->error), "cannot send READY %u: %s", k, strerror(errno));
            goto out;
        }

        /* The Sentry's nonce, into the mailbox: the nonce first, then the round number. */
        if (!receive_message(link, LIVE_NONCE, k, &message, &t_rx, &port_rx)) {
            if (!link->error[0])
                snprintf(link->error, sizeof(link->error), "no nonce for round %u", k);
            goto out;
        }
        memcpy((void *)box->down.iv, message.iv, sizeof(message.iv));
        memcpy((void *)box->down.cipher, message.cipher, sizeof(message.cipher));
        memcpy((void *)box->down.tag, message.tag, sizeof(message.tag));
        __atomic_thread_fence(__ATOMIC_RELEASE);
        box->down_seq = k;

        /* The answer, back to the Sentry, with the host's stamps. */
        deadline = live_now_ns() + (uint64_t)link->timeout_ms * 1000000ull;
        while (box_read(&box->answer_seq) != k) {
            if (link->stop || live_now_ns() > deadline) {
                snprintf(link->error, sizeof(link->error), "no answer for round %u", k);
                goto out;
            }
        }
        memset(&message, 0, sizeof(message));
        message.magic = LIVE_MAGIC;
        message.type = LIVE_ANSWER;
        message.seq = k;
        message.value = box->answer_flags;
        memcpy(message.iv, (const void *)box->up.iv, sizeof(message.iv));
        memcpy(message.cipher, (const void *)box->up.cipher, sizeof(message.cipher));
        memcpy(message.tag, (const void *)box->up.tag, sizeof(message.tag));
        stamps[0] = box->t_seen_ns;
        stamps[1] = box->t_ring_ns;
        stamps[2] = box->t_answer_ns;
        message.stamps[LIVE_T_READY] = t_ready;
        message.stamps[LIVE_T_RX] = t_rx;
        message.stamps[LIVE_T_SEEN] = stamps[0];
        message.stamps[LIVE_T_RING] = stamps[1];
        message.stamps[LIVE_T_ANSWER] = stamps[2];
        if (link->hw_stamps)
            live_hwstamp_drain(link->socket);   /* the READY's departure stamp */
        message.stamps[LIVE_T_TX] = live_now_ns();
        if (!send_message(link, &message)) {
            snprintf(link->error, sizeof(link->error), "cannot send ANSWER %u: %s", k, strerror(errno));
            goto out;
        }
        /* With port stamps: the answer's departure, for the next READY. Outside the time measured. */
        port_ns = 0;
        if (link->hw_stamps && port_rx && live_hwstamp_departure(link->socket, 5000, &port_tx) && port_tx > port_rx)
            port_ns = (uint32_t)(port_tx - port_rx);
        link->served = k;
    }

out:
    memset(&message, 0, sizeof(message));
    message.magic = LIVE_MAGIC;
    message.type = LIVE_BYE;
    message.seq = link->served;
    send_message(link, &message);
    return NULL;
}
