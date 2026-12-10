/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/**
 * Copyright (C) 2025-2026 Advanced Micro Devices, Inc. All rights reserved.
 *
 * This file is dual-licensed: you may select either the GNU General Public
 * License version 2 (GPL-2.0-only) or the MIT License.  See the LICENSE
 * files in the repository root for the full text of each license.
 */

/**
 * @file slash_interface.h
 *
 * User-kernel ABI for the slash control device and QDMA subsystem.
 *
 * This header defines the ioctl structures and command numbers used by
 * libslash to communicate with the slash kernel module. The system
 * emulation daemon also uses these command numbers and structures; See
 * "slash_sysemu.h" for details.
 * 
 * There are two covered areas of functionality:
 *
 *   1. **Control device operations** — querying PCIe BAR information,
 *      obtaining file descriptors for BAR mappings, and retrieving
 *      device identity (BDF, vendor/device IDs).
 *
 *   2. **QDMA operations** — querying QDMA capabilities, adding/
 *      starting/stopping/deleting queue pairs, and obtaining file
 *      descriptors for queue pair I/O.
 *
 * All ioctl structs carry a leading `size` field for versioning: the
 * caller sets `size = sizeof(struct ...)` so the kernel can detect
 * older or newer userspace and handle compatibility.
 *
 * This file is shared between kernel and userspace (UAPI) and must
 * remain compatible with both build environments.
 * 
 * Also, in order to maintain compatibility with the system emulation
 * daemon, future extensions to this interface must newer contain
 * a pointer to user space data, since these can't be transferred over
 * UNIX domain sockets.
 */


#ifndef SLASH_UAPI_INTERFACE_H
#define SLASH_UAPI_INTERFACE_H

#include <linux/types.h>

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/stddef.h>
#else
#include <sys/ioctl.h>
#include <stddef.h>
#endif /* __KERNEL__ */

/**
 * @brief End offset of a struct member: the number of bytes a caller must
 *        supply for @MEMBER to be fully present.
 *
 * Used to express the minimum accepted `size` of each ioctl. This is
 * deliberately not `offsetof()` of the following member, because alignment
 * padding between the two would overstate the requirement and reject callers
 * that the previous ABI accepted. For example, `struct
 * slash_ioctl_bar_fd_request` has four bytes of padding between `flags` and
 * `length`, so `offsetof(length)` is 16 where the boundary is 12.
 */
#define SLASH_OFFSETOFEND(TYPE, MEMBER) \
    (offsetof(TYPE, MEMBER) + sizeof(((TYPE *)0)->MEMBER))

/**
 * ioctl number allocation
 *
 * Numbers are chosen per the kernel's ioctl registry:
 *   https://www.kernel.org/doc/Documentation/userspace-api/ioctl/ioctl-number.rst
 *
 * The following codes are currently free:
 *   Code: 'v'
 *   Seq#: 30-BF
 *
 * We will aim to be good citizens and use a small range like 'v' 30-4F,
 * which is 32 ioctls. However, both these codes and the range used is
 * subject to change for future versions of the driver.
 */

/* ─────────────────────────────────────────────────────────────────────
 * Control device ioctls — BAR and device info
 * ───────────────────────────────────────────────────────────────────── */

/**
 * @brief Query information about a single PCIe BAR.
 */
struct slash_ioctl_bar_info {
    /**
     * Struct size for ABI versioning.  Caller must set to
     * sizeof(struct slash_ioctl_bar_info).
     */
    __u32 size;

    /* Userspace to kernel */
    __u8 bar_number;    /**< [in]  Which BAR to query (0–5). */

    /* Kernel to userspace */
    __u8 usable;        /**< [out] Non-zero if the BAR is present and usable. */
    __u8 in_use;        /**< [out] Non-zero if the BAR is currently mapped / claimed. */
    __u8 pad0;          /**< Padding for natural alignment. */

    __u64 start_address; /**< [out] Physical / bus start address of the BAR. */
    __u64 length;        /**< [out] Size of the BAR region in bytes. */
};
#define SLASH_IOCTL_BAR_INFO_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_ioctl_bar_info, bar_number)
#define SLASH_IOCTL_BAR_INFO_RESPONSE_SIZE \
    SLASH_OFFSETOFEND(struct slash_ioctl_bar_info, length)

