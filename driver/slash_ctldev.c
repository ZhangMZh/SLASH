/**
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All rights reserved.
 * This program is free software; you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation; version 2.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without
 * even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with this program; if
 * not, write to the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301, USA.
 */

/**
 * @file slash_ctldev.c
 *
 * Control device implementation for the SLASH kernel module.
 *
 * Creates a per-device character device (/dev/slash_ctl<N>) that
 * exposes device identity, BAR properties, and dma-buf-backed BAR
 * mappings to userspace via ioctl.  This is an ioctl-only interface —
 * no read/write/mmap file operations are provided on the control
 * device itself.
 *
 * The ioctl interface uses **size-versioned structs** for ABI
 * compatibility: every ioctl struct has a leading @size field that the
 * caller sets to sizeof(struct ...).  The kernel reads the minimum
 * required fields (MIN_SIZE), copies min(user_size, kernel_size)
 * bytes, and zero-fills any trailing space when a newer userspace sends
 * a larger struct than the kernel knows about.  This allows the driver
 * and userspace library to evolve independently.
 */

#include "slash_ctldev.h"

#include <linux/anon_inodes.h>
#include <linux/capability.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/log2.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#include <linux/printk.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/stddef.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "slash.h"
#include "slash_chrdev.h"
#include "slash_compat.h"
#include "slash_dmabuf.h"
#include "slash_pcie.h"

/**
 * struct slash_host_ring - Contiguous DMA-mapped Host Ring buffer on PF2.
 * @ref:      Lifetime reference held by open fd, active VMAs, and bound BDF entries.
 * @pdev:     Owning PF2 PCI device (held via pci_dev_get()).
 * @pages:    Array of split order-0 struct page* for vm_map_pages_zero().
 * @nr_pages: Number of 4 KiB pages in @pages.
 * @size:     Total byte size of the contiguous buffer.
 * @dma_addr: Contiguous IOMMU/PCIe DMA address mapped on @pdev.
 */
struct slash_host_ring {
    struct kref ref;
    struct pci_dev *pdev;
    struct page **pages;
    unsigned long nr_pages;
    size_t size;
    dma_addr_t dma_addr;
};

static void slash_host_ring_release_kref(struct kref *ref)
{
    struct slash_host_ring *ring =
        container_of(ref, struct slash_host_ring, ref);
    unsigned long i;

    dma_unmap_page(&ring->pdev->dev, ring->dma_addr, ring->size,
                   DMA_BIDIRECTIONAL);
    for (i = 0; i < ring->nr_pages; ++i) {
        if (ring->pages[i])
            __free_page(ring->pages[i]);
    }
    kvfree(ring->pages);
    pci_dev_put(ring->pdev);
    kfree(ring);
}

static void slash_host_ring_get(struct slash_host_ring *ring)
{
    kref_get(&ring->ref);
}

static void slash_host_ring_put(struct slash_host_ring *ring)
{
    if (ring)
        kref_put(&ring->ref, slash_host_ring_release_kref);
}

static void slash_host_ring_vm_open(struct vm_area_struct *vma)
{
    struct slash_host_ring *ring = vma->vm_private_data;

    if (ring)
        slash_host_ring_get(ring);
}

static void slash_host_ring_vm_close(struct vm_area_struct *vma)
{
    struct slash_host_ring *ring = vma->vm_private_data;

    if (ring)
        slash_host_ring_put(ring);
}

static const struct vm_operations_struct slash_host_ring_vm_ops = {
    .open  = slash_host_ring_vm_open,
    .close = slash_host_ring_vm_close,
};

static int slash_host_ring_mmap(struct file *file, struct vm_area_struct *vma)
{
    struct slash_host_ring *ring = file->private_data;
    unsigned long span = vma->vm_end - vma->vm_start;
    int rv;

    if (!ring)
        return -ENODEV;
    if (!(vma->vm_flags & VM_SHARED))
        return -EINVAL;
    if (vma->vm_pgoff != 0 || span != ring->size)
        return -EINVAL;

    /*
     * Ordinary split kernel pages mapped via vm_map_pages_zero() (internally
     * vm_insert_pages): no VM_IO or VM_PFNMAP, so GPU pin_user_pages() paths
     * in hipHostRegister() and cudaHostRegister(..., Mapped) succeed cleanly.
     */
    slash_vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);

    rv = vm_map_pages_zero(vma, ring->pages, ring->nr_pages);
    if (rv)
        return rv;

    vma->vm_ops = &slash_host_ring_vm_ops;
    vma->vm_private_data = ring;
    slash_host_ring_get(ring);
    return 0;
}

static int slash_host_ring_fop_release(struct inode *inode, struct file *file)
{
    struct slash_host_ring *ring = file->private_data;

    (void)inode;
    if (ring) {
        slash_host_ring_put(ring);
        file->private_data = NULL;
    }
    return 0;
}

static const struct file_operations slash_host_ring_fops = {
    .owner   = THIS_MODULE,
    .mmap    = slash_host_ring_mmap,
    .release = slash_host_ring_fop_release,
};

static int slash_ctldev_set_bar_info(struct pci_dev *pdev, struct slash_ctldev *ctldev);
static int slash_ctldev_create_bar_dmabufs(struct slash_ctldev *ctldev);
static int slash_ctldev_create_chrdev(struct slash_ctldev *ctldev);

static void slash_ctldev_destroy_dmabufs(struct slash_ctldev *ctldev);
static void slash_ctldev_release(struct kref *ref);
static void slash_ctldev_cdev_parent_release(struct kobject *kobj);

