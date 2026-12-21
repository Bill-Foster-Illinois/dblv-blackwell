/*
 * dblv_live: the Sentry's end of live rounds (../semaphore-gate, "Live
 * rounds"). For each round the host posts, it seals a fresh nonce for the IV
 * the host names, sends it, and times until the GPU's answer comes back.
 * Then it opens the answer and checks it is the nonce.
 *
 *   dblv_live KEY CHANNEL | --plain  [--host ADDRESS] [--port N] [--rounds N]
 *             [--gap-us N] [--timeout-ms N] [--busy-poll] [--cpu N] [--out FILE]
 *             [--rdma [--shared] [--warmup N [--warmup-delay-us N]]]
 *             [--pull [--pull-pace-ns N] [--pull-depth N] [--pull-connections 1|2] [--pull-stamps]]
 *
 * With --rdma (a build with -DWITH_RDMA), the rounds go by RDMA writes in
 * place of UDP: the Sentry writes each sealed nonce straight into the
 * test's mailbox, and spins on its own memory for the host's writes. The
 * host's port is then the RDMA one (default 2326). With --shared as well, the
 * Sentry's area is in shared pages from semaphore-gate/shmem/dblv_shmem.ko,
 * registered by its dma-buf, for a card to write in a confidential VM.
 * --warmup N sends N RDMA reads of the host's mailbox just before each
 * nonce, each waited for: they wake the path both ways after an idle gap.
 * They are outside the time measured. --warmup-delay-us N waits N
 * microseconds between the last of them and the nonce: how long a warm
 * path stays warm. --card-times asks both cards to stamp the timed writes,
 * to split the round trip: the Sentry's posting and the trip to the host's
 * card and back (ack), the host card's receipt to the test finding the nonce
 * (in), and the answer reaching the Sentry's card to the Sentry seeing it
 * (back).
 *
 * --pull (RDMA): the host's side sends nothing. The Sentry reads each
 * ready from the mailbox, writes the nonce, then polls the mailbox for the
 * answer with RDMA reads: a new one each --pull-pace-ns (default 500) while
 * fewer than --pull-depth (default 16, or the cards' limit) are in flight.
 * Its clock stops at the first read whose answer opens to the nonce. For a
 * host in a confidential VM, whose card cannot write the RDMA library's
 * queues. The host's stamps then give no receipt or send times.
 * --pull-connections 2 opens a second connection, for twice the reads in
 * flight. --pull-stamps has the Sentry's own card stamp the nonce's
 * acknowledgement and each read's arrival, asking nothing of the host: the
 * answer's arrival at the Sentry's card to the Sentry seeing it is the
 * Sentry's inbound share, which may be subtracted.
 *
 * --hw-stamps INTERFACE (UDP): the card stamps the nonce as it leaves its
 * port and the answer as it arrives, so the port-to-port round trip leaves
 * out the Sentry's own software and PCIe. With sim_live --hw-stamps on the
 * host, which reports its own port interval, the wire alone is the
 * difference, each interval from one card's clock.
 *
 * KEY is the export master key (sentry_nv_test --key-out; TEST-ONLY), and
 * CHANNEL the channel's place in the seed chain (dblv_nonce find, or the one
 * the Sentry withheld). The host's runner listens on --host and --port
 * (default 127.0.0.1, 2325).
 *
 * --plain, in place of KEY and CHANNEL: for the host's plain doorbell
 * (dblv_gate --mode plain-doorbell, no Confidential Computing). No keys:
 * the nonce goes in the clear, and an answer checks if it is the nonce. For
 * timing only, since the host could answer for the GPU.
 *
 * The Sentry refuses to seal for an IV that is not after the last one it
 * sealed for. Two nonces sealed under one key and IV would give away their
 * difference, and with it the means to forge.
 *
 * Exit status 0 if every round's answer checked.
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "hal/library/cryptlib.h"

#include "nv_keys.h"
#include "../semaphore-gate/live_proto.h"
#include "../semaphore-gate/live_hwstamp.h"

#ifdef WITH_RDMA
#include <stddef.h>
#include "../semaphore-gate/live_rdma.h"
#include "../semaphore-gate/uvm_dblv_gate_ioctl.h"
#endif

typedef struct
{
    uint64_t rtt;           /* the Sentry's clock: nonce sent to answer received */
    uint64_t host;          /* the host's: nonce received to answer sent */
    uint64_t gpu;           /* doorbell to the answer's tag */
    uint64_t in;            /* nonce received to the test finding it */
    uint64_t ring;          /* found to doorbell */
    uint64_t out;           /* answer's tag to answer sent */
    uint64_t ack;           /* card times: nonce posted to the host card's acknowledgement at the Sentry's card */
    uint64_t back;          /* card times: the answer at the Sentry's card to the Sentry seeing it */
    uint64_t rest;          /* card times: rtt less host (card receipt to sent) less back */
    uint64_t spread;        /* card times: how long the Sentry's clock reading took */
    /* Card times, each from one card's clock alone, so no mapping between clocks: */
    uint64_t card_host;     /* the Sentry's card: nonce acknowledged to answer in: all at the host */
    uint64_t wire;          /* the card-to-card round trip: the host card's interval less the Sentry card's */
    uint64_t own;           /* rtt less both: the Sentry's posting and its own inbound */
    uint64_t port;          /* hardware stamps: the Sentry's port, nonce out to answer in */
    bool split;             /* wire and own are known (the next round brought the host's interval) */
    uint32_t flags;
    bool good;
} round_t;