/**
 * @brief Obtain a file descriptor for a BAR.
 *
 * Userspace sends the desired \@bar_number and \@flags; the kernel returns
 * a new fd (via ioctl return convention) and fills in \@length.
 *
 * The actual fd is returned as the return value to the ioctl.
 */
struct slash_ioctl_bar_fd_request {
    __u32 size;          /**< Struct size for ABI versioning. */

    /* Userspace to kernel */
    __u8  bar_number;    /**< [in]  Which BAR to open. */
    __u8  pad0;          /**< Padding. */
    __u16 pad1;          /**< Padding. */

    __u32 flags;         /**< [in]  File descriptor flags.  Only O_CLOEXEC is honoured. */

    /* Kernel to userspace */
    __u64 length;        /**< [out] Size of the BAR region backing the returned fd. */
};
#define SLASH_IOCTL_BAR_FD_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_ioctl_bar_fd_request, flags)
#define SLASH_IOCTL_BAR_FD_RESPONSE_SIZE \
    SLASH_OFFSETOFEND(struct slash_ioctl_bar_fd_request, length)

/** Maximum length (including NUL) of a PCI BDF string ("DDDD:BB:DD.F"). */
#define SLASH_PCI_BDF_LEN 32

/**
 * @brief Retrieve PCI identity of the device.
 */
struct slash_ioctl_device_info {
    __u32 size;                       /**< Struct size for ABI versioning. */

    /* Kernel to userspace */
    char bdf[SLASH_PCI_BDF_LEN];      /**< [out] PCI Bus/Device/Function string, NUL-terminated. */
    __u16 vendor_id;                  /**< [out] PCI vendor ID. */
    __u16 device_id;                  /**< [out] PCI device ID. */
    __u16 subsystem_vendor_id;        /**< [out] PCI subsystem vendor ID. */
    __u16 subsystem_device_id;        /**< [out] PCI subsystem device ID. */
};

/*
 * GET_DEVICE_INFO is pure output: there are no input fields beyond `size`
 * itself, so the smallest meaningful user_size is the size field on its
 * own. A caller passing size==0 has either forgotten to initialise the
 * struct or claimed an incoherent "my struct has zero bytes" — either way
 * the kernel rejects with -EINVAL rather than silently writing 0 bytes
 * back.
 */
#define SLASH_IOCTL_DEVICE_INFO_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_ioctl_device_info, size)

/** Query BAR properties.  Fills the kernel-to-userspace fields of slash_ioctl_bar_info. */
#define SLASH_CTLDEV_IOCTL_GET_BAR_INFO _IOWR('v', 0x30, struct slash_ioctl_bar_info)

/** Obtain a mappable fd for a BAR region. */
#define SLASH_CTLDEV_IOCTL_GET_BAR_FD   _IOWR('v', 0x31, struct slash_ioctl_bar_fd_request)

/** Retrieve PCI identity strings and IDs for the device. */
#define SLASH_CTLDEV_IOCTL_GET_DEVICE_INFO _IOWR('v', 0x32, struct slash_ioctl_device_info)

/** Maximum number of PF3 P2P HBM ingress windows (BAR2/NoC0 and BAR4/NoC1). */
#define SLASH_P2P_MAX_INGRESS 2

/**
 * @brief Privileged PF3 P2P range export through the PF2 control node.
 *
 * \@hbm_addr is an FPGA AXI address (within [0x4000000000, 0x4800000000) for
 * 32 GiB HBM windows, or [0x20300000000, 0x20308000000) for the 128 MiB
 * PL_FAST PF3 BAR4 window), NOT a host physical address.  The
 * caller must retain its allocation and prevent reset/reprogram for the full
 * GPU registration lifetime; the returned dma-buf fd does not own the daemon
 * allocation.
 *
 * \@ingress selects the CPM5 NoC ingress window:
 *   - 0 = PF3 BAR2 / CPM_PCIE_NOC_0 (32 GiB HBM)
 *   - 1 = PF3 BAR4 / CPM_PCIE_NOC_1 (128 MiB PL_FAST or legacy 32 GiB HBM)
 * \@reserved must be zero.  Only O_CLOEXEC is accepted in \@flags.  Requests
 * must be page-aligned and non-empty (and contained within a single 1 GiB HBM
 * bank for HBM windows).  mmap offsets are relative to the exported range;
 * the ioctl returns the dma-buf fd.
 */
