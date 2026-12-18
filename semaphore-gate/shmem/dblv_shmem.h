/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/*
 * dblv_shmem: shared, unencrypted memory for a network card to write by
 * RDMA, in a confidential VM. The kernel module's interface, for it and for
 * the programs that use it.
 *
 * In an AMD SEV-SNP or Intel TDX guest, memory is private, encrypted with the
 * guest's key, and a device's writes reach only pages the guest has shared.
 * An ordinary RDMA registration maps the program's private pages through
 * bounce buffers, so a card's writes land there and are never seen. This
 * module allocates whole pages, shares them, and hands them out as a
 * dma-buf: the program maps the dma-buf to read and write the pages, and
 * registers it with ibv_reg_dmabuf_mr for the card to write them directly.
 *
 * Only sealed values go there (the Sentry's nonces, the GPU's answers), so
 * sharing the pages with the hypervisor gives nothing away: it could alter
 * them on the wire anyway.
 */

#ifndef DBLV_SHMEM_H
#define DBLV_SHMEM_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define DBLV_SHMEM_DEVICE "/dev/dblv_shmem"

/* The most one allocation gives. */
#define DBLV_SHMEM_MAX_SIZE (1u << 20)

/* Out, in flags: the pages were made shared, because memory encryption is on. */
#define DBLV_SHMEM_SHARED 0x1u

struct dblv_shmem_alloc
{
    __u64 size;     /* in: bytes wanted; out: bytes given, in whole pages */
    __s32 fd;       /* out: the dma-buf, to map and to register */
    __u32 flags;    /* in: 0; out: DBLV_SHMEM_SHARED or 0 */
};

#define DBLV_SHMEM_IOCTL_ALLOC _IOWR('D', 0x51, struct dblv_shmem_alloc)

#endif /* DBLV_SHMEM_H */