/*
 * Parent kobject type for the embedded cdev.  Its only job is to hold one
 * reference on the control device while the cdev is alive, so that the
 * container outlives cdev_purge() (see slash_chrdev_add()).
 */
static struct kobj_type slash_ctldev_cdev_parent_ktype = {
    .release = slash_ctldev_cdev_parent_release,
};

static int slash_ctldev_fop_open(struct inode *, struct file *);
static int slash_ctldev_fop_release(struct inode *, struct file *);
static long slash_ctldev_fop_ioctl(struct file *, unsigned int, unsigned long);
static long slash_ctldev_ioctl(struct slash_ctldev *, unsigned int,
                               unsigned long);

static struct file_operations slash_ctldev_fops = {
    .owner = THIS_MODULE,
    .open = slash_ctldev_fop_open,
    .release = slash_ctldev_fop_release,
    .unlocked_ioctl = slash_ctldev_fop_ioctl,
};

/**
 * slash_ctldev_create() - Create a control device for a PCI function.
 * @pdev: PCI device to create the control device for.
 *
 * Allocates the control device state, probes all PCI BARs, creates
 * dma-buf exporters for MMIO BARs, and registers a character device.
 * The state is stored as PCI driver data on @pdev.
 *
 * Return: 0 on success, negative errno on failure.
 */
int slash_ctldev_create(struct pci_dev *pdev)
{
    struct slash_ctldev *ctldev;
    int err;

    pci_set_drvdata(pdev, NULL);
    ctldev = kzalloc(sizeof(*ctldev), GFP_KERNEL);
    if (!ctldev) {
        dev_err(&pdev->dev, "ctldev: kzalloc failed\n");
        return -ENOMEM;
    }
    ctldev->pdev = pdev;
    ctldev->slot = -1;
    kref_init(&ctldev->ref);
    mutex_init(&ctldev->lock);

    dev_info(&pdev->dev, "ctldev: creating control device\n");

    err = slash_ctldev_set_bar_info(pdev, ctldev);
    if (err) {
        dev_err(&pdev->dev, "ctldev: set_bar_info failed: %d\n", err);
        goto err_free_ctldev;
    }

    err = slash_ctldev_create_bar_dmabufs(ctldev);
    if (err) {
        dev_err(&pdev->dev, "ctldev: creating BAR dma-bufs failed: %d\n", err);
        /*
         * Some dmabufs may have been created before the failure,
         * so we must destroy whatever was successfully created.
         */
        goto err_destroy_dmabufs;
    }

    err = slash_ctldev_create_chrdev(ctldev);
    if (err) {
        dev_err(&pdev->dev, "ctldev: creating character device failed: %d\n",
                err);
        goto err_destroy_dmabufs;
    }

    pci_set_drvdata(pdev, ctldev);
    dev_info(&pdev->dev, "ctldev: device created successfully\n");

    return 0;

err_destroy_dmabufs:
    slash_ctldev_destroy_dmabufs(ctldev);

err_free_ctldev:
    pci_set_drvdata(pdev, NULL);
    kref_put(&ctldev->ref, slash_ctldev_release);

    return err;
}

/**
 * slash_ctldev_set_bar_info() - Probe and cache BAR metadata.
 * @pdev:   PCI device to read BAR info from.
 * @ctldev: Control device state to populate.
 *
 * Iterates over all 6 standard PCI BARs and records their start
 * address, size, and type (MMIO vs I/O port).  BARs with a zero
 * start address are considered unused and skipped.
 *
 * Return: Always 0 (BAR discovery cannot fail).
 */
static int slash_ctldev_set_bar_info(struct pci_dev *pdev, struct slash_ctldev *ctldev)
{
    int i;

    dev_dbg(&pdev->dev, "ctldev: probing PCI BARs\n");
    for (i = 0; i < PCI_STD_NUM_BARS; i++) {
        unsigned long flags;

        if (!pci_resource_start(pdev, i)) {
            dev_dbg(&pdev->dev, "ctldev: BAR%d unused\n", i);
            continue; /* Unused BAR */
        }

        ctldev->bars[i].active  = 1;
        ctldev->bars[i].start   = pci_resource_start(pdev, i);
        ctldev->bars[i].raw_len = pci_resource_len(pdev, i);
        ctldev->bars[i].len     = ctldev->bars[i].raw_len;
        if (PCI_FUNC(pdev->devfn) == SLASH_PCIE_PF && i == 4 &&
            ctldev->bars[i].len > SLASH_PF2_BAR4_USER_MAX_LEN)
            ctldev->bars[i].len = SLASH_PF2_BAR4_USER_MAX_LEN;
        ctldev->bars[i].end     = ctldev->bars[i].start + ctldev->bars[i].len - 1;
        flags                   = pci_resource_flags(pdev, i);
        ctldev->bars[i].mmio    = ((flags & IORESOURCE_MEM) != 0);


        dev_info(&pdev->dev,
                "Found BAR%d: 0x%pa - 0x%pa (raw: %pa, user: %pa) %s\n",
                i, &ctldev->bars[i].start, &ctldev->bars[i].end,
                &ctldev->bars[i].raw_len, &ctldev->bars[i].len,
                (flags & IORESOURCE_MEM) ? "MMIO" :
                (flags & IORESOURCE_IO) ? "IO" : "UNKNOWN");
    }

    return 0;
}