struct slash_ioctl_p2p_range {
    __u32 size;
    __u32 flags;
    __u64 hbm_addr;
    __u64 length;
    __u32 ingress;
    __u32 reserved;
};
#define SLASH_IOCTL_P2P_RANGE_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_ioctl_p2p_range, reserved)
#define SLASH_CTLDEV_IOCTL_GET_P2P_RANGE_FD \
    _IOWR('v', 0x33, struct slash_ioctl_p2p_range)

/**
 * @brief Query PF3 P2P window readiness, geometry, and active mapping counts.
 *
 * \@ingress_mask has bit i set iff ingress window i is bound and live
 * (bit 0 = BAR2/NoC0, bit 1 = BAR4/NoC1).  A value of 0 indicates PF3 P2P
 * is currently unavailable on this card.
 */
struct slash_ioctl_p2p_info {
    __u32 size;
    __u32 ingress_mask;
    __u64 hbm_base;
    __u64 hbm_size;
    __u64 bank_size;
    __u64 bar_len[SLASH_P2P_MAX_INGRESS];
    __u32 active_exports[SLASH_P2P_MAX_INGRESS];
    __u32 active_mmaps[SLASH_P2P_MAX_INGRESS];
};
#define SLASH_IOCTL_P2P_INFO_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_ioctl_p2p_info, size)
#define SLASH_CTLDEV_IOCTL_GET_P2P_INFO \
    _IOWR('v', 0x34, struct slash_ioctl_p2p_info)

/* ─────────────────────────────────────────────────────────────────────
 * Ultra-Low-Latency Bidirectional P2P Mailbox & Slave Bridge
 * ───────────────────────────────────────────────────────────────────── */

/** FPGA AXI base address of the 128 MiB PL_FAST window on PF3 BAR4. */
#define SLASH_P2P_PL_FAST_AXI_BASE    0x20300000000ULL
/** Total byte size of the PF3 BAR4 PL_FAST window (128 MiB). */
#define SLASH_P2P_PL_FAST_WINDOW_SIZE 0x08000000ULL
/** Size of the p2p_mbox True Dual-Port URAM buffer (256 KiB). */
#define SLASH_P2P_MBOX_URAM_BYTES     0x00040000ULL
/** Byte offset of the 64B Doorbell write window within p2p_mbox. */
#define SLASH_P2P_MBOX_DB_OFFSET      0x00040000ULL
/** Byte offset of the 64B Read-Only Diagnostics window within p2p_mbox. */
#define SLASH_P2P_MBOX_STAT_OFFSET    0x00040040ULL
/** Page-aligned mmap span covering 256 KiB URAM + 4 KiB Doorbell/Diag page. */
#define SLASH_P2P_MBOX_MAP_BYTES      0x00041000ULL
/** Magic version value ("SLASH_M1") at SLASH_P2P_MBOX_STAT_OFFSET + 0x00. */
#define SLASH_P2P_MBOX_MAGIC_V1       0x534C4153485F4D31ULL

/* Doorbell flag bits (slash_p2p_doorbell::flags) */
#define SLASH_P2P_DB_FLAG_EMIT_HEADER        (1ULL << 0)
#define SLASH_P2P_DB_FLAG_WRITE_CONSUMED_SEQ (1ULL << 1)
#define SLASH_P2P_DB_FLAG_LOOPBACK_BYPASS    (1ULL << 2)
#define SLASH_P2P_DB_FLAG_CLEAR_ERR          (1ULL << 3)

/* Error status codes written by p2p_mbox to err_flag_offset */
#define SLASH_P2P_ERR_BAD_PARAM 0xDEADBEEF00000001ULL
#define SLASH_P2P_ERR_OVERFLOW  0xDEADBEEF00000002ULL

/* Standard 4 MiB Host DMA Ring tail flag offsets */
#define SLASH_P2P_RING_DEFAULT_BYTES     0x00400000ULL
#define SLASH_P2P_RING_DATA_CAPACITY     0x003FF000ULL
#define SLASH_P2P_RING_CONSUMED_SEQ_OFF  0x003FF000ULL
#define SLASH_P2P_RING_COMPLETED_SEQ_OFF 0x003FF040ULL
#define SLASH_P2P_RING_ERR_STATUS_OFF    0x003FF080ULL

