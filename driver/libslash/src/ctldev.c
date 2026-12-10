/**
 * Copyright (C) 2025 Advanced Micro Devices, Inc. All rights reserved.
 * This program is free software; you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation; version 2.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program; if not, write to the Free Software Foundation, Inc., 51
 * Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 */

/**
 * @file ctldev.c
 *
 * Implementation of the slash control device wrapper.
 *
 * Each public function either issues a single ioctl/syscall against the real
 * character device or executes a @ref slash_sock_request against the system
 * emulation socket. No caching or retry logic.
 *
 * Error handling follows POSIX conventions: -1 or NULL on failure
 * with errno set.
 */

#define _GNU_SOURCE

#include <slash/ctldev.h>

#include "mock_sock.h"
#include "sock_transport.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <stdlib.h>
#include <unistd.h>

#include <stdint.h>
#include <string.h>

#include <stdio.h>
#include <sys/mman.h>
#include <time.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
static __inline__ void slash_wc_fence(void) { _mm_sfence(); }
static __inline__ void slash_cpu_relax(void) { _mm_pause(); }
#else
static __inline__ void slash_wc_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static __inline__ void slash_cpu_relax(void) { __atomic_thread_fence(__ATOMIC_ACQUIRE); }
#endif

struct slash_ctldev *slash_ctldev_open(const char *path) {
    struct slash_ctldev *ctldev;
    int is_mock, is_sock;

    if (path == NULL) {
        errno = EINVAL;
        return NULL;
    }

    ctldev = calloc(1, sizeof(*ctldev));
    if (ctldev == NULL) {
        errno = ENOMEM;
        return NULL;
    }

    is_mock = strcmp(path, "@mock") == 0;
    if (!is_mock) {
        is_sock = slash_path_is_socket(path);
        if (is_sock < 0) {
            free(ctldev);
            /* With the error from slash_path_is_socket. */
            return NULL;
        }
    }

    if (is_mock) {
        ctldev->fd = slash_mock_sock_create(SLASH_MOCK_SOCK_ENDPOINT_CTLDEV);
        ctldev->transport = SLASH_TRANSPORT_SOCKET;
    } else if (is_sock) {
        ctldev->fd = slash_sock_connect(path);
        ctldev->transport = SLASH_TRANSPORT_SOCKET;
    } else {
        ctldev->fd = open(path, O_RDWR);
        ctldev->transport = SLASH_TRANSPORT_IOCTL;
    }
    ctldev->seq = 0;

    if (ctldev->fd < 0) {
        /* With the errno from open/slash_mock_sock_create/slash_sock_connect */
        goto err_free_ctldev;
    }

    return ctldev;

err_free_ctldev:
    free(ctldev);

    return NULL;
}

int slash_ctldev_close(struct slash_ctldev *ctldev) {
    int ret;

    if (ctldev == NULL) {
        errno = EINVAL;
        return -1;
    }

    ret = 0;
    if (ctldev->fd >= 0 && close(ctldev->fd) != 0) {
        /* With the errno from close */
        ret = -1;
    }

    /* Free unconditionally — the handle is invalid after this call. */
    free(ctldev);

    return ret;
}

struct slash_ioctl_device_info *
slash_device_info_read(struct slash_ctldev *ctldev) {
    int ret;
    int32_t rv;
    struct slash_ioctl_device_info *info;

    if (ctldev == NULL) {
        errno = EINVAL;
        return NULL;
    }

    info = calloc(1, sizeof(*info));
    if (info == NULL) {
        return NULL;
    }

    info->size = sizeof(*info);

    if (ctldev->transport == SLASH_TRANSPORT_SOCKET) {
        rv = slash_sock_request(
            ctldev->fd, (uint32_t)SLASH_CTLDEV_IOCTL_GET_DEVICE_INFO, info,
            sizeof(*info), NULL, 0, NULL, 0, NULL, &ctldev->seq);
    } else if (ctldev->transport == SLASH_TRANSPORT_IOCTL) {
        rv = ioctl(ctldev->fd, SLASH_CTLDEV_IOCTL_GET_DEVICE_INFO, info);
    } else {
        rv = -EINVAL;
    }

    if (rv < 0) {
        errno = -rv;
        goto err_free_info;
    }

    return info;

err_free_info:
    free(info);

    return NULL;
}

