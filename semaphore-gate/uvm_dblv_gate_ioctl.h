/*
 * DBLV semaphore-gate experiment: the call shared by the kernel test and the
 * user-space runner.
 *
 * This file is copied into the driver's kernel-open/nvidia-uvm/ folder by
 * apply_to_driver.py, and is also included by dblv_gate.c. Both sides must be
 * built from the same copy.
 *
 * Written against NVIDIA open-gpu-kernel-modules 620.85.02.
 */

#ifndef __UVM_DBLV_GATE_IOCTL_H__
#define __UVM_DBLV_GATE_IOCTL_H__

#ifdef __KERNEL__
#include "uvm_types.h"
#include "uvm_ioctl.h"
#else
#include <stdint.h>
typedef uint8_t  NvU8;
typedef uint32_t NvU32;
typedef int32_t  NvS32;
typedef uint64_t NvU64;
typedef uint32_t NV_STATUS;
#define UVM_IOCTL_BASE(i) i
#endif

/*
 * The driver's own test calls use UVM_IOCTL_BASE(200 + i), with i up to about
 * 122 in release 620.85.02. 900 is far above them. apply_to_driver.py checks
 * that the number is free in the driver tree it patches.
 */
#define UVM_TEST_DBLV_GATE                      UVM_IOCTL_BASE(200 + 900)

/*
 * Rounds in one call. A whole run is one call, so that its buffers are set up
 * once: the first round after they are set up is slower (December 11, 2026).
 * The results go straight into the runner's memory, 48 bytes a round.
 */
#define UVM_TEST_DBLV_GATE_MAX_ROUNDS           10000000

/*
 * mode bits. COPY, SECURE_COPY, DOORBELL and PLAIN_DOORBELL exclude each other.
 * Without Confidential Computing: MARKER, COPY, or both (step 1), or
 * PLAIN_DOORBELL, with or without MARKER (step 4).
 * With it: SECURE_COPY (step 2) or DOORBELL (step 3), each with or without
 * MARKER. There the GPU may write host memory only encrypted, so the marker
 * is an encrypted write too. Step 2 cannot work on a real GPU: its gate is a
 * plain read of host memory, which faults in that mode.
 */
#define UVM_TEST_DBLV_GATE_MODE_MARKER          0x1  /* a marker straight after the gate, or for DOORBELL,
                                                        the first thing the round does */
#define UVM_TEST_DBLV_GATE_MODE_COPY            0x2  /* plain copy-engine round after the gate (step 1) */
#define UVM_TEST_DBLV_GATE_MODE_SECURE_COPY     0x4  /* decrypt, then encrypt, after the gate (step 2) */
#define UVM_TEST_DBLV_GATE_MODE_DOORBELL        0x8  /* decrypt, then encrypt, queued on the GPU and
                                                        started by the CPU ringing its doorbell (step 3) */

/*
 * The test keeps its buffers, and a hold on the GPU, from one run to the
 * next, so that the driver's channels and the buffers stay set up while no
 * runner is open. RELEASE, alone and with no rounds, frees them. So does
 * unloading nvidia-uvm.
 */
#define UVM_TEST_DBLV_GATE_MODE_RELEASE         0x10

/*
 * DOORBELL and PLAIN_DOORBELL only: no flush after the marker or after the
 * decryption (for PLAIN_DOORBELL, the first copy). The
 * copy engine otherwise flushes its writes after each, to host memory after
 * the marker and within the GPU after the decryption. The answer keeps its
 * flush to host memory. If the encryption then reads the nonce before the
 * decryption has written it, the answer is wrong and the round is flagged.
 */
#define UVM_TEST_DBLV_GATE_MODE_NO_BARRIER      0x20

/*
 * DOORBELL only: the nonces come from the Sentry, already encrypted, in a
 * table the runner passes in `nonces`. Each entry is sealed for one IV of the
 * channel, and the table's IVs follow one another. For each round the test
 * takes the channel's next IV, as before, and looks for the entry made for
 * it. If there is one, the GPU decrypts the Sentry's nonce. If not, the test
 * uses a nonce of its own, so that the channel's IVs stay in step with the
 * GPU's, and flags the round OWN_NONCE. The test never sees a Sentry's nonce
 * in the clear and does not decrypt the answer: the Sentry checks it, from
 * the records in `crypto`.
 */