/**
 * @brief 64-byte hardware Doorbell descriptor written to p2p_mbox + 0x40000.
 *
 * Writing the MSB of @seq_id (+0x3F, >0) atomically enqueues the command into
 * the 16-deep hardware command FIFO.
 */
struct slash_p2p_doorbell {
    __u32 slot_byte_offset; /**< [0x00] 64B-aligned offset inside 256 KiB URAM. */
    __u32 tx_bytes;         /**< [0x04] 64B-multiple bytes to stream out axis_out. */
    __u32 rx_bytes;         /**< [0x08] 64B-multiple bytes to write back from axis_in. */
    __u32 item_count;       /**< [0x0C] User-defined item/frame count for this batch. */
    __u64 dst_byte_offset;  /**< [0x10] 64B-aligned Slave Bridge destination offset. */
    __u64 flag_byte_offset; /**< [0x18] 8B-aligned Slave Bridge completed_seq offset. */
    __u64 flags;            /**< [0x20] SLASH_P2P_DB_FLAG_* bitmask. */
    __u64 consumed_offset;  /**< [0x28] 8B-aligned consumed_seq offset (when bit1=1). */
    __u64 err_flag_offset;  /**< [0x30] 8B-aligned error flag offset. */
    __u64 seq_id;           /**< [0x38] Monotonic sequence ID (>0); write triggers enqueue. */
} __attribute__((aligned(64)));

/**
 * @brief 64-byte read-only telemetry snapshot at p2p_mbox + 0x40040.
 */
struct slash_p2p_mbox_status {
    __u64 magic_version;      /**< [0x00] 0x534C4153485F4D31 ("SLASH_M1"). */
    __u64 last_enqueued_seq;  /**< [0x08] Last accepted Doorbell seq_id. */
    __u64 last_consumed_seq;  /**< [0x10] Last seq_id drained from URAM Port B. */
    __u64 last_completed_seq; /**< [0x18] Last seq_id whose data + flag BRESPs completed. */
    __u32 err_param_cnt;      /**< [0x20] Rejected out-of-bounds/unaligned Doorbell count. */
    __u32 err_overflow_cnt;   /**< [0x24] Rejected cmd_fifo overflow count. */
    __u16 last_bresp_err_cnt; /**< [0x28] Non-OKAY M_AXI_HOST BRESP count. */
    __u16 pending_bresp_cnt;  /**< [0x2A] In-flight M_AXI_HOST writes awaiting BRESP. */
    __u8  mm2s_cmd_cnt;       /**< [0x2C] Queued MM2S commands (0..16). */
    __u8  s2mm_cmd_cnt;       /**< [0x2D] Queued S2MM commands (0..16). */
    __u16 engine_busy_flags;  /**< [0x2E] bit0 = mm2s_busy, bit1 = s2mm_busy. */
    __u64 last_e2e_cycles;    /**< [0x30] Cycles from Doorbell enqueue to flag BRESP. */
    __u64 free_run_cycles;    /**< [0x38] Free-running PL clock cycle counter. */
} __attribute__((aligned(64)));

/**
 * @brief Allocate a physically contiguous, DMA-mapped Host Ring buffer on PF2.
 *
 * Returns a mappable file descriptor whose VMA is backed by ordinary split
 * kernel pages via vm_map_pages_zero() (no VM_IO / VM_PFNMAP), allowing direct
 * GPU registration via hipHostRegister() or cudaHostRegister(..., Mapped).
 */
struct slash_ioctl_host_ring {
    __u32 size;     /**< Struct size for ABI versioning. */
    __u32 flags;    /**< [in] File descriptor flags (only O_CLOEXEC accepted). */
    __u64 length;   /**< [in/out] Requested/allocated byte length (0 -> 4 MiB default). */
    __u64 dma_addr; /**< [out] Contiguous PCIe/IOMMU DMA address mapped on PF2. */
};
#define SLASH_IOCTL_HOST_RING_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_ioctl_host_ring, length)
#define SLASH_IOCTL_HOST_RING_RESPONSE_SIZE \
    SLASH_OFFSETOFEND(struct slash_ioctl_host_ring, dma_addr)
#define SLASH_CTLDEV_IOCTL_ALLOC_HOST_RING \
    _IOWR('v', 0x35, struct slash_ioctl_host_ring)

/** Target types for SLASH_CTLDEV_IOCTL_BIND_SLAVE_BRIDGE. */
#define SLASH_SLAVE_BRIDGE_TARGET_HOST_RING 0U
#define SLASH_SLAVE_BRIDGE_TARGET_EXTERNAL  1U

