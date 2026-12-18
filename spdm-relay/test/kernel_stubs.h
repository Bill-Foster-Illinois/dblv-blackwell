/*
 * Stand-ins for the few parts of Linux that nv-spdm-relay.c uses, so that
 * the file can run in an ordinary program. See harness.c.
 *
 * Locks are real. Sleeping on a wait queue is replaced by looking again
 * every millisecond, which is slower and otherwise the same.
 */

#ifndef KERNEL_STUBS_H
#define KERNEL_STUBS_H

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint32_t u32;

#define __user
#define THIS_MODULE         NULL
#define CAP_SYS_ADMIN       21
#define MISC_DYNAMIC_MINOR  255

struct inode;
struct file;

struct file_operations
{
    void *owner;
    int (*open)(struct inode *, struct file *);
    int (*release)(struct inode *, struct file *);
    long (*unlocked_ioctl)(struct file *, unsigned int, unsigned long);
    long (*compat_ioctl)(struct file *, unsigned int, unsigned long);
    long long (*llseek)(struct file *, long long, int);
};

struct miscdevice
{
    int minor;
    const char *name;
    const struct file_operations *fops;
    unsigned short mode;
};

/* Supplied by harness.c. */
int misc_register(struct miscdevice *device);
void misc_deregister(struct miscdevice *device);
long long noop_llseek(struct file *file, long long offset, int whence);
bool capable(int capability);

struct mutex { pthread_mutex_t lock; };
#define DEFINE_MUTEX(name)      struct mutex name = { PTHREAD_MUTEX_INITIALIZER }
#define mutex_lock(m)           pthread_mutex_lock(&(m)->lock)
#define mutex_unlock(m)         pthread_mutex_unlock(&(m)->lock)
#define mutex_lock_killable(m)  pthread_mutex_lock(&(m)->lock)

typedef struct { int unused; } wait_queue_head_t;
#define DECLARE_WAIT_QUEUE_HEAD(name)   wait_queue_head_t name
#define wake_up(queue)                  ((void)(queue))
#define wake_up_all(queue)              ((void)(queue))
#define msecs_to_jiffies(ms)            ((long)(ms))

/* As in Linux: 0 if the time ran out with the condition false, otherwise at least 1. */
#define wait_event_killable_timeout(queue, condition, timeout)  \
    ({                                                          \
        long left_ = (timeout);                                 \
        (void)(queue);                                          \
        while (!(condition) && left_ > 0) {                     \
            usleep(1000);                                       \
            left_--;                                            \
        }                                                       \
        (condition) ? (left_ > 0 ? left_ : 1) : 0;              \
    })

#define vmalloc(size)                   malloc(size)
#define vzalloc(size)                   calloc(1, (size))
#define vfree(pointer)                  free(pointer)
#define memzero_explicit(data, size)    memset((data), 0, (size))

static inline unsigned long copy_from_user(void *to, const void *from, unsigned long size)
{
    memcpy(to, from, size);
    return 0;
}

static inline unsigned long copy_to_user(void *to, const void *from, unsigned long size)
{
    memcpy(to, from, size);
    return 0;
}

#endif /* KERNEL_STUBS_H */
