/**
 * Copyright (C) 2025-2026 Advanced Micro Devices, Inc. All rights reserved.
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
 * @file slash_config.h
 *
 * Build-time constants for the SLASH kernel module.
 *
 * Defines PCI identity, physical-function assignments, character-device
 * naming conventions, and the kernel log prefix used throughout the
 * driver.
 *
 * The SLASH design exposes two PCI physical functions per card:
 *
 *   - **PF1** (device 0x50C1) — QDMA function.  Hosts the Xilinx QDMA
 *     IP used for high-throughput DMA transfers between host memory and
 *     the FPGA fabric.
 *
 *   - **PF2** (device 0x50C2) — Control function.  Exposes PCI BARs
 *     that the host can mmap for register-level MMIO access to the
 *     FPGA design.
 *
 * Both functions share vendor ID 0x10EE (AMD/Xilinx).
 *
 * For backward compatibility the driver also binds the legacy device IDs
 * used by pre-compute-platform designs (PF1 0x50B5, PF2 0x50B6) and the
 * AVED/V80P QDMA function (0x50BD).  New designs should use 0x50C1/0x50C2.
 */

#ifndef SLASH_CONFIG_H
#define SLASH_CONFIG_H

/* --- PCI identity for the control function (PF2) --- */

/** AMD/Xilinx PCI vendor ID. */
#define SLASH_PCIE_VENDOR_ID 0x10EE
/** PCI device ID for the V80 SLASH control function. */
#define SLASH_PCIE_DEVICE_ID 0x50C2
/** Legacy PCI device ID for the control function (pre-compute-platform designs). */
#define SLASH_PCIE_DEVICE_ID_LEGACY 0x50B6
/** Physical function number for the control/BAR-access interface. */
#define SLASH_PCIE_PF 2

/* --- PCI identity for the P2P HBM target function (PF3) --- */

/** PCI device ID for PF3 (compute shell inbound HBM aperture). */
#define SLASH_P2P_DEVICE_ID 0x50C3
/** Physical function number for the P2P target function. */
#define SLASH_P2P_PF 3
/** Primary P2P BAR (steered to CPM_PCIE_NOC_0). */
#define SLASH_P2P_BAR 2
/** Secondary P2P BAR (steered to CPM_PCIE_NOC_1). */
#define SLASH_P2P_BAR_SECONDARY 4
/** Number of supported PF3 P2P ingress windows. */
#define SLASH_P2P_INGRESS_COUNT 2
/** Device AXI base address of the 32 GiB HBM aperture. */
#define SLASH_P2P_HBM_BASE 0x4000000000ULL
/** Total HBM aperture size exposed per PF3 P2P BAR (32 GiB). */
#define SLASH_P2P_HBM_SIZE 0x800000000ULL
/** Single HBM pseudo-channel bank size (1 GiB). */
#define SLASH_P2P_BANK_SIZE 0x40000000ULL
/** Device AXI base address of the 128 MiB PL_FAST aperture on PF3 BAR4. */
#define SLASH_P2P_PL_FAST_BASE 0x20300000000ULL
/** Total PL_FAST aperture size exposed on PF3 BAR4 (128 MiB). */
#define SLASH_P2P_PL_FAST_SIZE 0x08000000ULL

/* --- PF2 BAR4 privilege isolation & CPM5 Slave Bridge BDF Table --- */

/** Maximum PF2 BAR4 length exported to userspace dma-bufs (1 MiB: clk_wizard + build_id). */
#define SLASH_PF2_BAR4_USER_MAX_LEN 0x00100000ULL
/** Minimum physical PF2 BAR4 length when CPM5_DMA0_CSR is remapped at +0x0100_0000 (32 MiB). */
#define SLASH_PF2_BAR4_CPM5_CSR_MIN_LEN 0x02000000ULL
/**
 * Offset of CPM5_DMA0_ATTR (0xFCE1_0000) within PF2 BAR4 (0x0100_0000 + 0x00E1_0000),
 * and registers controlling AXI-to-PCIe Slave Bridge Region 2 (0x80_0000_0000, 4 GiB, 8 windows).
 */
#define SLASH_CPM5_DMA0_ATTR_BAR4_OFF           0x01E10000ULL
#define SLASH_CPM5_DMA0_ATTR_MAP_LEN            0x00002000ULL
#define SLASH_CPM5_DMA0_ATTR_WPROTP_OFF         0x0004U
#define SLASH_CPM5_AXIBAR2PCIE_NEW0_LO_OFF      0x1734U
#define SLASH_CPM5_AXIBAR2PCIE_NEW0_HI_OFF      0x1738U
#define SLASH_CPM5_AXIBAR2PCIE_NEW0_FIELDS_OFF  0x173CU
#define SLASH_CPM5_AXIBAR2PCIE_NEW2_FIELDS_OFF  0x1754U
#define SLASH_CPM5_AXIBAR2PCIE_NEW0_BASE_LO     0x00000000U
#define SLASH_CPM5_AXIBAR2PCIE_NEW0_BASE_HI     0x00000080U
/**
 * bar_size=13 (32 MiB = 4 KiB << 13), num_win=3 (8 windows x 4 MiB),
 * start_entry=0, bar_en=1.  Each window must be 4 MiB (matching the 4 MiB
 * Host DMA Ring natural IOVA alignment) because CPM5 Slave Bridge substitutes
 * the lower log2(region_size / num_windows) bits of bus_addr rather than adding.
 */
