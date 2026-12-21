/*
 * A simulated GPU for uvm_dblv_gate_test.c, and the scenarios that run the
 * test against it. Build and run with run_sim.sh.
 *
 * The "GPU" is a thread that executes each push in order: a semaphore release
 * is a write, a semaphore acquire spins until the semaphore reaches the
 * payload, and a copy is a memcpy. GPU addresses are plain pointers.
 *
 * Each scenario gives the simulated GPU a fault and checks that the test
 * reports it with the right status and flags.
 *
 * In Confidential Computing mode, as in the driver, ending a push does not
 * start it directly. The work launch channel queues it and then rings its
 * doorbell. For the one push the test asks to hold, the doorbell is not
 * rung, and the push waits until the CPU rings it (step 3).
 *
 * For steps 2 and 3 the copy engine can also decrypt and encrypt. The cipher is a
 * toy: a keystream and a 16-byte tag, both made from the key and the IV. It
 * has the property that matters here: a wrong IV, a wrong key, or a changed
 * byte makes the tag check fail. Each channel keeps four IV counters, as the
 * driver and the GPU do: the CPU's encryptions and the GPU's decryptions in
 * one direction, the GPU's encryptions and the CPU's expectations in the
 * other.
 */

#define _GNU_SOURCE

#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "uvm_stubs.h"
#include "uvm_dblv_gate_ioctl.h"

NV_STATUS uvm_test_dblv_gate(UVM_TEST_DBLV_GATE_PARAMS *params, struct file *filp);

/* ---- what the simulated GPU does wrong, if anything ---- */

typedef enum
{
    SIM_NORMAL,         /* behaves */
    SIM_GATE_OPEN,      /* the acquire does not wait */
    SIM_DEAD,           /* never executes anything */
    SIM_STUCK_AT_GATE,  /* reaches the gate and never leaves it */
    SIM_CORRUPT,        /* the copy out, or the encryption, damages the data */
    SIM_IV_SKEW,        /* the GPU decrypts with the IV after the right one */
    SIM_CC_READ_FAULT,  /* in Confidential Computing, even reading host memory faults */
    SIM_EARLY_LAUNCH,   /* held work starts anyway, before the CPU rings its doorbell */
    SIM_DOORBELL_IGNORED, /* the CPU's doorbell ring does nothing */
    SIM_NO_HOLD,        /* the driver does not hold the doorbell back: an unpatched tree */
} sim_fault_t;

static sim_fault_t sim_fault = SIM_NORMAL;
static unsigned sim_wake_delay_us = 0;
#ifdef SIM_LIVE
/* sim_live --gpu-in-place: the doorbell runs the round's work in the ringing
   thread, so no thread hand-off adds to the times. */
static bool sim_live_in_place = false;
#endif
static bool sim_no_gpu = false;
static unsigned sim_allocations = 0;     /* buffers the test has set up */
static unsigned sim_frees = 0;           /* buffers the test has freed */
static int sim_gpu_holds = 0;            /* holds the test has on the GPU, net */
static bool sim_second_gpu = false;      /* the process registered another GPU */
static int sim_signal_after = -1;        /* Ctrl-C arrives after this many checks; -1 never */
static bool sim_results_fault = false;   /* the runner's results are not locked in memory */
static bool sim_nonces_fault = false;    /* the Sentry's nonces are not locked in memory */
static unsigned sim_cpu_decrypts = 0;    /* decryptions by the CPU */

/* ---- channels, keys and the toy cipher ---- */

/* Two channels in each kind's pool, as the driver has several. */
static uvm_channel_t sim_all[3][2];
static uvm_channel_pool_t sim_pools[3] = {
    { 7, 0, 2, sim_all[0] },
    { 7, 1, 2, sim_all[1] },
    { 7, 2, 2, sim_all[2] },
};
static struct uvm_channel_manager_struct sim_manager = { { { &sim_pools[0], &sim_pools[1], &sim_pools[2] } } };

unsigned uvm_channel_index_in_pool(const uvm_channel_t *channel)
{
    return (unsigned)(channel - channel->pool->channels);
}
static bool sim_rotation_enabled = false;
static bool sim_rotation_seen_on = false;  /* key rotation was on when a push began */
static const NvU64 sim_key = 0x6a09e667f3bcc908ull;

static NvU64 sim_mix(NvU64 x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

static void sim_make_iv(NvU64 counter, NvU8 direction, UvmCslIv *iv)
{
    memset(iv, 0, sizeof(*iv));
    memcpy(iv->iv, &counter, sizeof(counter));
    iv->iv[8] = direction;
}

static NvU64 sim_iv_value(const UvmCslIv *iv)
{
    NvU64 value;

    memcpy(&value, iv->iv, sizeof(value));
    return value ^ ((NvU64)iv->iv[8] << 56);
}

static void sim_tag(NvU64 key, const UvmCslIv *iv, const NvU8 *cipher, size_t size, NvU8 tag[16])
{
    NvU64 h1 = sim_mix(key ^ sim_iv_value(iv)), h2 = sim_mix(h1);
    size_t i;

    for (i = 0; i < size; i++) {
        h1 = sim_mix(h1 ^ cipher[i]);
        h2 = sim_mix(h2 + cipher[i] + i);
    }
    memcpy(tag, &h1, 8);
    memcpy(tag + 8, &h2, 8);
}

#ifdef SIM_LIVE
/*
 * Built into sim_live: real AES-256-GCM with the channel's keys, chosen by
 * the direction byte of the simulator's IV. sim_live.c supplies them.
 */
bool sim_live_seal(const UvmCslIv *iv, NvU8 *cipher, const NvU8 *plain, size_t size, NvU8 tag[16]);
bool sim_live_open(const UvmCslIv *iv, NvU8 *plain, const NvU8 *cipher, size_t size, const NvU8 tag[16]);

static void sim_encrypt(NvU64 key, const UvmCslIv *iv, NvU8 *cipher, const NvU8 *plain, size_t size, NvU8 tag[16])
{
    (void)key;
    if (!sim_live_seal(iv, cipher, plain, size, tag))
        memset(tag, 0, 16);
}

static bool sim_decrypt(NvU64 key, const UvmCslIv *iv, NvU8 *plain, const NvU8 *cipher, size_t size, const NvU8 tag[16])
{
    (void)key;
    return sim_live_open(iv, plain, cipher, size, tag);
}
#else
static void sim_encrypt(NvU64 key, const UvmCslIv *iv, NvU8 *cipher, const NvU8 *plain, size_t size, NvU8 tag[16])
{
    size_t i;

    for (i = 0; i < size; i++)
        cipher[i] = plain[i] ^ (NvU8)sim_mix(key ^ sim_iv_value(iv) ^ (i * 0x100000001ull));
    sim_tag(key, iv, cipher, size, tag);
}

static bool sim_decrypt(NvU64 key, const UvmCslIv *iv, NvU8 *plain, const NvU8 *cipher, size_t size, const NvU8 tag[16])
{
    NvU8 expected[16];
    size_t i;

    sim_tag(key, iv, cipher, size, expected);
    if (memcmp(expected, tag, sizeof(expected)) != 0)
        return false;
    for (i = 0; i < size; i++)
        plain[i] = cipher[i] ^ (NvU8)sim_mix(key ^ sim_iv_value(iv) ^ (i * 0x100000001ull));
    return true;
}
#endif

void uvm_conf_computing_acquire_encryption_iv(uvm_channel_t *channel, UvmCslIv *iv)
{
    sim_make_iv(channel->cpu_encrypt_next++, 1, iv);
}

void uvm_conf_computing_log_gpu_encryption(uvm_channel_t *channel, size_t size, UvmCslIv *iv)
{
    (void)size;
    sim_make_iv(channel->cpu_expect_next++, 2, iv);
}

void uvm_conf_computing_cpu_encrypt(uvm_channel_t *channel,
                                    void *dst_cipher,
                                    const void *src_plain,
                                    UvmCslIv *encrypt_iv,
                                    size_t size,
                                    void *auth_tag_buffer)
{
    UvmCslIv iv;

    if (encrypt_iv)
        iv = *encrypt_iv;
    else
        sim_make_iv(channel->cpu_encrypt_next++, 1, &iv);
    sim_encrypt(sim_key, &iv, dst_cipher, src_plain, size, auth_tag_buffer);
}

NV_STATUS uvm_conf_computing_cpu_decrypt(uvm_channel_t *channel,
                                         void *dst_plain,
                                         const void *src_cipher,
                                         const UvmCslIv *src_iv,
                                         NvU32 key_version,
                                         size_t size,
                                         const void *auth_tag_buffer)
{
    sim_cpu_decrypts++;
    if (key_version != channel->pool->key_version)
        return NV_ERR_GENERIC;
    return sim_decrypt(sim_key, src_iv, dst_plain, src_cipher, size, auth_tag_buffer) ? NV_OK : NV_ERR_GENERIC;
}

NvU32 uvm_channel_pool_key_version(uvm_channel_pool_t *pool)
{
    return pool->key_version;
}

bool uvm_conf_computing_is_key_rotation_enabled(uvm_gpu_t *gpu)
{
    (void)gpu;
    return sim_rotation_enabled;
}

void uvm_conf_computing_enable_key_rotation(uvm_gpu_t *gpu)
{
    (void)gpu;
    sim_rotation_enabled = true;
}

void uvm_conf_computing_disable_key_rotation(uvm_gpu_t *gpu)
{
    (void)gpu;
    sim_rotation_enabled = false;
}

/* ---- kernel stand-ins ---- */

static struct task_struct sim_task;
struct task_struct *current = &sim_task;

bool fatal_signal_pending(struct task_struct *task)
{
    (void)task;
    if (sim_signal_after < 0)
        return false;
    if (sim_signal_after == 0)
        return true;
    sim_signal_after--;
    return false;
}

long copy_to_user_nofault(void __user *dst, const void *src, size_t size)
{
    if (sim_results_fault)
        return -14;     /* -EFAULT: the page would have to be brought in */
    memcpy(dst, src, size);
    return 0;
}

long copy_from_user_nofault(void *dst, const void __user *src, size_t size)
{
    if (sim_nonces_fault)
        return -14;
    memcpy(dst, src, size);
    return 0;
}
uvm_global_t g_uvm_global;

const char *nvstatusToString(NV_STATUS status)
{
    switch (status) {
        case NV_OK:                   return "NV_OK";
        case NV_ERR_GENERIC:          return "NV_ERR_GENERIC";
        case NV_ERR_INVALID_ADDRESS:  return "NV_ERR_INVALID_ADDRESS";
        case NV_ERR_INVALID_ARGUMENT: return "NV_ERR_INVALID_ARGUMENT";
        case NV_ERR_INVALID_DEVICE:   return "NV_ERR_INVALID_DEVICE";
        case NV_ERR_INVALID_STATE:    return "NV_ERR_INVALID_STATE";
        case NV_ERR_NOT_SUPPORTED:    return "NV_ERR_NOT_SUPPORTED";
        case NV_ERR_SIGNAL_PENDING:   return "NV_ERR_SIGNAL_PENDING";
        case NV_ERR_TIMEOUT:          return "NV_ERR_TIMEOUT";
        default:                      return "unknown status";
    }
}

NV_STATUS uvm_global_get_status(void)
{
    return NV_OK;
}

NvU64 ktime_get_raw_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC_RAW, &now);
    return (NvU64)now.tv_sec * 1000000000ull + (NvU64)now.tv_nsec;
}