static uint64_t now_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC_RAW, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

/* --plain: no keys. "Sealing" copies the nonce, and "opening" copies the answer back. */
static bool g_plain = false;

static bool gcm_seal(const uint8_t key[32], const uint8_t iv[12], const uint8_t plain[16], uint8_t cipher[16],
                     uint8_t tag[16])
{
    size_t size = 16;

    if (g_plain) {
        memcpy(cipher, plain, 16);
        memset(tag, 0, 16);
        return true;
    }
    return libspdm_aead_aes_gcm_encrypt(key, 32, iv, 12, NULL, 0, plain, 16, tag, 16, cipher, &size) && size == 16;
}

static bool gcm_open(const uint8_t key[32], const uint8_t iv[12], const uint8_t cipher[16], const uint8_t tag[16],
                     uint8_t plain[16])
{
    size_t size = 16;

    if (g_plain) {
        memcpy(plain, cipher, 16);
        return true;
    }
    return libspdm_aead_aes_gcm_decrypt(key, 32, iv, 12, NULL, 0, cipher, 16, tag, 16, plain, &size) && size == 16;
}

/* An IV's place in the channel's order: the rotation count in bytes 4 to 11, then the counter in 0 to 3. */
static bool iv_after(const uint8_t iv[12], const uint8_t last[12], bool first)
{
    uint64_t rotation = 0, last_rotation = 0;
    uint32_t counter = 0, last_counter = 0;
    int i;

    for (i = 11; i >= 4; i--) {
        rotation = (rotation << 8) | iv[i];
        last_rotation = (last_rotation << 8) | last[i];
    }
    for (i = 3; i >= 0; i--) {
        counter = (counter << 8) | iv[i];
        last_counter = (last_counter << 8) | last[i];
    }
    if (first)
        return true;
    return rotation > last_rotation || (rotation == last_rotation && counter > last_counter);
}

static int compare_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

    return x < y ? -1 : x > y;
}

static void summarize_split(const char *label, const round_t *rounds, size_t count, size_t offset);

static void summarize(const char *label, const round_t *rounds, size_t count, size_t offset)
{
    uint64_t *values = calloc(count ? count : 1, sizeof(uint64_t));
    size_t n = 0, i;

    for (i = 0; i < count; i++) {
        if (rounds[i].good)
            values[n++] = *(const uint64_t *)((const uint8_t *)&rounds[i] + offset);
    }
    if (n == 0) {
        printf("%-34s no rounds\n", label);
        free(values);
        return;
    }
    qsort(values, n, sizeof(values[0]), compare_u64);
    printf("%-34s n=%-7zu min %8.2f  5%% %8.2f  median %8.2f  max %9.2f  (us)\n", label, n,
           values[0] / 1000.0, values[(size_t)((n - 1) * 0.05)] / 1000.0, values[n / 2] / 1000.0,
           values[n - 1] / 1000.0);
    free(values);
}

/* The same, over the rounds whose card-clock split is known. */
static void summarize_split(const char *label, const round_t *rounds, size_t count, size_t offset)
{
    round_t *some = calloc(count ? count : 1, sizeof(round_t));
    size_t n = 0, i;

    for (i = 0; i < count; i++)
        if (rounds[i].good && rounds[i].split)
            some[n++] = rounds[i];
    summarize(label, some, n, offset);
    free(some);
}

#ifdef WITH_RDMA
/*
 * The rounds over RDMA. The host writes each ready and each answer into
 * `area`, its round number last; the Sentry spins on it. Returns the rounds
 * done, and counts the good ones.
 */
static bool pull_once(live_rdma_t *rdma, uint32_t offset, uint32_t size, UVM_TEST_DBLV_GATE_MAILBOX *view,
                      uint64_t deadline);