/**
 * @brief Program a CPM5 Slave Bridge BDF Table entry via privileged PF2 BAR4 CSRs.
 *
 * Requires CAP_SYS_RAWIO.
 *   - When @target_type == SLASH_SLAVE_BRIDGE_TARGET_HOST_RING:
 *     @target_fd must be a ring fd from SLASH_CTLDEV_IOCTL_ALLOC_HOST_RING;
 *     the kernel extracts its DMA address and length, retains a reference to
 *     keep the IOMMU mapping alive while bound, programs BDF Table @entry_index,
 *     and writes the resolved @bus_addr and @window_bytes back to userspace.
 *   - When @target_type == SLASH_SLAVE_BRIDGE_TARGET_EXTERNAL:
 *     Programs @bus_addr and @window_bytes directly (or unbinds @entry_index
 *     when @window_bytes == 0); @target_fd is reserved (-1 when unused, or an
 *     imported peer dma-buf fd in future extensions).
 */
struct slash_ioctl_bind_slave_bridge {
    __u32 size;         /**< Struct size for ABI versioning. */
    __u32 target_type;  /**< [in] SLASH_SLAVE_BRIDGE_TARGET_* selector. */
    __s32 target_fd;    /**< [in] Host ring fd or external dma-buf fd (-1 if none). */
    __u32 entry_index;  /**< [in] BDF Table entry index (0..7; 0 -> 0x80_0000_0000). */
    __u64 bus_addr;     /**< [in/out] Target PCIe bus/DMA address (4 KiB aligned). */
    __u64 window_bytes; /**< [in/out] Window size in bytes (4 KiB multiple, 0 to unbind). */
};
#define SLASH_IOCTL_BIND_SLAVE_BRIDGE_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_ioctl_bind_slave_bridge, window_bytes)
#define SLASH_CTLDEV_IOCTL_BIND_SLAVE_BRIDGE \
    _IOWR('v', 0x36, struct slash_ioctl_bind_slave_bridge)


/* ─────────────────────────────────────────────────────────────────────
 * QDMA ioctls — DMA queue management
 * ───────────────────────────────────────────────────────────────────── */

/**
 * @brief Query QDMA subsystem capabilities.
 *
 * \@caps is reserved for future use; the kernel currently sets it to 0.
 *
 * \@bdf returns the PCI BDF string of the QDMA physical function (PF 1),
 * NUL-terminated, e.g. "0000:61:00.1".  It lets userspace discover the device's
 * PCI identity without reading /sys/ (needed by the emulation daemon, which
 * exposes no sysfs, and convenient for real-driver device pairing).
 */
struct slash_qdma_info {
    __u32 size;          /**< Struct size for ABI versioning. */

    /* Kernel to userspace */
    __u32 qsets_max;     /**< [out] Maximum number of queue sets the hardware supports. */
    __u32 msix_qvecs;    /**< [out] Number of MSI-X vectors available for queues. */
    __u32 vf_max;        /**< [out] Maximum number of virtual functions. */
    __u32 caps;          /**< [out] Capability bitmask. */
    char bdf[SLASH_PCI_BDF_LEN]; /**< [out] Full PF1 PCI BDF string, NUL-terminated. */
};
#define SLASH_QDMA_INFO_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_qdma_info, size)

/**
 * @brief AXI-MM / NoC channel selection for a queue pair.
 *
 * Selects which CPM5 AXI-MM channel a queue pair uses.  libqdma mirrors the
 * channel into the SW-context host_id, which selects the programmed Host
 * Profile and hence the NoC channel.
 */
enum slash_qdma_mm_channel {
    SLASH_QDMA_MM_CHANNEL_AUTO = 0, /**< Stripe across channels by (qid & 1). */
    SLASH_QDMA_MM_CHANNEL_0    = 1, /**< Pin to AXI-MM/NoC channel 0. */
    SLASH_QDMA_MM_CHANNEL_1    = 2, /**< Pin to AXI-MM/NoC channel 1. */
};

