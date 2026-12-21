/*
 * DBLV semaphore-gate experiment: kernel side.
 *
 * A built-in test for NVIDIA's open nvidia-uvm module. It answers three
 * questions on a single GPU, with no network card:
 *
 *   1. Can a channel be parked on a semaphore in host memory, and woken by
 *      one write to that memory?
 *   2. How long does the wake take, and how long does a copy-engine round
 *      after it take?
 *   3. How long can the channel stay parked before the firmware objects?
 *
 * It is modeled on test_semaphore_acquire() in the driver's uvm_host_test.c,
 * which parks a channel for 10 ms. This file adds timing, a copy-engine round
 * behind the gate, and a variable park time.
 *
 * One round, in one push:
 *
 *     release  A = seq        the GPU reports that it reached the gate
 *     acquire  B >= seq       the gate; the CPU opens it by writing B
 *     release  C = seq        optional marker, straight after the gate
 *     copy     in  -> vid     optional copy-engine round: host memory to GPU
 *     copy     vid -> out     memory and back to host memory
 *
 * The nonce is written to "in" only after the GPU is parked, as a network
 * card would deliver it. If the gate did not hold, "out" receives stale data
 * and the round is flagged.
 *
 * Step 1 cannot run in Confidential Computing mode. There the GPU may not
 * write host memory in the clear at all: on Verda, December 11, 2026, a
 * plain semaphore release to host memory (the driver's own host test) ended
 * in an MMU fault of type FAULT_CC_VIOLATION, and the GPU needed a reboot.
 * Step 2 therefore signals only through the copy engine's encrypted writes:
 *
 *     encrypt  -> parked      the GPU reports that it reached the gate
 *     acquire  B >= seq       the gate; the CPU opens it by writing B
 *     encrypt  -> marker      optional marker, straight after the gate
 *     decrypt  in  -> secret  the copy engine decrypts the nonce into protected
 *                             GPU memory, and checks its authentication tag
 *     encrypt  secret -> out  and encrypts it back out to host memory, with a tag
 *
 * The CPU zeroes each authentication tag beforehand and watches for it to
 * change. The keys are the channel's own, which the driver set up from the
 * SPDM session with the GPU. The CPU reserves the channel's next encryption
 * IV while it builds the round, but encrypts the nonce only after the GPU is
 * parked, as a network card would deliver it. Once the round is over, the
 * CPU decrypts all three of the GPU's writes, and compares the answer with
 * the nonce. The time reported is from opening the gate until the answer's
 * tag appears in host memory.
 *
 * On Verda, later the same day, the GPU's wait on B faulted too: in this
 * mode the GPU may not read host memory in the clear either. So step 2
 * cannot work on a real GPU. Step 3 drops the gate in host memory:
 *
 *     encrypt  -> marker      optional: the first thing the round does
 *     decrypt  in  -> secret  the nonce, already in host memory
 *     encrypt  secret -> out  the answer, with a tag
 *
 * The round is queued on the GPU with its doorbell held back, by a hook
 * that apply_to_driver.py adds to the driver's work launch. The nonce is in
 * place before the round is queued, so that a round that starts early is
 * flagged, and does not fail. The CPU then rings the channel's doorbell, as
 * the driver itself does for its work launch channel. The time reported is
 * from the doorbell until the answer's tag appears in host memory.
 *
 * The nonce can also come from the Sentry (SENTRY_NONCE). The Sentry holds
 * the SPDM session's keys, and so the channel's, and seals each nonce for
 * one IV of the channel ahead of time. The test then passes the Sentry's
 * ciphertext and tag to the GPU as they are, and records the GPU's answer
 * for the Sentry to check. The host never has the nonce in the clear.
 *
 * Where the Sentry withheld the channel's host-to-GPU key from the host
 * (../spdm-relay, key package), the test cannot seal a nonce the GPU accepts.
 * A probe round (PROBE) then lets the Sentry check the channel and the
 * host's key without risk to the channel, and STRICT stops a run rather
 * than fall back to a nonce of the test's own.
 *
 * In a live round (LIVE) the nonce comes from the Sentry while the round
 * waits, through a mailbox in the runner's memory that a thread of the
 * runner connects to the Sentry over the network. The Sentry times the
 * round from sending the nonce to receiving the answer.
 *
 * Step 4 runs step 3's round without Confidential Computing, with plain
 * copies in place of the decryption and the encryption:
 *
 *     release  C = seq        optional marker: the first thing the round does
 *     copy     in  -> vid     the nonce, from host memory into GPU memory
 *     copy     vid -> out     and back out to host memory
 *
 * queued with its doorbell held back by a second hook, in the driver's
 * ordinary launch, and rung by the CPU. It times the same path less the
 * AES-GCM, live rounds included. With no keys it proves nothing about the
 * GPU's identity: it is for timing only.
 *
 * Written against NVIDIA open-gpu-kernel-modules 620.85.02. Install it into
 * a driver tree with apply_to_driver.py.
 */

#include "uvm_global.h"
#include "uvm_common.h"
#include "uvm_hal.h"
#include "uvm_push.h"
#include "uvm_test.h"
#include "uvm_va_space.h"
#include "uvm_mem.h"
#include "uvm_rm_mem.h"
#include "uvm_channel.h"
#include "uvm_conf_computing.h"
#include "uvm_dblv_gate_ioctl.h"

#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/random.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>

// The three semaphores sit on separate cache lines of one page.
#define DBLV_SEM_BYTES          4096
#define DBLV_SEM_A_OFFSET       0
#define DBLV_SEM_B_OFFSET       64
#define DBLV_SEM_C_OFFSET       128

// The secure copy's buffer in host memory. Each piece sits in its own 32-byte
// sector, as the copy engine requires for transfers this small.
#define DBLV_CRYPT_BYTES        4096
#define DBLV_IN_CIPHER          0       // the encrypted nonce
#define DBLV_IN_TAG             64      // its authentication tag
#define DBLV_OUT_CIPHER         128     // the GPU's encrypted answer
#define DBLV_OUT_TAG            192     // its authentication tag
#define DBLV_NONCE_PLAIN        256     // the nonce, before the CPU encrypts it
#define DBLV_ANSWER_PLAIN       320     // the answer, after the CPU decrypts it
#define DBLV_PARKED_CIPHER      384     // the GPU's encrypted "parked" signal
#define DBLV_PARKED_TAG         448
#define DBLV_MARKER_CIPHER      512     // the GPU's encrypted marker after the gate
#define DBLV_MARKER_TAG         576
#define DBLV_SIGNAL_PLAIN       640     // either signal, after the CPU decrypts it
#define DBLV_CRYPT_USED         704

// Where in protected GPU memory the two signals are encrypted from. Their
// content does not matter: only that they arrive, and decrypt.
#define DBLV_SECRET_SIGNAL      256

// Same size as the driver's own copy-engine test buffers (UVM_BIG_PAGE_SIZE).
#define DBLV_BUF_BYTES          (64 * 1024)
#define DBLV_NONCE_BYTES        16

#define DBLV_DEFAULT_TIMEOUT_MS 2000ull
#define DBLV_MAX_TIMEOUT_MS     60000ull

// Spin without yielding for this long after opening the gate, so that the
// timestamps are as fine as the clock read allows. Yield after that.
#define DBLV_TIGHT_SPIN_NS      (2ull * NSEC_PER_MSEC)

typedef struct
{
    uvm_rm_mem_t *sem_mem;
    NvU32 *sem_a;
    NvU32 *sem_b;
    NvU32 *sem_c;
    NvU64 sem_gpu_va;

    uvm_mem_t *in_mem;
    uvm_mem_t *out_mem;
    uvm_rm_mem_t *vid_mem;
    NvU64 *in_cpu;
    NvU64 *out_cpu;
    uvm_gpu_address_t in_gpu;
    uvm_gpu_address_t out_gpu;
    uvm_gpu_address_t vid_gpu;

    // Secure copy only
    uvm_mem_t *crypt_mem;               // unprotected host memory, see DBLV_IN_CIPHER and the rest
    uvm_mem_t *secret_mem;              // protected GPU memory
    NvU8 *crypt_cpu;
    uvm_gpu_address_t crypt_gpu;
    uvm_gpu_address_t secret_gpu;
} dblv_gate_bufs_t;

// Kept from one run to the next, so that a run's first round finds its
// buffers, and the driver's channels, already set up. While the buffers are
// kept, the test holds the GPU, as a registered process would. That keeps
// the driver from tearing down its GPU state, channels included, when the
// last runner exits. One run at a time.
typedef struct
{
    uvm_gpu_t *gpu;                     // held while set, released by dblv_gate_drop_warm()'s caller
    bool allocated;
    bool have_copy;
    bool have_secure;
    dblv_gate_bufs_t bufs;
} dblv_gate_warm_t;

static DEFINE_MUTEX(g_dblv_gate_lock);
static dblv_gate_warm_t g_dblv_gate_warm;

static uvm_gpu_address_t dblv_at(uvm_gpu_address_t address, NvU64 offset)
{
    address.address += offset;
    return address;
}

static void dblv_gate_free(dblv_gate_bufs_t *bufs)
{
    uvm_mem_free(bufs->secret_mem);
    uvm_mem_free(bufs->crypt_mem);
    uvm_rm_mem_free(bufs->vid_mem);
    uvm_mem_free(bufs->out_mem);
    uvm_mem_free(bufs->in_mem);
    uvm_rm_mem_free(bufs->sem_mem);
    memset(bufs, 0, sizeof(*bufs));
}

static NV_STATUS dblv_gate_alloc_sysmem(uvm_gpu_t *gpu, uvm_mem_t **mem_out)
{
    // Under Confidential Computing the buffers must be unprotected memory
    // that both the CPU and the GPU can reach, as in the driver's own tests.
    if (g_uvm_global.conf_computing_enabled)
        return uvm_mem_alloc_sysmem_dma_and_map_cpu_kernel(DBLV_BUF_BYTES, gpu, current->mm, mem_out);

    return uvm_mem_alloc_sysmem_and_map_cpu_kernel(DBLV_BUF_BYTES, current->mm, mem_out);
}