void udelay(unsigned long microseconds)
{
    NvU64 end = ktime_get_raw_ns() + (NvU64)microseconds * 1000;

    while (ktime_get_raw_ns() < end)
        ;
}

void usleep_range(unsigned long min_us, unsigned long max_us)
{
    (void)max_us;
    usleep((useconds_t)min_us);
}

unsigned long msleep_interruptible(unsigned int milliseconds)
{
    usleep((useconds_t)milliseconds * 1000);
    return 0;
}

void get_random_bytes(void *buffer, size_t bytes)
{
    unsigned char *out = buffer;
    size_t i;

    for (i = 0; i < bytes; i++)
        out[i] = (unsigned char)(rand() >> 7);
}

/* ---- memory: GPU addresses are CPU pointers ---- */

struct uvm_mem_struct
{
    void *data;
};

struct uvm_rm_mem_struct
{
    void *data;
};

static NV_STATUS sim_mem_alloc(NvU64 size, uvm_mem_t **mem_out)
{
    uvm_mem_t *mem = calloc(1, sizeof(*mem));

    sim_allocations++;
    mem->data = aligned_alloc(4096, (size_t)size);
    memset(mem->data, 0, (size_t)size);
    *mem_out = mem;
    return NV_OK;
}

NV_STATUS uvm_mem_alloc_sysmem_and_map_cpu_kernel(NvU64 size, struct mm_struct *mm, uvm_mem_t **mem_out)
{
    (void)mm;
    return sim_mem_alloc(size, mem_out);
}

NV_STATUS uvm_mem_alloc_sysmem_dma_and_map_cpu_kernel(NvU64 size,
                                                      uvm_gpu_t *gpu,
                                                      struct mm_struct *mm,
                                                      uvm_mem_t **mem_out)
{
    (void)gpu;
    (void)mm;
    return sim_mem_alloc(size, mem_out);
}

NV_STATUS uvm_mem_alloc_vidmem(NvU64 size, uvm_gpu_t *gpu, uvm_mem_t **mem_out)
{
    (void)gpu;
    return sim_mem_alloc(size, mem_out);
}

NV_STATUS uvm_mem_map_gpu_kernel(uvm_mem_t *mem, uvm_gpu_t *gpu)
{
    (void)mem;
    (void)gpu;
    return NV_OK;
}

void *uvm_mem_get_cpu_addr_kernel(uvm_mem_t *mem)
{
    return mem->data;
}

uvm_gpu_address_t uvm_mem_gpu_address_virtual_kernel(uvm_mem_t *mem, uvm_gpu_t *gpu)
{
    uvm_gpu_address_t address = { (NvU64)(uintptr_t)mem->data, true };

    (void)gpu;
    return address;
}

void uvm_mem_free(uvm_mem_t *mem)
{
    if (!mem)
        return;
    sim_frees++;
    free(mem->data);
    free(mem);
}

NV_STATUS uvm_rm_mem_alloc(uvm_gpu_t *gpu,
                           uvm_rm_mem_type_t type,
                           NvLength size,
                           NvU64 gpu_alignment,
                           uvm_rm_mem_t **rm_mem_out)
{
    uvm_rm_mem_t *mem = calloc(1, sizeof(*mem));

    sim_allocations++;
    (void)gpu;
    (void)type;
    (void)gpu_alignment;
    mem->data = aligned_alloc(4096, (size_t)size);
    memset(mem->data, 0xee, (size_t)size);
    *rm_mem_out = mem;
    return NV_OK;
}

NV_STATUS uvm_rm_mem_alloc_and_map_cpu(uvm_gpu_t *gpu,
                                       uvm_rm_mem_type_t type,
                                       NvLength size,
                                       NvU64 gpu_alignment,
                                       uvm_rm_mem_t **rm_mem_out)
{
    return uvm_rm_mem_alloc(gpu, type, size, gpu_alignment, rm_mem_out);
}

void uvm_rm_mem_free(uvm_rm_mem_t *rm_mem)
{
    if (!rm_mem)
        return;
    sim_frees++;
    free(rm_mem->data);
    free(rm_mem);
}

void *uvm_rm_mem_get_cpu_va(uvm_rm_mem_t *rm_mem)
{
    return rm_mem->data;
}

NvU64 uvm_rm_mem_get_gpu_uvm_va(uvm_rm_mem_t *rm_mem, uvm_gpu_t *gpu)
{
    (void)gpu;
    return (NvU64)(uintptr_t)rm_mem->data;
}

uvm_gpu_address_t uvm_rm_mem_get_gpu_va(uvm_rm_mem_t *rm_mem, uvm_gpu_t *gpu, bool is_proxy_va_space)
{
    uvm_gpu_address_t address = { (NvU64)(uintptr_t)rm_mem->data, true };

    (void)gpu;
    (void)is_proxy_va_space;
    return address;
}

/* ---- the GPU thread ---- */

static pthread_mutex_t sim_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sim_wake = PTHREAD_COND_INITIALIZER;
static uvm_push_t sim_pending;
static bool sim_has_work = false;
static bool sim_work_done = true;
static volatile bool sim_abandon = false;   /* the CPU gave up on the current push */
static volatile bool sim_channel_error = false;   /* a decryption failed its tag check, or a fault */
static unsigned sim_cc_plain_writes = 0;          /* plain writes to host memory in Confidential Computing */
static bool sim_shutdown = false;
static bool sim_staged = false;           /* a push is queued on the GPU, its doorbell not yet rung */
static bool sim_launch_by_cpu = false;    /* the current push was started by the CPU's doorbell */
static unsigned sim_cpu_rings = 0;
uvm_push_t *uvm_dblv_gate_hold_doorbell_push;

static void sim_execute(const uvm_push_t *push)
{
    int i;

    for (i = 0; i < push->op_count; i++) {
        const sim_op_t *op = &push->ops[i];

        switch (op->kind) {
            case SIM_OP_RELEASE:
                /* As on the real GPU: in this mode a plain write to host memory is a fault. */
                if (g_uvm_global.conf_computing_enabled) {
                    sim_cc_plain_writes++;
                    sim_channel_error = true;
                    return;
                }
                WRITE_ONCE(*(NvU32 *)(uintptr_t)op->dst, op->payload);
                break;

            case SIM_OP_ACQUIRE:
                if (sim_fault == SIM_CC_READ_FAULT && g_uvm_global.conf_computing_enabled) {
                    sim_channel_error = true;
                    return;
                }
                if (sim_fault == SIM_GATE_OPEN)
                    break;

                /* Circular greater-or-equal, as ACQ_CIRC_GEQ. */
                while ((int32_t)(READ_ONCE(*(NvU32 *)(uintptr_t)op->dst) - op->payload) < 0) {
                    if (sim_abandon)
                        return;
                }

                if (sim_fault == SIM_STUCK_AT_GATE) {
                    while (!sim_abandon)
                        ;
                    return;
                }

                if (sim_wake_delay_us)
                    udelay(sim_wake_delay_us);
                break;

            case SIM_OP_COPY:
                memcpy((void *)(uintptr_t)op->dst, (void *)(uintptr_t)op->src, op->size);
                if (sim_fault == SIM_CORRUPT && i == push->op_count - 1)
                    *(NvU8 *)(uintptr_t)op->dst ^= 0xff;
                break;

            case SIM_OP_DECRYPT: {
                UvmCslIv iv;

                sim_make_iv(push->channel->gpu_decrypt_next++ + (sim_fault == SIM_IV_SKEW ? 1 : 0), 1, &iv);
                if (!sim_decrypt(sim_key,
                                 &iv,
                                 (NvU8 *)(uintptr_t)op->dst,
                                 (const NvU8 *)(uintptr_t)op->src,
                                 op->size,
                                 (const NvU8 *)(uintptr_t)op->tag)) {
                    /* As a channel error: the rest of the push never runs. */
                    sim_channel_error = true;
                    return;
                }
                break;
            }

            case SIM_OP_ENCRYPT: {
                UvmCslIv iv;

                sim_make_iv(push->channel->gpu_encrypt_next++, 2, &iv);
                sim_encrypt(sim_key,
                            &iv,
                            (NvU8 *)(uintptr_t)op->dst,
                            (const NvU8 *)(uintptr_t)op->src,
                            op->size,
                            (NvU8 *)(uintptr_t)op->tag);
                if (sim_fault == SIM_CORRUPT)
                    *(NvU8 *)(uintptr_t)op->dst ^= 0xff;
                break;
            }
        }
    }
}

static void *sim_gpu_thread(void *unused)
{
    (void)unused;

    pthread_mutex_lock(&sim_lock);
    for (;;) {
        uvm_push_t push;
        bool by_cpu;

        while (!sim_has_work && !sim_shutdown)
            pthread_cond_wait(&sim_wake, &sim_lock);

        if (sim_shutdown)
            break;

        push = sim_pending;
        by_cpu = sim_launch_by_cpu;
        sim_has_work = false;
        pthread_mutex_unlock(&sim_lock);

        /* Step 3's wake time: from the CPU's doorbell until the channel runs. */
        if (by_cpu && sim_wake_delay_us)
            udelay(sim_wake_delay_us);

        if (sim_fault != SIM_DEAD)
            sim_execute(&push);

        pthread_mutex_lock(&sim_lock);
        sim_work_done = true;
        pthread_cond_broadcast(&sim_wake);
    }
    pthread_mutex_unlock(&sim_lock);

    return NULL;
}

/* ---- push interface ---- */

static void sim_add_op(uvm_push_t *push, sim_op_t op)
{
    if (push->op_count >= SIM_PUSH_MAX_OPS) {
        fprintf(stderr, "simulator: too many operations in one push\n");
        exit(2);
    }
    op.flush = push->next_flush;
    push->next_flush = SIM_FLUSH_SYS;
    push->ops[push->op_count++] = op;
}

uvm_gpu_t *uvm_push_get_gpu(uvm_push_t *push);

static NV_STATUS sim_begin(uvm_push_t *push, int type, int k)
{
    uvm_channel_t *channel = &sim_all[type][k];

    memset(push, 0, sizeof(*push));
    channel->pool = &sim_pools[type];
    channel->channel_info.hwChannelId = 100 + type * 2 + k;
    channel->channel_info.hwRunlistId = 10 + type;
    push->channel = channel;
    if (sim_rotation_enabled)
        sim_rotation_seen_on = true;
    return NV_OK;
}

NV_STATUS sim_push_begin(uvm_push_t *push, uvm_channel_type_t type)
{
    /* The driver would pick the least busy channel. The simulator always picks the first. */
    return sim_begin(push, type, 0);
}

