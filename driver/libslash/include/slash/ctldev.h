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
 * @file ctldev.h
 *
 * Userspace API for the slash control device — device info, BAR info,
 * and memory-mapped BAR access.
 *
 * A slash control device is a misc character device created for each
 * FPGA PCI function (specifically PF2).  Device nodes appear at
 * /dev/slash_ctl0, /dev/slash_ctl1, etc.
 *
 * Three groups of functionality:
 *   1. Device info — PCI identity (slash_device_info_read)
 *   2. BAR info    — BAR properties (slash_bar_info_read)
 *   3. BAR file    — mmap'd BAR access via dma-buf (slash_bar_file_open)
 *
 * BAR file access uses the kernel dma-buf framework. Callers must
 * bracket MMIO accesses with the start/end sync helpers for cache
 * coherency.
 *
 * Mock mode: passing "\@mock" as the path to slash_ctldev_open() creates
 * a device backed by files on disk for testing without hardware.
 *
 * All functions follow POSIX conventions: pointer-returning functions
 * return NULL on failure; int-returning functions return -1. errno is
 * set in both cases.
 */

#ifndef LIBSLASH_CTLDEV_H
#define LIBSLASH_CTLDEV_H

#include "uapi/slash_interface.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <linux/dma-buf.h>
#include <sys/file.h>

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

/**
 * @brief Transport selector for a slash handle.
 *
 * Determined at open time by stat()-ing the path:
 *   SLASH_TRANSPORT_IOCTL  — real character device (ioctl path)
 *   SLASH_TRANSPORT_SOCKET — AF_UNIX/SOCK_SEQPACKET daemon socket
 */
enum slash_transport {
    SLASH_TRANSPORT_IOCTL,
    SLASH_TRANSPORT_SOCKET
};

/**
 * @brief Handle to an open slash control device.
 */
struct slash_ctldev {
    int fd;                    /**< File descriptor (char device or socket). */
    enum slash_transport transport; /**< Transport selector. */
    uint32_t seq;              /**< Next sequence id for socket requests. */
};

/**
 * @brief A memory-mapped BAR region.
 *
 * Obtained via slash_bar_file_open(). Callers access MMIO registers
 * through \@map, bracketing accesses with the start/end sync helpers.
 */
struct slash_bar_file {
    void *map;    /**< Pointer to the mmap'd BAR region. */
    size_t len;   /**< Size of the mapping in bytes. */
    int fd;       /**< The dma-buf or memfd file descriptor backing the mapping. */
    enum slash_transport transport; /**< Transport selector (matches parent ctldev). */
};

/**
 * @brief Open a slash control device.
 *
 * @param path Path to the character device node, UNIX domain socket, or "\@mock" for mock mode.
 *
 * @return A heap-allocated handle on success, NULL on failure.
 */
struct slash_ctldev *slash_ctldev_open(const char *path);

/**
 * @brief Close the control device and free the handle.
 *
 * @param ctldev Handle from slash_ctldev_open(). NULL returns -1 / EINVAL.
 *               Must not be used after this call.
 *
 * @return 0 on success, -1 on failure.
 */
int slash_ctldev_close(struct slash_ctldev *ctldev);


/**
 * @brief Read PCI identity information.
 *
 * @param ctldev Open control device handle.
 *
 * @return A heap-allocated slash_ioctl_device_info on success (caller
 *         frees with slash_device_info_free()), or NULL on failure.
 */
struct slash_ioctl_device_info *slash_device_info_read(struct slash_ctldev *ctldev);

/** @brief Free a device info struct returned by slash_device_info_read(). */
void slash_device_info_free(struct slash_ioctl_device_info *info);

/**
 * @brief Read BAR information for a specific BAR.
 *
 * @param ctldev     Open control device handle.
 * @param bar_number Which BAR to query (0–5).
 *
 * @return A heap-allocated slash_ioctl_bar_info on success (caller
 *         frees with slash_bar_info_free()), or NULL on failure.
 */
struct slash_ioctl_bar_info *slash_bar_info_read(struct slash_ctldev *ctldev, int bar_number);