// Buffers for the secure copy, allocated as the driver's own
// encryption tests allocate theirs (uvm_ce_test.c).
static NV_STATUS dblv_gate_alloc_secure(uvm_gpu_t *gpu, dblv_gate_bufs_t *bufs)
{
    NV_STATUS status;

    status = uvm_mem_alloc_sysmem_dma_and_map_cpu_kernel(DBLV_CRYPT_BYTES, gpu, current->mm, &bufs->crypt_mem);
    if (status != NV_OK)
        return status;

    status = uvm_mem_map_gpu_kernel(bufs->crypt_mem, gpu);
    if (status != NV_OK)
        return status;

    status = uvm_mem_alloc_vidmem(DBLV_BUF_BYTES, gpu, &bufs->secret_mem);
    if (status != NV_OK)
        return status;

    status = uvm_mem_map_gpu_kernel(bufs->secret_mem, gpu);
    if (status != NV_OK)
        return status;

    bufs->crypt_cpu = uvm_mem_get_cpu_addr_kernel(bufs->crypt_mem);
    bufs->crypt_gpu = uvm_mem_gpu_address_virtual_kernel(bufs->crypt_mem, gpu);
    bufs->secret_gpu = uvm_mem_gpu_address_virtual_kernel(bufs->secret_mem, gpu);
    memset(bufs->crypt_cpu, 0, DBLV_CRYPT_BYTES);

    return NV_OK;
}

static NV_STATUS dblv_gate_alloc(uvm_gpu_t *gpu, bool want_copy, bool want_secure, dblv_gate_bufs_t *bufs)
{
    NV_STATUS status;
    NvU8 *sem_cpu;

    memset(bufs, 0, sizeof(*bufs));

    // RM-allocated system memory, mapped in the part of the GPU address space
    // that channel semaphore methods can address. uvm_host_test.c falls back
    // to the same kind of allocation.
    status = uvm_rm_mem_alloc_and_map_cpu(gpu, UVM_RM_MEM_TYPE_SYS, DBLV_SEM_BYTES, 0, &bufs->sem_mem);
    if (status != NV_OK) {
        UVM_TEST_PRINT("dblv gate: semaphore allocation failed: %s\n", nvstatusToString(status));
        return status;
    }

    bufs->sem_gpu_va = uvm_rm_mem_get_gpu_uvm_va(bufs->sem_mem, gpu);
    if (bufs->sem_gpu_va + DBLV_SEM_BYTES > gpu->parent->max_host_va) {
        UVM_TEST_PRINT("dblv gate: semaphore VA 0x%llx is above the channel limit 0x%llx\n",
                       bufs->sem_gpu_va,
                       gpu->parent->max_host_va);
        status = NV_ERR_INVALID_ADDRESS;
        goto error;
    }

    sem_cpu = uvm_rm_mem_get_cpu_va(bufs->sem_mem);
    memset(sem_cpu, 0, DBLV_SEM_BYTES);
    bufs->sem_a = (NvU32 *)(sem_cpu + DBLV_SEM_A_OFFSET);
    bufs->sem_b = (NvU32 *)(sem_cpu + DBLV_SEM_B_OFFSET);
    bufs->sem_c = (NvU32 *)(sem_cpu + DBLV_SEM_C_OFFSET);

    if (want_secure) {
        status = dblv_gate_alloc_secure(gpu, bufs);
        if (status != NV_OK)
            goto error;
    }

    if (!want_copy)
        return NV_OK;

    status = dblv_gate_alloc_sysmem(gpu, &bufs->in_mem);
    if (status != NV_OK)
        goto error;

    status = dblv_gate_alloc_sysmem(gpu, &bufs->out_mem);
    if (status != NV_OK)
        goto error;

    // GPU memory with a virtual address in the driver's own address space,
    // allocated the way uvm_ce_test.c does it.
    status = uvm_rm_mem_alloc(gpu, UVM_RM_MEM_TYPE_GPU, DBLV_BUF_BYTES, 0, &bufs->vid_mem);
    if (status != NV_OK)
        goto error;

    status = uvm_mem_map_gpu_kernel(bufs->in_mem, gpu);
    if (status != NV_OK)
        goto error;

    status = uvm_mem_map_gpu_kernel(bufs->out_mem, gpu);
    if (status != NV_OK)
        goto error;

    bufs->in_cpu = uvm_mem_get_cpu_addr_kernel(bufs->in_mem);
    bufs->out_cpu = uvm_mem_get_cpu_addr_kernel(bufs->out_mem);
    bufs->in_gpu = uvm_mem_gpu_address_virtual_kernel(bufs->in_mem, gpu);
    bufs->out_gpu = uvm_mem_gpu_address_virtual_kernel(bufs->out_mem, gpu);
    bufs->vid_gpu = uvm_rm_mem_get_gpu_va(bufs->vid_mem, gpu, false);

    // "in" must never be zero, so that a copy that runs before the gate opens
    // leaves a visible, non-zero, stale value in "out".
    bufs->in_cpu[0] = 0x5a5a5a5a5a5a5a5aull;
    bufs->in_cpu[1] = 0xa5a5a5a5a5a5a5a5ull;
    bufs->out_cpu[0] = 0;
    bufs->out_cpu[1] = 0;

    return NV_OK;

error:
    UVM_TEST_PRINT("dblv gate: buffer set-up failed: %s\n", nvstatusToString(status));
    dblv_gate_free(bufs);
    return status;
}

// Note which channel, engine and queue slot a round's work used.
static void dblv_note_channel(UVM_TEST_DBLV_GATE_ROUND *round, uvm_channel_t *channel)
{
    round->channel_id = channel->channel_info.hwChannelId;
    round->runlist_id = channel->channel_info.hwRunlistId;
    round->ce_index = channel->pool->engine_index;
    round->channel_index = uvm_channel_index_in_pool(channel);
    round->gpfifo_put = channel->cpu_put;
}

// Each run starts from the same state, whatever the last run left. In
// particular semaphore B, which a run's rounds count up from 1.
static void dblv_gate_reset(dblv_gate_bufs_t *bufs)
{
    memset(uvm_rm_mem_get_cpu_va(bufs->sem_mem), 0, DBLV_SEM_BYTES);

    if (bufs->in_cpu) {
        bufs->in_cpu[0] = 0x5a5a5a5a5a5a5a5aull;
        bufs->in_cpu[1] = 0xa5a5a5a5a5a5a5a5ull;
        bufs->out_cpu[0] = 0;
        bufs->out_cpu[1] = 0;
    }

    if (bufs->crypt_cpu)
        memset(bufs->crypt_cpu, 0, DBLV_CRYPT_BYTES);

    mb();
}

// Find or set up the kept buffers for this run. The caller holds
// g_dblv_gate_lock and the va_space lock, and has dropped buffers kept for
// any other GPU.
static NV_STATUS dblv_gate_warm_up(uvm_gpu_t *gpu, bool want_copy, bool want_secure, dblv_gate_bufs_t **bufs_out)
{
    dblv_gate_warm_t *warm = &g_dblv_gate_warm;
    NV_STATUS status;

    // Buffers of another kind are replaced. The hold on the GPU stays.
    if (warm->allocated && (warm->have_copy != want_copy || warm->have_secure != want_secure)) {
        dblv_gate_free(&warm->bufs);
        warm->allocated = false;
    }

    if (!warm->allocated) {
        status = dblv_gate_alloc(gpu, want_copy, want_secure, &warm->bufs);
        if (status != NV_OK)
            return status;
        warm->allocated = true;
        warm->have_copy = want_copy;
        warm->have_secure = want_secure;
    }

    // This process holds the GPU now, so one more hold is allowed.
    if (!warm->gpu) {
        uvm_gpu_retain(gpu);
        warm->gpu = gpu;
    }

    dblv_gate_reset(&warm->bufs);
    *bufs_out = &warm->bufs;
    return NV_OK;
}

// Free the kept buffers, and return the GPU they held, or NULL. The caller
// holds g_dblv_gate_lock, and releases the GPU once it holds no va_space
// lock: the release takes the driver's global lock, which comes first.
static uvm_gpu_t *dblv_gate_drop_warm(void)
{
    uvm_gpu_t *gpu = g_dblv_gate_warm.gpu;

    if (g_dblv_gate_warm.allocated)
        dblv_gate_free(&g_dblv_gate_warm.bufs);
    memset(&g_dblv_gate_warm, 0, sizeof(g_dblv_gate_warm));
    return gpu;
}

// Called as nvidia-uvm unloads, once no call can come in. apply_to_driver.py
// adds the call to uvm_exit().
void uvm_dblv_gate_exit(void)
{
    uvm_gpu_t *gpu;

    mutex_lock(&g_dblv_gate_lock);
    gpu = dblv_gate_drop_warm();
    mutex_unlock(&g_dblv_gate_lock);

    if (gpu)
        uvm_gpu_release(gpu);
}

// Leave the GPU parked for park_us. Short parks busy-wait so that they are
// exact. Long parks sleep in pieces, and stop early on a signal or when the
// driver has recorded a fatal error.
static NV_STATUS dblv_gate_park(NvU64 park_us)
{
    NvU64 remaining_ms;

    if (park_us == 0)
        return NV_OK;

    if (park_us < 1000) {
        udelay((unsigned long)park_us);
        return NV_OK;
    }

    if (park_us < 20000) {
        usleep_range((unsigned long)park_us, (unsigned long)park_us + 100);
        return NV_OK;
    }

    remaining_ms = park_us / 1000;
    while (remaining_ms > 0) {
        unsigned int chunk_ms = remaining_ms > 100 ? 100 : (unsigned int)remaining_ms;

        if (msleep_interruptible(chunk_ms) != 0)
            return NV_ERR_SIGNAL_PENDING;

        if (uvm_global_get_status() != NV_OK)
            return uvm_global_get_status();

        remaining_ms -= chunk_ms;
    }

    return NV_OK;
}