#define UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE    0x40

/*
 * DOORBELL and MARKER only: a probe round, for a Sentry that withheld the
 * channel's host-to-GPU key from the host (../spdm-relay, key package). The
 * GPU encrypts the marker and nothing else: no IV of the channel's is taken,
 * and nothing is decrypted, so the round cannot fail on the GPU. The record
 * (`crypto`) holds the marker in place of the answer, and in place of the
 * nonce, 16 bytes the host sealed with its own host-to-GPU key for the
 * channel, with an IV no real message uses (counter 0, the other eight bytes
 * 0xff), and their plain text. It is never sent to the GPU. With the record
 * the Sentry can check, before any nonce, that the channel is the one whose
 * key it withheld, and that the host's key for it is not the real one.
 */
#define UVM_TEST_DBLV_GATE_MODE_PROBE           0x80

/*
 * SENTRY_NONCE only: never the test's own nonce. When the channel's key is
 * withheld from the host, a nonce the host seals fails on the GPU, which
 * stops the channel. So a round whose IV has no nonce in the table queues
 * no decryption, is flagged NO_NONCE, and ends the run. The CPU has then
 * taken an IV the GPU has not used: the channel's IVs are out of step until
 * nvidia-uvm is loaded again.
 */
#define UVM_TEST_DBLV_GATE_MODE_STRICT          0x100

/*
 * DOORBELL only: live rounds. Each round's nonce comes from the Sentry while
 * the round waits, through a mailbox in the runner's memory (`mailbox`),
 * which a thread of the runner connects to the Sentry over the network.
 * For each round the test takes the channel's next IV, queues the round with
 * its doorbell held, and posts the IV in the mailbox (ready). The Sentry
 * seals a fresh nonce for that IV and sends it, starting its clock. The
 * test, spinning, finds the sealed nonce in the mailbox, puts it in place and
 * rings the doorbell. When the answer's tag appears it posts the answer, and
 * the runner's thread sends it back. The Sentry stops its clock and checks
 * the answer. The test stamps each step with its clock, the same one the
 * runner reads, so that the Sentry's time can be split up.
 *
 * Once a round is queued, its decryption is waiting on the GPU: a nonce
 * sealed for its IV must come. If none comes in the time allowed, the test
 * seals one of its own, as for SENTRY_NONCE, and flags the round OWN_NONCE.
 * With STRICT it cannot (the host may not hold the key): the round is rung
 * with nothing the GPU can open, which stops the channel, and the run ends.
 * So in strict use the Sentry must always answer a ready.
 *
 * Not with SENTRY_NONCE or PROBE. The run is `rounds` rounds long: runner
 * and Sentry agree the number beforehand.
 *
 * With PLAIN_DOORBELL the same, with nothing sealed: the Sentry sends the
 * nonce in the clear in `down.cipher`, the IV is a stand-in (the round's
 * number in the counter, the rest zero), and the answer in `up.cipher` is
 * the nonce as the GPU copied it, its tag zero. A nonce that does not come
 * in time is replaced by one of the test's own, flagged OWN_NONCE.
 */
#define UVM_TEST_DBLV_GATE_MODE_LIVE            0x200

/*
 * Step 4, without Confidential Computing: the doorbell round, with plain
 * copies in place of the decryption and the encryption. The round is queued
 * with its doorbell held back, as in step 3, by a second hook in the
 * driver's ordinary launch (apply_to_driver.py): GPPut is written, the
 * doorbell is not. Then the copy engine copies the nonce from host memory
 * into GPU memory, flushes within the GPU, and copies it back out to host
 * memory. The CPU watches for the nonce to appear there. With MARKER, a
 * plain semaphore release to host memory comes first.
 *
 * It measures the same path as step 3 less the AES-GCM, and so the
 * encryption's share of step 3's time. It proves nothing about the GPU's
 * identity: with no keys, the host could answer for the GPU. For timing
 * only. With NO_BARRIER (no flush after the marker or the first copy) and
 * LIVE. Not with SENTRY_NONCE, PROBE, STRICT or `crypto`.
 */