/**
 * @brief Add (allocate) a new QDMA queue pair.
 *
 * \@mode must be one of:
 *   - QDMA_Q_MODE_MM (0) — AXI Memory Mapped mode.
 *   - QDMA_Q_MODE_ST (1) — AXI Streaming mode.
 *
 * \@dir_mask selects which directions to enable:
 *   - bit 0 (0x1) — H2C  (Host-to-Card).
 *   - bit 1 (0x2) — C2H  (Card-to-Host).
 *   - bit 2 (0x4) — CMPT (Completion queue).
 *
 * The ring size fields are hardware CSR table indices (valid range
 * 0–15), not byte or descriptor counts.  Each index selects a
 * pre-configured descriptor-ring depth from the global CSR ring-size
 * table (e.g. index 0 → 2049 descriptors, index 15 → 16385).
 *
 * \@aperture_size controls libqdma keyhole mode for memory-mapped queues:
 * 0 keeps endpoint addressing linear; a non-zero power-of-two value wraps
 * endpoint addresses within that byte aperture.  Ordinary DDR/HBM queues
 * should leave this 0.
 */
struct slash_qdma_qpair_add {
    __u32 size;          /**< Struct size for ABI versioning. */

    /* Userspace to kernel */
    __u32 mode;          /**< [in]  Queue operating mode. */
    __u32 dir_mask;      /**< [in]  Direction bitmask — which directions to enable. */
    __u32 mm_channel;    /**< [in]  AXI-MM/NoC channel selection (enum slash_qdma_mm_channel). */

    __u32 h2c_ring_sz;   /**< [in]  Host-to-card descriptor ring size. */
    __u32 c2h_ring_sz;   /**< [in]  Card-to-host descriptor ring size. */
    __u32 cmpt_ring_sz;  /**< [in]  Completion ring size. */

    /* Kernel to userspace */
    __u32 qid;           /**< [out] Kernel-assigned queue pair ID. */

    /* Userspace to kernel; appended for ABI compatibility. */
    __u32 aperture_size; /**< [in]  0 = linear MM addressing, non-zero = keyhole aperture. */
};
#define SLASH_QDMA_QPAIR_ADD_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_qdma_qpair_add, cmpt_ring_sz)

/**
 * Queue pair lifecycle operations, used in slash_qdma_qpair_op::op.
 *
 * The expected lifecycle of a queue pair is:
 *   ADD → START → (I/O) → STOP → DEL
 */
enum {
    SLASH_QDMA_QUEUE_OP_START,  /**< Start (activate) the queue pair. */
    SLASH_QDMA_QUEUE_OP_STOP,   /**< Stop (quiesce) the queue pair. */
    SLASH_QDMA_QUEUE_OP_DEL,    /**< Delete (free) the queue pair. */
};

/**
 * @brief Perform a lifecycle operation on a queue pair.
 */
struct slash_qdma_qpair_op {
    __u32 size; /**< Struct size for ABI versioning. */

    /* Userspace to kernel */
    __u32 qid;  /**< [in] Queue pair ID (as returned by slash_qdma_qpair_add). */
    __u32 op;   /**< [in] One of the SLASH_QDMA_QUEUE_OP_* constants. */
};
#define SLASH_QDMA_QPAIR_OP_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_qdma_qpair_op, op)

/**
 * @brief Maximum number of queue pairs a single transfer fd may own.
 *
 * A transfer fd is a collection of up to this many queue pairs (the intended
 * use is one per AXI-MM/NoC channel).  A single transfer ioctl issued on the
 * fd may fan a buffer transfer across all of them, running up to this many
 * hardware DMAs in parallel.  Each bound qpair keeps whatever settings it was
 * given at SLASH_QDMA_IOCTL_QPAIR_ADD time (mm_channel, ring sizes, etc.), so
 * the two channels can be configured independently.
 */
#define SLASH_QDMA_FD_MAX_QPAIRS 2u

/**
 * @brief Obtain a file descriptor for queue I/O.
 *
 * The returned fd is a collection of one or two queue pairs.  It can be used
 * for registered-buffer ioctls to transfer data through those queue pairs.
 *
 * The fd is returned as the ioctl return value (same convention as the BAR fd
 * ioctl).  Data movement is issued via SLASH_QDMA_QPAIR_IOCTL_TRANSFER, whose
 * sub-transfers select a bound queue pair by index and a direction (which must
 * have been enabled in \@dir_mask when that queue pair was added).
 *
 * Set \@qpair_count to the number of queue pairs to bind and list their IDs in
 * \@qpair_ids; the array index becomes the qpair_index used by
 * struct slash_qdma_subxfer.  For backward compatibility \@qpair_count == 0
 * binds the single queue pair named by \@qid.
 */