// Step 1: plain semaphores and plain copies. Not for Confidential Computing.
static NV_STATUS dblv_gate_round_plain(uvm_gpu_t *gpu,
                                       dblv_gate_bufs_t *bufs,
                                       NvU32 mode,
                                       NvU64 park_us,
                                       NvU64 timeout_ns,
                                       NvU32 seq,
                                       NvU64 *submit_ns,
                                       NvU64 *gate_ns,
                                       NvU64 *copy_ns,
                                       NvU32 *flags)
{
    uvm_push_t push;
    NV_STATUS status;
    NV_STATUS wait_status;
    const bool want_marker = (mode & UVM_TEST_DBLV_GATE_MODE_MARKER) != 0;
    const bool want_copy = (mode & UVM_TEST_DBLV_GATE_MODE_COPY) != 0;
    NvU64 nonce[2] = {0, 0};
    NvU64 t_submit;
    NvU64 t_open = 0;
    NvU64 now;
    NvU64 t_marker = 0;
    NvU64 t_copy = 0;

    *submit_ns = 0;
    *gate_ns = 0;
    *copy_ns = 0;
    *flags = 0;

    if (want_copy) {
        // A nonce half of zero, or one equal to the stale value, would make
        // the checks below ambiguous.
        do {
            get_random_bytes(nonce, sizeof(nonce));
        } while (nonce[0] == 0 || nonce[1] == 0 || nonce[1] == READ_ONCE(bufs->in_cpu[1]));

        WRITE_ONCE(bufs->out_cpu[0], 0);
        WRITE_ONCE(bufs->out_cpu[1], 0);
        mb();
    }

    status = uvm_push_begin(gpu->channel_manager,
                            UVM_CHANNEL_TYPE_GPU_INTERNAL,
                            &push,
                            "dblv gate round %u",
                            seq);
    if (status != NV_OK)
        return status;

    gpu->parent->host_hal->semaphore_release(&push, bufs->sem_gpu_va + DBLV_SEM_A_OFFSET, seq);
    gpu->parent->host_hal->semaphore_acquire(&push, bufs->sem_gpu_va + DBLV_SEM_B_OFFSET, seq);

    if (want_marker) {
        // No wait-for-idle or memory barrier before this release: it should
        // show the bare time to pass the gate.
        uvm_push_set_flag(&push, UVM_PUSH_FLAG_NEXT_MEMBAR_NONE);
        gpu->parent->host_hal->semaphore_release(&push, bufs->sem_gpu_va + DBLV_SEM_C_OFFSET, seq);
    }

    if (want_copy) {
        gpu->parent->ce_hal->memcopy(&push, bufs->vid_gpu, bufs->in_gpu, DBLV_NONCE_BYTES);
        gpu->parent->ce_hal->memcopy(&push, bufs->out_gpu, bufs->vid_gpu, DBLV_NONCE_BYTES);
    }

    t_submit = ktime_get_raw_ns();
    uvm_push_end(&push);

    // Wait for the GPU to report that it reached the gate. Each loop reads
    // the memory first and the clock second, so that an interrupt between
    // the two can only make a time longer, never shorter.
    for (;;) {
        const bool parked = READ_ONCE(*bufs->sem_a) == seq;

        now = ktime_get_raw_ns();

        if (parked)
            break;

        if (now - t_submit > timeout_ns) {
            *flags |= UVM_TEST_DBLV_GATE_FLAG_ARM_TIMEOUT;
            status = NV_ERR_TIMEOUT;
            goto open_and_wait;
        }

        if (now - t_submit > DBLV_TIGHT_SPIN_NS)
            cond_resched();
    }
    *submit_ns = now - t_submit;

    status = dblv_gate_park(park_us);

    // The gate must still be closed.
    if (want_marker && READ_ONCE(*bufs->sem_c) == seq)
        *flags |= UVM_TEST_DBLV_GATE_FLAG_NOT_HELD;
    if (want_copy && READ_ONCE(bufs->out_cpu[1]) != 0)
        *flags |= UVM_TEST_DBLV_GATE_FLAG_NOT_HELD;

    if (status != NV_OK)
        goto open_and_wait;

    // Deliver the nonce, then open the gate, in the order a network card
    // would write them.
    if (want_copy) {
        WRITE_ONCE(bufs->in_cpu[0], nonce[0]);
        WRITE_ONCE(bufs->in_cpu[1], nonce[1]);
        mb();
    }

    t_open = ktime_get_raw_ns();
    WRITE_ONCE(*bufs->sem_b, seq);
    mb();

    for (;;) {
        // The GPU writes the marker before it copies. Reading the copy
        // first means the copy can never appear to finish before the marker.
        const bool copied = want_copy && READ_ONCE(bufs->out_cpu[1]) == nonce[1];
        const bool marked = want_marker && READ_ONCE(*bufs->sem_c) == seq;

        now = ktime_get_raw_ns();

        if (copied && t_copy == 0)
            t_copy = now;

        if (marked && t_marker == 0)
            t_marker = now;

        if ((!want_marker || t_marker != 0) && (!want_copy || t_copy != 0))
            break;

        if (now - t_open > timeout_ns) {
            *flags |= UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT;
            status = NV_ERR_TIMEOUT;
            break;
        }

        if (now - t_open > DBLV_TIGHT_SPIN_NS)
            cond_resched();
    }

    if (t_marker != 0)
        *gate_ns = t_marker - t_open;
    if (t_copy != 0)
        *copy_ns = t_copy - t_open;

open_and_wait:
    // Whatever happened, leave the gate open and let the push finish before
    // the buffers are reused or freed.
    WRITE_ONCE(*bufs->sem_b, seq);
    mb();

    wait_status = uvm_push_wait(&push);
    if (status == NV_OK)
        status = wait_status;

    if (want_copy && status == NV_OK) {
        if (READ_ONCE(bufs->out_cpu[0]) != nonce[0] || READ_ONCE(bufs->out_cpu[1]) != nonce[1])
            *flags |= UVM_TEST_DBLV_GATE_FLAG_MISMATCH;
    }

    return status;
}

// True once the GPU has written a 16-byte authentication tag that the CPU zeroed.
static bool dblv_tag_written(const NvU8 *tag)
{
    const NvU64 *words = (const NvU64 *)tag;

    return (READ_ONCE(words[0]) | READ_ONCE(words[1])) != 0;
}

// One of the GPU's encrypted writes to host memory, with the IV noted for the CPU.
static void dblv_encrypt_out(uvm_push_t *push,
                             dblv_gate_bufs_t *bufs,
                             NvU64 cipher,
                             NvU64 tag,
                             uvm_gpu_address_t source,
                             UvmCslIv *iv)
{
    uvm_gpu_t *gpu = uvm_push_get_gpu(push);

    uvm_conf_computing_log_gpu_encryption(push->channel, DBLV_NONCE_BYTES, iv);
    gpu->parent->ce_hal->encrypt(push,
                                 dblv_at(bufs->crypt_gpu, cipher),
                                 source,
                                 DBLV_NONCE_BYTES,
                                 dblv_at(bufs->crypt_gpu, tag));
}

