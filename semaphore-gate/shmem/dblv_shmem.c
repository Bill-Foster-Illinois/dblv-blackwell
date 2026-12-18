// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * dblv_shmem: shared, unencrypted memory for a network card to write by
 * RDMA, in a confidential VM. See dblv_shmem.h for why.
 *
 * /dev/dblv_shmem takes one ioctl, DBLV_SHMEM_IOCTL_ALLOC. It allocates
 * physically contiguous pages, zeroed; where memory encryption is on, makes
 * them shared with set_memory_decrypted and zeroes them again; and returns a
 * dma-buf of them. The dma-buf:
 *
 *   - maps into the program with the encryption bit clear, as the kernel's
 *     own mapping of the pages now is;
 *   - gives a device the pages' plain physical address, as dma-direct does
 *     for memory it has made shared itself (phys_to_dma_unencrypted), with no
 *     bounce buffer. So it refuses a device behind an IOMMU, a DMA offset, or
 *     DMA operations of its own, where that would be wrong;
 *   - on release, makes the pages private again before freeing them. If that
 *     fails they are leaked, never returned shared.
 *
 * Build:  make -C /lib/modules/$(uname -r)/build M=$PWD modules
 * Load:   sudo insmod dblv_shmem.ko
 *
 * An experiment, for the DBLV live rounds (../README.md, "Over RDMA").
 */

#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/dma-buf.h>
#include <linux/dma-map-ops.h>
#include <linux/iommu.h>
#include <linux/scatterlist.h>
#include <linux/set_memory.h>
#include <linux/cc_platform.h>
#include <linux/uaccess.h>

#include "dblv_shmem.h"

struct dblv_shmem
{
    struct page *pages;
    unsigned int order;
    size_t size;
    bool shared;            /* made shared with set_memory_decrypted */
};

static unsigned long dblv_shmem_address(const struct dblv_shmem *mem)
{
    return (unsigned long)page_address(mem->pages);
}

/* Free the pages, private again first. Leak them if they cannot be made private. */
static void dblv_shmem_free(struct dblv_shmem *mem)
{
    if (mem->shared && set_memory_encrypted(dblv_shmem_address(mem), 1 << mem->order) != 0)
        pr_warn("dblv_shmem: %zu bytes could not be made private again; leaking them\n", mem->size);
    else
        __free_pages(mem->pages, mem->order);
    kfree(mem);
}

/* A device may use the pages only if its DMA address is their physical address. */
static int dblv_shmem_attach(struct dma_buf *dmabuf, struct dma_buf_attachment *attach)
{
    struct device *dev = attach->dev;

    if (device_iommu_mapped(dev) || dev->dma_range_map || get_dma_ops(dev)) {
        dev_warn(dev, "dblv_shmem: this device's DMA goes through an IOMMU, an offset or operations of its own; "
                      "not supported\n");
        return -EOPNOTSUPP;
    }
    return 0;
}

static struct sg_table *dblv_shmem_map(struct dma_buf_attachment *attach, enum dma_data_direction direction)
{
    struct dblv_shmem *mem = attach->dmabuf->priv;
    struct sg_table *table = kzalloc(sizeof(*table), GFP_KERNEL);

    if (!table)
        return ERR_PTR(-ENOMEM);
    if (sg_alloc_table(table, 1, GFP_KERNEL) != 0) {
        kfree(table);
        return ERR_PTR(-ENOMEM);
    }
    sg_set_page(table->sgl, mem->pages, mem->size, 0);
    /* Shared pages: the device reaches them at their plain physical address. */
    sg_dma_address(table->sgl) = page_to_phys(mem->pages);
    sg_dma_len(table->sgl) = mem->size;
    return table;
}

static void dblv_shmem_unmap(struct dma_buf_attachment *attach, struct sg_table *table,
                             enum dma_data_direction direction)
{
    sg_free_table(table);
    kfree(table);
}

static int dblv_shmem_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
    struct dblv_shmem *mem = dmabuf->priv;
    const unsigned long pages = vma_pages(vma);

    if (vma->vm_pgoff + pages > (mem->size >> PAGE_SHIFT))
        return -EINVAL;
    /* As the kernel's own mapping of shared pages: the encryption bit clear. */
    vma->vm_page_prot = pgprot_decrypted(vma->vm_page_prot);
    return remap_pfn_range(vma, vma->vm_start, page_to_pfn(mem->pages) + vma->vm_pgoff,
                           pages << PAGE_SHIFT, vma->vm_page_prot);
}