/**
 * slash_ctldev_create_bar_dmabufs() - Create dma-buf exporters for MMIO BARs.
 * @ctldev: Control device whose BARs to export.
 *
 * Only active MMIO BARs get a dma-buf; I/O-port BARs are skipped.
 * The dma-buf lets userspace mmap the BAR for direct register access.
 *
 * Return: 0 on success, negative errno on first failure (some dmabufs
 *         may already have been created and must be cleaned up by the caller).
 */
static int slash_ctldev_create_bar_dmabufs(struct slash_ctldev *ctldev)
{
    int i;
    struct dma_buf *dmabuf;

    dev_dbg(&ctldev->pdev->dev, "ctldev: creating dma-bufs for MMIO BARs\n");
    for (i = 0; i < PCI_STD_NUM_BARS; i++) {
        if (!ctldev->bars[i].active || !ctldev->bars[i].mmio) {
            continue;
        }

        dmabuf = slash_bar_dmabuf_create(ctldev->pdev, i);
        if (IS_ERR(dmabuf)) {
            dev_err(&ctldev->pdev->dev, "ctldev: BAR%d dmabuf create failed: %ld\n", i, PTR_ERR(dmabuf));
            return PTR_ERR(dmabuf);
        }

        ctldev->bars[i].dmabuf = dmabuf;
        dev_dbg(&ctldev->pdev->dev, "ctldev: BAR%d dmabuf created\n", i);
    }

    return 0;
}

/**
 * slash_ctldev_create_chrdev() - Register the control character device.
 * @ctldev: Control device to register.
 *
 * The shared board allocator gives matching PF1/PF2 endpoints the same stable
 * card number.  Sysfs keeps the full PF2 BDF while the class devnode callback
 * names the node /dev/slash_ctl<N>.
 *
 * Return: 0 on success, negative errno on failure.
 */
static int slash_ctldev_create_chrdev(struct slash_ctldev *ctldev)
{
    char name[64];

    ctldev->slot = slash_chrdev_board_get(ctldev->pdev);
    if (ctldev->slot < 0)
        return ctldev->slot;

    snprintf(name, sizeof(name), SLASH_CTLDEV_NAME_FMT,
             pci_name(ctldev->pdev));
    /*
     * The cdev pins this struct through cdev_kobj: take the container
     * reference the parent kobject will drop on release, register, then
     * drop our own initial kobject reference so the cdev is the sole
     * owner.  On registration failure the kobject_put() releases the
     * container reference again.
     */
    kref_get(&ctldev->ref);
    kobject_init(&ctldev->cdev_kobj, &slash_ctldev_cdev_parent_ktype);
    ctldev->device =
        slash_chrdev_add(&ctldev->cdev, &ctldev->cdev_kobj,
                         &slash_ctldev_fops,
                         SLASH_CTLDEV_MINOR(ctldev->slot),
                         &ctldev->pdev->dev, ctldev, name);
    kobject_put(&ctldev->cdev_kobj);
    if (!IS_ERR(ctldev->device))
        return 0;

    slash_chrdev_board_put(ctldev->pdev);
    ctldev->slot = -1;
    return PTR_ERR(ctldev->device);
}

static void slash_ctldev_write_bdf_entry(void __iomem *entry_base,
                                         u64 bus_addr, u32 prot_and_size)
{
    /*
     * Per AMD PG347 (CPM DMA and Bridge Mode for PCIe), all six consecutive
     * 32-bit BDF Table entry registers (+0x00..+0x14) must be written
     * completely and in strict sequential ascending order; partial or
     * out-of-order writes leave an "incompleted BDF entry" (bdf_err_type = 1).
     */
    writel(0U, entry_base + 0x00);
    writel(0U, entry_base + 0x04);
    writel(0U, entry_base + 0x08);
    writel(0U, entry_base + 0x0C);
    writel(0U, entry_base + 0x10);
    writel(0U, entry_base + 0x14);
    (void)readl(entry_base + 0x10);

    if (prot_and_size != 0U) {
        wmb();
        writel(lower_32_bits(bus_addr), entry_base + 0x00);
        writel(upper_32_bits(bus_addr), entry_base + 0x04);
        writel(0U, entry_base + 0x08);                 /* PASID = 0 */
        writel((u32)SLASH_PCIE_PF, entry_base + 0x0C); /* RID = PF2 */
        writel(prot_and_size, entry_base + 0x10);      /* RW, prot=0, size */
        writel(0U, entry_base + 0x14);                 /* SMID = 0 (commit) */
        (void)readl(entry_base + 0x10);
    }
}

