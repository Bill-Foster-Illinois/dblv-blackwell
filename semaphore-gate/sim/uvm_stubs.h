/*
 * Stand-ins for the driver and kernel interfaces that uvm_dblv_gate_test.c
 * uses, so that the test file can be compiled and run in user space against
 * a simulated GPU (sim_gpu.c). run_sim.sh makes every header the test file
 * includes resolve to this one.
 *
 * The signatures are transcribed from NVIDIA open-gpu-kernel-modules
 * 620.85.02. This checks the test's logic. It does not check that the test
 * builds against the real driver, or how a real GPU behaves.
 */

#ifndef __UVM_STUBS_H__
#define __UVM_STUBS_H__

#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t  NvU8;
typedef uint32_t NvU32;
typedef int32_t  NvS32;
typedef unsigned long long NvU64;      /* as in the driver's nvtypes.h, so that %llx is right */
typedef unsigned long long NvLength;
typedef uint32_t NV_STATUS;

#define NV_OK                   0x00000000u
#define NV_ERR_GENERIC          0x0000FFFFu
#define NV_ERR_INVALID_ADDRESS  0x0000001Eu
#define NV_ERR_INVALID_ARGUMENT 0x0000001Fu
#define NV_ERR_INVALID_DEVICE   0x00000026u
#define NV_ERR_INVALID_STATE    0x00000040u
#define NV_ERR_NOT_SUPPORTED    0x00000056u
#define NV_ERR_SIGNAL_PENDING   0x00000064u
#define NV_ERR_TIMEOUT          0x00000065u

const char *nvstatusToString(NV_STATUS status);

#define UVM_IOCTL_BASE(i) i

#define UVM_TEST_PRINT(...)     fprintf(stderr, "  [test] " __VA_ARGS__)
#define BUILD_BUG_ON(condition) _Static_assert(!(condition), #condition)

#define READ_ONCE(x)        (*(const volatile __typeof__(x) *)&(x))
#define WRITE_ONCE(x, v)    (*(volatile __typeof__(x) *)&(x) = (v))
#define mb()                __sync_synchronize()

#define NSEC_PER_MSEC       1000000L

NvU64 ktime_get_raw_ns(void);
void udelay(unsigned long microseconds);
void usleep_range(unsigned long min_us, unsigned long max_us);
unsigned long msleep_interruptible(unsigned int milliseconds);
void get_random_bytes(void *buffer, size_t bytes);
#define cond_resched()      sched_yield()

struct mm_struct;
struct task_struct
{
    struct mm_struct *mm;
};
extern struct task_struct *current;
bool fatal_signal_pending(struct task_struct *task);

#define __user
long copy_to_user_nofault(void __user *dst, const void *src, size_t size);
long copy_from_user_nofault(void *dst, const void __user *src, size_t size);

struct file;

typedef struct
{
    bool conf_computing_enabled;
} uvm_global_t;
extern uvm_global_t g_uvm_global;
NV_STATUS uvm_global_get_status(void);

typedef struct
{
    NvU64 address;
    bool is_virtual;
} uvm_gpu_address_t;

typedef struct uvm_push_struct uvm_push_t;
typedef struct uvm_channel_manager_struct uvm_channel_manager_t;

/* ---- Confidential Computing ---- */

#define UVM_CONF_COMPUTING_AUTH_TAG_SIZE 16

typedef struct
{
    NvU8 iv[12];
    NvU8 fresh;
} UvmCslIv;

typedef struct uvm_channel_struct uvm_channel_t;

typedef struct
{
    NvU32 key_version;
    unsigned engine_index;
    NvU32 num_channels;
    uvm_channel_t *channels;
} uvm_channel_pool_t;

struct uvm_channel_struct
{
    uvm_channel_pool_t *pool;
    struct
    {
        NvU32 hwChannelId;
        NvU32 hwRunlistId;
    } channel_info;
    NvU32 cpu_put;

    /* The simulator's IV counters: what the CPU and the GPU each use next. */
    NvU64 cpu_encrypt_next;     /* CPU to GPU */
    NvU64 gpu_decrypt_next;
    NvU64 cpu_expect_next;      /* GPU to CPU */
    NvU64 gpu_encrypt_next;
};