// Step 2: Confidential Computing. The GPU writes host memory only encrypted.
static NV_STATUS dblv_gate_round_secure(uvm_gpu_t *gpu,
                                        dblv_gate_bufs_t *bufs,
                                        NvU32 mode,
                                        uvm_channel_type_t channel_type,
                                        NvU64 park_us,
                                        NvU64 timeout_ns,
                                        NvU32 seq,
                                        NvU64 *submit_ns,
                                        NvU64 *gate_ns,
                                        NvU64 *copy_ns,
                                        NvU32 *flags,
                                        uvm_channel_t *chosen,
                                        UVM_TEST_DBLV_GATE_ROUND *where)
{
    uvm_push_t push;
    NV_STATUS status;
    NV_STATUS wait_status;
    const bool want_marker = (mode & UVM_TEST_DBLV_GATE_MODE_MARKER) != 0;
    NvU8 *crypt = bufs->crypt_cpu;
    uvm_gpu_address_t signal_source = dblv_at(bufs->secret_gpu, DBLV_SECRET_SIGNAL);
    NvU64 nonce[2] = {0, 0};
    NvU64 t_submit;
    NvU64 t_open = 0;
    NvU64 now;
    NvU64 t_marker = 0;
    NvU64 t_copy = 0;
    uvm_channel_t *channel;
    UvmCslIv nonce_iv;                  // reserved for the CPU's encryption of the nonce
    UvmCslIv parked_iv;                 // the IVs the GPU's three encryptions will use
    UvmCslIv marker_iv;
    UvmCslIv answer_iv;
    NvU32 key_version;

    *submit_ns = 0;
    *gate_ns = 0;
    *copy_ns = 0;
    *flags = 0;

    do {
        get_random_bytes(nonce, sizeof(nonce));
    } while (nonce[0] == 0 || nonce[1] == 0);

    // Every tag starts at zero, so that the CPU can see the GPU write it.
    memset(crypt, 0, DBLV_CRYPT_USED);
    memcpy(crypt + DBLV_NONCE_PLAIN, nonce, DBLV_NONCE_BYTES);
    mb();

    if (chosen)
        status = uvm_push_begin_on_channel(chosen, &push, "dblv gate secure round %u", seq);
    else
        status = uvm_push_begin(gpu->channel_manager, channel_type, &push, "dblv gate secure round %u", seq);
    if (status != NV_OK)
        return status;

    channel = push.channel;
    dblv_note_channel(where, channel);

    // "Parked", the one way the GPU may write host memory in this mode.
    dblv_encrypt_out(&push, bufs, DBLV_PARKED_CIPHER, DBLV_PARKED_TAG, signal_source, &parked_iv);

    // The gate.
    gpu->parent->host_hal->semaphore_acquire(&push, bufs->sem_gpu_va + DBLV_SEM_B_OFFSET, seq);

    if (want_marker)
        dblv_encrypt_out(&push, bufs, DBLV_MARKER_CIPHER, DBLV_MARKER_TAG, signal_source, &marker_iv);

    // The GPU decrypts with the channel's next IV in its sequence. Reserve
    // that IV now, in order, and use it later, once the nonce exists.
    uvm_conf_computing_acquire_encryption_iv(channel, &nonce_iv);

    // The decrypted nonce must be in GPU memory before it is encrypted.
    uvm_push_set_flag(&push, UVM_PUSH_FLAG_NEXT_MEMBAR_GPU);
    gpu->parent->ce_hal->decrypt(&push,
                                 bufs->secret_gpu,
                                 dblv_at(bufs->crypt_gpu, DBLV_IN_CIPHER),
                                 DBLV_NONCE_BYTES,
                                 dblv_at(bufs->crypt_gpu, DBLV_IN_TAG));

    // The answer, with the default system memory barrier: when its tag is
    // seen, it is in host memory.
    dblv_encrypt_out(&push, bufs, DBLV_OUT_CIPHER, DBLV_OUT_TAG, bufs->secret_gpu, &answer_iv);
    key_version = uvm_channel_pool_key_version(channel->pool);

    t_submit = ktime_get_raw_ns();
    uvm_push_end(&push);

    // Wait for the encrypted "parked". Memory first, clock second.
    for (;;) {
        const bool parked = dblv_tag_written(crypt + DBLV_PARKED_TAG);

        now = ktime_get_raw_ns();

        if (parked)
            break;

        if (now - t_submit > timeout_ns) {
            *flags |= UVM_TEST_DBLV_GATE_FLAG_ARM_TIMEOUT;
            status = NV_ERR_TIMEOUT;
            goto open_and_wait;
        }

        if (now - t_submit > DBLV_TIGHT_SPIN_NS)
            cond_resched();
    }
    *submit_ns = now - t_submit;

    status = dblv_gate_park(park_us);

    // The gate must still be closed.
    if ((want_marker && dblv_tag_written(crypt + DBLV_MARKER_TAG)) || dblv_tag_written(crypt + DBLV_OUT_TAG))
        *flags |= UVM_TEST_DBLV_GATE_FLAG_NOT_HELD;

    if (status != NV_OK)
        goto open_and_wait;

    // Encrypted as the Sentry would encrypt it, with the IV reserved above.
    uvm_conf_computing_cpu_encrypt(channel,
                                   crypt + DBLV_IN_CIPHER,
                                   crypt + DBLV_NONCE_PLAIN,
                                   &nonce_iv,
                                   DBLV_NONCE_BYTES,
                                   crypt + DBLV_IN_TAG);
    mb();

    t_open = ktime_get_raw_ns();
    WRITE_ONCE(*bufs->sem_b, seq);
    mb();

    for (;;) {
        // The marker comes before the answer. Reading the answer first means
        // it can never appear to come before the marker.
        const bool answered = dblv_tag_written(crypt + DBLV_OUT_TAG);
        const bool marked = want_marker && dblv_tag_written(crypt + DBLV_MARKER_TAG);

        now = ktime_get_raw_ns();

        if (answered && t_copy == 0)
            t_copy = now;

        if (marked && t_marker == 0)
            t_marker = now;

        if ((!want_marker || t_marker != 0) && t_copy != 0)
            break;

        if (now - t_open > timeout_ns) {
            *flags |= UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT;
            status = NV_ERR_TIMEOUT;
            break;
        }

        if (now - t_open > DBLV_TIGHT_SPIN_NS)
            cond_resched();
    }

    if (t_marker != 0)
        *gate_ns = t_marker - t_open;
    if (t_copy != 0)
        *copy_ns = t_copy - t_open;

open_and_wait:
    // Whatever happened, leave the gate open and let the push finish before
    // the buffers are reused or freed. If the round never got its nonce, the
    // GPU decrypts stale bytes, fails the tag check, and the push reports an
    // error, which is what should happen.
    WRITE_ONCE(*bufs->sem_b, seq);
    mb();

    wait_status = uvm_push_wait(&push);
    if (status == NV_OK)
        status = wait_status;

    if (status == NV_OK) {
        // All three of the GPU's writes must decrypt, with the IVs noted above.
        // That also checks that the CPU and the GPU kept their IVs in step.
        if (uvm_conf_computing_cpu_decrypt(channel, crypt + DBLV_SIGNAL_PLAIN, crypt + DBLV_PARKED_CIPHER,
                                           &parked_iv, key_version, DBLV_NONCE_BYTES,
                                           crypt + DBLV_PARKED_TAG) != NV_OK ||
            (want_marker &&
             uvm_conf_computing_cpu_decrypt(channel, crypt + DBLV_SIGNAL_PLAIN, crypt + DBLV_MARKER_CIPHER,
                                            &marker_iv, key_version, DBLV_NONCE_BYTES,
                                            crypt + DBLV_MARKER_TAG) != NV_OK) ||
            uvm_conf_computing_cpu_decrypt(channel, crypt + DBLV_ANSWER_PLAIN, crypt + DBLV_OUT_CIPHER,
                                           &answer_iv, key_version, DBLV_NONCE_BYTES,
                                           crypt + DBLV_OUT_TAG) != NV_OK)
            *flags |= UVM_TEST_DBLV_GATE_FLAG_AUTH_FAIL;
        else if (memcmp(crypt + DBLV_ANSWER_PLAIN, nonce, DBLV_NONCE_BYTES) != 0)
            *flags |= UVM_TEST_DBLV_GATE_FLAG_MISMATCH;
    }

    return status;
}

// Step 3: Confidential Computing with no gate in host memory. The round is
// queued on the GPU with its doorbell held back, and the CPU rings it.
// The Sentry's table of sealed nonces, in the runner's memory.
typedef struct
{
    const UVM_TEST_DBLV_GATE_SEALED __user *table;
    NvU32 count;
    NvU32 first;        // the IV counter of the first entry
} dblv_sentry_t;

// The counter in an IV's first four bytes, least significant first.
static NvU32 dblv_iv_counter(const NvU8 *iv)
{
    return (NvU32)iv[0] | ((NvU32)iv[1] << 8) | ((NvU32)iv[2] << 16) | ((NvU32)iv[3] << 24);
}

// Put the Sentry's nonce for this IV in place, if the table has one.
static bool dblv_sentry_take(const dblv_sentry_t *sentry, const UvmCslIv *iv, NvU8 *cipher, NvU8 *tag)
{
    UVM_TEST_DBLV_GATE_SEALED entry;
    const NvU32 index = dblv_iv_counter(iv->iv) - sentry->first;

    if (index >= sentry->count)
        return false;

    // The driver's lock is held here: the runner locks the table in memory.
    if (copy_from_user_nofault(&entry, &sentry->table[index], sizeof(entry)) != 0)
        return false;

    // The whole IV must match, not just its counter.
    if (memcmp(entry.iv, iv->iv, sizeof(entry.iv)) != 0)
        return false;

    memcpy(cipher, entry.cipher, DBLV_NONCE_BYTES);
    memcpy(tag, entry.tag, UVM_CONF_COMPUTING_AUTH_TAG_SIZE);
    return true;
}

static void dblv_seal_note(UVM_TEST_DBLV_GATE_SEALED *sealed, const UvmCslIv *iv, const NvU8 *cipher, const NvU8 *tag)
{
    memcpy(sealed->iv, iv->iv, sizeof(sealed->iv));
    memcpy(sealed->cipher, cipher, sizeof(sealed->cipher));
    memcpy(sealed->tag, tag, sizeof(sealed->tag));
    sealed->reserved = 0;
}

// ---- live rounds: the mailbox in the runner's memory ----
//
// The driver's lock is held: every access is one that fails rather than
// wait for a page, and the runner locks the mailbox in memory.

static bool dblv_live_put(void __user *to, const void *from, size_t size)
{
    return copy_to_user_nofault(to, from, size) == 0;
}

static bool dblv_live_get(void *to, const void __user *from, size_t size)
{
    return copy_from_user_nofault(to, from, size) == 0;
}

// Say that round seq is queued, and the IV its nonce must be sealed for.
static bool dblv_live_post_ready(UVM_TEST_DBLV_GATE_MAILBOX __user *mailbox, NvU32 seq, const UvmCslIv *iv)
{
    const NvU64 now = ktime_get_raw_ns();

    if (!dblv_live_put(mailbox->ready_iv, iv->iv, sizeof(mailbox->ready_iv)) ||
        !dblv_live_put(&mailbox->t_ready_ns, &now, sizeof(now)))
        return false;
    mb();
    return dblv_live_put(&mailbox->ready_seq, &seq, sizeof(seq));
}

// Wait for the Sentry's nonce for round seq, and put it in place. False if
// none came in time, or it was not sealed for this IV.
static bool dblv_live_take(UVM_TEST_DBLV_GATE_MAILBOX __user *mailbox,
                           NvU32 seq,
                           const UvmCslIv *iv,
                           NvU64 timeout_ns,
                           NvU8 *cipher,
                           NvU8 *tag,
                           NvU64 *t_seen)
{
    const NvU64 t_start = ktime_get_raw_ns();
    UVM_TEST_DBLV_GATE_SEALED entry;
    NvU32 down_seq = 0;
    NvU64 now;

    for (;;) {
        if (!dblv_live_get(&down_seq, &mailbox->down_seq, sizeof(down_seq)))
            return false;
        now = ktime_get_raw_ns();
        if (down_seq == seq)
            break;
        if (now - t_start > timeout_ns || fatal_signal_pending(current))
            return false;
        if (now - t_start > DBLV_TIGHT_SPIN_NS)
            cond_resched();
    }
    mb();
    *t_seen = now;

    if (!dblv_live_get(&entry, &mailbox->down, sizeof(entry)) || memcmp(entry.iv, iv->iv, sizeof(entry.iv)) != 0)
        return false;
    memcpy(cipher, entry.cipher, DBLV_NONCE_BYTES);
    memcpy(tag, entry.tag, UVM_CONF_COMPUTING_AUTH_TAG_SIZE);
    return true;
}

