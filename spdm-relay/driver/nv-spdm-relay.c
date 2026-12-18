/*
 * The SPDM relay, on the side of the driver that knows Linux.
 *
 * While the driver waits for a Sentry (see spdm_relay.c), this file offers
 * /dev/nvidia-spdm-relay to one program run by root. That program hands in
 * one thing at a time: a frame for the GPU, or the end of the relay with or
 * without a key. Each is passed to the waiting driver, and the driver's
 * answer is passed back.
 *
 * There is one buffer and one exchange at a time:
 *
 *     idle  ->  handed in  ->  taken by the driver  ->  answered  ->  idle
 *
 * The device is created when the driver starts waiting and removed when it
 * stops. Nothing here reads a frame. The key passes through the buffer once
 * and is wiped from it.
 *
 * Written against NVIDIA open-gpu-kernel-modules 620.85.02. Compiled into
 * the driver against Linux 6.8 headers. Run on an RTX PRO 6000 on Verda, December 2026.
 * Part of the DBLV experiments, not of NVIDIA's driver.
 */

#include "os-interface.h"
#include "nv-linux.h"

#include <linux/capability.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

#include "nv-spdm-relay.h"
#include "nv-spdm-relay-ioctl.h"

#define RELAY_ANSWER_TIMEOUT_MS 60000   /* how long the relay program waits for the driver's answer */

enum spdm_relay_stage
{
    RELAY_IDLE,
    RELAY_HANDED_IN,
    RELAY_TAKEN,
    RELAY_ANSWERED,
};

static DEFINE_MUTEX(spdm_relay_lock);                    /* guards everything below */
static DEFINE_MUTEX(spdm_relay_one_caller);              /* one call from the relay program at a time */
static DECLARE_WAIT_QUEUE_HEAD(spdm_relay_driver_wait);  /* the driver sleeps here */
static DECLARE_WAIT_QUEUE_HEAD(spdm_relay_program_wait); /* the relay program sleeps here */

static bool             spdm_relay_active;       /* the driver is waiting for a Sentry */
static bool             spdm_relay_broken;       /* an exchange was abandoned half way */
static bool             spdm_relay_in_use;       /* a program has the device open */
static enum spdm_relay_stage spdm_relay_stage;
static u32              spdm_relay_event;
static u32              spdm_relay_size;
static u32              spdm_relay_max_frame;
static NV_STATUS        spdm_relay_status;
static u8              *spdm_relay_buffer;

/* ---- called by the relay program ---- */

/*
 * Hand one thing to the driver and sleep until it answers.
 * Returns 0 and the answer's size, or a negative error.
 */
static int spdm_relay_hand_in(u32 event, const u8 *data, u32 size, u8 *answer, u32 *answer_size)
{
    long waited;
    int result;

    if (mutex_lock_killable(&spdm_relay_one_caller))
        return -EINTR;

    mutex_lock(&spdm_relay_lock);
    if (!spdm_relay_active || spdm_relay_broken)
        result = -ENOTCONN;
    else if (spdm_relay_stage != RELAY_IDLE)
        result = -EBUSY;
    else if (size > spdm_relay_max_frame)
        result = -EMSGSIZE;
    else
    {
        if (size != 0)
            memcpy(spdm_relay_buffer, data, size);
        spdm_relay_size  = size;
        spdm_relay_event = event;
        spdm_relay_stage = RELAY_HANDED_IN;
        result = 0;
    }
    mutex_unlock(&spdm_relay_lock);

    if (result != 0)
        goto out;

    wake_up(&spdm_relay_driver_wait);

    waited = wait_event_killable_timeout(spdm_relay_program_wait,
                                         spdm_relay_stage == RELAY_ANSWERED || !spdm_relay_active,
                                         msecs_to_jiffies(RELAY_ANSWER_TIMEOUT_MS));

    mutex_lock(&spdm_relay_lock);
    if (spdm_relay_stage == RELAY_ANSWERED)
    {
        if (spdm_relay_status != NV_OK)
            result = -EIO;
        else if (answer != NULL)
        {
            memcpy(answer, spdm_relay_buffer, spdm_relay_size);
            *answer_size = spdm_relay_size;
        }
        spdm_relay_stage = RELAY_IDLE;
    }
    else if (!spdm_relay_active)
    {
        result = -ENOTCONN;
    }
    else
    {
        /* Timed out or killed with the driver half way. The session cannot be trusted now. */
        spdm_relay_broken = true;
        result = (waited == 0) ? -ETIMEDOUT : -EINTR;
    }
    mutex_unlock(&spdm_relay_lock);

    if (result == -ETIMEDOUT || result == -EINTR)
        wake_up(&spdm_relay_driver_wait);

out:
    mutex_unlock(&spdm_relay_one_caller);
    return result;
}