static void dblv_shmem_release(struct dma_buf *dmabuf)
{
    dblv_shmem_free(dmabuf->priv);
}

static const struct dma_buf_ops dblv_shmem_ops = {
    .attach = dblv_shmem_attach,
    .map_dma_buf = dblv_shmem_map,
    .unmap_dma_buf = dblv_shmem_unmap,
    .mmap = dblv_shmem_mmap,
    .release = dblv_shmem_release,
};

static long dblv_shmem_alloc(struct dblv_shmem_alloc __user *argument)
{
    DEFINE_DMA_BUF_EXPORT_INFO(info);
    struct dblv_shmem_alloc request;
    struct dblv_shmem *mem;
    struct dma_buf *dmabuf;
    int fd;

    if (copy_from_user(&request, argument, sizeof(request)) != 0)
        return -EFAULT;
    if (request.size == 0 || request.size > DBLV_SHMEM_MAX_SIZE || request.flags != 0)
        return -EINVAL;

    mem = kzalloc(sizeof(*mem), GFP_KERNEL);
    if (!mem)
        return -ENOMEM;
    mem->order = get_order(request.size);
    mem->size = PAGE_SIZE << mem->order;
    mem->pages = alloc_pages(GFP_KERNEL | __GFP_ZERO, mem->order);
    if (!mem->pages) {
        kfree(mem);
        return -ENOMEM;
    }
    if (cc_platform_has(CC_ATTR_MEM_ENCRYPT)) {
        if (set_memory_decrypted(dblv_shmem_address(mem), 1 << mem->order) != 0) {
            /* In an unknown state: never return them to the allocator. */
            pr_warn("dblv_shmem: %zu bytes could not be made shared; leaking them\n", mem->size);
            kfree(mem);
            return -EIO;
        }
        mem->shared = true;
        /* What was there reads as noise once shared. */
        memset(page_address(mem->pages), 0, mem->size);
    }

    info.ops = &dblv_shmem_ops;
    info.size = mem->size;
    info.flags = O_RDWR;
    info.priv = mem;
    dmabuf = dma_buf_export(&info);
    if (IS_ERR(dmabuf)) {
        dblv_shmem_free(mem);
        return PTR_ERR(dmabuf);
    }

    fd = get_unused_fd_flags(O_CLOEXEC);
    if (fd < 0) {
        dma_buf_put(dmabuf);
        return fd;
    }
    request.size = mem->size;
    request.fd = fd;
    request.flags = mem->shared ? DBLV_SHMEM_SHARED : 0;
    if (copy_to_user(argument, &request, sizeof(request)) != 0) {
        put_unused_fd(fd);
        dma_buf_put(dmabuf);
        return -EFAULT;
    }
    fd_install(fd, dmabuf->file);
    return 0;
}

static long dblv_shmem_ioctl(struct file *file, unsigned int command, unsigned long argument)
{
    if (command != DBLV_SHMEM_IOCTL_ALLOC)
        return -ENOTTY;
    return dblv_shmem_alloc((struct dblv_shmem_alloc __user *)argument);
}

static const struct file_operations dblv_shmem_fops = {
    .owner = THIS_MODULE,
    .unlocked_ioctl = dblv_shmem_ioctl,
    .compat_ioctl = dblv_shmem_ioctl,
};

static struct miscdevice dblv_shmem_device = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "dblv_shmem",
    .fops = &dblv_shmem_fops,
    .mode = 0600,
};

static int __init dblv_shmem_init(void)
{
    int status = misc_register(&dblv_shmem_device);

    if (status == 0)
        pr_info("dblv_shmem: ready; memory encryption is %s\n",
                cc_platform_has(CC_ATTR_MEM_ENCRYPT) ? "on, so pages are made shared" : "off");
    return status;
}

static void __exit dblv_shmem_exit(void)
{
    misc_deregister(&dblv_shmem_device);
}

module_init(dblv_shmem_init);
module_exit(dblv_shmem_exit);

MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("DBLV experiment: shared, unencrypted memory as a dma-buf, for RDMA in a confidential VM");
MODULE_IMPORT_NS(DMA_BUF);