unsigned uvm_channel_index_in_pool(const uvm_channel_t *channel);

struct uvm_channel_manager_struct
{
    struct
    {
        uvm_channel_pool_t *default_for_type[3];
    } pool_to_use;
};

void uvm_conf_computing_acquire_encryption_iv(uvm_channel_t *channel, UvmCslIv *iv);
void uvm_conf_computing_log_gpu_encryption(uvm_channel_t *channel, size_t size, UvmCslIv *iv);
void uvm_conf_computing_cpu_encrypt(uvm_channel_t *channel,
                                    void *dst_cipher,
                                    const void *src_plain,
                                    UvmCslIv *encrypt_iv,
                                    size_t size,
                                    void *auth_tag_buffer);
NV_STATUS uvm_conf_computing_cpu_decrypt(uvm_channel_t *channel,
                                         void *dst_plain,
                                         const void *src_cipher,
                                         const UvmCslIv *src_iv,
                                         NvU32 key_version,
                                         size_t size,
                                         const void *auth_tag_buffer);
NvU32 uvm_channel_pool_key_version(uvm_channel_pool_t *pool);

typedef struct
{
    void (*semaphore_release)(uvm_push_t *push, NvU64 gpu_va, NvU32 payload);
    void (*semaphore_acquire)(uvm_push_t *push, NvU64 gpu_va, NvU32 payload);
} uvm_host_hal_t;

typedef struct
{
    void (*memcopy)(uvm_push_t *push, uvm_gpu_address_t dst, uvm_gpu_address_t src, size_t size);
    void (*encrypt)(uvm_push_t *push, uvm_gpu_address_t dst, uvm_gpu_address_t src, NvU32 size,
                    uvm_gpu_address_t auth_tag);
    void (*decrypt)(uvm_push_t *push, uvm_gpu_address_t dst, uvm_gpu_address_t src, NvU32 size,
                    uvm_gpu_address_t auth_tag);
} uvm_ce_hal_t;

typedef struct
{
    NvU64 max_host_va;
    uvm_host_hal_t *host_hal;
    uvm_ce_hal_t *ce_hal;
} uvm_parent_gpu_t;

typedef struct
{
    uvm_parent_gpu_t *parent;
    uvm_channel_manager_t *channel_manager;
} uvm_gpu_t;

void uvm_gpu_retain(uvm_gpu_t *gpu);
void uvm_gpu_release(uvm_gpu_t *gpu);

#define DEFINE_MUTEX(name)  pthread_mutex_t name = PTHREAD_MUTEX_INITIALIZER
#define mutex_lock(m)       pthread_mutex_lock(m)
#define mutex_unlock(m)     pthread_mutex_unlock(m)

/* What apply_to_driver.py declares in uvm_test.h and calls from uvm_exit(). */
void uvm_dblv_gate_exit(void);

bool uvm_conf_computing_is_key_rotation_enabled(uvm_gpu_t *gpu);
void uvm_conf_computing_enable_key_rotation(uvm_gpu_t *gpu);
void uvm_conf_computing_disable_key_rotation(uvm_gpu_t *gpu);

typedef struct uvm_va_space_struct uvm_va_space_t;
uvm_va_space_t *uvm_va_space_get(struct file *filp);
void uvm_va_space_down_read_rm(uvm_va_space_t *va_space);
void uvm_va_space_up_read_rm(uvm_va_space_t *va_space);
uvm_gpu_t *uvm_va_space_find_first_gpu(uvm_va_space_t *va_space);

typedef struct uvm_mem_struct uvm_mem_t;
NV_STATUS uvm_mem_alloc_sysmem_and_map_cpu_kernel(NvU64 size, struct mm_struct *mm, uvm_mem_t **mem_out);
NV_STATUS uvm_mem_alloc_sysmem_dma_and_map_cpu_kernel(NvU64 size,
                                                      uvm_gpu_t *gpu,
                                                      struct mm_struct *mm,
                                                      uvm_mem_t **mem_out);
NV_STATUS uvm_mem_alloc_vidmem(NvU64 size, uvm_gpu_t *gpu, uvm_mem_t **mem_out);
NV_STATUS uvm_mem_map_gpu_kernel(uvm_mem_t *mem, uvm_gpu_t *gpu);
void *uvm_mem_get_cpu_addr_kernel(uvm_mem_t *mem);
uvm_gpu_address_t uvm_mem_gpu_address_virtual_kernel(uvm_mem_t *mem, uvm_gpu_t *gpu);
void uvm_mem_free(uvm_mem_t *mem);