NV_STATUS sim_push_begin_on_channel(uvm_push_t *push, uvm_channel_t *channel)
{
    int at = (int)(channel - &sim_all[0][0]);

    return sim_begin(push, at / 2, at % 2);
}

void uvm_push_set_flag(uvm_push_t *push, uvm_push_flag_t flag)
{
    push->next_flush = flag == UVM_PUSH_FLAG_NEXT_MEMBAR_NONE ? SIM_FLUSH_NONE : SIM_FLUSH_GPU;
}

static void sim_launch_locked(bool by_cpu)
{
    sim_staged = false;
    sim_has_work = true;
    sim_launch_by_cpu = by_cpu;
    pthread_cond_broadcast(&sim_wake);
}

void uvm_push_end(uvm_push_t *push)
{
    bool hold = false;

    /* As the driver: the channel's queue moves on by one entry. */
    push->channel->cpu_put = (push->channel->cpu_put + 1) % 64;

    pthread_mutex_lock(&sim_lock);
    sim_pending = *push;
    sim_work_done = false;
    sim_abandon = false;
    sim_channel_error = false;

    /* As the patched driver's launch: through the work launch channel in Confidential
       Computing (step 3), or its ordinary launch without it (step 4). */
    if (push == uvm_dblv_gate_hold_doorbell_push && sim_fault != SIM_NO_HOLD) {
        uvm_dblv_gate_hold_doorbell_push = NULL;
        hold = true;
    }

    if (hold && sim_fault != SIM_EARLY_LAUNCH)
        sim_staged = true;
    else
        sim_launch_locked(false);
    pthread_mutex_unlock(&sim_lock);
}

void uvm_dblv_gate_ring_doorbell(uvm_channel_t *channel)
{
    (void)channel;

    pthread_mutex_lock(&sim_lock);
    sim_cpu_rings++;
#ifdef SIM_LIVE
    if (sim_live_in_place && sim_staged && sim_fault == SIM_NORMAL) {
        uvm_push_t push = sim_pending;

        sim_staged = false;
        pthread_mutex_unlock(&sim_lock);
        sim_execute(&push);
        pthread_mutex_lock(&sim_lock);
        sim_work_done = true;
        pthread_cond_broadcast(&sim_wake);
        pthread_mutex_unlock(&sim_lock);
        return;
    }
#endif
    if (sim_staged && sim_fault != SIM_DOORBELL_IGNORED)
        sim_launch_locked(true);
    pthread_mutex_unlock(&sim_lock);
}

/*
 * On a real GPU a push that never finishes ends when the driver reports a
 * channel error. Here, a GPU that is dead or stuck is told to abandon the
 * push, and the wait returns an error.
 */
NV_STATUS uvm_push_wait(uvm_push_t *push)
{
    NV_STATUS status = NV_OK;

    (void)push;

    if (sim_fault == SIM_DEAD || sim_fault == SIM_STUCK_AT_GATE) {
        sim_abandon = true;
        status = NV_ERR_GENERIC;
    }

    pthread_mutex_lock(&sim_lock);
    if (sim_staged) {
        /* Queued, and its doorbell never rang: on a GPU the wait ends only
           when the driver reports an error. */
        sim_staged = false;
        sim_work_done = true;
        status = NV_ERR_GENERIC;
    }
    while (!sim_work_done)
        pthread_cond_wait(&sim_wake, &sim_lock);
    pthread_mutex_unlock(&sim_lock);

    if (sim_channel_error)
        status = NV_ERR_GENERIC;

    return status;
}

static void sim_semaphore_release(uvm_push_t *push, NvU64 gpu_va, NvU32 payload)
{
    sim_op_t op = { SIM_OP_RELEASE, SIM_FLUSH_SYS, gpu_va, 0, payload, 0, 0 };

    sim_add_op(push, op);
}

static void sim_semaphore_acquire(uvm_push_t *push, NvU64 gpu_va, NvU32 payload)
{
    sim_op_t op = { SIM_OP_ACQUIRE, SIM_FLUSH_SYS, gpu_va, 0, payload, 0, 0 };

    sim_add_op(push, op);
}

static void sim_memcopy(uvm_push_t *push, uvm_gpu_address_t dst, uvm_gpu_address_t src, size_t size)
{
    sim_op_t op = { SIM_OP_COPY, SIM_FLUSH_SYS, dst.address, src.address, 0, size, 0 };

    sim_add_op(push, op);
}

static void sim_ce_decrypt(uvm_push_t *push, uvm_gpu_address_t dst, uvm_gpu_address_t src, NvU32 size,
                           uvm_gpu_address_t auth_tag)
{
    sim_op_t op = { SIM_OP_DECRYPT, SIM_FLUSH_SYS, dst.address, src.address, 0, size, auth_tag.address };

    sim_add_op(push, op);
}

static void sim_ce_encrypt(uvm_push_t *push, uvm_gpu_address_t dst, uvm_gpu_address_t src, NvU32 size,
                           uvm_gpu_address_t auth_tag)
{
    sim_op_t op = { SIM_OP_ENCRYPT, SIM_FLUSH_SYS, dst.address, src.address, 0, size, auth_tag.address };

    sim_add_op(push, op);
}

/* ---- the one GPU and its address space ---- */

static uvm_host_hal_t sim_host_hal = { sim_semaphore_release, sim_semaphore_acquire };
static uvm_ce_hal_t sim_ce_hal = { sim_memcopy, sim_ce_encrypt, sim_ce_decrypt };
static uvm_parent_gpu_t sim_parent = { UINT64_MAX, &sim_host_hal, &sim_ce_hal };
static uvm_gpu_t sim_gpu = { &sim_parent, &sim_manager };
static uvm_gpu_t sim_gpu2 = { &sim_parent, &sim_manager };

void uvm_gpu_retain(uvm_gpu_t *gpu)
{
    (void)gpu;
    sim_gpu_holds++;
}

void uvm_gpu_release(uvm_gpu_t *gpu)
{
    (void)gpu;
    sim_gpu_holds--;
}

uvm_gpu_t *uvm_push_get_gpu(uvm_push_t *push)
{
    (void)push;
    return &sim_gpu;
}

uvm_va_space_t *uvm_va_space_get(struct file *filp)
{
    (void)filp;
    return NULL;
}

void uvm_va_space_down_read_rm(uvm_va_space_t *va_space)
{
    (void)va_space;
}

void uvm_va_space_up_read_rm(uvm_va_space_t *va_space)
{
    (void)va_space;
}

uvm_gpu_t *uvm_va_space_find_first_gpu(uvm_va_space_t *va_space)
{
    (void)va_space;
    if (sim_no_gpu)
        return NULL;
    return sim_second_gpu ? &sim_gpu2 : &sim_gpu;
}

#ifdef SIM_LIVE
/* For sim_live: the simulated GPU, started and stopped. */
static pthread_t sim_live_gpu;

void sim_live_start(unsigned wake_delay_us, bool in_place)
{
    sim_wake_delay_us = wake_delay_us;
    sim_live_in_place = in_place;
    pthread_create(&sim_live_gpu, NULL, sim_gpu_thread, NULL);
}

void sim_live_stop(void)
{
    pthread_mutex_lock(&sim_lock);
    sim_shutdown = true;
    pthread_cond_broadcast(&sim_wake);
    pthread_mutex_unlock(&sim_lock);
    pthread_join(sim_live_gpu, NULL);
}
#else
/* ---- scenarios ---- */

static int failures = 0;