#define SLASH_CPM5_AXIBAR2PCIE_NEW0_FIELDS_32M_8W 0x000001A7U
/**
 * Offset of CPM5 Slave Bridge BDF Table Entry 0 within PF2 BAR4 (0x0100_0000 + 0x00E2_2420).
 * Note: CPM5_DMA0_CSR is fixed at 0xFCE2_0000 (bdf_lookup_entry_addr_lo0 at +0x2420);
 * 0xFCE2_8000 (attr_dma_eqdma_dec = 0x023FCE28) is EQDMA_CSR, NOT Bridge CSR.
 */
#define SLASH_CPM5_BDF_TABLE_BAR4_OFF 0x01E22420ULL
/** Byte stride per CPM5 Slave Bridge BDF Table entry. */
#define SLASH_CPM5_BDF_TABLE_STRIDE 0x20ULL
/** Number of supported CPM5 Slave Bridge BDF Table entries. */
#define SLASH_CPM5_BDF_MAX_ENTRIES 8U
/** Default and maximum contiguous Host DMA Ring allocation size (4 MiB, order 10). */
#define SLASH_HOST_RING_DEFAULT_BYTES (4ULL << 20)
#define SLASH_HOST_RING_MAX_BYTES     (4ULL << 20)

/* --- PCI identity for the QDMA function (PF1) --- */

/** AMD/Xilinx PCI vendor ID (same as control function). */
#define SLASH_QDMA_PCI_VENDOR_ID 0x10EE
/** PCI device ID for the V80 SLASH QDMA function. */
#define SLASH_QDMA_PCI_DEVICE_ID 0x50C1
/** Legacy PCI device ID for the QDMA function (pre-compute-platform designs). */
#define SLASH_QDMA_PCI_DEVICE_ID_LEGACY 0x50B5
/** PCI device ID for the V80P/AVED QDMA function. */
#define SLASH_AVED_QDMA_PCI_DEVICE_ID 0x50BD
/** Physical function number for the QDMA DMA engine. */
#define SLASH_QDMA_PF 1

/* --- Driver name and character-device naming --- */

/** Short driver name used in log prefixes and sysfs entries. */
#define SLASH_NAME "slash"
/** PCI driver name for the PF2 control function. */
#define SLASH_PCIE_DRV_NAME SLASH_NAME "_ctl"
/** PCI driver name for the PF1 QDMA function. */
#define SLASH_QDMA_DRV_NAME SLASH_NAME "_qdma"

/** Maximum number of distinct board BDFs tracked until module unload. */
#define SLASH_MAX_CARDS 16
/** Shared character-device range: hotplug plus CTL and QDMA per card. */
#define SLASH_CHRDEV_MINORS (1 + 2 * SLASH_MAX_CARDS)

#define SLASH_HOTPLUG_MINOR 0
#define SLASH_CTLDEV_MINOR(card) (2 * (card) + 1)
#define SLASH_QDMA_MINOR(card) (2 * (card) + 2)
/** Recover the board slot from any non-hotplug CTL or QDMA minor. */
#define SLASH_CARD_FROM_MINOR(minor) (((minor) - 1) / 2)

/**
 * Sysfs name format for control character devices.
 * Uses pci_name() (e.g. "0000:03:00.2") — appears in /sys/class/slash.
 */
#define SLASH_CTLDEV_NAME_FMT "slash_ctl_%s"
/**
 * Node name format for control character devices.
 * Uses the board's stable slot — appears as /dev/slash_ctl0, etc.
 */
#define SLASH_CTLDEV_NODENAME_FMT "slash_ctl%d"

/** Sysfs name format for QDMA control devices (/sys/class/slash). */
#define SLASH_QDMA_CTLDEV_NAME_FMT "slash_qdma_ctl_%s"
/** Stable board-slot node name format for QDMA control devices (/dev/). */
#define SLASH_QDMA_CTLDEV_NODENAME_FMT "slash_qdma_ctl%d"

/*
 * Default /dev node permissions (owner read/write only).
 * For production, prefer a udev rule to set permissions instead of
 * changing these constants.
 */
#define SLASH_CHRDEV_MODE 0600

/*
 * Override the kernel's pr_fmt to prefix every pr_info/pr_err/pr_dbg
 * message with "slash:<function_name>: ".
 */
#undef pr_fmt
#define pr_fmt(fmt) "%s:%s: " fmt, SLASH_NAME, __func__

#endif /* SLASH_CONFIG_H */