static int slash_ctldev_enable_slave_bridge_region(struct slash_ctldev *ctldev)
{
    struct pci_dev *pdev = ctldev->pdev;
    void __iomem *attr;
    u32 new0_lo, new0_hi, new0_fields, new2_fields;

    if (!ctldev->dma0_attr_iomem) {
        ctldev->dma0_attr_iomem = pci_iomap_range(
            pdev, 4, SLASH_CPM5_DMA0_ATTR_BAR4_OFF,
            SLASH_CPM5_DMA0_ATTR_MAP_LEN);
        if (!ctldev->dma0_attr_iomem)
            return -ENOMEM;
    }

    attr = ctldev->dma0_attr_iomem;
    new0_lo = readl(attr + SLASH_CPM5_AXIBAR2PCIE_NEW0_LO_OFF);
    new0_hi = readl(attr + SLASH_CPM5_AXIBAR2PCIE_NEW0_HI_OFF);
    new0_fields = readl(attr + SLASH_CPM5_AXIBAR2PCIE_NEW0_FIELDS_OFF);
    new2_fields = readl(attr + SLASH_CPM5_AXIBAR2PCIE_NEW2_FIELDS_OFF);

    /*
     * Static-shell PDIs built without CPM_PCIE0_PCIE_REGION_2_EN leave
     * attr_dma_axibar2pciebar_new_0_fields (0xFCE1_173C) at 0 (bar_en=0) and
     * new_2_fields (0xFCE1_1754, 0xE000_0000) at 0x1 (start_entry=0), causing
     * all M_AXI_HOST accesses to 0x80_0000_0000 to fail region decode.
     */
    if (new0_lo != SLASH_CPM5_AXIBAR2PCIE_NEW0_BASE_LO ||
        new0_hi != SLASH_CPM5_AXIBAR2PCIE_NEW0_BASE_HI ||
        new0_fields != SLASH_CPM5_AXIBAR2PCIE_NEW0_FIELDS_32M_8W ||
        (new2_fields & 1U) != 0U) {
        writel(0U, attr + SLASH_CPM5_DMA0_ATTR_WPROTP_OFF);
        writel(0U, attr + SLASH_CPM5_AXIBAR2PCIE_NEW2_FIELDS_OFF);
        writel(SLASH_CPM5_AXIBAR2PCIE_NEW0_BASE_LO,
               attr + SLASH_CPM5_AXIBAR2PCIE_NEW0_LO_OFF);
        writel(SLASH_CPM5_AXIBAR2PCIE_NEW0_BASE_HI,
               attr + SLASH_CPM5_AXIBAR2PCIE_NEW0_HI_OFF);
        writel(SLASH_CPM5_AXIBAR2PCIE_NEW0_FIELDS_32M_8W,
               attr + SLASH_CPM5_AXIBAR2PCIE_NEW0_FIELDS_OFF);
        new0_fields = readl(attr + SLASH_CPM5_AXIBAR2PCIE_NEW0_FIELDS_OFF);
        dev_info(&pdev->dev,
                 "ctldev: enabled CPM5 Slave Bridge Region 2 (0x80_0000_0000, fields=0x%08x)\n",
                 new0_fields);
    }

    return 0;
}

void slash_ctldev_destroy(struct pci_dev *pdev)
{
    struct slash_ctldev *ctldev = pci_get_drvdata(pdev);
    unsigned int i;

    if (!ctldev)
        return;

    dev_info(&pdev->dev, "ctldev: destroying control device\n");
    pci_set_drvdata(pdev, NULL);

    mutex_lock(&ctldev->lock);
    ctldev->dead = true;
    for (i = 0; i < SLASH_CPM5_BDF_MAX_ENTRIES; ++i) {
        if (ctldev->bdf_page_iomem && ctldev->bound_rings[i]) {
            void __iomem *entry_base =
                ctldev->bdf_page_iomem +
                (SLASH_CPM5_BDF_TABLE_BAR4_OFF & ~PAGE_MASK) +
                i * SLASH_CPM5_BDF_TABLE_STRIDE;
            slash_ctldev_write_bdf_entry(entry_base, 0ULL, 0U);
        }
        if (ctldev->bound_rings[i]) {
            slash_host_ring_put(ctldev->bound_rings[i]);
            ctldev->bound_rings[i] = NULL;
        }
    }
    if (ctldev->bdf_page_iomem) {
        pci_iounmap(pdev, ctldev->bdf_page_iomem);
        ctldev->bdf_page_iomem = NULL;
    }
    if (ctldev->dma0_attr_iomem) {
        pci_iounmap(pdev, ctldev->dma0_attr_iomem);
        ctldev->dma0_attr_iomem = NULL;
    }
    mutex_unlock(&ctldev->lock);

    slash_chrdev_del(&ctldev->cdev, ctldev->device);
    ctldev->device = NULL;
    slash_chrdev_board_put(ctldev->pdev);
    ctldev->slot = -1;
    slash_ctldev_destroy_dmabufs(ctldev);

    kref_put(&ctldev->ref, slash_ctldev_release);
}

static void slash_ctldev_release(struct kref *ref)
{
    struct slash_ctldev *ctldev =
        container_of(ref, struct slash_ctldev, ref);

    mutex_destroy(&ctldev->lock);
    kfree(ctldev);
}

static void slash_ctldev_cdev_parent_release(struct kobject *kobj)
{
    struct slash_ctldev *ctldev =
        container_of(kobj, struct slash_ctldev, cdev_kobj);

    /* Last user of the cdev is gone: drop the reference it held on us. */
    kref_put(&ctldev->ref, slash_ctldev_release);
}

static void slash_ctldev_destroy_dmabufs(struct slash_ctldev *ctldev)
{
    int i;

    for (i = 0; i < PCI_STD_NUM_BARS; i++) {
        if (ctldev->bars[i].dmabuf) {
            dev_dbg(&ctldev->pdev->dev, "ctldev: destroying BAR%d dmabuf\n", i);
            slash_bar_dmabuf_destroy(ctldev->bars[i].dmabuf);
        }
    }
}

static int slash_ctldev_fop_open(struct inode *inode, struct file *file)
{
    struct slash_ctldev *ctldev =
        container_of(inode->i_cdev, struct slash_ctldev, cdev);

    mutex_lock(&ctldev->lock);
    if (ctldev->dead) {
        mutex_unlock(&ctldev->lock);
        return -ENODEV;
    }
    kref_get(&ctldev->ref);
    mutex_unlock(&ctldev->lock);

    file->private_data = ctldev;
    return 0;
}