typedef enum
{
    UVM_RM_MEM_TYPE_GPU,
    UVM_RM_MEM_TYPE_SYS,
} uvm_rm_mem_type_t;

typedef struct uvm_rm_mem_struct uvm_rm_mem_t;
NV_STATUS uvm_rm_mem_alloc(uvm_gpu_t *gpu,
                           uvm_rm_mem_type_t type,
                           NvLength size,
                           NvU64 gpu_alignment,
                           uvm_rm_mem_t **rm_mem_out);
NV_STATUS uvm_rm_mem_alloc_and_map_cpu(uvm_gpu_t *gpu,
                                       uvm_rm_mem_type_t type,
                                       NvLength size,
                                       NvU64 gpu_alignment,
                                       uvm_rm_mem_t **rm_mem_out);
void uvm_rm_mem_free(uvm_rm_mem_t *rm_mem);
void *uvm_rm_mem_get_cpu_va(uvm_rm_mem_t *rm_mem);
NvU64 uvm_rm_mem_get_gpu_uvm_va(uvm_rm_mem_t *rm_mem, uvm_gpu_t *gpu);
uvm_gpu_address_t uvm_rm_mem_get_gpu_va(uvm_rm_mem_t *rm_mem, uvm_gpu_t *gpu, bool is_proxy_va_space);

typedef enum
{
    UVM_CHANNEL_TYPE_CPU_TO_GPU,
    UVM_CHANNEL_TYPE_GPU_TO_CPU,
    UVM_CHANNEL_TYPE_GPU_INTERNAL,
} uvm_channel_type_t;

typedef enum
{
    UVM_PUSH_FLAG_NEXT_MEMBAR_NONE,
    UVM_PUSH_FLAG_NEXT_MEMBAR_GPU,
} uvm_push_flag_t;

#define SIM_PUSH_MAX_OPS 8

/* The flush after a copy-engine operation, as the driver chooses it from the push's flag. */
typedef enum
{
    SIM_FLUSH_SYS,      /* no flag: flush to host memory */
    SIM_FLUSH_NONE,     /* UVM_PUSH_FLAG_NEXT_MEMBAR_NONE */
    SIM_FLUSH_GPU,      /* UVM_PUSH_FLAG_NEXT_MEMBAR_GPU */
} sim_flush_t;

typedef struct
{
    enum { SIM_OP_RELEASE, SIM_OP_ACQUIRE, SIM_OP_COPY, SIM_OP_DECRYPT, SIM_OP_ENCRYPT } kind;
    sim_flush_t flush;
    NvU64 dst;
    NvU64 src;
    NvU32 payload;
    size_t size;
    NvU64 tag;
} sim_op_t;

struct uvm_push_struct
{
    sim_op_t ops[SIM_PUSH_MAX_OPS];
    int op_count;
    sim_flush_t next_flush;
    uvm_channel_t *channel;
};

NV_STATUS sim_push_begin(uvm_push_t *push, uvm_channel_type_t type);
NV_STATUS sim_push_begin_on_channel(uvm_push_t *push, uvm_channel_t *channel);
#define uvm_push_begin_on_channel(channel, push, ...) sim_push_begin_on_channel(push, channel)
uvm_gpu_t *uvm_push_get_gpu(uvm_push_t *push);
#define uvm_push_begin(manager, type, push, ...) ((void)(manager), sim_push_begin(push, type))
void uvm_push_set_flag(uvm_push_t *push, uvm_push_flag_t flag);
void uvm_push_end(uvm_push_t *push);
NV_STATUS uvm_push_wait(uvm_push_t *push);

/*
 * What apply_to_driver.py adds to uvm_channel.c and uvm_channel.h: the one
 * push whose doorbell the driver holds back, and the CPU's ring.
 */
extern uvm_push_t *uvm_dblv_gate_hold_doorbell_push;
void uvm_dblv_gate_ring_doorbell(uvm_channel_t *channel);

#endif /* __UVM_STUBS_H__ */