static long spdm_relay_exchange(unsigned long arg)
{
    struct nv_spdm_relay_exchange *exchange;
    u32 answer_size = 0;
    long result;

    exchange = vmalloc(sizeof(*exchange));
    if (exchange == NULL)
        return -ENOMEM;

    if (copy_from_user(exchange, (void __user *)arg, sizeof(*exchange)))
        result = -EFAULT;
    else if (exchange->request_size == 0 || exchange->request_size > NV_SPDM_RELAY_MAX_FRAME)
        result = -EMSGSIZE;
    else
    {
        result = spdm_relay_hand_in(NV_SPDM_RELAY_EVENT_FRAME, exchange->frame, exchange->request_size,
                               exchange->frame, &answer_size);
        if (result == 0)
        {
            exchange->response_size = answer_size;
            if (copy_to_user((void __user *)arg, exchange, sizeof(*exchange)))
                result = -EFAULT;
        }
    }

    vfree(exchange);
    return result;
}

static long spdm_relay_finish(unsigned long arg)
{
    struct nv_spdm_relay_finish finish;
    long result;

    if (copy_from_user(&finish, (void __user *)arg, sizeof(finish)))
        return -EFAULT;

    if (finish.have_key)
        result = spdm_relay_hand_in(NV_SPDM_RELAY_EVENT_KEY, finish.key, sizeof(finish.key), NULL, NULL);
    else
        result = spdm_relay_hand_in(NV_SPDM_RELAY_EVENT_NO_KEY, NULL, 0, NULL, NULL);

    memzero_explicit(&finish, sizeof(finish));
    return result;
}

static long spdm_relay_finish_package(unsigned long arg)
{
    struct nv_spdm_relay_finish_package *finish;
    long result;

    finish = vmalloc(sizeof(*finish));
    if (finish == NULL)
        return -ENOMEM;

    if (copy_from_user(finish, (void __user *)arg, sizeof(*finish)))
        result = -EFAULT;
    else if (finish->size != NV_SPDM_RELAY_PACKAGE_SIZE || finish->reserved != 0)
        result = -EINVAL;
    else
        result = spdm_relay_hand_in(NV_SPDM_RELAY_EVENT_PACKAGE, finish->package, finish->size, NULL, NULL);

    memzero_explicit(finish, sizeof(*finish));
    vfree(finish);
    return result;
}

static long spdm_relay_ioctl(struct file *file, unsigned int command, unsigned long arg)
{
    switch (command)
    {
        case NV_SPDM_RELAY_INFO:
        {
            struct nv_spdm_relay_info info = { 0 };

            mutex_lock(&spdm_relay_lock);
            info.max_frame = spdm_relay_active ? spdm_relay_max_frame : 0;
            mutex_unlock(&spdm_relay_lock);
            if (info.max_frame == 0)
                return -ENOTCONN;
            return copy_to_user((void __user *)arg, &info, sizeof(info)) ? -EFAULT : 0;
        }

        case NV_SPDM_RELAY_EXCHANGE:
            return spdm_relay_exchange(arg);

        case NV_SPDM_RELAY_FINISH:
            return spdm_relay_finish(arg);
        case NV_SPDM_RELAY_FINISH_PACKAGE:
            return spdm_relay_finish_package(arg);

        default:
            return -ENOTTY;
    }
}

static int spdm_relay_open(struct inode *inode, struct file *file)
{
    int result = 0;

    /* The program on this device decides what reaches the GPU's SPDM responder. Root only. */
    if (!capable(CAP_SYS_ADMIN))
        return -EPERM;

    mutex_lock(&spdm_relay_lock);
    if (!spdm_relay_active)
        result = -ENOTCONN;
    else if (spdm_relay_in_use)
        result = -EBUSY;
    else
        spdm_relay_in_use = true;
    mutex_unlock(&spdm_relay_lock);

    return result;
}

static int spdm_relay_release(struct inode *inode, struct file *file)
{
    mutex_lock(&spdm_relay_lock);
    spdm_relay_in_use = false;
    mutex_unlock(&spdm_relay_lock);
    return 0;
}

static const struct file_operations spdm_relay_fops =
{
    .owner          = THIS_MODULE,
    .open           = spdm_relay_open,
    .release        = spdm_relay_release,
    .unlocked_ioctl = spdm_relay_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl   = spdm_relay_ioctl,
#endif
    .llseek         = noop_llseek,
};

static struct miscdevice spdm_relay_device =
{
    .minor = MISC_DYNAMIC_MINOR,
    .name  = NV_SPDM_RELAY_DEVICE_NAME,
    .fops  = &spdm_relay_fops,
    .mode  = 0600,
};

/* ---- called by the driver. See nv-spdm-relay.h ---- */