static int slash_ctldev_fop_release(struct inode *inode, struct file *file)
{
    struct slash_ctldev *ctldev = file->private_data;

    (void)inode;

    if (ctldev)
        kref_put(&ctldev->ref, slash_ctldev_release);
    file->private_data = NULL;
    return 0;
}

static long slash_ctldev_fop_ioctl(struct file *file, unsigned int op,
                                   unsigned long arg)
{
    struct slash_ctldev *ctldev = file->private_data;
    long ret;

    if (!ctldev)
        return -ENODEV;

    mutex_lock(&ctldev->lock);
    if (ctldev->dead) {
        mutex_unlock(&ctldev->lock);
        return -ENODEV;
    }
    ret = slash_ctldev_ioctl(ctldev, op, arg);
    mutex_unlock(&ctldev->lock);
    return ret;
}

/**
 * slash_ctldev_ioctl() - Handle control device ioctls.
 * @ctldev: Control device for the open file.
 * @op:   ioctl command number.
 * @arg:  Pointer to the user-space ioctl struct.
 *
 * Dispatches to one of:
 *   - GET_BAR_INFO:    Return BAR properties (start, size, usability).
 *   - GET_BAR_FD:      Return a dma-buf fd for mmap'ing a BAR.
 *   - GET_DEVICE_INFO: Return PCI identity (BDF, vendor/device IDs).
 *
 * All ioctls use the size-versioning pattern described in the file
 * header.
 *
 * Return: 0 (or positive fd for GET_BAR_FD) on success, negative errno on failure.
 */