static size_t run_rdma(const char *host, uint16_t port, unsigned long rounds, unsigned long gap_us,
                       unsigned long timeout_ms, bool use_shared, unsigned long warmup, unsigned long warmup_delay_us,
                       bool card_times, bool pull, unsigned long pace_ns, unsigned long depth_wanted,
                       unsigned connections, bool stamps,
                       const uint8_t h2d[32], const uint8_t d2h[32],
                       round_t *results, size_t *good)
{
    static live_rdma_area_t own_area __attribute__((aligned(64)));
    live_rdma_area_t *area = &own_area;
    live_shared_t shared = { NULL, 0, -1, false };
    volatile live_rdma_area_t *in;
    /* What one write puts in the mailbox: the sealed nonce, then its round number. */
    struct {
        UVM_TEST_DBLV_GATE_SEALED down;
        uint32_t seq;
    } message;
    UVM_TEST_DBLV_GATE_SEALED *const down = &message.down;
    _Static_assert(sizeof(message) == sizeof(UVM_TEST_DBLV_GATE_SEALED) + sizeof(uint32_t),
                   "the round number must follow the nonce with no gap");
    uint8_t last_iv[12] = { 0 };
    live_rdma_t rdma, rdma2;
    live_rdma_t *const conn[2] = { &rdma, &rdma2 };
    const unsigned nconn = pull && connections >= 2 ? 2 : 1;
    uint32_t link_flags;
    size_t done;
    /* Pull mode: what the Sentry reads of the mailbox, from ready_seq to the end, and a copy to read it in. */
    const uint32_t pull_offset = offsetof(UVM_TEST_DBLV_GATE_MAILBOX, ready_seq);
    const uint32_t pull_size = sizeof(UVM_TEST_DBLV_GATE_MAILBOX) - offsetof(UVM_TEST_DBLV_GATE_MAILBOX, ready_seq);
    UVM_TEST_DBLV_GATE_MAILBOX view, last_view;
    unsigned depth = 1;
    unsigned long long pull_reads = 0, pull_early = 0, pull_torn = 0;
    _Static_assert(sizeof(UVM_TEST_DBLV_GATE_MAILBOX) - offsetof(UVM_TEST_DBLV_GATE_MAILBOX, ready_seq) <=
                   LIVE_RDMA_PULL_SIZE, "a pull read must hold the mailbox from ready_seq on");

    if (use_shared) {
        char why[200];

        if (!live_shared_alloc(&shared, sizeof(*area), why, sizeof(why))) {
            printf("%s\n", why);
            return 0;
        }
        area = shared.memory;
        printf("the Sentry's area is in %s\n", shared.shared ? "shared pages" : "the module's pages, not shared");
    }
    in = area;
    memset(area, 0, sizeof(*area));
    memset(&rdma2, 0, sizeof(rdma2));
    link_flags = (card_times ? LIVE_RDMA_CARD_TIMES : 0) | (pull ? LIVE_RDMA_PULL : 0) |
                 (nconn == 2 ? LIVE_RDMA_PULL_TWO : 0) | (pull && stamps ? LIVE_RDMA_SENTRY_STAMPS : 0);
    if (!live_rdma_connect(&rdma, host, port, (unsigned)timeout_ms, area, sizeof(*area), (uint32_t)rounds,
                           shared.fd, link_flags) ||
        (nconn == 2 && !live_rdma_connect(&rdma2, host, port, (unsigned)timeout_ms, area, sizeof(*area),
                                          (uint32_t)rounds, shared.fd, link_flags))) {
        printf("cannot connect over RDMA to %s port %u: %s\n", host, port, rdma.error[0] ? rdma.error : rdma2.error);
        live_rdma_close(&rdma2);
        live_rdma_close(&rdma);
        live_shared_free(&shared);
        return 0;
    }
    if (rdma.peer.size < sizeof(UVM_TEST_DBLV_GATE_MAILBOX)) {
        printf("the host's mailbox is too small\n");
        live_rdma_close(&rdma);
        live_shared_free(&shared);
        return 0;
    }
    if (pull) {
        /* Per connection. */
        depth = rdma.read_depth < depth_wanted ? rdma.read_depth : (unsigned)depth_wanted;
        if (depth > LIVE_RDMA_PULL_SLOTS)
            depth = LIVE_RDMA_PULL_SLOTS;
        if (depth < 1)
            depth = 1;
    }
    printf("connected over RDMA to %s port %u; %lu rounds", host, port, rounds);
    if (pull)
        printf("; pulling: up to %u reads in flight on each of %u connection%s, one every %lu ns at most%s", depth,
               nconn, nconn == 2 ? "s" : "", pace_ns, stamps ? ", the Sentry card's stamps on" : "");
    printf("\n");
    fflush(stdout);

    for (done = 0; done < rounds; done++) {
        const uint32_t k = (uint32_t)done + 1;
        uint8_t nonce[16], plain[16], iv[12];
        uint64_t t_send, t_recv, start, deadline = now_ns() + timeout_ms * 1000000ull;
        live_card_clock_t clock_reading = { 0, 0, 0 };
        round_t *r = &results[done];

        if (pull) {
            /*
             * Read the mailbox until it shows round k queued, then once more: the
             * test wrote the IV before the round number, so a read begun after one
             * that saw the number sees the IV too. One read can be torn.
             */
            bool seen = false;

            for (;;) {
                if (!pull_once(&rdma, pull_offset, pull_size, &view, deadline)) {
                    printf("round %u: %s\n", k, rdma.error[0] ? rdma.error : "the host never posted it");
                    goto out;
                }
                pull_reads++;
                if (view.ready_seq == k) {
                    if (seen)
                        break;
                    seen = true;
                }
            }
            memcpy(iv, view.ready_iv, sizeof(iv));
        }
        else {
            while (in->ready_seq != k) {
                if (now_ns() > deadline) {
                    printf("round %u: the host never posted it\n", k);
                    goto out;
                }
            }
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            memcpy(iv, (const void *)in->ready_iv, sizeof(iv));
        }
        if (card_times && done > 0 && in->ready_card_ns != 0) {
            round_t *last = &results[done - 1];

            last->wire = in->ready_card_ns - last->card_host;
            last->own = last->rtt - last->wire - last->card_host;
            last->split = in->ready_card_ns > last->card_host && last->rtt > last->wire + last->card_host;
        }
        if (!iv_after(iv, last_iv, done == 0)) {
            printf("round %u: the host asked to seal for an IV not after the last one. Refused.\n", k);
            goto out;
        }
        memcpy(last_iv, iv, sizeof(iv));
        memset(&message, 0, sizeof(message));
        memcpy(down->iv, iv, sizeof(iv));
        message.seq = k;
        if (getrandom(nonce, sizeof(nonce), 0) != (ssize_t)sizeof(nonce) ||
            !gcm_seal(h2d, iv, nonce, down->cipher, down->tag))
            goto out;

        start = now_ns();
        while (now_ns() - start < gap_us * 1000ull)
            ;

        /* Wake the path both ways, if asked. Outside the time measured. */
        for (unsigned long w = 0; w < warmup; w++)
            if (!live_rdma_read_wait(&rdma, offsetof(UVM_TEST_DBLV_GATE_MAILBOX, down_seq), 8)) {
                printf("round %u: warm-up: %s\n", k, rdma.error);
                goto out;
            }
        if (warmup && warmup_delay_us) {
            start = now_ns();
            while (now_ns() - start < warmup_delay_us * 1000ull)
                ;
        }

        /* With card times: read the card's clock just before, to map its stamps onto ours. */
        if ((card_times || (pull && stamps)) && !live_rdma_card_clock(&rdma, &clock_reading)) {
            printf("round %u: %s\n", k, rdma.error);
            goto out;
        }

        /* One write: the nonce, then its round number, on which the test is spinning. */
        t_send = now_ns();
        if (!(card_times
                  ? live_rdma_write_timed(&rdma, offsetof(UVM_TEST_DBLV_GATE_MAILBOX, down), &message, sizeof(message), k)
                  : pull && stamps
                  ? live_rdma_write_marked(&rdma, offsetof(UVM_TEST_DBLV_GATE_MAILBOX, down), &message, sizeof(message))
                  : live_rdma_write(&rdma, offsetof(UVM_TEST_DBLV_GATE_MAILBOX, down), &message, sizeof(message)))) {
            printf("round %u: %s\n", k, rdma.error);
            goto out;
        }
        deadline = t_send + timeout_ms * 1000000ull;
        if (pull) {
            /*
             * Poll for the answer: a new read whenever fewer than `depth` are in
             * flight and pace_ns has passed since the last. The clock stops at
             * the first read whose answer opens to the nonce, or that carries
             * the round's flags. A read that shows round k's number but an
             * answer that does not open may be torn, the number newer than the
             * answer: keep reading. Then take the reads still in flight; the
             * last that shows round k gives the host's stamps, all written by then.
             */
            unsigned in_flight[2] = { 0, 0 }, next_slot[2] = { 0, 0 }, slot, torn = 0, c, turn = 0;
            uint64_t last_post = 0, answer_card = 0;
            bool answered = false, have_last = false;

            while (!answered) {
                uint64_t now = now_ns();
                int got;

                /* Post on the connection with fewer reads in flight. */
                c = nconn == 2 && in_flight[1] < in_flight[0] ? 1 : 0;
                if (in_flight[c] < depth && now - last_post >= pace_ns) {
                    if (!live_rdma_pull_post(conn[c], pull_offset, pull_size, next_slot[c])) {
                        printf("round %u: %s\n", k, conn[c]->error);
                        goto out;
                    }
                    next_slot[c] = (next_slot[c] + 1) % LIVE_RDMA_PULL_SLOTS;
                    in_flight[c]++;
                    last_post = now;
                }
                c = turn;
                turn = (turn + 1) % nconn;
                got = live_rdma_pull_poll(conn[c], &slot);
                if (got < 0) {
                    printf("round %u: %s\n", k, conn[c]->error);
                    goto out;
                }
                if (got == 1) {
                    t_recv = now_ns();
                    in_flight[c]--;
                    pull_reads++;
                    memcpy((uint8_t *)&view + pull_offset, live_rdma_pull_data(conn[c], slot), pull_size);
                    if (view.answer_seq == k) {
                        if (view.answer_flags != 0 ||
                            (gcm_open(d2h, view.up.iv, view.up.cipher, view.up.tag, plain) &&
                             memcmp(plain, nonce, sizeof(nonce)) == 0)) {
                            answered = true;
                            r->rtt = t_recv - t_send;
                            r->flags = view.answer_flags;
                            r->good = view.answer_flags == 0;
                            answer_card = conn[c]->pull_card;
                            last_view = view;
                            have_last = true;
                        }
                        else if (++torn >= 64) {
                            /* Not torn: an answer that does not open. The round fails. */
                            answered = true;
                            r->rtt = t_recv - t_send;
                            r->flags = view.answer_flags;
                            r->good = false;
                            last_view = view;
                            have_last = true;
                        }
                        else {
                            pull_torn++;
                        }
                    }
                    else {
                        pull_early++;
                    }
                }
                if (!answered && now_ns() > deadline) {
                    printf("round %u: no answer\n", k);
                    goto out;
                }
            }
            for (c = 0; c < nconn; c++) {
                while (in_flight[c] > 0 || (c == 0 && stamps && rdma.acks < k)) {
                    int got = live_rdma_pull_poll(conn[c], &slot);

                    if (got < 0 || now_ns() > deadline) {
                        printf("round %u: %s\n", k, got < 0 ? conn[c]->error : "a read never finished");
                        goto out;
                    }
                    if (got == 1) {
                        in_flight[c]--;
                        pull_reads++;
                        memcpy((uint8_t *)&view + pull_offset, live_rdma_pull_data(conn[c], slot), pull_size);
                        if (view.answer_seq == k) {
                            last_view = view;
                            have_last = true;
                        }
                    }
                }
            }
            (void)have_last;
            if (stamps) {
                /* The Sentry card's own times: the nonce's acknowledgement, and the answer's arrival. */
                /* Mapped through one clock reading, so each is uncertain by half its spread; clamped at 0. */
                const int64_t ack = (int64_t)(live_rdma_card_to_cpu(&rdma, &clock_reading, rdma.ack_card) - t_send);
                const int64_t back = (int64_t)(t_recv - live_rdma_card_to_cpu(&rdma, &clock_reading, answer_card));
                const int64_t span = (int64_t)(answer_card - rdma.ack_card);

                r->ack = ack > 0 ? (uint64_t)ack : 0;
                r->back = back > 0 ? (uint64_t)back : 0;
                r->spread = clock_reading.spread_ns;
                r->card_host = span > 0 ? (uint64_t)span * 1000000ull / rdma.card_khz : 0;
                r->rest = r->rtt - r->back;
            }
            r->host = last_view.t_answer_ns - last_view.t_seen_ns;     /* found the nonce to its answer */
            r->in = 0;
            r->ring = last_view.t_ring_ns - last_view.t_seen_ns;
            r->gpu = last_view.t_answer_ns - last_view.t_ring_ns;
            r->out = 0;
        }
        else {
            while (in->answer_seq != k) {
                if (now_ns() > deadline) {
                    printf("round %u: no answer\n", k);
                    goto out;
                }
            }
            t_recv = now_ns();
            __atomic_thread_fence(__ATOMIC_ACQUIRE);

            r->rtt = t_recv - t_send;
            r->flags = in->answer_flags;
            if (card_times) {
                /* The host card's acknowledgement of the nonce, and the answer's arrival at this card. */
                while (rdma.acks < k || rdma.arrival_round != k) {
                    if (!live_rdma_poll(&rdma) || now_ns() > deadline) {
                        printf("round %u: the card logged no %s\n", k, rdma.acks < k ? "acknowledgement" : "answer");
                        goto out;
                    }
                }
                r->ack = live_rdma_card_to_cpu(&rdma, &clock_reading, rdma.ack_card) - t_send;
                r->back = t_recv - live_rdma_card_to_cpu(&rdma, &clock_reading, rdma.arrival_card);
                r->spread = clock_reading.spread_ns;
                r->host = in->stamps[LIVE_T_TX] - in->stamps[LIVE_T_RX];
                r->in = in->stamps[LIVE_T_SEEN] - in->stamps[LIVE_T_RX];
                r->rest = r->rtt - r->host - r->back;
                r->card_host = (rdma.arrival_card - rdma.ack_card) * 1000000ull / rdma.card_khz;
            }
            else {
                r->host = in->stamps[LIVE_T_TX] - in->stamps[LIVE_T_SEEN];   /* no receive stamp over RDMA */
                r->in = 0;
            }
            r->ring = in->stamps[LIVE_T_RING] - in->stamps[LIVE_T_SEEN];
            r->gpu = in->stamps[LIVE_T_ANSWER] - in->stamps[LIVE_T_RING];
            r->out = in->stamps[LIVE_T_TX] - in->stamps[LIVE_T_ANSWER];
            r->good = r->flags == 0 &&
                      gcm_open(d2h, (const uint8_t *)in->answer_iv, (const uint8_t *)in->answer_cipher,
                               (const uint8_t *)in->answer_tag, plain) &&
                      memcmp(plain, nonce, sizeof(nonce)) == 0;
        }
        *good += r->good;
        nv_wipe(nonce, sizeof(nonce));
        nv_wipe(plain, sizeof(plain));
    }
out:
    live_rdma_close(&rdma2);
    if (pull)
        printf("pull reads: %llu in all; %llu before the answer, %llu torn (the round's number, not yet its answer)\n",
               pull_reads, pull_early, pull_torn);
    live_rdma_close(&rdma);
    live_shared_free(&shared);
    return done;
}