// Post round seq's answer, its flags and the test's stamps.
static void dblv_live_post_answer(UVM_TEST_DBLV_GATE_MAILBOX __user *mailbox,
                                  NvU32 seq,
                                  NvU32 flags,
                                  const UvmCslIv *iv,
                                  const NvU8 *cipher,
                                  const NvU8 *tag,
                                  NvU64 t_seen,
                                  NvU64 t_ring,
                                  NvU64 t_answer)
{
    UVM_TEST_DBLV_GATE_SEALED answer;
    NvU64 stamps[3] = { t_seen, t_ring, t_answer };

    BUILD_BUG_ON(offsetof(UVM_TEST_DBLV_GATE_MAILBOX, t_answer_ns) !=
                 offsetof(UVM_TEST_DBLV_GATE_MAILBOX, t_seen_ns) + 2 * sizeof(NvU64));

    dblv_seal_note(&answer, iv, cipher, tag);
    if (!dblv_live_put(&mailbox->up, &answer, sizeof(answer)) ||
        !dblv_live_put(&mailbox->answer_flags, &flags, sizeof(flags)) ||
        !dblv_live_put(&mailbox->t_seen_ns, stamps, sizeof(stamps)))
        return;
    mb();
    dblv_live_put(&mailbox->answer_seq, &seq, sizeof(seq));
}

static NV_STATUS dblv_gate_round_doorbell(uvm_gpu_t *gpu,
                                          dblv_gate_bufs_t *bufs,
                                          NvU32 mode,
                                          uvm_channel_type_t channel_type,
                                          NvU64 park_us,
                                          NvU64 timeout_ns,
                                          NvU32 seq,
                                          NvU64 *submit_ns,
                                          NvU64 *gate_ns,
                                          NvU64 *copy_ns,
                                          NvU32 *flags,
                                          uvm_channel_t *chosen,
                                          UVM_TEST_DBLV_GATE_ROUND *where,
                                          const dblv_sentry_t *sentry,
                                          UVM_TEST_DBLV_GATE_CRYPTO *seal,
                                          UVM_TEST_DBLV_GATE_MAILBOX __user *mailbox)
{
    uvm_push_t push;
    NV_STATUS status;
    NV_STATUS wait_status;
    const bool want_marker = (mode & UVM_TEST_DBLV_GATE_MODE_MARKER) != 0;
    const bool no_barrier = (mode & UVM_TEST_DBLV_GATE_MODE_NO_BARRIER) != 0;
    const bool probe = (mode & UVM_TEST_DBLV_GATE_MODE_PROBE) != 0;
    const bool strict = (mode & UVM_TEST_DBLV_GATE_MODE_STRICT) != 0;
    bool want_answer = !probe;
    const bool live = mailbox != NULL;
    bool posted = false;
    NvU64 t_seen = 0;
    NV_STATUS end_status = NV_OK;
    NvU8 *crypt = bufs->crypt_cpu;
    uvm_gpu_address_t signal_source = dblv_at(bufs->secret_gpu, DBLV_SECRET_SIGNAL);
    NvU64 nonce[2] = {0, 0};
    NvU64 t_queue;
    NvU64 t_open = 0;
    NvU64 now;
    NvU64 t_marker = 0;
    NvU64 t_copy = 0;
    uvm_channel_t *channel;
    UvmCslIv nonce_iv;                  // the IV the GPU will decrypt the nonce with
    UvmCslIv marker_iv;                 // the IVs the GPU's encryptions will use
    UvmCslIv answer_iv;
    NvU32 key_version;
    bool rung = false;
    bool from_sentry = false;


    *submit_ns = 0;
    *gate_ns = 0;
    *copy_ns = 0;
    *flags = 0;

    do {
        get_random_bytes(nonce, sizeof(nonce));
    } while (nonce[0] == 0 || nonce[1] == 0);

    // Every tag starts at zero, so that the CPU can see the GPU write it.
    memset(crypt, 0, DBLV_CRYPT_USED);
    memcpy(crypt + DBLV_NONCE_PLAIN, nonce, DBLV_NONCE_BYTES);

    if (chosen)
        status = uvm_push_begin_on_channel(chosen, &push, "dblv gate doorbell round %u", seq);
    else
        status = uvm_push_begin(gpu->channel_manager, channel_type, &push, "dblv gate doorbell round %u", seq);
    if (status != NV_OK)
        return status;

    channel = push.channel;
    dblv_note_channel(where, channel);

    // The first thing the GPU does once the doorbell rings. Without a flush,
    // if asked, so that the decryption need not wait for it.
    if (want_marker) {
        if (no_barrier)
            uvm_push_set_flag(&push, UVM_PUSH_FLAG_NEXT_MEMBAR_NONE);
        dblv_encrypt_out(&push, bufs, DBLV_MARKER_CIPHER, DBLV_MARKER_TAG, signal_source, &marker_iv);
    }

    memset(&nonce_iv, 0, sizeof(nonce_iv));
    memset(&answer_iv, 0, sizeof(answer_iv));

    if (probe) {
        // No IV of the channel's is taken. The host seals 16 bytes with its
        // own key for the channel, with an IV no real message uses, for the
        // Sentry to look at. They never go to the GPU.
        memset(nonce_iv.iv + 4, 0xff, sizeof(nonce_iv.iv) - 4);
        nonce_iv.fresh = 1;
        uvm_conf_computing_cpu_encrypt(channel,
                                       crypt + DBLV_IN_CIPHER,
                                       crypt + DBLV_NONCE_PLAIN,
                                       &nonce_iv,
                                       DBLV_NONCE_BYTES,
                                       crypt + DBLV_IN_TAG);
    }
    else {
        // The GPU decrypts with the channel's next IV in its sequence.
        uvm_conf_computing_acquire_encryption_iv(channel, &nonce_iv);

        // The Sentry's nonce for this IV, if it sealed one.
        if (sentry) {
            from_sentry = dblv_sentry_take(sentry, &nonce_iv, crypt + DBLV_IN_CIPHER, crypt + DBLV_IN_TAG);
            if (from_sentry) {
                memset(nonce, 0, sizeof(nonce));
                memset(crypt + DBLV_NONCE_PLAIN, 0, DBLV_NONCE_BYTES);
            }
            else if (strict) {
                // Nothing the GPU would accept: queue no decryption, and stop.
                *flags |= UVM_TEST_DBLV_GATE_FLAG_NO_NONCE;
                end_status = NV_ERR_INVALID_STATE;
                want_answer = false;
            }
            else {
                *flags |= UVM_TEST_DBLV_GATE_FLAG_OWN_NONCE;
            }
        }
    }

    if (want_answer) {
        // The decrypted nonce must be in GPU memory before it is encrypted. A
        // flush within the GPU makes sure, unless asked to go without.
        uvm_push_set_flag(&push, no_barrier ? UVM_PUSH_FLAG_NEXT_MEMBAR_NONE : UVM_PUSH_FLAG_NEXT_MEMBAR_GPU);
        gpu->parent->ce_hal->decrypt(&push,
                                     bufs->secret_gpu,
                                     dblv_at(bufs->crypt_gpu, DBLV_IN_CIPHER),
                                     DBLV_NONCE_BYTES,
                                     dblv_at(bufs->crypt_gpu, DBLV_IN_TAG));

        // The answer, with the default system memory barrier: when its tag is
        // seen, it is in host memory.
        dblv_encrypt_out(&push, bufs, DBLV_OUT_CIPHER, DBLV_OUT_TAG, bufs->secret_gpu, &answer_iv);
    }
    key_version = uvm_channel_pool_key_version(channel->pool);

    // The nonce is in place before the round is queued, as it would be
    // before the CPU rings the doorbell. A round that starts too early then
    // finds a good nonce: it is flagged, and does not fail. Without the
    // Sentry's, the test's own: the IV is taken, and the GPU will decrypt
    // with it, so a nonce sealed for it must be there.
    if (want_answer && !from_sentry && !live)
        uvm_conf_computing_cpu_encrypt(channel,
                                       crypt + DBLV_IN_CIPHER,
                                       crypt + DBLV_NONCE_PLAIN,
                                       &nonce_iv,
                                       DBLV_NONCE_BYTES,
                                       crypt + DBLV_IN_TAG);
    mb();

    // Queue the round. The driver's hook sees this push, writes the GPU's
    // queue entry and its write pointer, but does not ring the doorbell, and
    // clears the pointer to say so.
    WRITE_ONCE(uvm_dblv_gate_hold_doorbell_push, &push);
    t_queue = ktime_get_raw_ns();
    uvm_push_end(&push);
    *submit_ns = ktime_get_raw_ns() - t_queue;

    if (READ_ONCE(uvm_dblv_gate_hold_doorbell_push) == &push) {
        // The hook never saw the push: the driver launched it, and rang the
        // doorbell, some other way.
        WRITE_ONCE(uvm_dblv_gate_hold_doorbell_push, NULL);
        *flags |= UVM_TEST_DBLV_GATE_FLAG_NO_HOLD;
        status = NV_ERR_NOT_SUPPORTED;
        rung = true;
        goto ring_and_wait;
    }

    if (live) {
        // The Sentry's nonce for this round, while the round waits. Without
        // one the queued decryption cannot be undone: with STRICT the round
        // is rung with nothing the GPU can open, otherwise with the test's own.
        if (dblv_live_post_ready(mailbox, seq, &nonce_iv) &&
            dblv_live_take(mailbox, seq, &nonce_iv, timeout_ns, crypt + DBLV_IN_CIPHER, crypt + DBLV_IN_TAG, &t_seen)) {
            from_sentry = true;
            memset(nonce, 0, sizeof(nonce));
            memset(crypt + DBLV_NONCE_PLAIN, 0, DBLV_NONCE_BYTES);
        }
        else if (strict) {
            *flags |= UVM_TEST_DBLV_GATE_FLAG_NO_NONCE;
            end_status = NV_ERR_INVALID_STATE;
        }
        else {
            *flags |= UVM_TEST_DBLV_GATE_FLAG_OWN_NONCE;
            uvm_conf_computing_cpu_encrypt(channel,
                                           crypt + DBLV_IN_CIPHER,
                                           crypt + DBLV_NONCE_PLAIN,
                                           &nonce_iv,
                                           DBLV_NONCE_BYTES,
                                           crypt + DBLV_IN_TAG);
        }
        mb();
        status = NV_OK;
    }
    else {
        status = dblv_gate_park(park_us);
    }

    // Nothing may have run before the doorbell.
    if ((want_marker && dblv_tag_written(crypt + DBLV_MARKER_TAG)) || dblv_tag_written(crypt + DBLV_OUT_TAG))
        *flags |= UVM_TEST_DBLV_GATE_FLAG_NOT_HELD;

    if (status != NV_OK)
        goto ring_and_wait;

    t_open = ktime_get_raw_ns();
    uvm_dblv_gate_ring_doorbell(channel);
    rung = true;

    for (;;) {
        // The marker comes before the answer. Reading the answer first means
        // it can never appear to come before the marker. Memory first, clock
        // second.
        const bool answered = want_answer && dblv_tag_written(crypt + DBLV_OUT_TAG);
        const bool marked = want_marker && dblv_tag_written(crypt + DBLV_MARKER_TAG);

        now = ktime_get_raw_ns();

        if (answered && t_copy == 0)
            t_copy = now;

        if (marked && t_marker == 0)
            t_marker = now;

        if ((!want_marker || t_marker != 0) && (!want_answer || t_copy != 0))
            break;

        if (now - t_open > timeout_ns) {
            *flags |= UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT;
            status = NV_ERR_TIMEOUT;
            break;
        }

        if (now - t_open > DBLV_TIGHT_SPIN_NS)
            cond_resched();
    }

    if (t_marker != 0)
        *gate_ns = t_marker - t_open;
    if (t_copy != 0)
        *copy_ns = t_copy - t_open;

    // The answer goes back at once, before the push is waited for.
    if (live && t_copy != 0) {
        dblv_live_post_answer(mailbox, seq, *flags, &answer_iv, crypt + DBLV_OUT_CIPHER, crypt + DBLV_OUT_TAG,
                              t_seen, t_open, t_copy);
        posted = true;
    }

ring_and_wait:
    // The push must run before the buffers are reused or freed. Ring the
    // doorbell if that has not happened, or again if no answer came. A ring
    // with nothing queued does nothing.
    if (!rung || status != NV_OK)
        uvm_dblv_gate_ring_doorbell(channel);

    wait_status = uvm_push_wait(&push);
    if (status == NV_OK)
        status = wait_status;

    if (status == NV_OK) {
        // Both of the GPU's writes must decrypt, with the IVs noted above.
        // The answer to a Sentry's nonce is the Sentry's to check.
        if ((want_marker &&
             uvm_conf_computing_cpu_decrypt(channel, crypt + DBLV_SIGNAL_PLAIN, crypt + DBLV_MARKER_CIPHER,
                                            &marker_iv, key_version, DBLV_NONCE_BYTES,
                                            crypt + DBLV_MARKER_TAG) != NV_OK) ||
            (want_answer && !from_sentry &&
             uvm_conf_computing_cpu_decrypt(channel, crypt + DBLV_ANSWER_PLAIN, crypt + DBLV_OUT_CIPHER,
                                            &answer_iv, key_version, DBLV_NONCE_BYTES,
                                            crypt + DBLV_OUT_TAG) != NV_OK))
            *flags |= UVM_TEST_DBLV_GATE_FLAG_AUTH_FAIL;
        else if (want_answer && !from_sentry && memcmp(crypt + DBLV_ANSWER_PLAIN, nonce, DBLV_NONCE_BYTES) != 0)
            *flags |= UVM_TEST_DBLV_GATE_FLAG_MISMATCH;
    }

    // What went to the GPU and what came back, for the Sentry.
    if (seal) {
        dblv_seal_note(&seal->nonce, &nonce_iv, crypt + DBLV_IN_CIPHER, crypt + DBLV_IN_TAG);
        if (probe)
            dblv_seal_note(&seal->answer, &marker_iv, crypt + DBLV_MARKER_CIPHER, crypt + DBLV_MARKER_TAG);
        else
            dblv_seal_note(&seal->answer, &answer_iv, crypt + DBLV_OUT_CIPHER, crypt + DBLV_OUT_TAG);
        memcpy(seal->plain, nonce, sizeof(seal->plain));
        seal->key_version = key_version;
        seal->from_sentry = from_sentry ? 1 : 0;
    }

    // A round that failed still says so, so that the runner and the Sentry do not wait for it.
    if (live && !posted)
        dblv_live_post_answer(mailbox, seq, *flags, &answer_iv, crypt + DBLV_OUT_CIPHER, crypt + DBLV_OUT_TAG,
                              t_seen, t_open, t_copy);

    if (status == NV_OK)
        status = end_status;
    return status;
}

