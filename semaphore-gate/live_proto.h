/*
 * Live rounds over the network: the messages between the Sentry (sentry/
 * dblv_live) and the runner's link thread (live_link.c). UDP, one message a
 * datagram, all fields little-endian. See README.md, "Live rounds".
 *
 *   Sentry  HELLO(rounds)  ->  runner     the run's length; the runner answers HELLO
 *   runner  READY(k, iv)   ->  Sentry     round k is queued; seal its nonce for iv
 *   Sentry  NONCE(k, ...)  ->  runner     the sealed nonce. The Sentry's clock starts.
 *   runner  ANSWER(k, ...) ->  Sentry     the GPU's answer and the host's stamps. Clock stops.
 *   runner  BYE            ->  Sentry     the run is over
 *
 * Plain definitions, so that the Sentry's side can include this file too.
 */

#ifndef LIVE_PROTO_H
#define LIVE_PROTO_H

#include <stdint.h>

#define LIVE_MAGIC          0x31564c44u     /* "DLV1" */
#define LIVE_DEFAULT_PORT   2325

#define LIVE_HELLO          1
#define LIVE_READY          2
#define LIVE_NONCE          3
#define LIVE_ANSWER         4
#define LIVE_BYE            5

/* The host's stamps in an ANSWER: its raw monotonic clock, in nanoseconds. */
#define LIVE_T_READY        0   /* the test queued round k and posted its IV */
#define LIVE_T_RX           1   /* the runner received the nonce */
#define LIVE_T_SEEN         2   /* the test found it in the mailbox */
#define LIVE_T_RING         3   /* the test rang the doorbell */
#define LIVE_T_ANSWER       4   /* the answer's tag appeared */
#define LIVE_T_TX           5   /* the runner sent the answer */
#define LIVE_STAMPS         6

typedef struct
{
    uint32_t magic;
    uint32_t type;
    uint32_t seq;           /* the round, from 1 */
    uint32_t value;         /* HELLO: the number of rounds. ANSWER: the round's flags. */
    uint8_t  iv[12];        /* READY: the IV to seal for. NONCE: the IV it is sealed for. ANSWER: the answer's IV. */
    uint8_t  cipher[16];
    uint8_t  tag[16];
    uint32_t port_ns;       /* READY, with hardware stamps: on the host's card, the last round's nonce in at
                               the port to its answer out at the port, in ns; else 0 */
    uint64_t stamps[LIVE_STAMPS];
} live_message_t;

#define LIVE_MESSAGE_SIZE   112

_Static_assert(sizeof(live_message_t) == LIVE_MESSAGE_SIZE, "live_message_t has an unexpected size");

/*
 * ---- Over RDMA (--live-rdma, dblv_live --rdma) ----
 *
 * The same rounds, by RDMA writes into each other's memory, with no
 * messages to receive. The Sentry writes the sealed nonce straight into the
 * test's mailbox (UVM_TEST_DBLV_GATE_MAILBOX: `down`, then `down_seq`), where
 * the test is already spinning. A thread on the host writes each ready and
 * each answer into the Sentry's area below, where the Sentry is spinning.
 *
 * Each round number sits in memory just after the data it guards, so one
 * write carries both: one write each way per message. A card places a
 * small write's bytes in address order, so the number lands last; the
 * reader spins on it. Should a write ever land out of order, the reader
 * would take a stale IV or a damaged seal: the nonce or answer would not
 * open, and the round would be flagged, never accepted.
 *
 * Set-up is by the RDMA connection manager, the host listening. Each side's
 * hello travels as the connection's private data.
 */
#define LIVE_RDMA_MAGIC     0x31524c44u     /* "DLR1" */
#define LIVE_RDMA_DEFAULT_PORT 2326

typedef struct
{
    uint32_t magic;
    uint32_t rounds;        /* the Sentry's: the run's length. The host's: the same, agreed. */
    uint64_t address;       /* where the other side may write: the Sentry's area, or the host's mailbox */
    uint32_t rkey;
    uint32_t size;
    uint32_t flags;         /* the Sentry's: LIVE_RDMA_CARD_TIMES, LIVE_RDMA_PULL, or 0. The host's: the same,
                               agreed. */
    uint32_t read_depth;    /* how many RDMA reads this side's card takes at once: the Sentry's as
                               initiator, the host's as responder */
} live_rdma_hello_t;

/*
 * Card time stamps, for measurement: the nonce and the answer go as RDMA
 * writes with an immediate value (the round number), so the other side's
 * card logs each arrival with its own clock. Each side maps its card's clock
 * onto its CPU clock just before each round. The host then fills LIVE_T_RX
 * with the moment its card received the nonce. And in each ready it gives,
 * from its card's clock alone, the last round's nonce arrival to its
 * answer's acknowledgement: with the Sentry card's own interval, that gives
 * the card-to-card round trip with no clock to map.
 */
#define LIVE_RDMA_CARD_TIMES 0x1u

/*
 * Pull mode: the host's side sends nothing over RDMA. The Sentry reads each
 * ready from the mailbox with RDMA reads, writes the nonce as usual, and
 * then polls the mailbox for the answer with a stream of RDMA reads, several
 * in flight. The host's card answers reads and takes writes by itself, so
 * the host needs no completion queue and no network thread. That matters in
 * a confidential VM, where a card cannot write the queues the RDMA library
 * keeps in the program's own memory. The Sentry stops its clock at the first
 * read whose answer opens to its nonce. Not with card times.
 */
#define LIVE_RDMA_PULL      0x2u

/*
 * With pull mode: a second connection follows the first, so that the
 * Sentry can have twice as many reads in flight as one connection allows.
 * The host accepts it on the same port, for the same mailbox.
 */
#define LIVE_RDMA_PULL_TWO  0x4u

/* The Sentry's area, written by the host. */
typedef struct
{
    /* ready: round seq is queued; its nonce must be sealed for iv */
    uint8_t  ready_iv[12];
    uint32_t ready_card_ns;  /* with card times: on the host's card, the last round's nonce in to its answer
                                acknowledged, in ns; 0 for the first round */
    uint64_t t_ready;
    uint32_t ready_seq;     /* last in the ready's one write */
    uint32_t ready_pad;

    /* answer: the GPU's answer to round seq, its flags and the host's stamps */
    uint8_t  answer_iv[12];
    uint8_t  answer_cipher[16];
    uint8_t  answer_tag[16];
    uint32_t answer_flags;
    uint64_t stamps[LIVE_STAMPS];   /* LIVE_T_RX: 0, or with card times the card's receipt of the nonce */
    uint32_t answer_seq;    /* last in the answer's one write */
    uint32_t answer_pad;
} live_rdma_area_t;

#define LIVE_RDMA_AREA_SIZE 136

_Static_assert(sizeof(live_rdma_hello_t) == 32, "live_rdma_hello_t has an unexpected size");
_Static_assert(sizeof(live_rdma_area_t) == LIVE_RDMA_AREA_SIZE, "live_rdma_area_t has an unexpected size");

#endif /* LIVE_PROTO_H */