/* Pull mode: one read of the mailbox, waited for, into the same place in `view`. */
static bool pull_once(live_rdma_t *rdma, uint32_t offset, uint32_t size, UVM_TEST_DBLV_GATE_MAILBOX *view,
                      uint64_t deadline)
{
    unsigned slot;
    int got;

    rdma->error[0] = '\0';
    if (!live_rdma_pull_post(rdma, offset, size, 0))
        return false;
    while ((got = live_rdma_pull_poll(rdma, &slot)) == 0)
        if (now_ns() > deadline)
            return false;
    if (got < 0)
        return false;
    memcpy((uint8_t *)view + offset, live_rdma_pull_data(rdma, slot), size);
    return true;
}
_Static_assert(offsetof(UVM_TEST_DBLV_GATE_MAILBOX, down_seq) ==
               offsetof(UVM_TEST_DBLV_GATE_MAILBOX, down) + sizeof(UVM_TEST_DBLV_GATE_SEALED),
               "the mailbox's round number must follow the nonce, for one write to carry both");
#endif

static void usage(void)
{
    fprintf(stderr, "usage: dblv_live KEY CHANNEL | --plain  [--host ADDRESS] [--port N] [--rounds N] [--gap-us N]\n"
                    "                 [--timeout-ms N] [--busy-poll] [--cpu N] [--out FILE]\n"
                    "                 [--hw-stamps INTERFACE]\n"
                    "                 [--rdma [--shared] [--warmup N [--warmup-delay-us N]] [--card-times]]\n"
                    "                 [--pull [--pull-pace-ns N] [--pull-depth N] [--pull-connections 1|2]\n"
                    "                         [--pull-stamps]]\n");
}