// Step 4: no Confidential Computing. The live rounds' stand-in for an IV:
// the round's number in the counter, the rest zero.
static void dblv_plain_iv(UvmCslIv *iv, NvU32 seq)
{
    memset(iv, 0, sizeof(*iv));
    iv->iv[0] = (NvU8)seq;
    iv->iv[1] = (NvU8)(seq >> 8);
    iv->iv[2] = (NvU8)(seq >> 16);
    iv->iv[3] = (NvU8)(seq >> 24);
}

// True once the GPU's copy has put the whole of the nonce in "out".
static bool dblv_plain_answered(const dblv_gate_bufs_t *bufs, const NvU64 nonce[2])
{
    return READ_ONCE(bufs->out_cpu[1]) == nonce[1] && READ_ONCE(bufs->out_cpu[0]) == nonce[0];
}

// Step 4: the doorbell round of step 3, without Confidential Computing, so
// with plain copies in place of the decryption and the encryption:
//
//     release  C = seq        optional marker: the first thing the round does
//     copy     in  -> vid     the nonce, from host memory into GPU memory
//     copy     vid -> out     and back out to host memory
//
// queued with its doorbell held back, and started by the CPU ringing it.
// For timing only: with no keys, nothing proves the GPU answered.
static NV_STATUS dblv_gate_round_plain_doorbell(uvm_gpu_t *gpu,
                                                dblv_gate_bufs_t *bufs,
                                                NvU32 mode,
                                                uvm_channel_type_t channel_type,
                                                NvU64 park_us,
                                                NvU64 timeout_ns,
                                                NvU32 seq,
                                                NvU64 *submit_ns,
                                                NvU64 *gate_ns,
                                                NvU64 *copy_ns,
                                                NvU32 *flags,
                                                uvm_channel_t *chosen,
                                                UVM_TEST_DBLV_GATE_ROUND *where,
                                                UVM_TEST_DBLV_GATE_MAILBOX __user *mailbox)
{
    uvm_push_t push;
    NV_STATUS status;
    NV_STATUS wait_status;
    const bool want_marker = (mode & UVM_TEST_DBLV_GATE_MODE_MARKER) != 0;
    const bool no_barrier = (mode & UVM_TEST_DBLV_GATE_MODE_NO_BARRIER) != 0;
    const bool live = mailbox != NULL;
    static const NvU8 zero_tag[16];
    NvU8 sentry_nonce[DBLV_NONCE_BYTES];
    NvU8 unused_tag[16];
    NvU64 nonce[2] = {0, 0};
    NvU64 answer[2];
    NvU64 t_queue;
    NvU64 t_open = 0;
    NvU64 t_seen = 0;
    NvU64 now;
    NvU64 t_marker = 0;
    NvU64 t_copy = 0;
    uvm_channel_t *channel;
    UvmCslIv iv;
    bool rung = false;
    bool posted = false;

    *submit_ns = 0;
    *gate_ns = 0;
    *copy_ns = 0;
    *flags = 0;

    // A nonce half of zero, or one equal to the stale value, would make the
    // checks below ambiguous.
    do {
        get_random_bytes(nonce, sizeof(nonce));
    } while (nonce[0] == 0 || nonce[1] == 0 || nonce[1] == 0xa5a5a5a5a5a5a5a5ull);

    // "out" starts at zero, so that the CPU can see the copy arrive. The
    // nonce is in "in" before the round is queued, as in step 3, so that a
    // round that starts too early is flagged and does not fail. A live
    // round's nonce comes later: until then "in" holds a stale value, which
    // a round that starts early copies out, and is flagged.
    WRITE_ONCE(bufs->out_cpu[0], 0);
    WRITE_ONCE(bufs->out_cpu[1], 0);
    WRITE_ONCE(bufs->in_cpu[0], live ? 0x5a5a5a5a5a5a5a5aull : nonce[0]);
    WRITE_ONCE(bufs->in_cpu[1], live ? 0xa5a5a5a5a5a5a5a5ull : nonce[1]);
    mb();

    if (chosen)
        status = uvm_push_begin_on_channel(chosen, &push, "dblv gate plain doorbell round %u", seq);
    else
        status = uvm_push_begin(gpu->channel_manager, channel_type, &push, "dblv gate plain doorbell round %u", seq);
    if (status != NV_OK)
        return status;

    channel = push.channel;
    dblv_note_channel(where, channel);

    // The first thing the GPU does once the doorbell rings.
    if (want_marker) {
        if (no_barrier)
            uvm_push_set_flag(&push, UVM_PUSH_FLAG_NEXT_MEMBAR_NONE);
        gpu->parent->host_hal->semaphore_release(&push, bufs->sem_gpu_va + DBLV_SEM_C_OFFSET, seq);
    }

    // The nonce must be in GPU memory before it is copied back out. A flush
    // within the GPU makes sure, unless asked to go without.
    uvm_push_set_flag(&push, no_barrier ? UVM_PUSH_FLAG_NEXT_MEMBAR_NONE : UVM_PUSH_FLAG_NEXT_MEMBAR_GPU);
    gpu->parent->ce_hal->memcopy(&push, bufs->vid_gpu, bufs->in_gpu, DBLV_NONCE_BYTES);

    // The answer, with the default system memory barrier: when it is seen,
    // it is in host memory.
    gpu->parent->ce_hal->memcopy(&push, bufs->out_gpu, bufs->vid_gpu, DBLV_NONCE_BYTES);

    // Queue the round. The driver's hook in its ordinary launch sees this
    // push, writes the GPU's queue entry and its write pointer, but does not
    // ring the doorbell, and clears the pointer to say so.
    WRITE_ONCE(uvm_dblv_gate_hold_doorbell_push, &push);
    t_queue = ktime_get_raw_ns();
    uvm_push_end(&push);
    *submit_ns = ktime_get_raw_ns() - t_queue;

    dblv_plain_iv(&iv, seq);

    if (READ_ONCE(uvm_dblv_gate_hold_doorbell_push) == &push) {
        // The hook never saw the push: the driver launched it, and rang the
        // doorbell, some other way.
        WRITE_ONCE(uvm_dblv_gate_hold_doorbell_push, NULL);
        *flags |= UVM_TEST_DBLV_GATE_FLAG_NO_HOLD;
        status = NV_ERR_NOT_SUPPORTED;
        rung = true;
        goto ring_and_wait;
    }

    if (live) {
        // The Sentry's nonce, in the clear, while the round waits. Without
        // one, the test's own.
        if (dblv_live_post_ready(mailbox, seq, &iv) &&
            dblv_live_take(mailbox, seq, &iv, timeout_ns, sentry_nonce, unused_tag, &t_seen))
            memcpy(nonce, sentry_nonce, sizeof(nonce));
        else
            *flags |= UVM_TEST_DBLV_GATE_FLAG_OWN_NONCE;
        WRITE_ONCE(bufs->in_cpu[0], nonce[0]);
        WRITE_ONCE(bufs->in_cpu[1], nonce[1]);
        mb();
        status = NV_OK;
    }
    else {
        status = dblv_gate_park(park_us);
    }

    // Nothing may have run before the doorbell.
    if ((want_marker && READ_ONCE(*bufs->sem_c) == seq) ||
        READ_ONCE(bufs->out_cpu[0]) != 0 || READ_ONCE(bufs->out_cpu[1]) != 0)
        *flags |= UVM_TEST_DBLV_GATE_FLAG_NOT_HELD;

    if (status != NV_OK)
        goto ring_and_wait;

    t_open = ktime_get_raw_ns();
    uvm_dblv_gate_ring_doorbell(channel);
    rung = true;

    for (;;) {
        // The marker comes before the answer. Reading the answer first means
        // it can never appear to come before the marker. Memory first, clock
        // second.
        const bool answered = dblv_plain_answered(bufs, nonce);
        const bool marked = want_marker && READ_ONCE(*bufs->sem_c) == seq;

        now = ktime_get_raw_ns();

        if (answered && t_copy == 0)
            t_copy = now;

        if (marked && t_marker == 0)
            t_marker = now;

        if ((!want_marker || t_marker != 0) && t_copy != 0)
            break;

        if (now - t_open > timeout_ns) {
            *flags |= UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT;
            status = NV_ERR_TIMEOUT;
            break;
        }

        if (now - t_open > DBLV_TIGHT_SPIN_NS)
            cond_resched();
    }

    if (t_marker != 0)
        *gate_ns = t_marker - t_open;
    if (t_copy != 0)
        *copy_ns = t_copy - t_open;

    // The answer goes back at once, before the push is waited for.
    if (live && t_copy != 0) {
        answer[0] = READ_ONCE(bufs->out_cpu[0]);
        answer[1] = READ_ONCE(bufs->out_cpu[1]);
        dblv_live_post_answer(mailbox, seq, *flags, &iv, (const NvU8 *)answer, zero_tag, t_seen, t_open, t_copy);
        posted = true;
    }

ring_and_wait:
    // The push must run before the buffers are reused or freed. Ring the
    // doorbell if that has not happened, or again if no answer came. A ring
    // with nothing queued does nothing.
    if (!rung || status != NV_OK)
        uvm_dblv_gate_ring_doorbell(channel);

    wait_status = uvm_push_wait(&push);
    if (status == NV_OK)
        status = wait_status;

    if (status == NV_OK && !dblv_plain_answered(bufs, nonce))
        *flags |= UVM_TEST_DBLV_GATE_FLAG_MISMATCH;

    // A round that failed still says so, so that the runner and the Sentry do not wait for it.
    if (live && !posted) {
        answer[0] = READ_ONCE(bufs->out_cpu[0]);
        answer[1] = READ_ONCE(bufs->out_cpu[1]);
        dblv_live_post_answer(mailbox, seq, *flags, &iv, (const NvU8 *)answer, zero_tag, t_seen, t_open, t_copy);
    }

    return status;
}