void slash_device_info_free(struct slash_ioctl_device_info *info) {
    free(info);
}

struct slash_ioctl_bar_info *slash_bar_info_read(struct slash_ctldev *ctldev,
                                                 int bar_number) {
    int ret;
    int32_t rv;
    struct slash_ioctl_bar_info *bar_info;

    if (ctldev == NULL) {
        errno = EINVAL;
        return NULL;
    }

    bar_info = calloc(1, sizeof(*bar_info));
    if (bar_info == NULL) {
        return NULL;
    }

    bar_info->size = sizeof(*bar_info);
    bar_info->bar_number = (uint8_t)bar_number;

    if (ctldev->transport == SLASH_TRANSPORT_SOCKET) {
        rv = slash_sock_request(
            ctldev->fd, (uint32_t)SLASH_CTLDEV_IOCTL_GET_BAR_INFO, bar_info,
            sizeof(*bar_info), NULL, 0, NULL, 0, NULL, &ctldev->seq);
    } else if (ctldev->transport == SLASH_TRANSPORT_IOCTL) {
        rv = ioctl(ctldev->fd, SLASH_CTLDEV_IOCTL_GET_BAR_INFO, bar_info);
    } else {
        rv = -EINVAL;
    }

    if (rv < 0) {
        errno = (int)-rv;
        goto err_free_bar_info;
    }
    return bar_info;

err_free_bar_info:
    free(bar_info);

    return NULL;
}

struct slash_bar_file *slash_bar_file_open(struct slash_ctldev *ctldev,
                                           int bar_number, int flags) {
    struct slash_ioctl_bar_fd_request req;
    struct slash_bar_file *bar_file;
    size_t n_recv;
    int32_t rv;

    memset(&req, 0, sizeof(req));
    req.size = sizeof(req);
    req.bar_number = (uint8_t)bar_number;
    req.flags = (uint32_t)flags;

    if (ctldev == NULL) {
        errno = EINVAL;
        return NULL;
    }

    bar_file = calloc(1, sizeof(*bar_file));
    if (bar_file == NULL) {
        return NULL;
    }

    if (ctldev->transport == SLASH_TRANSPORT_SOCKET) {
        n_recv = 0;
        rv = slash_sock_request(
            ctldev->fd, (uint32_t)SLASH_CTLDEV_IOCTL_GET_BAR_FD, &req,
            sizeof(req), NULL, 0, &bar_file->fd, 1, &n_recv, &ctldev->seq);
        if (rv < 0) {
            errno = -rv;
            goto err_free_bar_file;
        }
        if (n_recv < 1 || bar_file->fd < 0) {
            /* Daemon didn't send us an fd — treat as transport error */
            errno = ENODEV;
            goto err_free_bar_file;
        }
    } else if (ctldev->transport == SLASH_TRANSPORT_IOCTL) {
        bar_file->fd = ioctl(ctldev->fd, SLASH_CTLDEV_IOCTL_GET_BAR_FD, &req);
        if (bar_file->fd < 0) {
            goto err_free_bar_file;
        }
    } else {
        errno = EINVAL;
        goto err_free_bar_file;
    }

    /* After this point, bar_file->fd is a valid FD */

    /* req.length was filled in by the server. */
    bar_file->len = (size_t)req.length;
    bar_file->transport = ctldev->transport;

    bar_file->map = mmap(NULL, bar_file->len, PROT_READ | PROT_WRITE,
                         MAP_SHARED, bar_file->fd, 0);
    if (bar_file->map == MAP_FAILED) {
        close(bar_file->fd);
        goto err_close_fd;
    }
    return bar_file;

err_close_fd:
    if (bar_file->fd >= 0) {
        (void)close(bar_file->fd);
    }

err_free_bar_file:
    free(bar_file);

    return NULL;
}