static long slash_ctldev_ioctl(struct slash_ctldev *ctldev, unsigned int op,
                               unsigned long arg)
{
    struct pci_dev *pdev = ctldev->pdev;

    dev_dbg(&pdev->dev, "ctldev: ioctl op=0x%x\n", op);
    switch(op) {
    case SLASH_CTLDEV_IOCTL_GET_P2P_RANGE_FD: {
        struct slash_ioctl_p2p_range req = {0};
        struct dma_buf *dmabuf;
        u32 user_size;
        size_t copy_size;
        int fd;

        if (!capable(CAP_SYS_RAWIO))
            return -EPERM;
        if (copy_from_user(&user_size, (void __user *)arg, sizeof(user_size)))
            return -EFAULT;
        if (user_size < SLASH_IOCTL_P2P_RANGE_MIN_SIZE)
            return -EINVAL;

        copy_size = min_t(size_t, user_size, sizeof(req));
        if (copy_from_user(&req, (void __user *)arg, copy_size))
            return -EFAULT;
        if (user_size > sizeof(req)) {
            int zeroed = check_zeroed_user(
                (void __user *)((unsigned long)arg + sizeof(req)),
                user_size - sizeof(req));
            if (zeroed < 0)
                return zeroed;
            if (!zeroed)
                return -E2BIG;
        }
        if ((req.flags & ~O_CLOEXEC) || req.reserved)
            return -EINVAL;

        dmabuf = slash_pcie_export_p2p(pdev, req.hbm_addr, req.length, req.ingress);
        if (IS_ERR(dmabuf))
            return PTR_ERR(dmabuf);

        fd = dma_buf_fd(dmabuf, req.flags);
        if (fd < 0)
            dma_buf_put(dmabuf);
        return fd;
    }

    case SLASH_CTLDEV_IOCTL_GET_P2P_INFO: {
        struct slash_ioctl_p2p_info info;
        u32 user_size = 0;
        size_t copy_size;

        if (copy_from_user(&user_size, (void __user *)arg, sizeof(user_size)))
            return -EFAULT;
        if (user_size < SLASH_IOCTL_P2P_INFO_MIN_SIZE)
            return -EINVAL;

        slash_pcie_get_p2p_info(pdev, &info);

        copy_size = min_t(size_t, user_size, sizeof(info));
        if (copy_to_user((void __user *)arg, &info, copy_size))
            return -EFAULT;
        if (user_size > sizeof(info)) {
            size_t extra = user_size - sizeof(info);
            void __user *dst = (void __user *)((unsigned long)arg + sizeof(info));

            if (clear_user(dst, extra))
                return -EFAULT;
        }
        return 0;
    }

    case SLASH_CTLDEV_IOCTL_ALLOC_HOST_RING: {
        struct slash_ioctl_host_ring req = {0};
        struct slash_host_ring *ring;
        struct page *base_page;
        struct file *file;
        unsigned long nr_pages, i;
        unsigned int order;
        u64 length;
        u32 user_size = 0;
        size_t copy_size;
        int fd;

        if (copy_from_user(&user_size, (void __user *)arg, sizeof(user_size)))
            return -EFAULT;
        if (user_size < SLASH_IOCTL_HOST_RING_MIN_SIZE ||
            user_size < SLASH_IOCTL_HOST_RING_RESPONSE_SIZE)
            return -EINVAL;

        copy_size = min_t(size_t, user_size, sizeof(req));
        if (copy_from_user(&req, (void __user *)arg, copy_size))
            return -EFAULT;
        if (user_size > sizeof(req)) {
            int zeroed = check_zeroed_user(
                (void __user *)((unsigned long)arg + sizeof(req)),
                user_size - sizeof(req));
            if (zeroed < 0)
                return zeroed;
            if (!zeroed)
                return -E2BIG;
        }
        if (req.flags & ~O_CLOEXEC)
            return -EINVAL;

        length = req.length ? req.length : SLASH_HOST_RING_DEFAULT_BYTES;
        if (length < PAGE_SIZE || length > SLASH_HOST_RING_MAX_BYTES ||
            !is_power_of_2(length))
            return -EINVAL;

        order = get_order(length);
        nr_pages = (unsigned long)(length >> PAGE_SHIFT);

        ring = kzalloc(sizeof(*ring), GFP_KERNEL);
        if (!ring)
            return -ENOMEM;

        ring->pages = kvmalloc_array(nr_pages, sizeof(*ring->pages), GFP_KERNEL);
        if (!ring->pages) {
            kfree(ring);
            return -ENOMEM;
        }

        base_page = alloc_pages(GFP_KERNEL | __GFP_ZERO, order);
        if (!base_page) {
            kvfree(ring->pages);
            kfree(ring);
            return -ENOMEM;
        }
        split_page(base_page, order);
        for (i = 0; i < nr_pages; ++i)
            ring->pages[i] = nth_page(base_page, i);

        ring->dma_addr = dma_map_page(&pdev->dev, base_page, 0,
                                      (size_t)length, DMA_BIDIRECTIONAL);
        if (dma_mapping_error(&pdev->dev, ring->dma_addr)) {
            for (i = 0; i < nr_pages; ++i)
                __free_page(ring->pages[i]);
            kvfree(ring->pages);
            kfree(ring);
            return -ENOMEM;
        }

        kref_init(&ring->ref);
        ring->pdev = pci_dev_get(pdev);
        ring->nr_pages = nr_pages;
        ring->size = (size_t)length;

        fd = get_unused_fd_flags(O_RDWR | (req.flags & O_CLOEXEC));
        if (fd < 0) {
            slash_host_ring_put(ring);
            return fd;
        }

        file = anon_inode_getfile("[slash_host_ring]", &slash_host_ring_fops,
                                  ring, O_RDWR | (req.flags & O_CLOEXEC));
        if (IS_ERR(file)) {
            put_unused_fd(fd);
            slash_host_ring_put(ring);
            return PTR_ERR(file);
        }

        req.size = sizeof(req);
        req.length = length;
        req.dma_addr = (u64)ring->dma_addr;

        copy_size = min_t(size_t, user_size, sizeof(req));
        if (copy_to_user((void __user *)arg, &req, copy_size)) {
            fput(file); /* drops ring ref via slash_host_ring_fop_release */
            put_unused_fd(fd);
            return -EFAULT;
        }
        if (user_size > sizeof(req)) {
            size_t extra = user_size - sizeof(req);
            void __user *dst = (void __user *)((unsigned long)arg + sizeof(req));

            if (clear_user(dst, extra)) {
                fput(file);
                put_unused_fd(fd);
                return -EFAULT;
            }
        }

        fd_install(fd, file);
        return fd;
    }

    case SLASH_CTLDEV_IOCTL_BIND_SLAVE_BRIDGE: {
        struct slash_ioctl_bind_slave_bridge req = {0};
        struct slash_host_ring *new_ring = NULL;
        struct slash_host_ring *old_ring = NULL;
        void __iomem *entry_base;
        u64 bus_addr = 0;
        u64 window_bytes = 0;
        u32 user_size = 0;
        size_t copy_size;

        if (!capable(CAP_SYS_RAWIO))
            return -EPERM;
        if (copy_from_user(&user_size, (void __user *)arg, sizeof(user_size)))
            return -EFAULT;
        if (user_size < SLASH_IOCTL_BIND_SLAVE_BRIDGE_MIN_SIZE)
            return -EINVAL;

        copy_size = min_t(size_t, user_size, sizeof(req));
        if (copy_from_user(&req, (void __user *)arg, copy_size))
            return -EFAULT;
        if (user_size > sizeof(req)) {
            int zeroed = check_zeroed_user(
                (void __user *)((unsigned long)arg + sizeof(req)),
                user_size - sizeof(req));
            if (zeroed < 0)
                return zeroed;
            if (!zeroed)
                return -E2BIG;
        }

        if (req.entry_index >= SLASH_CPM5_BDF_MAX_ENTRIES)
            return -EINVAL;

        if (req.target_type == SLASH_SLAVE_BRIDGE_TARGET_HOST_RING) {
            struct file *rf = fget(req.target_fd);
            struct slash_host_ring *ring;

            if (!rf)
                return -EBADF;
            if (rf->f_op != &slash_host_ring_fops) {
                fput(rf);
                return -EINVAL;
            }
            ring = rf->private_data;
            if (!ring || ring->pdev != pdev) {
                fput(rf);
                return -EXDEV;
            }
            slash_host_ring_get(ring);
            fput(rf);
            new_ring = ring;
            bus_addr = (u64)ring->dma_addr;
            window_bytes = (u64)ring->size;
        } else if (req.target_type == SLASH_SLAVE_BRIDGE_TARGET_EXTERNAL) {
            if (req.target_fd != -1)
                return -EOPNOTSUPP;
            bus_addr = req.bus_addr;
            window_bytes = req.window_bytes;
        } else {
            return -EINVAL;
        }

        if (window_bytes != 0) {
            if (!IS_ALIGNED(bus_addr, SZ_4K) ||
                !IS_ALIGNED(window_bytes, SZ_4K) ||
                (window_bytes >> 12) == 0 ||
                (window_bytes >> 12) > 0x03FFFFFFULL) {
                slash_host_ring_put(new_ring);
                return -EINVAL;
            }
        }

        if (!ctldev->bars[4].active || !ctldev->bars[4].mmio ||
            ctldev->bars[4].raw_len < SLASH_PF2_BAR4_CPM5_CSR_MIN_LEN) {
            dev_err(&pdev->dev,
                    "ctldev: PF2 BAR4 raw_len=%pa lacks CPM5_DMA0_CSR remap (>= 0x%llx)\n",
                    &ctldev->bars[4].raw_len,
                    (unsigned long long)SLASH_PF2_BAR4_CPM5_CSR_MIN_LEN);
            slash_host_ring_put(new_ring);
            return -ENODEV;
        }

        if (window_bytes != 0) {
            int err = slash_ctldev_enable_slave_bridge_region(ctldev);

            if (err) {
                slash_host_ring_put(new_ring);
                return err;
            }
        }

        if (!ctldev->bdf_page_iomem) {
            ctldev->bdf_page_iomem = pci_iomap_range(
                pdev, 4, SLASH_CPM5_BDF_TABLE_BAR4_OFF & PAGE_MASK, PAGE_SIZE);
            if (!ctldev->bdf_page_iomem) {
                slash_host_ring_put(new_ring);
                return -ENOMEM;
            }
        }

        entry_base = ctldev->bdf_page_iomem +
                     (SLASH_CPM5_BDF_TABLE_BAR4_OFF & ~PAGE_MASK) +
                     req.entry_index * SLASH_CPM5_BDF_TABLE_STRIDE;

        if (window_bytes != 0) {
            u32 pages_4k = (u32)(window_bytes >> 12) & 0x03FFFFFFU;
            u32 prot_and_size = 0xC0000000U | pages_4k;

            slash_ctldev_write_bdf_entry(entry_base, bus_addr, prot_and_size);
        } else {
            slash_ctldev_write_bdf_entry(entry_base, 0ULL, 0U);
        }

        old_ring = ctldev->bound_rings[req.entry_index];
        ctldev->bound_rings[req.entry_index] = new_ring;
        if (old_ring)
            slash_host_ring_put(old_ring);

        req.size = sizeof(req);
        req.bus_addr = bus_addr;
        req.window_bytes = window_bytes;

        copy_size = min_t(size_t, user_size, sizeof(req));
        if (copy_to_user((void __user *)arg, &req, copy_size))
            return -EFAULT;
        if (user_size > sizeof(req)) {
            size_t extra = user_size - sizeof(req);
            void __user *dst = (void __user *)((unsigned long)arg + sizeof(req));

            if (clear_user(dst, extra))
                return -EFAULT;
        }
        return 0;
    }

    case SLASH_CTLDEV_IOCTL_GET_BAR_INFO: {
        struct slash_ioctl_bar_info bar_info = {0};
        struct slash_ctldev_bar *bar = NULL;
        u32 bar_info_alleged_size;
        size_t copy_size;

        /*
         * Size-versioning: read the leading size field first to
         * determine how much data the caller provided.
         */
        if (copy_from_user(&bar_info_alleged_size, (void __user *)arg, sizeof(bar_info_alleged_size))) {
            dev_err(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_INFO copy_from_user failed\n");
            return -EFAULT;
        }

        if (bar_info_alleged_size < SLASH_IOCTL_BAR_INFO_MIN_SIZE) {
            dev_warn(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_INFO size too small (%u)\n", bar_info_alleged_size);
            return -EINVAL;
        }

        /*
         * Copy the smaller of (user struct, kernel struct), then
         * zero-fill any kernel fields that the user struct doesn't
         * cover.  This handles older userspace gracefully.
         */
        copy_size = min_t(size_t, bar_info_alleged_size, sizeof(bar_info));
        if (copy_from_user(&bar_info, (void __user *)arg, copy_size)) {
            dev_err(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_INFO copy_from_user failed\n");
            return -EFAULT;
        }
        if (copy_size < sizeof(bar_info)) {
            memset((u8 *)&bar_info + copy_size, 0, sizeof(bar_info) - copy_size);
        }

        if (bar_info.bar_number < 0 || bar_info.bar_number >= PCI_STD_NUM_BARS) {
            dev_warn(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_INFO invalid BAR %d\n", bar_info.bar_number);
            return -EINVAL;
        }

        bar = &ctldev->bars[bar_info.bar_number];

        /* Populate output fields. */
        bar_info.usable = bar->active && bar->mmio;
        bar_info.in_use = 0;
        bar_info.start_address = bar->start;
        bar_info.length = bar->len;

        /* Tell userspace the kernel's struct size for version negotiation. */
        bar_info.size = sizeof(bar_info);

        if (bar_info_alleged_size < SLASH_IOCTL_BAR_INFO_RESPONSE_SIZE) {
            dev_warn(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_INFO response size too small (%u)\n", bar_info_alleged_size);
            return -EINVAL;
        }

        copy_size = min_t(size_t, bar_info_alleged_size, sizeof(bar_info));
        if (copy_to_user((void __user *)arg, &bar_info, copy_size)) {
            dev_err(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_INFO copy_to_user failed\n");
            return -EFAULT;
        }
        /*
         * If the user struct is larger than what we know, zero-fill
         * the tail.  This ensures newer userspace sees zeroed fields
         * when talking to an older kernel (forward compatibility).
         */
        if (bar_info_alleged_size > sizeof(bar_info)) {
            size_t extra = bar_info_alleged_size - sizeof(bar_info);
            void __user *dst = (void __user *)((unsigned long)arg + sizeof(bar_info));

            if (clear_user(dst, extra)) {
                dev_err(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_INFO clear_user failed\n");
                return -EFAULT;
            }
        }

        return 0;
    }

    case SLASH_CTLDEV_IOCTL_GET_BAR_FD: {
        struct slash_ioctl_bar_fd_request fd_request = {0};
        struct slash_ctldev_bar *bar = NULL;
        int ret;
        u32 fd_request_alleged_size;
        size_t copy_size;

        /*
         * Access control is enforced by device-node permissions
         * (udev: slash_ctl* is 0600, owned by vrtd:vrtd).
         * No capability check is needed here or at mmap() time —
         * the dma-buf mmap handler uses fault-based vmf_insert_pfn()
         * which does not require CAP_SYS_RAWIO.
         */

        /* Size-versioning: same pattern as GET_BAR_INFO above. */
        if (copy_from_user(&fd_request_alleged_size, (void __user *)arg, sizeof(fd_request_alleged_size))) {
            dev_err(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_FD copy_from_user failed\n");
            return -EFAULT;
        }

        if (fd_request_alleged_size < SLASH_IOCTL_BAR_FD_MIN_SIZE) {
            dev_warn(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_FD size too small (%u)\n", fd_request_alleged_size);
            return -EINVAL;
        }

        copy_size = min_t(size_t, fd_request_alleged_size, sizeof(fd_request));
        if (copy_from_user(&fd_request, (void __user *)arg, copy_size)) {
            dev_err(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_FD copy_from_user failed\n");
            return -EFAULT;
        }
        if (copy_size < sizeof(fd_request)) {
            memset((u8 *)&fd_request + copy_size, 0, sizeof(fd_request) - copy_size);
        }

        if (fd_request.bar_number < 0 || fd_request.bar_number >= PCI_STD_NUM_BARS) {
            dev_warn(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_FD invalid BAR %d\n", fd_request.bar_number);
            return -EINVAL;
        }
        if (fd_request.flags & ~O_CLOEXEC) {
            dev_warn(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_FD invalid flags 0x%x\n", fd_request.flags);
            return -EINVAL;
        }

        bar = &ctldev->bars[fd_request.bar_number];

        if (!bar->dmabuf) {
            dev_err(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_FD BAR%d has no dmabuf\n", fd_request.bar_number);
            return -ENODEV;
        }

        fd_request.length = bar->len;
        fd_request.size = sizeof(fd_request);

        if (fd_request_alleged_size < SLASH_IOCTL_BAR_FD_RESPONSE_SIZE) {
            dev_warn(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_FD response size too small (%u)\n", fd_request_alleged_size);
            return -EINVAL;
        }

        copy_size = min_t(size_t, fd_request_alleged_size, sizeof(fd_request));
        if (copy_to_user((void __user *)arg, &fd_request, copy_size)) {
            dev_err(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_FD copy_to_user failed\n");
            return -EFAULT;
        }
        if (fd_request_alleged_size > sizeof(fd_request)) {
            size_t extra = fd_request_alleged_size - sizeof(fd_request);
            void __user *dst = (void __user *)((unsigned long)arg + sizeof(fd_request));

            if (clear_user(dst, extra)) {
                dev_err(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_BAR_FD clear_user failed\n");
                return -EFAULT;
            }
        }

        /*
         * Take an extra reference on the dma-buf before creating the
         * fd.  The fd will hold this reference; if dma_buf_fd() fails
         * we must drop it ourselves.
         */
        get_dma_buf(bar->dmabuf);
        ret = dma_buf_fd(bar->dmabuf, fd_request.flags);
        if (ret < 0) {
            dev_err(&pdev->dev, "ctldev: GET_BAR_FD dma_buf_fd failed: %d\n", ret);
            dma_buf_put(bar->dmabuf);
            return ret;
        }

        /* The fd number is returned as the ioctl return value. */
        dev_dbg(&pdev->dev, "ctldev: GET_BAR_FD BAR%d -> fd %d\n", fd_request.bar_number, ret);
        return ret;
    }

    case SLASH_CTLDEV_IOCTL_GET_DEVICE_INFO: {
        struct slash_ioctl_device_info info;
        u32 user_size = 0;
        size_t copy_size;

        if (copy_from_user(&user_size, (void __user *)arg, sizeof(user_size))) {
            dev_err(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_DEVICE_INFO copy_from_user failed\n");
            return -EFAULT;
        }

        if (user_size < SLASH_IOCTL_DEVICE_INFO_MIN_SIZE) {
            dev_warn(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_DEVICE_INFO size too small (%u)\n", user_size);
            return -EINVAL;
        }

        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);

        strscpy(info.bdf, pci_name(pdev), sizeof(info.bdf));
        info.vendor_id = pdev->vendor;
        info.device_id = pdev->device;
        info.subsystem_vendor_id = pdev->subsystem_vendor;
        info.subsystem_device_id = pdev->subsystem_device;

        copy_size = min_t(size_t, user_size, sizeof(info));
        if (copy_to_user((void __user *)arg, &info, copy_size)) {
            dev_err(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_DEVICE_INFO copy_to_user failed\n");
            return -EFAULT;
        }
        if (user_size > sizeof(info)) {
            size_t extra = user_size - sizeof(info);
            void __user *dst = (void __user *)((unsigned long)arg + sizeof(info));

            if (clear_user(dst, extra)) {
                dev_err(&pdev->dev, "ctldev: SLASH_CTLDEV_IOCTL_GET_DEVICE_INFO clear_user failed\n");
                return -EFAULT;
            }
        }

        return 0;
    }

    default:
        dev_warn(&pdev->dev, "ctldev: unknown ioctl op=0x%x\n", op);
        return -ENOTTY;
    }
}