static NV_STATUS dblv_gate_run(uvm_gpu_t *gpu, UVM_TEST_DBLV_GATE_PARAMS *params)
{
    NV_STATUS status;
    dblv_gate_bufs_t *bufs;
    const bool want_copy = (params->mode & UVM_TEST_DBLV_GATE_MODE_COPY) != 0;
    const bool want_secure_copy = (params->mode & UVM_TEST_DBLV_GATE_MODE_SECURE_COPY) != 0;
    const bool want_doorbell = (params->mode & UVM_TEST_DBLV_GATE_MODE_DOORBELL) != 0;
    const bool want_plain_doorbell = (params->mode & UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL) != 0;
    const bool want_secure = want_secure_copy || want_doorbell;
    uvm_channel_type_t channel_type = UVM_CHANNEL_TYPE_CPU_TO_GPU;
    uvm_channel_t *chosen = NULL;
    bool rotation_was_enabled = false;
    NvU64 timeout_ms = params->timeout_ms;
    UVM_TEST_DBLV_GATE_ROUND __user *results = (UVM_TEST_DBLV_GATE_ROUND __user *)(uintptr_t)params->results;
    UVM_TEST_DBLV_GATE_CRYPTO __user *crypto = (UVM_TEST_DBLV_GATE_CRYPTO __user *)(uintptr_t)params->crypto;
    UVM_TEST_DBLV_GATE_MAILBOX __user *mailbox = (UVM_TEST_DBLV_GATE_MAILBOX __user *)(uintptr_t)params->mailbox;
    dblv_sentry_t sentry_table;
    const dblv_sentry_t *sentry = NULL;
    NvU32 i;

    if (timeout_ms == 0)
        timeout_ms = DBLV_DEFAULT_TIMEOUT_MS;
    if (timeout_ms > DBLV_MAX_TIMEOUT_MS)
        timeout_ms = DBLV_MAX_TIMEOUT_MS;

    if (!want_secure && g_uvm_global.conf_computing_enabled) {
        // The plain modes write host memory in the clear, which this mode refuses with a fault.
        UVM_TEST_PRINT("dblv gate: in Confidential Computing mode only the secure modes can run\n");
        return NV_ERR_NOT_SUPPORTED;
    }

    if (want_secure && !g_uvm_global.conf_computing_enabled) {
        UVM_TEST_PRINT("dblv gate: the secure-copy and doorbell modes need Confidential Computing mode\n");
        return NV_ERR_NOT_SUPPORTED;
    }

    if (want_secure || want_plain_doorbell) {
        channel_type = UVM_TEST_DBLV_GATE_CHANNEL_KIND(params->channel) == UVM_TEST_DBLV_GATE_CHANNEL_GPU_TO_CPU ?
                       UVM_CHANNEL_TYPE_GPU_TO_CPU :
                       UVM_CHANNEL_TYPE_CPU_TO_GPU;

        // A channel chosen by its index in the driver's pool for that kind.
        if (UVM_TEST_DBLV_GATE_CHANNEL_INDEX(params->channel) != 0) {
            uvm_channel_pool_t *pool = gpu->channel_manager->pool_to_use.default_for_type[channel_type];
            NvU32 index = UVM_TEST_DBLV_GATE_CHANNEL_INDEX(params->channel) - 1;

            if (!pool || index >= pool->num_channels) {
                UVM_TEST_PRINT("dblv gate: the pool has no channel %u\n", index);
                return NV_ERR_INVALID_ARGUMENT;
            }
            chosen = pool->channels + index;
        }
    }

    if (want_secure) {
        // Key rotation waits for every channel of a pool to go idle, and a
        // channel parked on the gate is not idle. A rotation between reserving
        // an IV and using it would also change the key. So rotation is off
        // for the run, as in the driver's own channel tests.
        rotation_was_enabled = uvm_conf_computing_is_key_rotation_enabled(gpu);
        uvm_conf_computing_disable_key_rotation(gpu);
    }

    // The Sentry's table: its first IV, read now, says where it starts.
    if (params->mode & UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE) {
        UVM_TEST_DBLV_GATE_SEALED first;

        sentry_table.table = (const UVM_TEST_DBLV_GATE_SEALED __user *)(uintptr_t)params->nonces;
        sentry_table.count = params->nonce_count;
        if (copy_from_user_nofault(&first, sentry_table.table, sizeof(first)) != 0) {
            UVM_TEST_PRINT("dblv gate: the Sentry's nonces could not be read; they must be locked in memory\n");
            status = NV_ERR_INVALID_ADDRESS;
            goto out;
        }
        sentry_table.first = dblv_iv_counter(first.iv);
        sentry = &sentry_table;
    }

    // The mailbox must be there, and zeroed, before any round is queued.
    if (mailbox) {
        UVM_TEST_DBLV_GATE_MAILBOX first;
        static const UVM_TEST_DBLV_GATE_MAILBOX zero;

        if (!dblv_live_get(&first, mailbox, sizeof(first)) || !dblv_live_put(mailbox, &first, sizeof(first))) {
            UVM_TEST_PRINT("dblv gate: the live mailbox cannot be read and written; it must be locked in memory\n");
            status = NV_ERR_INVALID_ADDRESS;
            goto out;
        }
        if (memcmp(&first, &zero, sizeof(first)) != 0) {
            status = NV_ERR_INVALID_ARGUMENT;
            goto out;
        }
    }

    // Set up at the first run, and kept. The first round after set-up is slower.
    status = dblv_gate_warm_up(gpu, want_copy || want_plain_doorbell, want_secure, &bufs);
    if (status != NV_OK)
        goto out;

    for (i = 0; i < params->rounds; i++) {
        UVM_TEST_DBLV_GATE_ROUND round;
        UVM_TEST_DBLV_GATE_CRYPTO seal;

        memset(&round, 0, sizeof(round));
        memset(&seal, 0, sizeof(seal));

        // A run can be long. Let Ctrl-C end it between rounds.
        if (fatal_signal_pending(current)) {
            status = NV_ERR_SIGNAL_PENDING;
            break;
        }

        // The gate waits for B >= seq. B holds the previous round's seq, so
        // each new round starts closed.
        if (want_doorbell)
            status = dblv_gate_round_doorbell(gpu,
                                              bufs,
                                              params->mode,
                                              channel_type,
                                              params->park_us,
                                              timeout_ms * NSEC_PER_MSEC,
                                              i + 1,
                                              &round.submit_ns,
                                              &round.gate_ns,
                                              &round.copy_ns,
                                              &round.flags,
                                              chosen,
                                              &round,
                                              sentry,
                                              crypto ? &seal : NULL,
                                              mailbox);
        else if (want_plain_doorbell)
            status = dblv_gate_round_plain_doorbell(gpu,
                                                    bufs,
                                                    params->mode,
                                                    channel_type,
                                                    params->park_us,
                                                    timeout_ms * NSEC_PER_MSEC,
                                                    i + 1,
                                                    &round.submit_ns,
                                                    &round.gate_ns,
                                                    &round.copy_ns,
                                                    &round.flags,
                                                    chosen,
                                                    &round,
                                                    mailbox);
        else if (want_secure)
            status = dblv_gate_round_secure(gpu,
                                            bufs,
                                            params->mode,
                                            channel_type,
                                            params->park_us,
                                            timeout_ms * NSEC_PER_MSEC,
                                            i + 1,
                                            &round.submit_ns,
                                            &round.gate_ns,
                                            &round.copy_ns,
                                            &round.flags,
                                            chosen,
                                            &round);
        else
            status = dblv_gate_round_plain(gpu,
                                           bufs,
                                           params->mode,
                                           params->park_us,
                                           timeout_ms * NSEC_PER_MSEC,
                                           i + 1,
                                           &round.submit_ns,
                                           &round.gate_ns,
                                           &round.copy_ns,
                                           &round.flags);

        // Into the runner's memory. The driver's lock is held here, so the
        // copy must not wait for a page: the runner locks its results in
        // memory first, and a copy that would fault fails instead.
        if (copy_to_user_nofault(&results[i], &round, sizeof(round)) != 0) {
            UVM_TEST_PRINT("dblv gate: the results for round %u could not be written; "
                           "they must be locked in memory\n", i + 1);
            if (status == NV_OK)
                status = NV_ERR_INVALID_ADDRESS;
            break;
        }

        if (crypto && copy_to_user_nofault(&crypto[i], &seal, sizeof(seal)) != 0) {
            UVM_TEST_PRINT("dblv gate: the crypto record for round %u could not be written; "
                           "it must be locked in memory\n", i + 1);
            if (status == NV_OK)
                status = NV_ERR_INVALID_ADDRESS;
            break;
        }

        params->rounds_done = i + 1;

        if (status != NV_OK) {
            UVM_TEST_PRINT("dblv gate: round %u failed: %s, flags 0x%x\n",
                           i + 1,
                           nvstatusToString(status),
                           round.flags);
            break;
        }
    }

out:
    if (rotation_was_enabled)
        uvm_conf_computing_enable_key_rotation(gpu);

    return status;
}