int slash_bar_file_close(struct slash_bar_file *bar_file) {
    int ret = 0;

    if (bar_file == NULL) {
        errno = EINVAL;
        return -1;
    }

    if (munmap(bar_file->map, bar_file->len) != 0) {
        ret = -1;
    }

    if (close(bar_file->fd) != 0) {
        ret = -1;
    }

    /* Free unconditionally — the handle is invalid after this call. */
    free(bar_file);

    return ret;
}

void slash_bar_info_free(struct slash_ioctl_bar_info *bar_info) {
    free(bar_info);
}

int slash_p2p_info_read(struct slash_ctldev *ctldev,
                        struct slash_ioctl_p2p_info *info) {
    if (ctldev == NULL || info == NULL) {
        errno = EINVAL;
        return -1;
    }
    if (ctldev->transport == SLASH_TRANSPORT_SOCKET) {
        errno = ENOTSUP;
        return -1;
    }
    if (ctldev->transport != SLASH_TRANSPORT_IOCTL) {
        errno = EINVAL;
        return -1;
    }

    memset(info, 0, sizeof(*info));
    info->size = sizeof(*info);
    return ioctl(ctldev->fd, SLASH_CTLDEV_IOCTL_GET_P2P_INFO, info);
}

int slash_p2p_range_fd_open(struct slash_ctldev *ctldev, uint64_t hbm_addr,
                            uint64_t length, uint32_t ingress, int flags) {
    struct slash_ioctl_p2p_range req;

    if (ctldev == NULL || length == 0) {
        errno = EINVAL;
        return -1;
    }
    if (ctldev->transport == SLASH_TRANSPORT_SOCKET) {
        errno = ENOTSUP;
        return -1;
    }
    if (ctldev->transport != SLASH_TRANSPORT_IOCTL) {
        errno = EINVAL;
        return -1;
    }
    if ((flags & ~O_CLOEXEC) != 0) {
        errno = EINVAL;
        return -1;
    }

    memset(&req, 0, sizeof(req));
    req.size = sizeof(req);
    req.flags = (uint32_t)flags;
    req.hbm_addr = hbm_addr;
    req.length = length;
    req.ingress = ingress;
    return ioctl(ctldev->fd, SLASH_CTLDEV_IOCTL_GET_P2P_RANGE_FD, &req);
}

struct slash_bar_file *slash_p2p_file_open(struct slash_ctldev *ctldev,
                                           uint64_t hbm_addr, uint64_t length,
                                           uint32_t ingress, int flags) {
    struct slash_bar_file *bar_file;
    int fd;

    if (ctldev == NULL || length == 0 || length > (uint64_t)SIZE_MAX) {
        errno = EINVAL;
        return NULL;
    }

    fd = slash_p2p_range_fd_open(ctldev, hbm_addr, length, ingress, flags);
    if (fd < 0) {
        return NULL;
    }

    bar_file = calloc(1, sizeof(*bar_file));
    if (bar_file == NULL) {
        int saved = errno;
        (void)close(fd);
        errno = saved;
        return NULL;
    }

    bar_file->fd = fd;
    bar_file->len = (size_t)length;
    bar_file->transport = ctldev->transport;
    bar_file->map = mmap(NULL, bar_file->len, PROT_READ | PROT_WRITE,
                         MAP_SHARED, bar_file->fd, 0);
    if (bar_file->map == MAP_FAILED) {
        int saved = errno;
        (void)close(bar_file->fd);
        free(bar_file);
        errno = saved;
        return NULL;
    }
    return bar_file;
}

struct slash_bar_file *slash_p2p_open_mbox(struct slash_ctldev *ctldev, int flags) {
    return slash_p2p_file_open(ctldev, SLASH_P2P_PL_FAST_AXI_BASE,
                               SLASH_P2P_MBOX_MAP_BYTES, 1U, flags);
}