#define UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL  0x400

/*
 * For the secure copy and both doorbells: the channel the round runs on. The
 * low 8 bits are the kind of channel. Bits 8 to 15, if not zero, are one more
 * than the index of the channel in the driver's pool for that kind; zero lets
 * the driver choose, as it does for its own work.
 */
#define UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU   0
#define UVM_TEST_DBLV_GATE_CHANNEL_GPU_TO_CPU   1
#define UVM_TEST_DBLV_GATE_CHANNEL_KIND(c)      ((c) & 0xff)
#define UVM_TEST_DBLV_GATE_CHANNEL_INDEX(c)     (((c) >> 8) & 0xff)    /* 0: the driver chooses */
#define UVM_TEST_DBLV_GATE_CHANNEL_PICK(kind, index) ((kind) | (((index) + 1) << 8))

/* per-round flags */
#define UVM_TEST_DBLV_GATE_FLAG_NOT_HELD        0x1  /* the GPU passed the gate before it was opened */
#define UVM_TEST_DBLV_GATE_FLAG_ARM_TIMEOUT     0x2  /* the GPU never reported reaching the gate */
#define UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT    0x4  /* the GPU did not finish after the gate was opened */
#define UVM_TEST_DBLV_GATE_FLAG_MISMATCH        0x8  /* the data copied out is not the nonce */
#define UVM_TEST_DBLV_GATE_FLAG_AUTH_FAIL       0x10 /* the CPU could not decrypt the GPU's answer */
#define UVM_TEST_DBLV_GATE_FLAG_NO_HOLD         0x20 /* DOORBELL: the driver rang the doorbell itself */
#define UVM_TEST_DBLV_GATE_FLAG_OWN_NONCE       0x40 /* SENTRY_NONCE: the table had no nonce for the
                                                        round's IV, so the test used its own */
#define UVM_TEST_DBLV_GATE_FLAG_NO_NONCE        0x80 /* STRICT: the table had no nonce for the round's
                                                        IV; nothing was decrypted, and the run ends */

/* One round's result, written by the test into the runner's memory. */
typedef struct
{
    NvU64     submit_ns;    /* submit until the GPU reaches the gate, or for DOORBELL,
                               how long queuing the round took */
    NvU64     gate_ns;      /* gate opened (DOORBELL: doorbell rung) until the marker appears */
    NvU64     copy_ns;      /* gate opened until the nonce is copied out, or for the secure
                               copy and the doorbell, until the encrypted answer's tag is in
                               host memory */
    NvU32     flags;        /* per-round flags */
    NvU32     channel_id;   /* the hardware channel the round ran on (secure copy and doorbell) */
    NvU32     runlist_id;   /* its runlist, which belongs to one engine */
    NvU32     ce_index;     /* the copy engine of the channel's pool */
    NvU32     channel_index;/* the channel's index in its pool */
    NvU32     gpfifo_put;   /* the slot of the channel's queue the round's work went into */
} UVM_TEST_DBLV_GATE_ROUND;

#define UVM_TEST_DBLV_GATE_ROUND_SIZE           48

/*
 * Sixteen bytes sealed with AES-256-GCM under one of the channel's keys, as
 * the copy engine reads or writes them. The IV is the driver's, byte for
 * byte (UvmCslIv). On Blackwell a copy-engine channel's IV mask is zero, so
 * these are also the bytes given to AES-GCM: a counter in the first four,
 * least significant first, and a count of IV rotations in the other eight.
 * There is no associated data.
 */
typedef struct
{
    NvU8      iv[12];
    NvU8      cipher[16];
    NvU8      tag[16];
    NvU32     reserved;     /* zero */
} UVM_TEST_DBLV_GATE_SEALED;

#define UVM_TEST_DBLV_GATE_SEALED_SIZE          48

/*
 * DOORBELL only: what went to the GPU and what came back, for one round,
 * written into the runner's memory if it asks. From these the Sentry finds
 * the channel's keys, and checks its nonces' answers.
 */