NV_STATUS uvm_test_dblv_gate(UVM_TEST_DBLV_GATE_PARAMS *params, struct file *filp)
{
    NV_STATUS status;
    uvm_va_space_t *va_space = uvm_va_space_get(filp);
    uvm_gpu_t *gpu;
    uvm_gpu_t *stale = NULL;
    const NvU32 known_modes = UVM_TEST_DBLV_GATE_MODE_MARKER |
                              UVM_TEST_DBLV_GATE_MODE_COPY |
                              UVM_TEST_DBLV_GATE_MODE_SECURE_COPY |
                              UVM_TEST_DBLV_GATE_MODE_DOORBELL |
                              UVM_TEST_DBLV_GATE_MODE_NO_BARRIER |
                              UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE |
                              UVM_TEST_DBLV_GATE_MODE_PROBE |
                              UVM_TEST_DBLV_GATE_MODE_STRICT |
                              UVM_TEST_DBLV_GATE_MODE_LIVE |
                              UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL;
    const NvU32 rounds = params->mode & (UVM_TEST_DBLV_GATE_MODE_COPY |
                                         UVM_TEST_DBLV_GATE_MODE_SECURE_COPY |
                                         UVM_TEST_DBLV_GATE_MODE_DOORBELL |
                                         UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL);
    const NvU32 doorbells = UVM_TEST_DBLV_GATE_MODE_DOORBELL | UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL;

    BUILD_BUG_ON(sizeof(UVM_TEST_DBLV_GATE_PARAMS) != UVM_TEST_DBLV_GATE_PARAMS_SIZE);
    BUILD_BUG_ON(sizeof(UVM_TEST_DBLV_GATE_ROUND) != UVM_TEST_DBLV_GATE_ROUND_SIZE);
    BUILD_BUG_ON(sizeof(UVM_TEST_DBLV_GATE_SEALED) != UVM_TEST_DBLV_GATE_SEALED_SIZE);
    BUILD_BUG_ON(sizeof(UVM_TEST_DBLV_GATE_CRYPTO) != UVM_TEST_DBLV_GATE_CRYPTO_SIZE);
    BUILD_BUG_ON(sizeof(UVM_TEST_DBLV_GATE_MAILBOX) != UVM_TEST_DBLV_GATE_MAILBOX_SIZE);

    params->rounds_done = 0;
    params->conf_computing = g_uvm_global.conf_computing_enabled ? 1 : 0;

    if (params->mode & UVM_TEST_DBLV_GATE_MODE_RELEASE) {
        if (params->mode != UVM_TEST_DBLV_GATE_MODE_RELEASE || params->rounds != 0)
            return NV_ERR_INVALID_ARGUMENT;

        mutex_lock(&g_dblv_gate_lock);
        stale = dblv_gate_drop_warm();
        mutex_unlock(&g_dblv_gate_lock);

        if (stale)
            uvm_gpu_release(stale);
        return NV_OK;
    }

    if (params->rounds == 0 || params->rounds > UVM_TEST_DBLV_GATE_MAX_ROUNDS)
        return NV_ERR_INVALID_ARGUMENT;

    if (params->results == 0)
        return NV_ERR_INVALID_ARGUMENT;

    if ((params->mode & known_modes) == 0 || (params->mode & ~known_modes) != 0)
        return NV_ERR_INVALID_ARGUMENT;

    // At most one kind of round.
    if ((rounds & (rounds - 1)) != 0)
        return NV_ERR_INVALID_ARGUMENT;

    if ((params->mode & UVM_TEST_DBLV_GATE_MODE_NO_BARRIER) && !(params->mode & doorbells))
        return NV_ERR_INVALID_ARGUMENT;

    // The crypto records and the Sentry's nonces are for the doorbell. The
    // nonces come with the mode, and only with it.
    if (params->crypto != 0 && !(params->mode & UVM_TEST_DBLV_GATE_MODE_DOORBELL))
        return NV_ERR_INVALID_ARGUMENT;

    if (params->mode & UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE) {
        if (!(params->mode & UVM_TEST_DBLV_GATE_MODE_DOORBELL) ||
            params->nonces == 0 ||
            params->nonce_count == 0 ||
            params->nonce_count > UVM_TEST_DBLV_GATE_MAX_ROUNDS)
            return NV_ERR_INVALID_ARGUMENT;
    }
    else if (params->nonces != 0 || params->nonce_count != 0) {
        return NV_ERR_INVALID_ARGUMENT;
    }

    if (params->reserved != 0)
        return NV_ERR_INVALID_ARGUMENT;

    // A probe is a doorbell round with its marker and nothing else.
    if ((params->mode & UVM_TEST_DBLV_GATE_MODE_PROBE) &&
        (!(params->mode & UVM_TEST_DBLV_GATE_MODE_DOORBELL) || !(params->mode & UVM_TEST_DBLV_GATE_MODE_MARKER) ||
         (params->mode & UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE)))
        return NV_ERR_INVALID_ARGUMENT;

    // Strict is for a withheld key, and the plain doorbell has none.
    if ((params->mode & UVM_TEST_DBLV_GATE_MODE_STRICT) &&
        (!(params->mode & (UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE | UVM_TEST_DBLV_GATE_MODE_LIVE)) ||
         (params->mode & UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL)))
        return NV_ERR_INVALID_ARGUMENT;

    // Live rounds take their nonces from the mailbox, and from nowhere else.
    if (params->mode & UVM_TEST_DBLV_GATE_MODE_LIVE) {
        if (!(params->mode & doorbells) || params->mailbox == 0 ||
            (params->mode & (UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE | UVM_TEST_DBLV_GATE_MODE_PROBE)))
            return NV_ERR_INVALID_ARGUMENT;
    }
    else if (params->mailbox != 0) {
        return NV_ERR_INVALID_ARGUMENT;
    }

    if ((UVM_TEST_DBLV_GATE_CHANNEL_KIND(params->channel) != UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU &&
         UVM_TEST_DBLV_GATE_CHANNEL_KIND(params->channel) != UVM_TEST_DBLV_GATE_CHANNEL_GPU_TO_CPU) ||
        (params->channel >> 16) != 0)
        return NV_ERR_INVALID_ARGUMENT;

    // Only the secure copy and the doorbells run on a channel the test can choose.
    if (UVM_TEST_DBLV_GATE_CHANNEL_INDEX(params->channel) != 0 &&
        !(params->mode & (UVM_TEST_DBLV_GATE_MODE_SECURE_COPY | doorbells)))
        return NV_ERR_INVALID_ARGUMENT;

    // One run at a time, since the kept buffers are shared.
    mutex_lock(&g_dblv_gate_lock);
    uvm_va_space_down_read_rm(va_space);

    gpu = uvm_va_space_find_first_gpu(va_space);

    // Buffers kept for another GPU go, and so does the hold on it.
    if (g_dblv_gate_warm.gpu && g_dblv_gate_warm.gpu != gpu)
        stale = dblv_gate_drop_warm();

    if (gpu)
        status = dblv_gate_run(gpu, params);
    else
        status = NV_ERR_INVALID_DEVICE;

    uvm_va_space_up_read_rm(va_space);
    mutex_unlock(&g_dblv_gate_lock);

    if (stale)
        uvm_gpu_release(stale);

    return status;
}
