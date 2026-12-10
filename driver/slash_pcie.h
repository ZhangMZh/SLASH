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
 * @file slash_pcie.h
 *
 * PCI driver registration interface for the SLASH control function (PF2).
 *
 * The PCI driver handles probe/remove callbacks for each V80 SLASH
 * control function discovered on the bus.  It is registered during
 * module init and unregistered during module exit.
 */

#ifndef SLASH_PCIE_H
#define SLASH_PCIE_H

#include <linux/atomic.h>
#include <linux/init.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include <linux/pci.h>

struct dma_buf;
struct slash_ioctl_p2p_info;

enum slash_p2p_aperture {
    SLASH_P2P_APERTURE_HBM = 0,
    SLASH_P2P_APERTURE_PL_FAST = 1,
};

/**
 * struct slash_p2p_region - State for one PF3 P2P BAR window (HBM or PL_FAST).
 *
 * The PF3 PCI binding and each exported range dma-buf own a kref.
 * A reference preserves this software object, not hardware across
 * reset/unbind.
 */
struct slash_p2p_region {
    struct kref ref;
    struct mutex lock;
    struct pci_dev *pdev;
    unsigned int bar;
    enum slash_p2p_aperture aperture;
    resource_size_t start;
    resource_size_t len;
    bool prefetchable;
    bool dead;
    atomic_t active_exports;
    atomic_t active_mmaps;
};

void slash_p2p_region_put(struct slash_p2p_region *region);
struct dma_buf *slash_pcie_export_p2p(struct pci_dev *pf2,
                                      u64 hbm_addr, u64 length, u32 ingress);
void slash_pcie_get_p2p_info(struct pci_dev *pf2,
                             struct slash_ioctl_p2p_info *info);

/**
 * slash_pcie_init() - Register the SLASH PCI driver with the kernel.
 *
 * Called from module init.  Triggers probe callbacks for any SLASH
 * devices already present on the bus.
 *
 * Return: 0 on success, negative errno on failure.
 */
int __init slash_pcie_init(void);

/**
 * slash_pcie_exit() - Unregister the SLASH PCI driver.
 *
 * Called from module exit.  Triggers remove callbacks for all
 * currently bound devices.
 */
void __exit slash_pcie_exit(void);

#endif /* SLASH_PCIE_H */