struct slash_qdma_qpair_fd_request {
    __u32 size;  /**< Struct size for ABI versioning. */

    /* Userspace to kernel */
    __u32 qid;   /**< [in] Legacy single queue pair ID; used only when
                  *        @qpair_count == 0. */
    __u32 flags; /**< [in] File descriptor flags.  Only O_CLOEXEC is honoured. */
    __u32 qpair_count; /**< [in] Number of valid entries in @qpair_ids
                        *        (1..SLASH_QDMA_FD_MAX_QPAIRS); 0 = use @qid. */
    __u32 qpair_ids[SLASH_QDMA_FD_MAX_QPAIRS]; /**< [in] Queue pair IDs bound to
                        *  this fd; the array index is the qpair_index. */
};
#define SLASH_QDMA_QPAIR_FD_REQUEST_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_qdma_qpair_fd_request, flags)

/**
 * @brief Transfer direction for a registered-buffer DMA transfer.
 */
enum slash_qdma_transfer_dir {
    SLASH_QDMA_XFER_H2C = 1, /**< Host-to-Card (write to device). */
    SLASH_QDMA_XFER_C2H = 2, /**< Card-to-Host (read from device). */
};

/**
 * @brief Advisory transfer topology for a registered QDMA buffer.
 *
 * The kernel returns this hint when a buffer is registered so userspace can
 * choose a suitable transfer strategy without hard-coding hardware-specific
 * scheduling policy.  The hint is advisory: transfers are still valid with any
 * queue pair whose direction and ownership checks pass.
 */
enum slash_qdma_transfer_hint {
    SLASH_QDMA_TRANSFER_HINT_SINGLE_QPAIR = 1, /**< Prefer a single qpair (all traffic on one channel). */
    SLASH_QDMA_TRANSFER_HINT_V80          = 2, /**< Apply the V80 placement-aware channel policy. */
};

/**
 * @brief Create a kernel-owned DMA buffer and return a mappable fd.
 *
 * The kernel allocates @length bytes of host memory as a set of 4 KiB base
 * pages (not physically contiguous), builds the transfer scatter-gather list,
 * and DMA-maps every page once.  All of this expensive setup happens here, at
 * creation time, so the steady-state transfer path only slices the prebuilt
 * SGL, syncs the relevant pages, and submits.
 *
 * The new buffer is returned as an fd (via the ioctl return value, same
 * convention as the BAR/queue-pair fd ioctls).  Userspace maps it with
 * mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, buf_fd, 0) to obtain
 * a CPU pointer, and passes @buf_fd in struct slash_qdma_subxfer to move data.
 * The pages stay alive as long as either the fd or any mapping exists, and the
 * DMA mapping is torn down once both are gone and no transfer is in flight.
 *
 * The buffer is bound to the QDMA device of the fd it is created on (control
 * fd or queue-pair fd); transfers must use a queue-pair fd of the same device.
 *
 * \@length must be a non-zero multiple of the host page size.  The kernel
 * returns the page @granule (bytes per descriptor) and a @transfer_hint;
 * current SLASH hardware returns SLASH_QDMA_TRANSFER_HINT_V80.
 */
struct slash_qdma_buf_create {
    __u32 size;          /**< Struct size for ABI versioning. */

    /* Userspace to kernel */
    __u32 flags;         /**< [in]  File descriptor flags.  Only O_CLOEXEC is honoured. */
    __u64 length;        /**< [in]  Buffer length in bytes (page multiple). */

    /* Kernel to userspace */
    __u32 granule;       /**< [out] Bytes per SGL descriptor (host page size). */
    __u32 transfer_hint; /**< [out] enum slash_qdma_transfer_hint. */
};
#define SLASH_QDMA_BUF_CREATE_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_qdma_buf_create, length)

/**
 * @brief One per-queue-pair sub-transfer within a transfer batch.
 *
 * Moves \@length bytes between the kernel buffer named by \@buf_fd at
 * \@buf_offset and the device endpoint address \@dev_addr, on the queue pair
 * selected by \@qpair_index (an index into the fd's bound qpairs).
 * \@buf_offset must be aligned to the buffer's 4 KiB page granule.  \@length
 * is an exact, non-zero byte count that may end within the final page, and
 * \@buf_offset + \@length must not exceed the buffer length.  \@direction must
 * be one of enum slash_qdma_transfer_dir and must be enabled on the selected
 * queue pair.
 */