/** @brief Free a BAR info struct returned by slash_bar_info_read(). */
void slash_bar_info_free(struct slash_ioctl_bar_info *ctldev);

/**
 * @brief Open and mmap a BAR region.
 *
 * @param ctldev     Open control device handle.
 * @param bar_number Which BAR to map (0–5).
 * @param flags      Only O_CLOEXEC is accepted.
 *
 * On success returns a handle whose \@map field points to the BAR
 * (PROT_READ|PROT_WRITE, MAP_SHARED). The underlying fd is a dma-buf;
 * callers must use the sync helpers to bracket accesses.
 *
 * @return NULL on failure.
 */
struct slash_bar_file *slash_bar_file_open(struct slash_ctldev *ctldev, int bar_number, int flags);

/**
 * @brief Unmap and close a BAR file.
 *
 * @param bar_file Handle from slash_bar_file_open(). NULL returns -1 / EINVAL.
 *
 * @return 0 on success, -1 if munmap or close fails.
 *         The handle is freed regardless.
 */
int slash_bar_file_close(struct slash_bar_file *bar_file);

/**
 * @brief Query PF3 P2P window readiness, geometry, and active mapping counts.
 *
 * Only supported on the real character-device (ioctl) transport; returns -1
 * with errno=ENOTSUP on socket/mock transports.
 *
 * @param ctldev Open control device handle.
 * @param info   Output struct populated by the kernel.
 *
 * @return 0 on success, -1 on failure with errno set.
 */
int slash_p2p_info_read(struct slash_ctldev *ctldev,
                        struct slash_ioctl_p2p_info *info);

/**
 * @brief Export a PF3 P2P HBM range as a dma-buf file descriptor.
 *
 * Requires CAP_SYS_RAWIO.  Only supported on the real ioctl transport.
 *
 * @param ctldev   Open control device handle.
 * @param hbm_addr Page-aligned FPGA HBM AXI address.
 * @param length   Page-aligned non-zero byte length within one 1 GiB bank.
 * @param ingress  CPM NoC ingress window (0 = BAR2/NoC0, 1 = BAR4/NoC1).
 * @param flags    Only O_CLOEXEC is accepted.
 *
 * @return Non-negative dma-buf fd on success, -1 on failure with errno set.
 */
int slash_p2p_range_fd_open(struct slash_ctldev *ctldev, uint64_t hbm_addr,
                            uint64_t length, uint32_t ingress, int flags);

/**
 * @brief Export and mmap a PF3 P2P HBM range ready for GPU registration.
 *
 * Wraps slash_p2p_range_fd_open() + mmap(PROT_READ|PROT_WRITE, MAP_SHARED).
 * Close and unmap with slash_bar_file_close().
 *
 * @return Newly allocated handle on success, NULL on failure with errno set.
 */
struct slash_bar_file *slash_p2p_file_open(struct slash_ctldev *ctldev,
                                           uint64_t hbm_addr, uint64_t length,
                                           uint32_t ingress, int flags);

/**
 * @brief Memory-mapped contiguous Host DMA Ring handle on PF2.
 */
struct slash_host_ring_file {
    void *map;         /**< Userspace mmap pointer (ordinary pages, GPU-registrable). */
    size_t len;        /**< Allocated byte length (e.g., 4 MiB). */
    uint64_t dma_addr; /**< Contiguous PCIe/IOMMU DMA address mapped on PF2. */
    int fd;            /**< Backing anon_inode file descriptor. */
};

/**
 * @brief Open and WC-mmap the 260 KiB p2p_mbox window (256 KiB URAM + 4 KiB Doorbell/Diag)
 *        on PF3 BAR4 (ingress 1, AXI base 0x203_0000_0000).
 *
 * Close and unmap with slash_bar_file_close().
 */
struct slash_bar_file *slash_p2p_open_mbox(struct slash_ctldev *ctldev, int flags);

/**
 * @brief Allocate and mmap a physically contiguous Host DMA Ring buffer on PF2.
 *
 * @param ctldev Open PF2 control device handle.
 * @param length Requested power-of-two byte length (0 selects 4 MiB default).
 * @param flags  Only O_CLOEXEC is accepted.
 *
 * @return Newly allocated handle on success, NULL on failure with errno set.
 */