struct slash_host_ring_file *slash_p2p_alloc_host_ring(struct slash_ctldev *ctldev,
                                                       uint64_t length, int flags) {
    struct slash_ioctl_host_ring req;
    struct slash_host_ring_file *ring;
    int fd;

    if (ctldev == NULL) {
        errno = EINVAL;
        return NULL;
    }
    if (ctldev->transport == SLASH_TRANSPORT_SOCKET) {
        errno = ENOTSUP;
        return NULL;
    }
    if (ctldev->transport != SLASH_TRANSPORT_IOCTL) {
        errno = EINVAL;
        return NULL;
    }
    if ((flags & ~O_CLOEXEC) != 0) {
        errno = EINVAL;
        return NULL;
    }

    memset(&req, 0, sizeof(req));
    req.size = sizeof(req);
    req.flags = (uint32_t)flags;
    req.length = length;

    fd = ioctl(ctldev->fd, SLASH_CTLDEV_IOCTL_ALLOC_HOST_RING, &req);
    if (fd < 0) {
        return NULL;
    }

    ring = calloc(1, sizeof(*ring));
    if (ring == NULL) {
        int saved = errno;
        (void)close(fd);
        errno = saved;
        return NULL;
    }

    ring->fd = fd;
    ring->len = (size_t)req.length;
    ring->dma_addr = req.dma_addr;
    ring->map = mmap(NULL, ring->len, PROT_READ | PROT_WRITE, MAP_SHARED, ring->fd, 0);
    if (ring->map == MAP_FAILED) {
        int saved = errno;
        (void)close(ring->fd);
        free(ring);
        errno = saved;
        return NULL;
    }
    return ring;
}

int slash_p2p_free_host_ring(struct slash_host_ring_file *ring) {
    int ret = 0;

    if (ring == NULL) {
        errno = EINVAL;
        return -1;
    }
    if (ring->map != NULL && ring->map != MAP_FAILED) {
        if (munmap(ring->map, ring->len) != 0) {
            ret = -1;
        }
    }
    if (ring->fd >= 0) {
        if (close(ring->fd) != 0) {
            ret = -1;
        }
    }
    free(ring);
    return ret;
}

int slash_p2p_bind_slave_bridge(struct slash_ctldev *ctldev,
                                uint32_t target_type, int target_fd,
                                uint32_t entry_index,
                                uint64_t *bus_addr_inout,
                                uint64_t *window_bytes_inout) {
    struct slash_ioctl_bind_slave_bridge req;
    int rc;

    if (ctldev == NULL) {
        errno = EINVAL;
        return -1;
    }
    if (ctldev->transport == SLASH_TRANSPORT_SOCKET) {
        errno = ENOTSUP;
        return -1;
    }
    if (ctldev->transport != SLASH_TRANSPORT_IOCTL) {
        errno = EINVAL;
        return -1;
    }

    memset(&req, 0, sizeof(req));
    req.size = sizeof(req);
    req.target_type = target_type;
    req.target_fd = target_fd;
    req.entry_index = entry_index;
    req.bus_addr = bus_addr_inout ? *bus_addr_inout : 0ULL;
    req.window_bytes = window_bytes_inout ? *window_bytes_inout : 0ULL;

    rc = ioctl(ctldev->fd, SLASH_CTLDEV_IOCTL_BIND_SLAVE_BRIDGE, &req);
    if (rc < 0) {
        return -1;
    }
    if (bus_addr_inout) {
        *bus_addr_inout = req.bus_addr;
    }
    if (window_bytes_inout) {
        *window_bytes_inout = req.window_bytes;
    }
    return 0;
}

int slash_p2p_channel_init(struct slash_p2p_channel *ch,
                           void *mbox_base, void *ring_base,
                           size_t ring_bytes, uint32_t num_slots) {
    if (ch == NULL || mbox_base == NULL || ring_base == NULL || ring_bytes < 0x2000U ||
        (ring_bytes & 0xFFFU) != 0U) {
        errno = EINVAL;
        return -1;
    }
    if (num_slots == 0U) {
        num_slots = 4U;
    }
    if (num_slots != 1U && num_slots != 2U && num_slots != 4U) {
        errno = EINVAL;
        return -1;
    }

    memset(ch, 0, sizeof(*ch));
    ch->mbox_base = (uint8_t *)mbox_base;
    ch->ring_base = (uint8_t *)ring_base;
    ch->ring_bytes = ring_bytes;
    ch->num_slots = num_slots;
    ch->slot_bytes = (uint32_t)(SLASH_P2P_MBOX_URAM_BYTES / num_slots);
    ch->next_seq = 1ULL;
    ch->consumed_seq_off = (uint64_t)(ring_bytes - 0x1000U);
    ch->completed_seq_off = (uint64_t)(ring_bytes - 0x0FC0U);
    ch->err_status_off = (uint64_t)(ring_bytes - 0x0F80U);

    memset(ch->ring_base + ch->consumed_seq_off, 0, 0x100U);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return 0;
}