static void expect(bool condition, const char *what)
{
    printf("    %s  %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition)
        failures++;
}

static NvU32 sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU;

/* What one call returned, with the results laid out as the scenarios read them. */
#define SIM_MAX_RESULTS 256

typedef struct
{
    NV_STATUS rmStatus;
    NvU32 rounds_done;
    NvU32 conf_computing;
    NvU64 submit_ns[SIM_MAX_RESULTS];
    NvU64 gate_ns[SIM_MAX_RESULTS];
    NvU64 copy_ns[SIM_MAX_RESULTS];
    NvU32 flags[SIM_MAX_RESULTS];
    NvU32 channel_id[SIM_MAX_RESULTS];
    NvU32 runlist_id[SIM_MAX_RESULTS];
    NvU32 ce_index[SIM_MAX_RESULTS];
    NvU32 channel_index[SIM_MAX_RESULTS];
    NvU32 gpfifo_put[SIM_MAX_RESULTS];
} sim_run_t;

static UVM_TEST_DBLV_GATE_ROUND sim_results[SIM_MAX_RESULTS];
static bool sim_no_results = false;      /* the runner passes no results buffer */

/* The crypto records, and the Sentry's nonces, if a scenario passes them. */
static UVM_TEST_DBLV_GATE_CRYPTO sim_crypto[SIM_MAX_RESULTS];
static bool sim_want_crypto = false;
static UVM_TEST_DBLV_GATE_SEALED sim_nonces[SIM_MAX_RESULTS];
static NvU8 sim_secrets[SIM_MAX_RESULTS][16];   /* what only the Sentry knows */
static NvU32 sim_nonce_count = 0;
static bool sim_pass_nonces = false;
static NvU32 sim_reserved = 0;
static UVM_TEST_DBLV_GATE_MAILBOX sim_mailbox;
static UVM_TEST_DBLV_GATE_MAILBOX *sim_pass_mailbox = NULL;

static sim_run_t run(NvU32 mode, NvU32 rounds, NvU64 park_us, NvU64 timeout_ms)
{
    UVM_TEST_DBLV_GATE_PARAMS params;
    sim_run_t out;
    NvU32 i;

    memset(&params, 0, sizeof(params));
    memset(&out, 0, sizeof(out));
    memset(sim_results, 0, sizeof(sim_results));
    params.mode = mode;
    params.channel = sim_channel_choice;
    params.rounds = rounds;
    params.park_us = park_us;
    params.timeout_ms = timeout_ms;
    params.results = sim_no_results ? 0 : (NvU64)(uintptr_t)sim_results;
    memset(sim_crypto, 0, sizeof(sim_crypto));
    params.crypto = sim_want_crypto ? (NvU64)(uintptr_t)sim_crypto : 0;
    params.nonces = sim_pass_nonces ? (NvU64)(uintptr_t)sim_nonces : 0;
    params.nonce_count = sim_nonce_count;
    params.reserved = sim_reserved;
    params.mailbox = (NvU64)(uintptr_t)sim_pass_mailbox;
    params.rmStatus = uvm_test_dblv_gate(&params, NULL);

    out.rmStatus = params.rmStatus;
    out.rounds_done = params.rounds_done;
    out.conf_computing = params.conf_computing;
    for (i = 0; i < params.rounds_done && i < SIM_MAX_RESULTS; i++) {
        out.submit_ns[i] = sim_results[i].submit_ns;
        out.gate_ns[i] = sim_results[i].gate_ns;
        out.copy_ns[i] = sim_results[i].copy_ns;
        out.flags[i] = sim_results[i].flags;
        out.channel_id[i] = sim_results[i].channel_id;
        out.runlist_id[i] = sim_results[i].runlist_id;
        out.ce_index[i] = sim_results[i].ce_index;
        out.channel_index[i] = sim_results[i].channel_index;
        out.gpfifo_put[i] = sim_results[i].gpfifo_put;
    }
    return out;
}

static NV_STATUS release(NvU32 mode, NvU32 rounds)
{
    UVM_TEST_DBLV_GATE_PARAMS params;

    memset(&params, 0, sizeof(params));
    params.mode = mode;
    params.rounds = rounds;
    return uvm_test_dblv_gate(&params, NULL);
}

/* The Sentry seals `count` nonces, for IV counters from `first` on, with its key. */
static void sim_sentry_seal(NvU32 first, NvU32 count, NvU64 key)
{
    NvU32 k, b;

    memset(sim_nonces, 0, sizeof(sim_nonces));
    for (k = 0; k < count; k++) {
        UvmCslIv iv;

        for (b = 0; b < 16; b++)
            sim_secrets[k][b] = (NvU8)(sim_mix(k * 16 + b + first * 977) | 1);
        sim_make_iv(first + k, 1, &iv);
        memcpy(sim_nonces[k].iv, iv.iv, sizeof(iv.iv));
        sim_encrypt(key, &iv, sim_nonces[k].cipher, sim_secrets[k], 16, sim_nonces[k].tag);
    }
    sim_nonce_count = count;
    sim_pass_nonces = true;
}

/* The Sentry's check of one round: its answer decrypts to the nonce sealed for its IV. */
static bool sim_sentry_checks(const UVM_TEST_DBLV_GATE_CRYPTO *record)
{
    UvmCslIv iv;
    NvU8 plain[16];
    NvU32 k;

    for (k = 0; k < sim_nonce_count; k++) {
        if (memcmp(sim_nonces[k].iv, record->nonce.iv, 12) == 0)
            break;
    }
    if (k == sim_nonce_count || memcmp(sim_nonces[k].cipher, record->nonce.cipher, 16) != 0)
        return false;
    memcpy(iv.iv, record->answer.iv, 12);
    return sim_decrypt(sim_key, &iv, plain, record->answer.cipher, 16, record->answer.tag) &&
           memcmp(plain, sim_secrets[k], 16) == 0;
}

/* A round with the test's own nonce, checked from its record alone. */
static bool sim_own_nonce_checks(const UVM_TEST_DBLV_GATE_CRYPTO *record)
{
    static const NvU8 zero[16];
    UvmCslIv iv;
    NvU8 plain[16];

    if (record->from_sentry != 0 || memcmp(record->plain, zero, 16) == 0)
        return false;
    memcpy(iv.iv, record->nonce.iv, 12);
    if (!sim_decrypt(sim_key, &iv, plain, record->nonce.cipher, 16, record->nonce.tag) ||
        memcmp(plain, record->plain, 16) != 0)
        return false;
    memcpy(iv.iv, record->answer.iv, 12);
    return sim_decrypt(sim_key, &iv, plain, record->answer.cipher, 16, record->answer.tag) &&
           memcmp(plain, record->plain, 16) == 0;
}

/*
 * A Sentry in a thread of its own, at the other end of the live mailbox, as
 * the runner's network thread and the Sentry together would be. It seals a
 * fresh nonce for each IV the test posts, and checks each answer.
 */
typedef struct
{
    NvU32 rounds;
    NvU32 silent_round;         /* send no nonce for this round; 0 for none */
    bool wrong_iv;              /* seal for the IV after the one posted */
    bool plain;                 /* step 4: no keys; the nonce in the clear, the IV a stand-in */
    bool iv_stand_in;           /* plain: every IV posted was the round's number, the rest zero */
    NvU32 answers_checked;      /* answers that opened to the nonce */
    NvU32 answers_seen;
    bool stamps_in_order;
} sim_live_sentry_t;

static void *sim_live_sentry(void *argument)
{
    sim_live_sentry_t *sentry = argument;
    volatile UVM_TEST_DBLV_GATE_MAILBOX *box = &sim_mailbox;
    NvU32 k, b;

    sentry->stamps_in_order = true;
    sentry->iv_stand_in = true;
    for (k = 1; k <= sentry->rounds; k++) {
        NvU8 secret[16], plain[16];
        UvmCslIv iv;
        NvU64 deadline = ktime_get_raw_ns() + 3000000000ull, t_ready;

        /* A run that ended early never posts the next round: give up after 3 s. */
        while (box->ready_seq != k && ktime_get_raw_ns() < deadline)
            usleep(1);
        if (box->ready_seq != k)
            break;
        __sync_synchronize();
        /* What the ready says is read now: the next round's ready overwrites it. */
        memset(&iv, 0, sizeof(iv));
        memcpy(iv.iv, (const void *)box->ready_iv, 12);
        t_ready = box->t_ready_ns;
        if (sentry->plain) {
            static const NvU8 rest[8];

            if (iv.iv[0] != (NvU8)k || iv.iv[1] != (NvU8)(k >> 8) || iv.iv[2] != 0 || iv.iv[3] != 0 ||
                memcmp(iv.iv + 4, rest, 8) != 0)
                sentry->iv_stand_in = false;
        }
        if (sentry->wrong_iv)
            iv.iv[0]++;
        for (b = 0; b < 16; b++)
            secret[b] = (NvU8)(sim_mix(k * 31 + b) | 1);
        if (k != sentry->silent_round) {
            memcpy((void *)box->down.iv, iv.iv, 12);
            if (sentry->plain) {
                memcpy((void *)box->down.cipher, secret, 16);
                memset((void *)box->down.tag, 0, 16);
            }
            else
                sim_encrypt(sim_key, &iv, (NvU8 *)box->down.cipher, secret, 16, (NvU8 *)box->down.tag);
            __sync_synchronize();
            box->down_seq = k;
        }
        deadline = ktime_get_raw_ns() + 3000000000ull;
        while (box->answer_seq != k && ktime_get_raw_ns() < deadline)
            usleep(1);
        if (box->answer_seq != k)
            break;
        __sync_synchronize();
        sentry->answers_seen++;
        memcpy(iv.iv, (const void *)box->up.iv, 12);
        if (sentry->plain ? memcmp((const void *)box->up.cipher, secret, 16) == 0
                          : sim_decrypt(sim_key, &iv, plain, (const NvU8 *)box->up.cipher, 16, (const NvU8 *)box->up.tag) &&
                                memcmp(plain, secret, 16) == 0)
            sentry->answers_checked++;
        if (box->answer_flags == 0 &&
            !(t_ready <= box->t_seen_ns && box->t_seen_ns <= box->t_ring_ns && box->t_ring_ns <= box->t_answer_ns))
            sentry->stamps_in_order = false;
    }
    return NULL;
}

/* A live run of `rounds` rounds, with the Sentry thread at the other end. */
static sim_run_t run_live(NvU32 mode, NvU32 rounds, NvU64 timeout_ms, sim_live_sentry_t *sentry)
{
    pthread_t thread;
    sim_run_t out;

    memset(&sim_mailbox, 0, sizeof(sim_mailbox));
    sim_pass_mailbox = &sim_mailbox;
    sentry->rounds = rounds;
    pthread_create(&thread, NULL, sim_live_sentry, sentry);
    out = run(mode, rounds, 0, timeout_ms);
    pthread_join(thread, NULL);
    sim_pass_mailbox = NULL;
    return out;
}

static bool all_flags_are(const sim_run_t *params, NvU32 flags)
{
    NvU32 i;

    for (i = 0; i < params->rounds_done; i++) {
        if (params->flags[i] != flags)
            return false;
    }
    return true;
}

int main(void)
{
    const NvU32 MARKER = UVM_TEST_DBLV_GATE_MODE_MARKER;
    const NvU32 COPY = UVM_TEST_DBLV_GATE_MODE_COPY;
    const NvU32 SECURE = UVM_TEST_DBLV_GATE_MODE_SECURE_COPY;
    const NvU32 DOORBELL = UVM_TEST_DBLV_GATE_MODE_DOORBELL;
    const NvU32 RELEASE = UVM_TEST_DBLV_GATE_MODE_RELEASE;
    const NvU32 NO_BARRIER = UVM_TEST_DBLV_GATE_MODE_NO_BARRIER;
    unsigned frees;
    sim_run_t p;
    pthread_t gpu_thread;
    unsigned allocations;
    NvU32 i;
    bool timed;

    pthread_create(&gpu_thread, NULL, sim_gpu_thread, NULL);

    printf("1. A GPU that behaves, marker and copy, 64 rounds\n");
    sim_fault = SIM_NORMAL;
    sim_wake_delay_us = 20;
    p = run(MARKER | COPY, 64, 50, 500);
    expect(p.rmStatus == NV_OK, "status is NV_OK");
    expect(p.rounds_done == 64, "all 64 rounds ran");
    expect(all_flags_are(&p, 0), "no round is flagged");
    timed = true;
    for (i = 0; i < p.rounds_done; i++) {
        if (p.gate_ns[i] < 20000 || p.copy_ns[i] < p.gate_ns[i] || p.submit_ns[i] == 0) {
            printf("    round %u: submit %llu ns, gate %llu ns, copy %llu ns\n",
                   i + 1,
                   p.submit_ns[i],
                   p.gate_ns[i],
                   p.copy_ns[i]);
            timed = false;
        }
    }
    expect(timed, "every round took at least the 20 us wake delay, and the copy followed the marker");
    sim_wake_delay_us = 0;

    printf("2. A GPU that behaves, marker only and copy only\n");
    p = run(MARKER, 8, 0, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 8 && all_flags_are(&p, 0), "marker only passes");
    expect(p.gate_ns[0] > 0 && p.copy_ns[0] == 0, "marker time recorded, no copy time");
    p = run(COPY, 8, 2000, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 8 && all_flags_are(&p, 0), "copy only passes, with a 2 ms park");
    expect(p.copy_ns[0] > 0 && p.gate_ns[0] == 0, "copy time recorded, no marker time");

    printf("3. A gate that does not hold\n");
    sim_fault = SIM_GATE_OPEN;
    p = run(MARKER, 4, 200, 100);
    expect(p.rmStatus == NV_OK && p.rounds_done == 4, "marker only: the rounds complete");
    expect(all_flags_are(&p, UVM_TEST_DBLV_GATE_FLAG_NOT_HELD), "marker only: every round is flagged NOT_HELD");
    p = run(COPY, 4, 200, 100);
    expect(p.rmStatus == NV_ERR_TIMEOUT && p.rounds_done == 1, "copy: stops at the first round with a timeout");
    expect(p.flags[0] == (UVM_TEST_DBLV_GATE_FLAG_NOT_HELD | UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT),
           "copy: flagged NOT_HELD and OPEN_TIMEOUT, because stale data was copied");

    printf("4. A GPU that never runs the work\n");
    sim_fault = SIM_DEAD;
    p = run(MARKER | COPY, 4, 0, 50);
    expect(p.rmStatus == NV_ERR_TIMEOUT && p.rounds_done == 1, "stops at the first round with a timeout");
    expect(p.flags[0] == UVM_TEST_DBLV_GATE_FLAG_ARM_TIMEOUT, "flagged ARM_TIMEOUT");

    printf("5. A GPU that reaches the gate and never leaves it\n");
    sim_fault = SIM_STUCK_AT_GATE;
    p = run(MARKER | COPY, 4, 0, 50);
    expect(p.rmStatus == NV_ERR_TIMEOUT && p.rounds_done == 1, "stops at the first round with a timeout");
    expect(p.flags[0] == UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT, "flagged OPEN_TIMEOUT");

    printf("6. A copy that damages the data\n");
    sim_fault = SIM_CORRUPT;
    p = run(COPY, 4, 0, 100);
    expect(p.rmStatus == NV_OK && p.rounds_done == 4, "the rounds complete");
    expect(all_flags_are(&p, UVM_TEST_DBLV_GATE_FLAG_MISMATCH), "every round is flagged MISMATCH");

    printf("7. Arguments and modes that must be refused\n");
    sim_fault = SIM_NORMAL;
    expect(run(0, 4, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "no mode bit");
    expect(run(0x20, 4, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "unknown mode bit");
    expect(run(MARKER, 0, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "zero rounds");
    expect(run(MARKER, UVM_TEST_DBLV_GATE_MAX_ROUNDS + 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT,
           "more rounds than the limit");
    sim_no_results = true;
    expect(run(MARKER, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "no results buffer");
    sim_no_results = false;
    sim_no_gpu = true;
    expect(run(MARKER, 1, 0, 100).rmStatus == NV_ERR_INVALID_DEVICE, "no GPU registered");
    sim_no_gpu = false;
    g_uvm_global.conf_computing_enabled = true;
    p = run(COPY, 1, 0, 100);
    expect(p.rmStatus == NV_ERR_NOT_SUPPORTED && p.conf_computing == 1, "plain copy under Confidential Computing");
    expect(run(COPY | SECURE, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "plain and secure copy together");
    sim_channel_choice = 2;
    expect(run(SECURE, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "an unknown kind of channel");
    sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU;
    g_uvm_global.conf_computing_enabled = false;
    p = run(SECURE, 1, 0, 100);
    expect(p.rmStatus == NV_ERR_NOT_SUPPORTED && p.conf_computing == 0, "secure copy without Confidential Computing");

    printf("8. The GPU still works after the faults\n");
    p = run(MARKER | COPY, 64, 0, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 64 && all_flags_are(&p, 0), "64 clean rounds");

    /* ---- step 2: the secure copy, in Confidential Computing mode ---- */
    g_uvm_global.conf_computing_enabled = true;

    printf("9. Secure copy: a GPU that behaves, marker and secure round, 64 rounds\n");
    sim_fault = SIM_NORMAL;
    sim_wake_delay_us = 20;
    sim_rotation_enabled = true;
    sim_rotation_seen_on = false;
    p = run(MARKER | SECURE, 64, 50, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 64, "all 64 rounds ran");
    expect(all_flags_are(&p, 0), "no round is flagged: every answer decrypts to its nonce");
    timed = true;
    for (i = 0; i < p.rounds_done; i++) {
        if (p.gate_ns[i] < 20000 || p.copy_ns[i] < p.gate_ns[i]) {
            printf("    round %u: gate %llu ns, answer %llu ns\n", i + 1, p.gate_ns[i], p.copy_ns[i]);
            timed = false;
        }
    }
    expect(timed, "every round took at least the wake delay, and the answer followed the marker");
    expect(!sim_rotation_seen_on, "key rotation was off while the rounds ran");
    expect(sim_rotation_enabled, "key rotation is on again afterwards");
    expect(sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].gpu_decrypt_next == 64 &&
           sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].gpu_encrypt_next == 3 * 64,
           "the rounds ran on the CPU-to-GPU channel: one decryption, three encryptions each");
    expect(sim_cc_plain_writes == 0, "the GPU never wrote host memory in the clear");
    sim_wake_delay_us = 0;

    printf("10. Secure copy on the GPU-to-CPU channel, rotation already off\n");
    sim_rotation_enabled = false;
    sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_GPU_TO_CPU;
    p = run(SECURE, 8, 2000, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 8 && all_flags_are(&p, 0), "8 clean rounds, with a 2 ms park");
    expect(p.copy_ns[0] > 0 && p.gate_ns[0] == 0, "answer time recorded, no marker time");
    expect(sim_all[UVM_CHANNEL_TYPE_GPU_TO_CPU][0].gpu_decrypt_next == 8 &&
           sim_all[UVM_CHANNEL_TYPE_GPU_TO_CPU][0].gpu_encrypt_next == 2 * 8,
           "the rounds ran on the GPU-to-CPU channel: one decryption, two encryptions each");
    expect(!sim_rotation_enabled, "key rotation stays off, as it was");
    sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU;

    printf("11. Secure copy: a gate that does not hold\n");
    sim_fault = SIM_GATE_OPEN;
    p = run(MARKER | SECURE, 4, 200, 100);
    expect(p.rounds_done == 1 && p.rmStatus != NV_OK, "stops at the first round with an error");
    expect(p.flags[0] == (UVM_TEST_DBLV_GATE_FLAG_NOT_HELD | UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT),
           "flagged NOT_HELD and OPEN_TIMEOUT: the GPU decrypted before the nonce came, and failed");

    printf("12. Secure copy: a GPU that decrypts with the wrong IV\n");
    sim_fault = SIM_IV_SKEW;
    p = run(SECURE, 4, 0, 100);
    expect(p.rounds_done == 1 && p.rmStatus != NV_OK, "stops at the first round with an error");
    expect(p.flags[0] == UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT, "flagged OPEN_TIMEOUT: no answer came");

    printf("13. Secure copy: a GPU whose answer is damaged\n");
    sim_fault = SIM_CORRUPT;
    p = run(SECURE, 4, 0, 100);
    expect(p.rmStatus == NV_OK && p.rounds_done == 4, "the rounds complete");
    expect(all_flags_are(&p, UVM_TEST_DBLV_GATE_FLAG_AUTH_FAIL), "every round is flagged AUTH_FAIL");

    printf("14. Secure copy: the GPU still works after the faults\n");
    sim_fault = SIM_NORMAL;
    for (i = 0; i < 3; i++) {
        /* The faults above left the two sides' IV counters apart, as a real
           channel error would. A new channel starts them together again. */
        memset(sim_all[i], 0, sizeof(sim_all[i]));
    }
    p = run(MARKER | SECURE, 64, 0, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 64 && all_flags_are(&p, 0), "64 clean rounds");

    printf("15. Confidential Computing refuses plain writes, so the plain modes are refused first\n");
    sim_cc_plain_writes = 0;
    expect(run(MARKER, 1, 0, 100).rmStatus == NV_ERR_NOT_SUPPORTED, "gate alone, with plain markers, is refused");
    expect(run(MARKER | COPY, 1, 0, 100).rmStatus == NV_ERR_NOT_SUPPORTED, "the plain copy is refused");
    expect(sim_cc_plain_writes == 0, "and no plain write reached the GPU");

    printf("16. Confidential Computing: a GPU that may not even read the gate word\n");
    sim_fault = SIM_CC_READ_FAULT;
    p = run(SECURE, 4, 0, 100);
    expect(p.rounds_done == 1 && p.rmStatus != NV_OK, "stops at the first round with an error");
    expect(p.submit_ns[0] > 0, "the encrypted 'parked' still arrived");
    expect(p.flags[0] == UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT, "flagged OPEN_TIMEOUT: no answer came");
    sim_fault = SIM_NORMAL;

    /* ---- step 3: the doorbell, in Confidential Computing mode ---- */
    for (i = 0; i < 3; i++)
        memset(sim_all[i], 0, sizeof(sim_all[i]));

    printf("17. Doorbell: a GPU that behaves, marker and round, 64 rounds\n");
    sim_wake_delay_us = 20;
    sim_rotation_enabled = true;
    sim_rotation_seen_on = false;
    sim_cc_plain_writes = 0;
    sim_cpu_rings = 0;
    p = run(MARKER | DOORBELL, 64, 50, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 64, "all 64 rounds ran");
    expect(all_flags_are(&p, 0), "no round is flagged: nothing ran before the doorbell, and every answer is the nonce");
    timed = true;
    for (i = 0; i < p.rounds_done; i++) {
        if (p.gate_ns[i] < 20000 || p.copy_ns[i] < p.gate_ns[i] || p.submit_ns[i] == 0) {
            printf("    round %u: queue %llu ns, marker %llu ns, answer %llu ns\n",
                   i + 1, p.submit_ns[i], p.gate_ns[i], p.copy_ns[i]);
            timed = false;
        }
    }
    expect(timed, "every round took at least the wake delay after the doorbell, and the answer followed the marker");
    expect(sim_cpu_rings == 64, "the CPU rang the doorbell once a round");
    expect(uvm_dblv_gate_hold_doorbell_push == NULL, "no push is left held");
    expect(!sim_rotation_seen_on && sim_rotation_enabled, "key rotation was off during the run, and is on again");
    expect(sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].gpu_decrypt_next == 64 &&
           sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].gpu_encrypt_next == 2 * 64,
           "the rounds ran on the CPU-to-GPU channel: one decryption, two encryptions each");
    expect(sim_cc_plain_writes == 0, "the GPU never wrote host memory in the clear");
    sim_wake_delay_us = 0;

    printf("18. Doorbell on the GPU-to-CPU channel, no marker, 2 ms before each doorbell\n");
    sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_GPU_TO_CPU;
    p = run(DOORBELL, 8, 2000, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 8 && all_flags_are(&p, 0), "8 clean rounds");
    expect(p.copy_ns[0] > 0 && p.gate_ns[0] == 0, "answer time recorded, no marker time");
    expect(sim_all[UVM_CHANNEL_TYPE_GPU_TO_CPU][0].gpu_decrypt_next == 8 &&
           sim_all[UVM_CHANNEL_TYPE_GPU_TO_CPU][0].gpu_encrypt_next == 8,
           "the rounds ran on the GPU-to-CPU channel: one decryption, one encryption each");
    sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU;

    printf("19. Doorbell: held work that starts before the CPU rings\n");
    sim_fault = SIM_EARLY_LAUNCH;
    p = run(MARKER | DOORBELL, 4, 20000, 100);
    expect(p.rmStatus == NV_OK && p.rounds_done == 4, "the rounds complete, because the nonce was already in place");
    expect(all_flags_are(&p, UVM_TEST_DBLV_GATE_FLAG_NOT_HELD), "every round is flagged NOT_HELD");

    printf("20. Doorbell: a GPU that ignores the CPU's doorbell\n");
    sim_fault = SIM_DOORBELL_IGNORED;
    p = run(DOORBELL, 4, 0, 50);
    expect(p.rounds_done == 1 && p.rmStatus != NV_OK, "stops at the first round with an error");
    expect(p.flags[0] == UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT, "flagged OPEN_TIMEOUT: no answer came");

    printf("21. Doorbell: a driver that does not hold the doorbell back\n");
    /* A fault before this one may have left the two sides' IV counters apart. */
    for (i = 0; i < 3; i++)
        memset(sim_all[i], 0, sizeof(sim_all[i]));
    sim_fault = SIM_NO_HOLD;
    p = run(DOORBELL, 4, 0, 100);
    expect(p.rmStatus == NV_ERR_NOT_SUPPORTED && p.rounds_done == 1, "refused at the first round");
    expect(p.flags[0] == UVM_TEST_DBLV_GATE_FLAG_NO_HOLD, "flagged NO_HOLD");
    expect(uvm_dblv_gate_hold_doorbell_push == NULL, "no push is left held");

    printf("22. Doorbell: a GPU that decrypts with the wrong IV\n");
    /* A fault before this one may have left the two sides' IV counters apart. */
    for (i = 0; i < 3; i++)
        memset(sim_all[i], 0, sizeof(sim_all[i]));
    sim_fault = SIM_IV_SKEW;
    p = run(DOORBELL, 4, 0, 100);
    expect(p.rounds_done == 1 && p.rmStatus != NV_OK, "stops at the first round with an error");
    expect(p.flags[0] == UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT, "flagged OPEN_TIMEOUT: no answer came");

    printf("23. Doorbell: a GPU whose answer is damaged\n");
    for (i = 0; i < 3; i++)
        memset(sim_all[i], 0, sizeof(sim_all[i]));
    sim_fault = SIM_CORRUPT;
    p = run(DOORBELL, 4, 0, 100);
    expect(p.rmStatus == NV_OK && p.rounds_done == 4, "the rounds complete");
    expect(all_flags_are(&p, UVM_TEST_DBLV_GATE_FLAG_AUTH_FAIL), "every round is flagged AUTH_FAIL");

    printf("24. Doorbell: combinations that must be refused\n");
    sim_fault = SIM_NORMAL;
    expect(run(DOORBELL | SECURE, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "doorbell and secure copy together");
    expect(run(DOORBELL | COPY, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "doorbell and plain copy together");
    g_uvm_global.conf_computing_enabled = false;
    p = run(DOORBELL, 1, 0, 100);
    expect(p.rmStatus == NV_ERR_NOT_SUPPORTED && p.conf_computing == 0, "doorbell without Confidential Computing");
    g_uvm_global.conf_computing_enabled = true;

    printf("25. Doorbell: the GPU still works after the faults\n");
    for (i = 0; i < 3; i++)
        memset(sim_all[i], 0, sizeof(sim_all[i]));
    p = run(MARKER | DOORBELL, 64, 0, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 64 && all_flags_are(&p, 0), "64 clean rounds");

    printf("26. Buffers are set up once, and kept from one run to the next\n");
    expect(release(RELEASE, 0) == NV_OK && sim_gpu_holds == 0, "after a release, nothing is kept or held");
    allocations = sim_allocations;
    p = run(MARKER | DOORBELL, 1, 0, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 1 && sim_allocations > allocations && sim_gpu_holds == 1,
           "the first run sets up its buffers, and holds the GPU");
    allocations = sim_allocations;
    p = run(MARKER | DOORBELL, 200, 0, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 200 && all_flags_are(&p, 0), "a second run, of 200 rounds, is clean");
    expect(sim_allocations == allocations && sim_gpu_holds == 1, "it sets up nothing new, and still holds the GPU once");

    printf("27. Ctrl-C ends a long run between rounds\n");
    sim_signal_after = 3;
    p = run(DOORBELL, 200, 0, 500);
    sim_signal_after = -1;
    expect(p.rmStatus == NV_ERR_SIGNAL_PENDING && p.rounds_done == 3, "stops after the third round");
    expect(all_flags_are(&p, 0) && p.copy_ns[2] > 0, "the three rounds that ran are reported");
    expect(uvm_dblv_gate_hold_doorbell_push == NULL, "no push is left held");

    printf("28. Results that are not locked in memory\n");
    sim_results_fault = true;
    p = run(DOORBELL, 4, 0, 500);
    sim_results_fault = false;
    expect(p.rmStatus == NV_ERR_INVALID_ADDRESS && p.rounds_done == 0, "refused at the first round's results");
    p = run(DOORBELL, 8, 0, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 8 && all_flags_are(&p, 0), "the next run is clean");
    g_uvm_global.conf_computing_enabled = false;

    printf("29. Kept buffers: reset each run, replaced when needed, freed on release and at unload\n");
    p = run(MARKER | COPY, 8, 50, 100);
    expect(p.rmStatus == NV_OK && all_flags_are(&p, 0), "step 1 after step 3: a clean run on buffers of the new kind");
    allocations = sim_allocations;
    p = run(MARKER | COPY, 8, 50, 100);
    expect(p.rmStatus == NV_OK && all_flags_are(&p, 0) && sim_allocations == allocations,
           "a second step-1 run on the same buffers: the gate, counted from 1 again, holds");
    expect(sim_gpu_holds == 1, "the GPU is held once throughout");
    frees = sim_frees;
    sim_second_gpu = true;
    p = run(MARKER | COPY, 4, 0, 100);
    sim_second_gpu = false;
    expect(p.rmStatus == NV_OK && all_flags_are(&p, 0) && sim_frees > frees && sim_gpu_holds == 1,
           "another GPU: the old buffers are freed, the old hold dropped, the new GPU held");
    expect(release(RELEASE | MARKER, 0) == NV_ERR_INVALID_ARGUMENT, "a release with other mode bits is refused");
    expect(release(RELEASE, 1) == NV_ERR_INVALID_ARGUMENT, "a release with rounds is refused");
    frees = sim_frees;
    expect(release(RELEASE, 0) == NV_OK && sim_frees > frees && sim_gpu_holds == 0, "a release frees the buffers and the hold");
    expect(release(RELEASE, 0) == NV_OK && sim_gpu_holds == 0, "a second release does nothing");
    p = run(MARKER, 4, 0, 100);
    expect(p.rmStatus == NV_OK && sim_gpu_holds == 1, "a run after a release sets up again");
    frees = sim_frees;
    uvm_dblv_gate_exit();
    expect(sim_frees > frees && sim_gpu_holds == 0, "unloading the module frees the buffers and the hold");

    printf("30. Doorbell: the flushes, with and without --no-barrier\n");
    g_uvm_global.conf_computing_enabled = true;
    for (i = 0; i < 3; i++)
        memset(sim_all[i], 0, sizeof(sim_all[i]));
    p = run(MARKER | DOORBELL, 1, 0, 500);
    expect(p.rmStatus == NV_OK && sim_pending.op_count == 3 &&
           sim_pending.ops[0].kind == SIM_OP_ENCRYPT && sim_pending.ops[0].flush == SIM_FLUSH_SYS &&
           sim_pending.ops[1].kind == SIM_OP_DECRYPT && sim_pending.ops[1].flush == SIM_FLUSH_GPU &&
           sim_pending.ops[2].kind == SIM_OP_ENCRYPT && sim_pending.ops[2].flush == SIM_FLUSH_SYS,
           "by default: marker flushed to host memory, decryption within the GPU, answer to host memory");
    p = run(MARKER | DOORBELL | NO_BARRIER, 8, 0, 500);
    expect(p.rmStatus == NV_OK && p.rounds_done == 8 && all_flags_are(&p, 0), "8 clean rounds without the two flushes");
    expect(sim_pending.op_count == 3 &&
           sim_pending.ops[0].flush == SIM_FLUSH_NONE && sim_pending.ops[1].flush == SIM_FLUSH_NONE &&
           sim_pending.ops[2].flush == SIM_FLUSH_SYS,
           "with --no-barrier: no flush after the marker or the decryption, the answer's kept");
    expect(run(MARKER | SECURE | NO_BARRIER, 1, 0, 500).rmStatus == NV_ERR_INVALID_ARGUMENT,
           "--no-barrier without the doorbell is refused");
    expect(release(RELEASE, 0) == NV_OK, "released");
    g_uvm_global.conf_computing_enabled = false;

    printf("31. Doorbell: each round records its channel, and a chosen channel is used\n");
    g_uvm_global.conf_computing_enabled = true;
    for (i = 0; i < 3; i++)
        memset(sim_all[i], 0, sizeof(sim_all[i]));
    sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU;
    p = run(DOORBELL, 4, 0, 500);
    timed = p.rmStatus == NV_OK && p.rounds_done == 4 && all_flags_are(&p, 0);
    for (i = 0; i < p.rounds_done; i++) {
        if (p.channel_id[i] != 100 || p.runlist_id[i] != 10 || p.ce_index[i] != 0 || p.channel_index[i] != 0 ||
            p.gpfifo_put[i] != i)
            timed = false;
    }
    expect(timed, "the driver's choice: the pool's first channel, and its queue slot moves on by one a round");
    sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_PICK(UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU, 1);
    p = run(DOORBELL, 4, 0, 500);
    expect(p.rmStatus == NV_OK && all_flags_are(&p, 0) && p.channel_id[0] == 101 && p.channel_index[3] == 1 &&
           sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][1].gpu_decrypt_next == 4,
           "channel 1 of the CPU-to-GPU pool chosen: the rounds ran on it");
    sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_PICK(UVM_TEST_DBLV_GATE_CHANNEL_GPU_TO_CPU, 1);
    p = run(DOORBELL, 2, 0, 500);
    expect(p.rmStatus == NV_OK && all_flags_are(&p, 0) && p.channel_id[0] == 103 && p.runlist_id[0] == 11 &&
           p.ce_index[0] == 1, "channel 1 of the GPU-to-CPU pool: its own channel, runlist and engine");
    sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_PICK(UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU, 2);
    expect(run(DOORBELL, 1, 0, 500).rmStatus == NV_ERR_INVALID_ARGUMENT, "a channel the pool does not have is refused");
    sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_PICK(UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU, 0);
    g_uvm_global.conf_computing_enabled = false;
    expect(run(MARKER | COPY, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "a chosen channel with step 1 is refused");
    sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU;
    expect(release(RELEASE, 0) == NV_OK, "released");

    printf("32. Doorbell: the Sentry's nonces, and the records it checks\n");
    g_uvm_global.conf_computing_enabled = true;
    for (i = 0; i < 3; i++)
        memset(sim_all[i], 0, sizeof(sim_all[i]));
    sim_want_crypto = true;
    p = run(DOORBELL, 4, 0, 500);
    timed = p.rmStatus == NV_OK && p.rounds_done == 4 && all_flags_are(&p, 0);
    for (i = 0; i < p.rounds_done; i++) {
        if (!sim_own_nonce_checks(&sim_crypto[i]) || sim_crypto[i].nonce.iv[0] != i ||
            sim_crypto[i].key_version != 7)
            timed = false;
    }
    expect(timed, "the test's own nonces: each record holds the nonce, its IV, and an answer that decrypts to it");
    sim_sentry_seal(4, 16, sim_key);
    sim_cpu_decrypts = 0;
    p = run(DOORBELL | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE, 8, 0, 500);
    timed = p.rmStatus == NV_OK && p.rounds_done == 8 && all_flags_are(&p, 0);
    for (i = 0; i < p.rounds_done; i++) {
        static const NvU8 zero[16];

        if (sim_crypto[i].from_sentry != 1 || memcmp(sim_crypto[i].plain, zero, 16) != 0 ||
            !sim_sentry_checks(&sim_crypto[i]))
            timed = false;
    }
    expect(timed, "8 rounds on the Sentry's nonces: every answer decrypts, with the Sentry's key, to its nonce");
    expect(sim_cpu_decrypts == 0, "the host decrypted nothing: the answers are the Sentry's to check");
    expect(sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].cpu_encrypt_next == 12 &&
           sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].gpu_decrypt_next == 12,
           "the CPU's and the GPU's IVs are still in step");
    p = run(MARKER | DOORBELL | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE, 2, 0, 500);
    expect(p.rmStatus == NV_OK && all_flags_are(&p, 0) && sim_sentry_checks(&sim_crypto[1]) && sim_cpu_decrypts == 2,
           "with the marker: the host decrypts only the marker");
    sim_sentry_seal(16, 8, sim_key);
    p = run(DOORBELL | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE, 4, 0, 500);
    expect(p.rmStatus == NV_OK && p.flags[0] == UVM_TEST_DBLV_GATE_FLAG_OWN_NONCE &&
           p.flags[1] == UVM_TEST_DBLV_GATE_FLAG_OWN_NONCE && p.flags[2] == 0 && p.flags[3] == 0 &&
           sim_own_nonce_checks(&sim_crypto[0]) && sim_own_nonce_checks(&sim_crypto[1]) &&
           sim_sentry_checks(&sim_crypto[2]) && sim_sentry_checks(&sim_crypto[3]),
           "a table that starts two IVs late: two rounds on the test's own nonces, flagged, then the Sentry's");
    sim_sentry_seal(18, 8, sim_key);
    sim_nonces[0].iv[8] ^= 0x40;
    p = run(DOORBELL | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE, 2, 0, 500);
    expect(p.rmStatus == NV_OK && p.flags[0] == UVM_TEST_DBLV_GATE_FLAG_OWN_NONCE && p.flags[1] == 0 &&
           sim_sentry_checks(&sim_crypto[1]),
           "an entry whose counter matches but whose other IV bytes do not is not used");
    sim_sentry_seal(20, 8, sim_key);
    sim_nonces_fault = true;
    p = run(DOORBELL | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE, 2, 0, 500);
    expect(p.rmStatus == NV_ERR_INVALID_ADDRESS && p.rounds_done == 0 &&
           sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].cpu_encrypt_next == 20,
           "a table not locked in memory: refused before any round, and no IV taken");
    sim_nonces_fault = false;
    sim_sentry_seal(20, 8, sim_key ^ 1);
    p = run(DOORBELL | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE, 2, 0, 200);
    expect(p.rounds_done == 1 && p.rmStatus != NV_OK && p.flags[0] == UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT,
           "nonces sealed with the wrong key: the GPU's decryption fails, no answer comes, the run stops");
    for (i = 0; i < 3; i++)
        memset(sim_all[i], 0, sizeof(sim_all[i]));
    sim_sentry_seal(0, 8, sim_key);
    expect(run(MARKER | SECURE | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE, 1, 0, 500).rmStatus == NV_ERR_INVALID_ARGUMENT,
           "the Sentry's nonces without the doorbell are refused");
    sim_pass_nonces = false;
    expect(run(DOORBELL | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE, 1, 0, 500).rmStatus == NV_ERR_INVALID_ARGUMENT,
           "the mode without a table is refused");
    sim_pass_nonces = true;
    sim_nonce_count = 0;
    expect(run(DOORBELL | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE, 1, 0, 500).rmStatus == NV_ERR_INVALID_ARGUMENT,
           "an empty table is refused");
    sim_nonce_count = 8;
    expect(run(DOORBELL, 1, 0, 500).rmStatus == NV_ERR_INVALID_ARGUMENT, "a table without the mode is refused");
    sim_pass_nonces = false;
    sim_nonce_count = 0;
    expect(run(MARKER | SECURE, 1, 0, 500).rmStatus == NV_ERR_INVALID_ARGUMENT,
           "crypto records without the doorbell are refused");
    sim_want_crypto = false;
    sim_reserved = 1;
    expect(run(DOORBELL, 1, 0, 500).rmStatus == NV_ERR_INVALID_ARGUMENT, "a reserved field not zero is refused");
    sim_reserved = 0;
    p = run(DOORBELL, 2, 0, 500);
    expect(p.rmStatus == NV_OK && all_flags_are(&p, 0), "without records or a table, the doorbell runs as before");
    expect(release(RELEASE, 0) == NV_OK, "released");
    g_uvm_global.conf_computing_enabled = false;

    printf("33. Doorbell: the probe round, and the strict mode for a withheld key\n");
    g_uvm_global.conf_computing_enabled = true;
    for (i = 0; i < 3; i++)
        memset(sim_all[i], 0, sizeof(sim_all[i]));
    sim_want_crypto = true;
    sim_cpu_decrypts = 0;
    p = run(MARKER | DOORBELL | UVM_TEST_DBLV_GATE_MODE_PROBE, 4, 0, 500);
    timed = p.rmStatus == NV_OK && p.rounds_done == 4 && all_flags_are(&p, 0);
    for (i = 0; i < p.rounds_done; i++) {
        static const NvU8 zero[16];
        UvmCslIv iv;
        NvU8 plain[16];

        memcpy(iv.iv, sim_crypto[i].answer.iv, 12);
        if (!sim_decrypt(sim_key, &iv, plain, sim_crypto[i].answer.cipher, 16, sim_crypto[i].answer.tag) ||
            sim_crypto[i].answer.iv[8] != 2 || p.gate_ns[i] == 0 || p.copy_ns[i] != 0)
            timed = false;
        memcpy(iv.iv, sim_crypto[i].nonce.iv, 12);
        if (sim_crypto[i].nonce.iv[0] != 0 || sim_crypto[i].nonce.iv[4] != 0xff || sim_crypto[i].nonce.iv[11] != 0xff ||
            memcmp(sim_crypto[i].plain, zero, 16) == 0 ||
            !sim_decrypt(sim_key, &iv, plain, sim_crypto[i].nonce.cipher, 16, sim_crypto[i].nonce.tag) ||
            memcmp(plain, sim_crypto[i].plain, 16) != 0)
            timed = false;
    }
    expect(timed, "4 probe rounds: each record holds the GPU's marker, and the host's own seal of a test nonce");
    expect(sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].cpu_encrypt_next == 0 &&
           sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].gpu_decrypt_next == 0,
           "no IV of the channel's was taken, and the GPU decrypted nothing");
    expect(sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].gpu_encrypt_next == 4 * 1 && sim_cpu_decrypts == 4,
           "the GPU encrypted only the markers, and the host decrypted only those");
    expect(run(DOORBELL | UVM_TEST_DBLV_GATE_MODE_PROBE, 1, 0, 500).rmStatus == NV_ERR_INVALID_ARGUMENT,
           "a probe without the marker is refused");
    sim_sentry_seal(0, 4, sim_key);
    expect(run(MARKER | DOORBELL | UVM_TEST_DBLV_GATE_MODE_PROBE | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE, 1, 0, 500)
               .rmStatus == NV_ERR_INVALID_ARGUMENT,
           "a probe with the Sentry's nonces is refused");
    p = run(DOORBELL | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE | UVM_TEST_DBLV_GATE_MODE_STRICT, 6, 0, 500);
    expect(p.rounds_done == 5 && p.rmStatus == NV_ERR_INVALID_STATE &&
           p.flags[0] == 0 && p.flags[3] == 0 && p.flags[4] == UVM_TEST_DBLV_GATE_FLAG_NO_NONCE &&
           sim_sentry_checks(&sim_crypto[3]),
           "strict: four rounds on the Sentry's nonces, then the fifth has none: flagged, and the run ends");
    expect(sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].cpu_encrypt_next == 5 &&
           sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].gpu_decrypt_next == 4,
           "the fifth round queued no decryption: the GPU did not fail, and the IVs are now one apart, as documented");
    sim_pass_nonces = false;
    sim_nonce_count = 0;
    expect(run(DOORBELL | UVM_TEST_DBLV_GATE_MODE_STRICT, 1, 0, 500).rmStatus == NV_ERR_INVALID_ARGUMENT,
           "strict without the Sentry's nonces is refused");
    sim_want_crypto = false;
    expect(release(RELEASE, 0) == NV_OK, "released");
    g_uvm_global.conf_computing_enabled = false;

    printf("34. Doorbell: live rounds, with the Sentry's nonces through the mailbox\n");
    {
        const NvU32 LIVE = UVM_TEST_DBLV_GATE_MODE_LIVE;
        const NvU32 STRICT = UVM_TEST_DBLV_GATE_MODE_STRICT;
        sim_live_sentry_t sentry;

        g_uvm_global.conf_computing_enabled = true;
        for (i = 0; i < 3; i++)
            memset(sim_all[i], 0, sizeof(sim_all[i]));
        sim_want_crypto = true;
        sim_cpu_decrypts = 0;
        memset(&sentry, 0, sizeof(sentry));
        p = run_live(DOORBELL | LIVE | STRICT, 8, 500, &sentry);
        timed = p.rmStatus == NV_OK && p.rounds_done == 8 && all_flags_are(&p, 0);
        for (i = 0; i < p.rounds_done; i++) {
            if (sim_crypto[i].from_sentry != 1 || sim_crypto[i].nonce.iv[0] != i)
                timed = false;
        }
        expect(timed, "8 live rounds, strict: each on the nonce the Sentry sealed for the IV the test posted");
        expect(sentry.answers_seen == 8 && sentry.answers_checked == 8,
               "the Sentry got all 8 answers back through the mailbox, and each opens to its nonce");
        expect(sentry.stamps_in_order, "the test's stamps are in order: posted, nonce seen, doorbell, answer");
        expect(sim_cpu_decrypts == 0, "the host decrypted nothing");
        expect(sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].cpu_encrypt_next == 8 &&
               sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].gpu_decrypt_next == 8, "the IVs are in step");

        memset(&sentry, 0, sizeof(sentry));
        sentry.silent_round = 3;
        p = run_live(DOORBELL | LIVE, 5, 100, &sentry);
        expect(p.rmStatus == NV_OK && p.rounds_done == 5 && p.flags[2] == UVM_TEST_DBLV_GATE_FLAG_OWN_NONCE &&
               p.flags[1] == 0 && p.flags[3] == 0 && sentry.answers_seen == 5 && sentry.answers_checked == 4,
               "not strict, a Sentry silent for round 3: the test's own nonce, flagged, and the run goes on");

        memset(&sentry, 0, sizeof(sentry));
        sentry.wrong_iv = true;
        p = run_live(DOORBELL | LIVE, 2, 100, &sentry);
        expect(p.rmStatus == NV_OK && all_flags_are(&p, UVM_TEST_DBLV_GATE_FLAG_OWN_NONCE) && sentry.answers_checked == 0,
               "a nonce sealed for another IV is not used");

        memset(&sentry, 0, sizeof(sentry));
        sentry.silent_round = 2;
        p = run_live(DOORBELL | LIVE | STRICT, 4, 100, &sentry);
        expect(p.rounds_done == 2 && p.rmStatus != NV_OK &&
               (p.flags[1] & UVM_TEST_DBLV_GATE_FLAG_NO_NONCE) && sentry.answers_seen == 2,
               "strict, a Sentry silent for round 2: nothing the GPU can open, the channel stops, the run ends, "
               "and the failure is posted");
        for (i = 0; i < 3; i++)
            memset(sim_all[i], 0, sizeof(sim_all[i]));

        sim_pass_mailbox = &sim_mailbox;
        memset(&sim_mailbox, 0, sizeof(sim_mailbox));
        sim_mailbox.down_seq = 7;
        expect(run(DOORBELL | LIVE, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "a mailbox not zeroed is refused");
        memset(&sim_mailbox, 0, sizeof(sim_mailbox));
        sim_nonces_fault = true;
        expect(run(DOORBELL | LIVE, 1, 0, 100).rmStatus == NV_ERR_INVALID_ADDRESS &&
               sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].cpu_encrypt_next == 0,
               "a mailbox not locked in memory is refused before any IV is taken");
        sim_nonces_fault = false;
        expect(run(MARKER | SECURE | LIVE, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "live without the doorbell is refused");
        sim_sentry_seal(0, 4, sim_key);
        expect(run(DOORBELL | LIVE | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT,
               "live with a table of nonces is refused");
        sim_pass_nonces = false;
        sim_nonce_count = 0;
        expect(run(MARKER | DOORBELL | LIVE | UVM_TEST_DBLV_GATE_MODE_PROBE, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT,
               "live with a probe is refused");
        expect(run(DOORBELL, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "a mailbox without live is refused");
        sim_pass_mailbox = NULL;
        expect(run(DOORBELL | LIVE, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "live without a mailbox is refused");
        sim_want_crypto = false;
        expect(release(RELEASE, 0) == NV_OK, "released");
        g_uvm_global.conf_computing_enabled = false;
    }

    /* ---- step 4: the doorbell without Confidential Computing ---- */
    {
        const NvU32 PLAIN = UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL;
        const NvU32 LIVE = UVM_TEST_DBLV_GATE_MODE_LIVE;
        sim_live_sentry_t sentry;

        printf("35. Plain doorbell: a GPU that behaves, marker and copies, 64 rounds\n");
        g_uvm_global.conf_computing_enabled = false;
        for (i = 0; i < 3; i++)
            memset(sim_all[i], 0, sizeof(sim_all[i]));
        sim_fault = SIM_NORMAL;
        sim_wake_delay_us = 20;
        sim_cpu_rings = 0;
        sim_cpu_decrypts = 0;
        p = run(MARKER | PLAIN, 64, 50, 500);
        expect(p.rmStatus == NV_OK && p.rounds_done == 64, "all 64 rounds ran");
        expect(all_flags_are(&p, 0), "no round is flagged: nothing ran before the doorbell, and every answer is the nonce");
        timed = true;
        for (i = 0; i < p.rounds_done; i++) {
            if (p.gate_ns[i] < 20000 || p.copy_ns[i] < p.gate_ns[i])
                timed = false;
        }
        expect(timed, "every round took at least the wake delay after the doorbell, and the copy followed the marker");
        expect(sim_cpu_rings == 64, "the CPU rang the doorbell once a round");
        expect(uvm_dblv_gate_hold_doorbell_push == NULL, "no push is left held");
        expect(sim_cpu_decrypts == 0 && sim_all[UVM_CHANNEL_TYPE_CPU_TO_GPU][0].cpu_encrypt_next == 0,
               "nothing was encrypted or decrypted");
        expect(p.channel_id[0] == 100 + 2 * UVM_CHANNEL_TYPE_CPU_TO_GPU, "the round ran on a CPU-to-GPU channel");
        sim_wake_delay_us = 0;
        p = run(PLAIN | NO_BARRIER, 8, 0, 500);
        expect(p.rmStatus == NV_OK && p.rounds_done == 8 && all_flags_are(&p, 0) && p.gate_ns[0] == 0,
               "no marker, no flushes, no park: passes, with no marker time");
        sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_PICK(UVM_TEST_DBLV_GATE_CHANNEL_GPU_TO_CPU, 1);
        p = run(PLAIN, 2, 0, 500);
        expect(p.rmStatus == NV_OK && all_flags_are(&p, 0) && p.channel_id[0] == 100 + 2 * UVM_CHANNEL_TYPE_GPU_TO_CPU + 1,
               "a chosen channel is used");
        sim_channel_choice = UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU;

        printf("36. Plain doorbell: faults are flagged\n");
        sim_fault = SIM_EARLY_LAUNCH;
        p = run(MARKER | PLAIN, 4, 100, 100);
        expect(p.rmStatus == NV_OK && all_flags_are(&p, UVM_TEST_DBLV_GATE_FLAG_NOT_HELD),
               "work that starts before the doorbell: every round flagged 0x1");
        sim_fault = SIM_DOORBELL_IGNORED;
        p = run(PLAIN, 4, 0, 50);
        expect(p.rmStatus != NV_OK && p.rounds_done == 1 && (p.flags[0] & UVM_TEST_DBLV_GATE_FLAG_OPEN_TIMEOUT),
               "a GPU that ignores the doorbell: the round times out and the run ends");
        sim_fault = SIM_NO_HOLD;
        p = run(PLAIN, 4, 0, 100);
        expect(p.rmStatus == NV_ERR_NOT_SUPPORTED && p.rounds_done == 1 && (p.flags[0] & UVM_TEST_DBLV_GATE_FLAG_NO_HOLD) &&
               uvm_dblv_gate_hold_doorbell_push == NULL,
               "a driver that does not hold the doorbell (an unpatched launch): flagged 0x20, and the run ends");
        sim_fault = SIM_CORRUPT;
        p = run(PLAIN, 2, 0, 50);
        expect(p.rounds_done == 1 && p.flags[0] != 0 && p.rmStatus != NV_OK, "a damaged copy is never taken for the answer");
        sim_fault = SIM_NORMAL;
        p = run(MARKER | PLAIN, 4, 0, 500);
        expect(p.rmStatus == NV_OK && all_flags_are(&p, 0), "the GPU still works after the faults");

        printf("37. Plain doorbell: combinations that must be refused\n");
        g_uvm_global.conf_computing_enabled = true;
        sim_cc_plain_writes = 0;
        p = run(PLAIN, 1, 0, 100);
        expect(p.rmStatus == NV_ERR_NOT_SUPPORTED && p.rounds_done == 0 && sim_cc_plain_writes == 0,
               "in Confidential Computing mode it is refused, before anything runs");
        g_uvm_global.conf_computing_enabled = false;
        expect(run(PLAIN | COPY, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "with the plain copy");
        expect(run(PLAIN | DOORBELL, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "with the encrypted doorbell");
        sim_want_crypto = true;
        expect(run(PLAIN, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT, "with crypto records");
        sim_want_crypto = false;
        sim_sentry_seal(0, 4, sim_key);
        expect(run(PLAIN | UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT,
               "with a table of the Sentry's nonces");
        sim_pass_nonces = false;
        sim_nonce_count = 0;
        expect(run(MARKER | PLAIN | UVM_TEST_DBLV_GATE_MODE_PROBE, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT,
               "with a probe");
        memset(&sim_mailbox, 0, sizeof(sim_mailbox));
        sim_pass_mailbox = &sim_mailbox;
        expect(run(PLAIN | LIVE | UVM_TEST_DBLV_GATE_MODE_STRICT, 1, 0, 100).rmStatus == NV_ERR_INVALID_ARGUMENT,
               "live and strict: strict is for a withheld key");
        sim_pass_mailbox = NULL;

        printf("38. Plain doorbell: live rounds, the nonce in the clear through the mailbox\n");
        memset(&sentry, 0, sizeof(sentry));
        sentry.plain = true;
        p = run_live(PLAIN | LIVE, 8, 500, &sentry);
        expect(p.rmStatus == NV_OK && p.rounds_done == 8 && all_flags_are(&p, 0), "8 live rounds, none flagged");
        expect(sentry.iv_stand_in, "each ready gave the round's number as the IV, the rest zero");
        expect(sentry.answers_seen == 8 && sentry.answers_checked == 8,
               "the Sentry got all 8 answers back, and each is its nonce");
        expect(sentry.stamps_in_order, "the test's stamps are in order: posted, nonce seen, doorbell, answer");
        memset(&sentry, 0, sizeof(sentry));
        sentry.plain = true;
        sentry.silent_round = 2;
        p = run_live(MARKER | PLAIN | LIVE, 4, 100, &sentry);
        expect(p.rmStatus == NV_OK && p.rounds_done == 4 && p.flags[1] == UVM_TEST_DBLV_GATE_FLAG_OWN_NONCE &&
               p.flags[0] == 0 && p.flags[2] == 0 && sentry.answers_seen == 4 && sentry.answers_checked == 3,
               "a Sentry silent for round 2: the test's own nonce, flagged, and the run goes on");
        memset(&sentry, 0, sizeof(sentry));
        sentry.plain = true;
        sentry.wrong_iv = true;
        p = run_live(PLAIN | LIVE, 2, 100, &sentry);
        expect(p.rmStatus == NV_OK && all_flags_are(&p, UVM_TEST_DBLV_GATE_FLAG_OWN_NONCE) && sentry.answers_checked == 0,
               "a nonce sent for another round's IV is not used");
        sim_fault = SIM_EARLY_LAUNCH;
        memset(&sentry, 0, sizeof(sentry));
        sentry.plain = true;
        p = run_live(PLAIN | LIVE, 1, 50, &sentry);
        expect(p.rounds_done == 1 && p.rmStatus != NV_OK && (p.flags[0] & UVM_TEST_DBLV_GATE_FLAG_NOT_HELD) &&
               sentry.answers_seen == 1 && sentry.answers_checked == 0,
               "live, work that starts before the doorbell copies the stale value: flagged, posted, and no answer checks");
        sim_fault = SIM_NORMAL;
        expect(release(RELEASE, 0) == NV_OK, "released");
    }

    pthread_mutex_lock(&sim_lock);
    sim_shutdown = true;
    pthread_cond_broadcast(&sim_wake);
    pthread_mutex_unlock(&sim_lock);
    pthread_join(gpu_thread, NULL);

    printf("\n%s\n", failures == 0 ? "all scenarios passed" : "SOME SCENARIOS FAILED");
    return failures == 0 ? 0 : 1;
}
#endif /* SIM_LIVE */