struct slash_host_ring_file *slash_p2p_alloc_host_ring(struct slash_ctldev *ctldev,
                                                       uint64_t length, int flags);

/** @brief Unmap, close, and free a Host DMA Ring handle. */
int slash_p2p_free_host_ring(struct slash_host_ring_file *ring);

/**
 * @brief Program a CPM5 Slave Bridge BDF Table entry via privileged PF2 BAR4 CSRs.
 */
int slash_p2p_bind_slave_bridge(struct slash_ctldev *ctldev,
                                uint32_t target_type, int target_fd,
                                uint32_t entry_index,
                                uint64_t *bus_addr_inout,
                                uint64_t *window_bytes_inout);

/** @brief Convenience helper binding a Host DMA Ring to Slave Bridge BDF @entry_index. */
static __inline__ int slash_p2p_bind_host_ring(struct slash_ctldev *ctldev,
                                               const struct slash_host_ring_file *ring,
                                               uint32_t entry_index)
{
    uint64_t bus_addr = 0;
    uint64_t win_bytes = 0;

    if (ring == NULL) {
        errno = EINVAL;
        return -1;
    }
    return slash_p2p_bind_slave_bridge(ctldev, SLASH_SLAVE_BRIDGE_TARGET_HOST_RING,
                                       ring->fd, entry_index, &bus_addr, &win_bytes);
}

/** Optional callback invoked after each 64B Doorbell write (used in offline/sim tests). */
typedef void (*slash_p2p_doorbell_hook_fn)(void *user_ctx,
                                           void *mbox_base,
                                           void *ring_base,
                                           const struct slash_p2p_doorbell *db);

/** Optional callback to format/write a sub-chunk into its assigned URAM slot. */
typedef void (*slash_p2p_chunk_prep_fn)(void *prep_ctx,
                                        uint8_t *uram_slot_dst,
                                        const uint8_t *chunk_src,
                                        uint32_t chunk_items,
                                        uint32_t tx_bytes_per_item,
                                        uint32_t rx_bytes_per_item,
                                        uint64_t seq_id);

/**
 * @brief Stateful P2P mailbox channel with dynamic URAM slotting, zero-PCIe-read
 *        credit flow control, and automatic oversized-batch item chunking.
 */
struct slash_p2p_channel {
    uint8_t *mbox_base;         /**< Mapped p2p_mbox base (260 KiB). */
    uint8_t *ring_base;         /**< Mapped Host DMA Ring base (e.g., 4 MiB). */
    size_t ring_bytes;          /**< Total Host DMA Ring size in bytes. */
    uint32_t num_slots;         /**< URAM ring slot count (1, 2, or 4; default 4). */
    uint32_t slot_bytes;        /**< Bytes per URAM slot (256 KiB / num_slots). */
    uint64_t next_seq;          /**< Next monotonic sequence ID (starts at 1). */
    uint64_t consumed_seq_off;  /**< Byte offset in ring for 8B consumed_seq. */
    uint64_t completed_seq_off; /**< Byte offset in ring for 8B completed_seq. */
    uint64_t err_status_off;    /**< Byte offset in ring for 8B err_status. */
    slash_p2p_doorbell_hook_fn doorbell_hook; /**< Optional test/sim hook (NULL in HW). */
    void *hook_ctx;             /**< Opaque context passed to @doorbell_hook. */
};

/**
 * @brief Initialize a P2P mailbox channel over mapped @mbox_base and @ring_base.
 *
 * @param num_slots 4 (4 x 64 KiB default), 2 (2 x 128 KiB), or 1 (1 x 256 KiB); 0 -> 4.
 */
int slash_p2p_channel_init(struct slash_p2p_channel *ch,
                           void *mbox_base, void *ring_base,
                           size_t ring_bytes, uint32_t num_slots);

/**
 * @brief Submit a batch of @total_items, automatically pipelining across URAM slots
 *        and splitting oversized batches (> slot_bytes) into item-aligned sub-chunks.
 */