static void slash_p2p_ring_doorbell_mmio(uint8_t *mbox_base,
                                         const struct slash_p2p_doorbell *db) {
    volatile uint64_t *dst =
        (volatile uint64_t *)(mbox_base + SLASH_P2P_MBOX_DB_OFFSET);
    const uint64_t *src = (const uint64_t *)db;

    /* Ensure URAM slot writes drain before the Doorbell descriptor is posted. */
    slash_wc_fence();
    dst[0] = src[0];
    dst[1] = src[1];
    dst[2] = src[2];
    dst[3] = src[3];
    dst[4] = src[4];
    dst[5] = src[5];
    dst[6] = src[6];
    /* Writing word 7 (seq_id @ +0x38..+0x3F) atomically enqueues the command. */
    dst[7] = src[7];
    slash_wc_fence();
}

int slash_p2p_submit_chunks(struct slash_p2p_channel *ch,
                            const void *tx_buf,
                            uint32_t total_items,
                            uint32_t tx_bytes_per_item,
                            uint32_t rx_bytes_per_item,
                            uint64_t dst_base_offset,
                            uint64_t db_flags,
                            slash_p2p_chunk_prep_fn prep_fn,
                            void *prep_ctx,
                            uint64_t *out_final_seq) {
    uint32_t max_items_tx, max_items_rx, max_items_per_slot;
    uint32_t item_off;
    uint64_t total_rx_bytes;
    const uint64_t *cons_ptr;
    const uint64_t *comp_ptr;
    const uint64_t *err_ptr;

    if (ch == NULL || ch->mbox_base == NULL || ch->ring_base == NULL ||
        total_items == 0U || tx_bytes_per_item == 0U ||
        (tx_bytes_per_item & 63U) != 0U || (rx_bytes_per_item & 63U) != 0U ||
        tx_bytes_per_item > ch->slot_bytes || (dst_base_offset & 63ULL) != 0ULL) {
        errno = EINVAL;
        return -1;
    }
    if (tx_buf == NULL && prep_fn == NULL) {
        errno = EINVAL;
        return -1;
    }

    total_rx_bytes = (uint64_t)total_items * (uint64_t)rx_bytes_per_item;
    if (dst_base_offset > ch->consumed_seq_off ||
        total_rx_bytes > ch->consumed_seq_off - dst_base_offset) {
        errno = ENOSPC;
        return -1;
    }

    max_items_tx = ch->slot_bytes / tx_bytes_per_item;
    if (rx_bytes_per_item > 0U) {
        /* Hardware rx_bytes per Doorbell is bounded below 4 MiB (< (1 << 22)). */
        max_items_rx = ((1U << 21)) / rx_bytes_per_item;
        if (max_items_rx == 0U) {
            errno = EINVAL;
            return -1;
        }
        max_items_per_slot = max_items_tx < max_items_rx ? max_items_tx : max_items_rx;
    } else {
        max_items_per_slot = max_items_tx;
    }

    cons_ptr = (const uint64_t *)(ch->ring_base + ch->consumed_seq_off);
    comp_ptr = (const uint64_t *)(ch->ring_base + ch->completed_seq_off);
    err_ptr  = (const uint64_t *)(ch->ring_base + ch->err_status_off);

    for (item_off = 0U; item_off < total_items; ) {
        uint32_t rem = total_items - item_off;
        uint32_t chunk_items = rem < max_items_per_slot ? rem : max_items_per_slot;
        uint64_t seq = ch->next_seq++;
        uint32_t slot_idx = (uint32_t)((seq - 1ULL) % (uint64_t)ch->num_slots);
        uint32_t slot_byte_off = slot_idx * ch->slot_bytes;
        uint32_t chunk_tx_bytes = chunk_items * tx_bytes_per_item;
        uint32_t chunk_rx_bytes = chunk_items * rx_bytes_per_item;
        uint8_t *slot_dst = ch->mbox_base + slot_byte_off;
        const uint8_t *chunk_src = tx_buf
            ? ((const uint8_t *)tx_buf + (size_t)item_off * tx_bytes_per_item)
            : NULL;
        struct slash_p2p_doorbell db;

        /* Zero-PCIe-Read local L3 cache credit check before touching URAM slot. */
        for (;;) {
            uint64_t cons = __atomic_load_n(cons_ptr, __ATOMIC_ACQUIRE);
            uint64_t comp = __atomic_load_n(comp_ptr, __ATOMIC_ACQUIRE);
            uint64_t ack  = cons > comp ? cons : comp;
            uint64_t errv;

            if (seq - ack <= (uint64_t)ch->num_slots) {
                break;
            }
            errv = __atomic_load_n(err_ptr, __ATOMIC_ACQUIRE);
            if (errv != 0ULL) {
                errno = EIO;
                return -1;
            }
            slash_cpu_relax();
        }

        if (prep_fn != NULL) {
            prep_fn(prep_ctx, slot_dst, chunk_src, chunk_items,
                    tx_bytes_per_item, rx_bytes_per_item, seq);
        } else {
            memcpy(slot_dst, chunk_src, chunk_tx_bytes);
        }

        memset(&db, 0, sizeof(db));
        db.slot_byte_offset = slot_byte_off;
        db.tx_bytes = chunk_tx_bytes;
        db.rx_bytes = chunk_rx_bytes;
        db.item_count = chunk_items;
        db.dst_byte_offset = dst_base_offset + (uint64_t)item_off * rx_bytes_per_item;
        db.flag_byte_offset = ch->completed_seq_off;
        db.flags = db_flags;
        db.consumed_offset = ch->consumed_seq_off;
        db.err_flag_offset = ch->err_status_off;
        db.seq_id = seq;

        slash_p2p_ring_doorbell_mmio(ch->mbox_base, &db);
        if (ch->doorbell_hook != NULL) {
            ch->doorbell_hook(ch->hook_ctx, ch->mbox_base, ch->ring_base, &db);
        }

        if (out_final_seq != NULL) {
            *out_final_seq = seq;
        }
        item_off += chunk_items;
    }

    return 0;
}