NV_STATUS NV_API_CALL os_spdm_relay_open(NvU32 maxFrameSize)
{
    u8 *buffer;

    if (maxFrameSize == 0 || maxFrameSize > NV_SPDM_RELAY_MAX_FRAME)
        return NV_ERR_INVALID_ARGUMENT;

    buffer = vzalloc(NV_SPDM_RELAY_MAX_FRAME);
    if (buffer == NULL)
        return NV_ERR_NO_MEMORY;

    mutex_lock(&spdm_relay_lock);
    if (spdm_relay_active)
    {
        mutex_unlock(&spdm_relay_lock);
        vfree(buffer);
        return NV_ERR_IN_USE;       /* one GPU at a time */
    }
    spdm_relay_buffer    = buffer;
    spdm_relay_max_frame = maxFrameSize;
    spdm_relay_stage     = RELAY_IDLE;
    spdm_relay_broken    = false;
    spdm_relay_active    = true;
    mutex_unlock(&spdm_relay_lock);

    spdm_relay_device.minor = MISC_DYNAMIC_MINOR;      /* older kernels leave the last number there */
    if (misc_register(&spdm_relay_device) != 0)
    {
        mutex_lock(&spdm_relay_lock);
        spdm_relay_active = false;
        spdm_relay_buffer = NULL;
        mutex_unlock(&spdm_relay_lock);
        vfree(buffer);
        return NV_ERR_OPERATING_SYSTEM;
    }

    return NV_OK;
}

NV_STATUS NV_API_CALL os_spdm_relay_wait(NvU8 *pBuffer, NvU32 bufferSize,
                                         NvU32 *pSize, NvU32 *pEvent, NvU32 timeoutMs)
{
    NV_STATUS status = NV_OK;
    long waited;

    waited = wait_event_killable_timeout(spdm_relay_driver_wait,
                                         spdm_relay_stage == RELAY_HANDED_IN || spdm_relay_broken,
                                         msecs_to_jiffies(timeoutMs));
    if (waited == 0)
        return NV_ERR_TIMEOUT;
    if (waited < 0)
        return NV_ERR_SIGNAL_PENDING;

    mutex_lock(&spdm_relay_lock);
    if (spdm_relay_broken || spdm_relay_stage != RELAY_HANDED_IN)
        status = NV_ERR_INVALID_STATE;
    else if (spdm_relay_size > bufferSize)
    {
        spdm_relay_status = NV_ERR_BUFFER_TOO_SMALL;
        spdm_relay_stage  = RELAY_ANSWERED;
        status       = NV_ERR_BUFFER_TOO_SMALL;
    }
    else
    {
        if (spdm_relay_size != 0)
            memcpy(pBuffer, spdm_relay_buffer, spdm_relay_size);
        *pSize  = spdm_relay_size;
        *pEvent = spdm_relay_event;
        spdm_relay_stage = RELAY_TAKEN;

        /* The buffer may have held a key. The driver has its copy now. */
        memzero_explicit(spdm_relay_buffer, NV_SPDM_RELAY_MAX_FRAME);
    }
    mutex_unlock(&spdm_relay_lock);

    if (status == NV_ERR_BUFFER_TOO_SMALL)
        wake_up(&spdm_relay_program_wait);

    return status;
}

void NV_API_CALL os_spdm_relay_reply(const NvU8 *pBuffer, NvU32 size, NV_STATUS status)
{
    mutex_lock(&spdm_relay_lock);
    if (spdm_relay_stage == RELAY_TAKEN)
    {
        if (status == NV_OK && pBuffer != NULL && size != 0 && size <= NV_SPDM_RELAY_MAX_FRAME)
        {
            memcpy(spdm_relay_buffer, pBuffer, size);
            spdm_relay_size = size;
        }
        else
        {
            spdm_relay_size = 0;
        }
        spdm_relay_status = status;
        spdm_relay_stage  = RELAY_ANSWERED;
    }
    mutex_unlock(&spdm_relay_lock);

    wake_up(&spdm_relay_program_wait);
}

void NV_API_CALL os_spdm_relay_close(void)
{
    u8 *buffer;

    mutex_lock(&spdm_relay_lock);
    if (!spdm_relay_active)
    {
        mutex_unlock(&spdm_relay_lock);
        return;
    }
    spdm_relay_active = false;
    mutex_unlock(&spdm_relay_lock);

    /* Let a waiting relay program see that it is over, then take the device away. */
    wake_up_all(&spdm_relay_program_wait);
    misc_deregister(&spdm_relay_device);

    /* Any call still inside takes spdm_relay_one_caller, and leaves on seeing spdm_relay_active false. */
    mutex_lock(&spdm_relay_one_caller);
    mutex_lock(&spdm_relay_lock);
    buffer       = spdm_relay_buffer;
    spdm_relay_buffer = NULL;
    spdm_relay_stage  = RELAY_IDLE;
    mutex_unlock(&spdm_relay_lock);
    mutex_unlock(&spdm_relay_one_caller);

    if (buffer != NULL)
    {
        memzero_explicit(buffer, NV_SPDM_RELAY_MAX_FRAME);
        vfree(buffer);
    }
}