struct slash_qdma_subxfer {
    __u32 qpair_index; /**< [in] Index into the fd's bound qpairs. */
    __u32 direction;   /**< [in] enum slash_qdma_transfer_dir (H2C or C2H). */
    __s32 buf_fd;      /**< [in] Kernel buffer fd from SLASH_QDMA_IOCTL_BUF_CREATE. */
    __u32 pad0;        /**< Padding for natural alignment. */
    __u64 buf_offset;  /**< [in] Byte offset within the buffer. */
    __u64 dev_addr;    /**< [in] Device-side (endpoint) address. */
    __u64 length;      /**< [in] Number of bytes to transfer. */
};

/**
 * @brief Perform one or more buffer DMA sub-transfers in one call.
 *
 * Issued on a queue-pair I/O fd (from SLASH_QDMA_IOCTL_QPAIR_GET_FD).  The
 * kernel submits all \@count sub-transfers and waits for completion, running
 * those that target distinct queue pairs concurrently (so a single syscall can
 * drive both NoC channels in parallel).  The total number of bytes transferred
 * across all sub-transfers is returned as the ioctl return value.
 */
struct slash_qdma_transfer {
    __u32 size;        /**< Struct size for ABI versioning. */
    __u32 count;       /**< [in] Number of sub-transfers (1..SLASH_QDMA_FD_MAX_QPAIRS). */
    struct slash_qdma_subxfer xfers[SLASH_QDMA_FD_MAX_QPAIRS]; /**< [in] Sub-transfers. */
};
#define SLASH_QDMA_TRANSFER_MIN_SIZE \
    SLASH_OFFSETOFEND(struct slash_qdma_transfer, count)

/**
 * Encoded size of the original slash_qdma_info ABI.
 *
 * The ioctl number must retain this size as fields are appended; the leading
 * size member carries the caller's actual structure size.
 */
#define SLASH_QDMA_INFO_IOCTL_SIZE (5U * sizeof(__u32))

/** Query QDMA subsystem capabilities without changing the original ioctl number. */
#define SLASH_QDMA_IOCTL_INFO \
    _IOC(_IOC_READ | _IOC_WRITE, 'v', 0x50, SLASH_QDMA_INFO_IOCTL_SIZE)

/** Allocate a new queue pair; returns assigned qid. */
#define SLASH_QDMA_IOCTL_QPAIR_ADD     _IOWR('v', 0x51, struct slash_qdma_qpair_add)

/** Start, stop, or delete an existing queue pair. */
#define SLASH_QDMA_IOCTL_Q_OP          _IOWR('v', 0x52, struct slash_qdma_qpair_op)

/** Obtain an I/O file descriptor for a queue pair. */
#define SLASH_QDMA_IOCTL_QPAIR_GET_FD  _IOWR('v', 0x53, struct slash_qdma_qpair_fd_request)

/**
 * Create a kernel-owned DMA buffer (allocate pages + build SGL + DMA-map once);
 * returns a mappable buffer fd as the ioctl return value.  May be issued on the
 * control device or a queue-pair I/O fd.
 */
#define SLASH_QDMA_IOCTL_BUF_CREATE    _IOWR('v', 0x54, struct slash_qdma_buf_create)

/* 'v' 0x55 is reserved (previously SLASH_QDMA_IOCTL_BUF_UNREGISTER, removed:
 * kernel buffers are released by closing their fd). */

/**
 * Perform a buffer DMA transfer.  Issued on a queue-pair I/O fd (not the
 * control device); returns the number of bytes transferred.
 */
#define SLASH_QDMA_QPAIR_IOCTL_TRANSFER _IOWR('v', 0x56, struct slash_qdma_transfer)

/**
 * io_uring command opcode (SQE cmd_op) for an asynchronous buffer transfer
 * batch, issued on a queue-pair I/O fd via IORING_OP_URING_CMD.  The SQE inline
 * command carries a single __u64: the userspace pointer to a struct
 * slash_qdma_transfer.  The completion CQE res holds the total bytes
 * transferred (>= 0) or a negative errno.  This path is optional and only
 * available on kernels with io_uring uring_cmd support.
 */
#define SLASH_QDMA_URING_CMD_TRANSFER 0x56u

#endif