typedef struct
{
    UVM_TEST_DBLV_GATE_SEALED nonce;    /* the nonce as the GPU decrypted it (host-to-GPU key) */
    UVM_TEST_DBLV_GATE_SEALED answer;   /* the answer as the GPU encrypted it (GPU-to-host key) */
    NvU8      plain[16];    /* the test's own nonce in the clear; zero for a Sentry's */
    NvU32     key_version;  /* the driver's key version for the channel's pool */
    NvU32     from_sentry;  /* 1 if the nonce was the Sentry's */
} UVM_TEST_DBLV_GATE_CRYPTO;

#define UVM_TEST_DBLV_GATE_CRYPTO_SIZE          120

/*
 * LIVE only: the mailbox between the test and the runner's network thread,
 * in the runner's memory, locked. Each side writes its sequence number last,
 * after what it guards, and the other reads the number first. `down_seq`
 * follows `down` in memory, so one RDMA write can carry both, the number
 * last. The reader
 * must take ready_iv and t_ready_ns as soon as ready_seq changes: once the
 * round's answer is posted, the next round's ready overwrites them. Times
 * are the raw monotonic clock in nanoseconds (CLOCK_MONOTONIC_RAW in user
 * space).
 */
typedef struct
{
    /* runner to test */
    UVM_TEST_DBLV_GATE_SEALED down;     /* the sealed nonce, with the IV it was sealed for */
    NvU32     down_seq;     /* the round, from 1, that `down` is the Sentry's nonce for */
    NvU32     down_reserved;

    /* test to runner */
    NvU32     ready_seq;    /* the round, from 1, that is queued and waits for its nonce */
    NvU32     answer_seq;   /* the round whose answer is in `up` */
    NvU8      ready_iv[12]; /* the IV the GPU will open that round's nonce with */
    NvU32     answer_flags; /* the round's flags */
    UVM_TEST_DBLV_GATE_SEALED up;       /* the GPU's answer, with its IV */
    NvU64     t_ready_ns;   /* the round was queued and posted */
    NvU64     t_seen_ns;    /* the test found the nonce */
    NvU64     t_ring_ns;    /* the test rang the doorbell */
    NvU64     t_answer_ns;  /* the answer's tag appeared */
} UVM_TEST_DBLV_GATE_MAILBOX;

#define UVM_TEST_DBLV_GATE_MAILBOX_SIZE         160

typedef struct
{
    NvU32     mode;             /* In: mode bits, at least one */
    NvU32     rounds;           /* In: 1..UVM_TEST_DBLV_GATE_MAX_ROUNDS */
    NvU64     park_us;          /* In: time to leave the GPU parked on the gate, or queued
                                   before the doorbell */
    NvU64     timeout_ms;       /* In: limit for each wait; 0 means 2000 */
    NvU64     results;          /* In: address in the runner of `rounds` UVM_TEST_DBLV_GATE_ROUND,
                                   locked in memory: the test will not wait for a page */
    NvU32     rounds_done;      /* Out: rounds whose results were written */
    NvU32     conf_computing;   /* Out: 1 if Confidential Computing is on */
    NvU32     channel;          /* In: UVM_TEST_DBLV_GATE_CHANNEL_*, secure copy and doorbell only */
    NV_STATUS rmStatus;         /* Out */
    NvU64     crypto;           /* In: DOORBELL only: address in the runner of `rounds`
                                   UVM_TEST_DBLV_GATE_CRYPTO, locked in memory; or 0 */
    NvU64     nonces;           /* In: SENTRY_NONCE only: address in the runner of `nonce_count`
                                   UVM_TEST_DBLV_GATE_SEALED for consecutive IVs, locked in memory */
    NvU32     nonce_count;      /* In: SENTRY_NONCE only: 1..UVM_TEST_DBLV_GATE_MAX_ROUNDS */
    NvU32     reserved;         /* In: zero */
    NvU64     mailbox;          /* In: LIVE only: address in the runner of a UVM_TEST_DBLV_GATE_MAILBOX,
                                   locked in memory, zeroed */
} UVM_TEST_DBLV_GATE_PARAMS;

/* Small enough for the driver to keep on its stack. */
#define UVM_TEST_DBLV_GATE_PARAMS_SIZE          80

#endif /* __UVM_DBLV_GATE_IOCTL_H__ */