static uint64_t slash_monotonic_ns(void) {
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

int slash_p2p_wait_seq(struct slash_p2p_channel *ch,
                       uint64_t target_seq, uint64_t timeout_ns) {
    const uint64_t *comp_ptr;
    const uint64_t *err_ptr;
    uint64_t start_ns = 0ULL;
    uint32_t spins = 0U;

    if (ch == NULL || ch->ring_base == NULL) {
        errno = EINVAL;
        return -1;
    }
    if (target_seq == 0ULL) {
        return 0;
    }

    comp_ptr = (const uint64_t *)(ch->ring_base + ch->completed_seq_off);
    err_ptr  = (const uint64_t *)(ch->ring_base + ch->err_status_off);
    if (timeout_ns > 0ULL) {
        start_ns = slash_monotonic_ns();
    }

    for (;;) {
        uint64_t comp = __atomic_load_n(comp_ptr, __ATOMIC_ACQUIRE);
        if (comp >= target_seq) {
            return 0;
        }
        if (__atomic_load_n(err_ptr, __ATOMIC_ACQUIRE) != 0ULL) {
            errno = EIO;
            return -1;
        }
        if (timeout_ns > 0ULL && (++spins & 0x3FFU) == 0U) {
            if (slash_monotonic_ns() - start_ns >= timeout_ns) {
                errno = ETIMEDOUT;
                return -1;
            }
        }
        slash_cpu_relax();
    }
}