static bool receive(int sock, bool busy_poll, uint64_t deadline, uint32_t type, uint32_t seq,
                    live_message_t *message, uint64_t *t_rx, bool hw_stamps, uint64_t *port_rx)
{
    for (;;) {
        uint64_t stamp = 0;
        ssize_t got = hw_stamps ? live_hwstamp_recv(sock, message, sizeof(*message), busy_poll ? MSG_DONTWAIT : 0,
                                                    NULL, NULL, &stamp)
                                : recv(sock, message, sizeof(*message), busy_poll ? MSG_DONTWAIT : 0);
        uint64_t now = now_ns();

        if (got == (ssize_t)sizeof(*message) && message->magic == LIVE_MAGIC) {
            if (message->type == LIVE_BYE)
                return false;
            if (message->type == type && message->seq == seq) {
                *t_rx = now;
                if (port_rx)
                    *port_rx = stamp;
                return true;
            }
        }
        else if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            return false;
        }
        if (now > deadline)
            return false;
    }
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1", *out_path = NULL, *hw_stamps = NULL;
    unsigned long port = LIVE_DEFAULT_PORT, rounds = 1000, gap_us = 100, timeout_ms = 2000, channel;
    long cpu = -1;
    bool busy_poll = false, rdma = false, port_given = false, use_shared = false, card_times = false, pull = false;
    unsigned long pull_pace_ns = 500, pull_depth = 16, pull_connections = 1;
    bool pull_stamps = false;
    unsigned long warmup = 0, warmup_delay_us = 0;
    uint8_t master[NV_KEY_SIZE], h2d[NV_KEY_SIZE], d2h[NV_KEY_SIZE], last_iv[12] = { 0 };
    nv_channel_seed_t chain;
    struct sockaddr_in where;
    struct timeval tick = { 0, 100000 };
    live_message_t message;
    round_t *results;
    FILE *key_file, *out = NULL;
    size_t done = 0, good = 0, i;
    uint64_t t_rx;
    int sock, a;
    char *end;
    int first_option = 3;

    if (argc >= 2 && strcmp(argv[1], "--plain") == 0) {
        g_plain = true;
        channel = 0;
        first_option = 2;
    }
    else {
        if (argc < 3) {
            usage();
            return 2;
        }
        channel = strtoul(argv[2], &end, 10);
        if (*end != '\0' || channel > 65535) {
            usage();
            return 2;
        }
    }
    for (a = first_option; a < argc; a++) {
        if (strcmp(argv[a], "--host") == 0 && a + 1 < argc)
            host = argv[++a];
        else if (strcmp(argv[a], "--port") == 0 && a + 1 < argc) {
            port = strtoul(argv[++a], NULL, 10);
            port_given = true;
        }
        else if (strcmp(argv[a], "--rdma") == 0)
            rdma = true;
        else if (strcmp(argv[a], "--shared") == 0)
            use_shared = true;
        else if (strcmp(argv[a], "--warmup") == 0 && a + 1 < argc)
            warmup = strtoul(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--pull") == 0)
            pull = rdma = true;
        else if (strcmp(argv[a], "--pull-pace-ns") == 0 && a + 1 < argc)
            pull_pace_ns = strtoul(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--pull-depth") == 0 && a + 1 < argc)
            pull_depth = strtoul(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--pull-connections") == 0 && a + 1 < argc)
            pull_connections = strtoul(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--pull-stamps") == 0)
            pull_stamps = true;
        else if (strcmp(argv[a], "--card-times") == 0)
            card_times = true;
        else if (strcmp(argv[a], "--hw-stamps") == 0 && a + 1 < argc)
            hw_stamps = argv[++a];
        else if (strcmp(argv[a], "--warmup-delay-us") == 0 && a + 1 < argc)
            warmup_delay_us = strtoul(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--rounds") == 0 && a + 1 < argc)
            rounds = strtoul(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--gap-us") == 0 && a + 1 < argc)
            gap_us = strtoul(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--timeout-ms") == 0 && a + 1 < argc)
            timeout_ms = strtoul(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--cpu") == 0 && a + 1 < argc)
            cpu = strtol(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--busy-poll") == 0)
            busy_poll = true;
        else if (strcmp(argv[a], "--out") == 0 && a + 1 < argc)
            out_path = argv[++a];
        else {
            usage();
            return 2;
        }
    }
    if (pull && (card_times || pull_depth == 0 || pull_connections < 1 || pull_connections > 2)) {
        fprintf(stderr, "--pull goes without --card-times, with a depth of 1 or more, and 1 or 2 connections\n");
        return 2;
    }
    if ((pull_stamps || pull_connections != 1) && !pull) {
        fprintf(stderr, "--pull-stamps and --pull-connections go with --pull\n");
        return 2;
    }
    (void)pull_pace_ns;     /* used only in a build with RDMA */
    if (port == 0 || port > 65535 || rounds == 0 || rounds > 10000000 || timeout_ms == 0) {
        usage();
        return 2;
    }

    /* The channel's two keys, unless plain. */
    if (g_plain) {
        memset(h2d, 0, sizeof(h2d));
        memset(d2h, 0, sizeof(d2h));
        printf("plain: no keys; the nonce goes in the clear. For timing only: nothing proves that the GPU answered\n");
        goto keys_done;
    }
    key_file = fopen(argv[1], "rb");
    if (!key_file || fread(master, 1, sizeof(master), key_file) != sizeof(master)) {
        fprintf(stderr, "dblv_live: cannot read a 32-byte key from %s\n", argv[1]);
        return 1;
    }
    fclose(key_file);
    if (!nv_channel_seed_init(&chain, master)) {
        fprintf(stderr, "dblv_live: cannot derive the channel keys\n");
        return 1;
    }
    for (i = 0; i <= channel; i++) {
        if (!nv_channel_keys_next(&chain, h2d, d2h)) {
            fprintf(stderr, "dblv_live: cannot derive the channel keys\n");
            return 1;
        }
    }
    nv_wipe(master, sizeof(master));
    nv_wipe(&chain, sizeof(chain));
keys_done:

    if (cpu >= 0) {
        cpu_set_t set;

        CPU_ZERO(&set);
        CPU_SET((int)cpu, &set);
        sched_setaffinity(0, sizeof(set), &set);
    }

    results = calloc(rounds, sizeof(*results));
    if (!results) {
        fprintf(stderr, "dblv_live: out of memory\n");
        return 1;
    }
    if (rdma) {
#ifdef WITH_RDMA
        done = run_rdma(host, (uint16_t)(port_given ? port : LIVE_RDMA_DEFAULT_PORT), rounds, gap_us, timeout_ms,
                        use_shared, warmup, warmup_delay_us, card_times, pull, pull_pace_ns, pull_depth,
                        (unsigned)pull_connections, pull_stamps,
                        h2d, d2h, results, &good);
        nv_wipe(h2d, sizeof(h2d));
        nv_wipe(d2h, sizeof(d2h));
        goto report;
#else
        fprintf(stderr, "dblv_live: this build has no RDMA; build dblv_live_rdma\n");
        return 2;
#endif
    }
    (void)port_given;
    (void)warmup_delay_us;
    if (use_shared || warmup || card_times) {
        fprintf(stderr, "dblv_live: --shared, --warmup and --card-times go with --rdma\n");
        return 2;
    }
    sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    memset(&where, 0, sizeof(where));
    where.sin_family = AF_INET;
    where.sin_port = htons((uint16_t)port);
    if (sock < 0 || inet_pton(AF_INET, host, &where.sin_addr) != 1 ||
        connect(sock, (struct sockaddr *)&where, sizeof(where)) != 0) {
        fprintf(stderr, "dblv_live: cannot reach %s port %lu: %s\n", host, port, strerror(errno));
        return 1;
    }
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tick, sizeof(tick));
    if (hw_stamps) {
        char why[200];

        if (!live_hwstamp_enable(sock, hw_stamps, why, sizeof(why))) {
            fprintf(stderr, "dblv_live: %s\n", why);
            return 1;
        }
    }

    /* HELLO, until the runner answers. */
    for (i = 0; ; i++) {
        memset(&message, 0, sizeof(message));
        message.magic = LIVE_MAGIC;
        message.type = LIVE_HELLO;
        message.value = (uint32_t)rounds;
        send(sock, &message, sizeof(message), 0);
        if (receive(sock, false, now_ns() + 500000000ull, LIVE_HELLO, 0, &message, &t_rx, hw_stamps != NULL, NULL))
            break;
        if (i == 120) {
            fprintf(stderr, "dblv_live: no answer from the runner at %s port %lu\n", host, port);
            return 1;
        }
    }
    printf("the runner at %s port %lu answered; %lu rounds on channel %lu\n", host, port, rounds, channel);
    fflush(stdout);

    for (done = 0; done < rounds; done++) {
        const uint32_t k = (uint32_t)done + 1;
        uint8_t nonce[16], plain[16], iv[12];
        uint64_t t_send, t_recv, start, port_tx = 0, port_rx = 0;
        round_t *r = &results[done];

        /* The round is queued: seal a fresh nonce for the IV the host names, and only for a later one. */
        if (!receive(sock, busy_poll, now_ns() + timeout_ms * 1000000ull, LIVE_READY, k, &message, &t_rx,
                     hw_stamps != NULL, NULL)) {
            printf("round %u: the host never posted it\n", k);
            break;
        }
        if (hw_stamps && done > 0 && message.port_ns != 0) {
            round_t *last = &results[done - 1];

            /* The host's port interval for the last round: the wire is the rest of the port round trip. */
            last->card_host = message.port_ns;
            last->split = last->port > message.port_ns;
            last->wire = last->split ? last->port - message.port_ns : 0;
        }
        memcpy(iv, message.iv, sizeof(iv));
        if (!iv_after(iv, last_iv, done == 0)) {
            printf("round %u: the host asked to seal for an IV not after the last one. Refused.\n", k);
            break;
        }
        memcpy(last_iv, iv, sizeof(iv));
        if (getrandom(nonce, sizeof(nonce), 0) != (ssize_t)sizeof(nonce))
            break;
        memset(&message, 0, sizeof(message));
        message.magic = LIVE_MAGIC;
        message.type = LIVE_NONCE;
        message.seq = k;
        memcpy(message.iv, iv, sizeof(iv));
        if (!gcm_seal(h2d, iv, nonce, message.cipher, message.tag))
            break;

        /* The gap: the round waits on the GPU, queued, for as long as the Sentry likes. */
        start = now_ns();
        while (now_ns() - start < gap_us * 1000ull)
            ;

        if (hw_stamps)
            live_hwstamp_drain(sock);
        t_send = now_ns();
        if (send(sock, &message, sizeof(message), 0) != (ssize_t)sizeof(message)) {
            printf("round %u: cannot send the nonce: %s\n", k, strerror(errno));
            break;
        }
        if (!receive(sock, busy_poll, t_send + timeout_ms * 1000000ull, LIVE_ANSWER, k, &message, &t_recv,
                     hw_stamps != NULL, &port_rx)) {
            printf("round %u: no answer\n", k);
            break;
        }

        r->rtt = t_recv - t_send;
        if (hw_stamps && port_rx && live_hwstamp_departure(sock, 5000, &port_tx) && port_rx > port_tx) {
            r->port = port_rx - port_tx;
            r->own = r->rtt > r->port ? r->rtt - r->port : 0;
        }
        r->flags = message.value;
        r->host = message.stamps[LIVE_T_TX] - message.stamps[LIVE_T_RX];
        r->in = message.stamps[LIVE_T_SEEN] - message.stamps[LIVE_T_RX];
        r->ring = message.stamps[LIVE_T_RING] - message.stamps[LIVE_T_SEEN];
        r->gpu = message.stamps[LIVE_T_ANSWER] - message.stamps[LIVE_T_RING];
        r->out = message.stamps[LIVE_T_TX] - message.stamps[LIVE_T_ANSWER];
        r->good = message.value == 0 && gcm_open(d2h, message.iv, message.cipher, message.tag, plain) &&
                  memcmp(plain, nonce, sizeof(nonce)) == 0;
        good += r->good;
        nv_wipe(nonce, sizeof(nonce));
        nv_wipe(plain, sizeof(plain));
    }
    nv_wipe(h2d, sizeof(h2d));
    nv_wipe(d2h, sizeof(d2h));
    close(sock);

#ifdef WITH_RDMA
report:
#endif
    if (out_path) {
        out = fopen(out_path, "w");
        if (out) {
            fprintf(out, "round,rtt_ns,host_ns,in_ns,ring_ns,gpu_ns,out_ns,flags,good,ack_ns,back_ns,rest_ns,spread_ns,"
                         "card_host_ns,wire_ns,own_ns,split,port_ns\n");
            for (i = 0; i < done; i++)
                fprintf(out, "%zu,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                             ",0x%x,%d,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%d,%" PRIu64 "\n",
                        i + 1, results[i].rtt, results[i].host, results[i].in, results[i].ring, results[i].gpu,
                        results[i].out, results[i].flags, results[i].good, results[i].ack, results[i].back,
                        results[i].rest, results[i].spread, results[i].card_host, results[i].wire, results[i].own,
                        results[i].split, results[i].port);
            fclose(out);
        }
    }

    printf("rounds: %zu of %lu, answers that check: %zu\n", done, rounds, good);
    summarize("Sentry: nonce sent to answer back", results, done, offsetof(round_t, rtt));
    summarize(card_times ? "host: card receipt to answer out" : "host: nonce in to answer out", results, done,
              offsetof(round_t, host));
    if (!rdma || card_times)
        summarize(card_times ? "  card receipt to the test finding it" : "  nonce in to the test finding it",
                  results, done, offsetof(round_t, in));
    summarize("  found to doorbell", results, done, offsetof(round_t, ring));
    summarize("  doorbell to answer (the GPU)", results, done, offsetof(round_t, gpu));
    summarize("  answer to sent", results, done, offsetof(round_t, out));
    if (card_times) {
        summarize("Sentry: nonce posted to host card's ack", results, done, offsetof(round_t, ack));
        summarize("Sentry: answer at its card to seen", results, done, offsetof(round_t, back));
        summarize("rest: wire, both cards, posting", results, done, offsetof(round_t, rest));
        summarize("  (Sentry's clock reading took)", results, done, offsetof(round_t, spread));
        printf("from card clocks alone, no mapping:\n");
        summarize("  all at the host, card to card", results, done, offsetof(round_t, card_host));
        summarize_split("  wire: card-to-card round trip", results, done, offsetof(round_t, wire));
        summarize_split("  the Sentry's own: post + inbound", results, done, offsetof(round_t, own));
    }
    if (pull && pull_stamps) {
        printf("from the Sentry card's stamps:\n");
        summarize("  nonce posted to host card's ack", results, done, offsetof(round_t, ack));
        summarize("  answer at its card to seen", results, done, offsetof(round_t, back));
        summarize("  rtt less that inbound share", results, done, offsetof(round_t, rest));
        summarize("  (the clock reading took)", results, done, offsetof(round_t, spread));
        summarize("  card clock alone: ack to answer in", results, done, offsetof(round_t, card_host));
    }
    if (hw_stamps) {
        printf("from the cards' port stamps:\n");
        summarize("  the Sentry's port: out to in", results, done, offsetof(round_t, port));
        summarize("  the Sentry's own: rtt less port", results, done, offsetof(round_t, own));
        summarize_split("  the host's port: in to out", results, done, offsetof(round_t, card_host));
        summarize_split("  the wire: port less host's port", results, done, offsetof(round_t, wire));
    }
    printf("%s\n", good == rounds ? "PASS" : "FAIL");
    free(results);
    return good == rounds ? 0 : 1;
}