int slash_p2p_submit_chunks(struct slash_p2p_channel *ch,
                            const void *tx_buf,
                            uint32_t total_items,
                            uint32_t tx_bytes_per_item,
                            uint32_t rx_bytes_per_item,
                            uint64_t dst_base_offset,
                            uint64_t db_flags,
                            slash_p2p_chunk_prep_fn prep_fn,
                            void *prep_ctx,
                            uint64_t *out_final_seq);

/**
 * @brief Poll Host DMA Ring L3-cached completed_seq until >= @target_seq (0 PCIe reads).
 *
 * @param timeout_ns Maximum wait time in nanoseconds (0 = spin indefinitely).
 */
int slash_p2p_wait_seq(struct slash_p2p_channel *ch,
                       uint64_t target_seq, uint64_t timeout_ns);

/**
 * @brief Issue a DMA_BUF_IOCTL_SYNC on the BAR fd.
 *
 * @param bar_file Open BAR file handle.
 * @param flags    DMA_BUF_SYNC_* flags (START/END combined with READ/WRITE).
 *
 * Must be called to bracket MMIO accesses for cache coherency.
 * No-op in mock mode.
 *
 * @return 0 on success, -1 on failure.
 */
static __inline__ int slash_bar_file_sync(struct slash_bar_file *bar_file, unsigned int flags)
{
    struct dma_buf_sync sync;
    int how;
    int ret;

    if (bar_file == NULL) {
        errno = EINVAL;
        return -1;
    }

    if (bar_file->transport == SLASH_TRANSPORT_SOCKET) {
        /*
         * Translate DMA_BUF_SYNC_* into flock(2) operations.
         *
         * DMA_BUF_SYNC_END (bit 2) set   → LOCK_UN (release any lock).
         * DMA_BUF_SYNC_END clear:
         *   DMA_BUF_SYNC_WRITE (bit 1) set → LOCK_EX (exclusive, START+WRITE)
         *   else                            → LOCK_SH (shared,    START+READ)
         *
         * flock operates on open file descriptions; each slash_bar_file_open()
         * call receives a distinct memfd description (daemon reopens via
         * /proc/self/fd), so two clients sharing the same BAR can correctly
         * exclude each other.
         */
        if (flags & DMA_BUF_SYNC_END) {
            how = LOCK_UN;
        } else if (flags & DMA_BUF_SYNC_WRITE) {
            how = LOCK_EX;
        } else {
            how = LOCK_SH;
        }
        do {
            ret = flock(bar_file->fd, how);
        } while (ret == -1 && errno == EINTR);
        return ret;
    } else {
        /* IOCTL path: issue DMA_BUF_IOCTL_SYNC against the dma-buf fd. */
        sync.flags = flags;
        ret = ioctl(bar_file->fd, DMA_BUF_IOCTL_SYNC, &sync);
        if (ret == -1) {
            fprintf(stderr, "slash_bar_file_sync: DMA_BUF_IOCTL_SYNC failed "
                    "(flags=0x%x, fd=%d, errno=%d)\n",
                    flags, bar_file->fd, errno);
        }
        return ret;
    }
}

/** Acquire write access to the BAR mapping. Equivalent to slash_bar_file_sync(bar_file, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE). */
static __inline__ int slash_bar_file_start_write(struct slash_bar_file *bar_file)
{
    return slash_bar_file_sync(bar_file, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
}

/** Release write access to the BAR mapping. Equivalent to slash_bar_file_sync(bar_file, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE). */
static __inline__ int slash_bar_file_end_write(struct slash_bar_file *bar_file)
{
    return slash_bar_file_sync(bar_file, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
}

/** Acquire read access to the BAR mapping. Equivalent to slash_bar_file_sync(bar_file, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ). */
static __inline__ int slash_bar_file_start_read(struct slash_bar_file *bar_file)
{
    return slash_bar_file_sync(bar_file, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
}

/** Release read access to the BAR mapping. Equivalent to slash_bar_file_sync(bar_file, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ). */
static __inline__ int slash_bar_file_end_read(struct slash_bar_file *bar_file)
{
    return slash_bar_file_sync(bar_file, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
}

#ifdef __cplusplus
} /* extern "C" */
#endif /* __cplusplus */

#endif /* LIBSLASH_CTLDEV_H */
