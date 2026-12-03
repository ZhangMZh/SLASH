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
 * @file slash_hotplug.c
 *
 * PCIe hot-plug and reset subsystem for the SLASH kernel module.
 *
 * This file manages the PCIe-level lifecycle of SLASH FPGA devices,
 * providing four operations via /dev/slash_hotplug:
 *
 *   - **RESCAN**     — rescan all PCI root buses to discover new devices.
 *   - **REMOVE**     — remove a specific device from the PCI bus.
 *   - **TOGGLE_SBR** — assert and deassert a Secondary Bus Reset on
 *                      the device's immediate upstream bridge.
 *   - **HOTPLUG**    — atomic remove + rescan cycle on the device's
 *                      immediate parent bus.
 *
 * These operations are essential for FPGA reconfiguration workflows.
 * When a new bitstream is loaded, the FPGA's PCI identity and BAR
 * layout may change, requiring the device to be removed from the bus,
 * reset via SBR, and re-enumerated.
 *
 * A typical reconfiguration flow:
 *   1. REMOVE each PCI function (PF0, PF1, PF2 ...)
 *   2. TOGGLE_SBR to reset the device
 *   3. Wait in userspace for the FPGA to re-initialize
 *   4. RESCAN to discover the new configuration
 *
 * All ioctls that operate on a specific device require an explicit
 * BDF string in the request.
 */

#include "slash_hotplug_driver.h"

#include "slash.h"
#include "slash_chrdev.h"

#include <slash/uapi/slash_hotplug.h>

#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#define SLASH_HOTPLUG_MAX_BRIDGES 16

struct slash_hotplug_bridge_slot {
    int domain;
    unsigned int bus_nr;
};

struct slash_hotplug_device {
    struct cdev cdev;
    struct device *device;
};

static struct slash_hotplug_device slash_hotplug_device;

/*
 * Downstream bus numbers whose endpoints were removed or SBR-reset through
 * /dev/slash_hotplug.  Protected by pci_lock_rescan_remove().
 */
static struct slash_hotplug_bridge_slot slash_hotplug_pending_bridges[SLASH_HOTPLUG_MAX_BRIDGES];
static unsigned int slash_hotplug_pending_bridge_count;

/* Caller must hold pci_lock_rescan_remove(). */
static void slash_hotplug_track_bridge_locked(struct pci_bus *bus)
{
    int domain;
    unsigned int bus_nr;
    unsigned int i;

    if (!bus || !bus->self || bus->self->hdr_type != PCI_HEADER_TYPE_BRIDGE)
        return;

    domain = pci_domain_nr(bus);
    bus_nr = bus->number;

    for (i = 0; i < slash_hotplug_pending_bridge_count; ++i) {
        if (slash_hotplug_pending_bridges[i].domain == domain &&
            slash_hotplug_pending_bridges[i].bus_nr == bus_nr)
            return;
    }

    if (slash_hotplug_pending_bridge_count >= SLASH_HOTPLUG_MAX_BRIDGES) {
        pr_warn("slash_hotplug: pending bridge table full; cannot track %04x:%02x\n",
                domain, bus_nr);
        return;
    }

    slash_hotplug_pending_bridges[slash_hotplug_pending_bridge_count].domain = domain;
    slash_hotplug_pending_bridges[slash_hotplug_pending_bridge_count].bus_nr = bus_nr;
    slash_hotplug_pending_bridge_count++;
    pr_info("slash_hotplug: tracking bridge %s (bus %04x:%02x) for window resize on rescan\n",
            pci_name(bus->self), domain, bus_nr);
}

/*
 * Program a PCIe bridge's prefetchable memory window hardware registers to
 * match bridge->resource[PCI_BRIDGE_PREF_MEM_WINDOW].
 *
 * __pci_bus_assign_resources() only calls pci_setup_bridge() when
 * !pci_is_enabled(bridge).  Active root ports bound to pcieport are already
 * enabled, so after releasing and reassigning the prefetchable memory window
 * we must update the hardware Base/Limit/Upper32 registers before probing
 * newly discovered downstream endpoints.
 */
static void slash_hotplug_program_bridge_pref_mem(struct pci_dev *bridge)
{
    struct resource *res = &bridge->resource[PCI_BRIDGE_PREF_MEM_WINDOW];
    struct pci_bus_region region;
    bool is_64bit = (res->flags & IORESOURCE_MEM_64) != 0;
    u32 l, bu = 0, lu = 0;

    if ((res->flags & (IORESOURCE_MEM | IORESOURCE_PREFETCH)) !=
        (IORESOURCE_MEM | IORESOURCE_PREFETCH))
        return;

    if (res->parent) {
        pcibios_resource_to_bus(bridge->bus, &region, res);
        l = (u32)((region.start >> 16) & 0xfff0U);
        l |= (u32)(region.end & 0xfff00000U);
        if (is_64bit) {
            bu = upper_32_bits(region.start);
            lu = upper_32_bits(region.end);
        }

        /*
         * Disable prefetchable window decoding while updating Base/Limit so
         * no transient partial window is ever active.
         */
        if (is_64bit)
            pci_write_config_dword(bridge, PCI_PREF_LIMIT_UPPER32, 0);
        pci_write_config_dword(bridge, PCI_PREF_MEMORY_BASE, 0x0000fff0U);

        if (is_64bit && lu) {
            pci_write_config_dword(bridge, PCI_PREF_BASE_UPPER32, bu);
            pci_write_config_dword(bridge, PCI_PREF_MEMORY_BASE, l);
            pci_write_config_dword(bridge, PCI_PREF_LIMIT_UPPER32, lu);
        } else {
            if (is_64bit) {
                pci_write_config_dword(bridge, PCI_PREF_BASE_UPPER32, 0);
                pci_write_config_dword(bridge, PCI_PREF_LIMIT_UPPER32, 0);
            }
            pci_write_config_dword(bridge, PCI_PREF_MEMORY_BASE, l);
        }

        pr_info("slash_hotplug: rescan: programmed bridge %s pref mem window %pR (bus 0x%llx-0x%llx)\n",
                pci_name(bridge), res,
                (unsigned long long)region.start,
                (unsigned long long)region.end);
    } else {
        if (is_64bit) {
            pci_write_config_dword(bridge, PCI_PREF_LIMIT_UPPER32, 0);
            pci_write_config_dword(bridge, PCI_PREF_BASE_UPPER32, 0);
        }
        pci_write_config_dword(bridge, PCI_PREF_MEMORY_BASE, 0x0000fff0U);
        pr_info("slash_hotplug: rescan: bridge %s pref mem window left disabled (no downstream pref mem)\n",
                pci_name(bridge));
    }
}

/**
 * slash_hotplug_copy_request() - Copy and sanitize a hotplug request from userspace.
 * @arg: Userspace pointer to the request struct.
 * @req: Kernel-side buffer to populate.
 *
 * NUL-terminates and trims whitespace from the BDF string.
 *
 * Return: 0 on success, -EFAULT or -EINVAL on failure.
 */
static int slash_hotplug_copy_request(unsigned long arg, struct slash_hotplug_device_request *req)
{
    pr_debug("slash_hotplug: copy_request: copying %zu bytes from userspace\n", sizeof(*req));

    if (copy_from_user(req, (void __user *)arg, sizeof(*req))) {
        pr_err("slash_hotplug: copy_request: copy_from_user failed\n");
        return -EFAULT;
    }

    pr_debug("slash_hotplug: copy_request: size=%u bdf='%.*s'\n",
             req->size, (int)(SLASH_HOTPLUG_BDF_LEN - 1), req->bdf);

    if (req->size < sizeof(*req)) {
        pr_err("slash_hotplug: request size %u too small (expected %zu)\n",
               req->size, sizeof(*req));
        return -EINVAL;
    }

    /* Defend against unterminated strings from userspace. */
    req->bdf[SLASH_HOTPLUG_BDF_LEN - 1] = '\0';
    strim(req->bdf);

    if (!req->bdf[0]) {
        pr_err("slash_hotplug: empty BDF in request\n");
        return -EINVAL;
    }

    pr_debug("slash_hotplug: copy_request: sanitized BDF='%s'\n", req->bdf);
    return 0;
}

/**
 * slash_hotplug_get_pci_dev() - Look up a PCI device by BDF string.
 * @bdf:      BDF string in "DDDD:BB:SS.F" hex format.
 * @pdev_out: On success, receives a reference-counted pci_dev pointer.
 *            Caller must call pci_dev_put() when done.
 *
 * Return: 0 on success, -EINVAL if the BDF is malformed, -ENODEV if
 *         the device is not present.
 */
static int slash_hotplug_get_pci_dev(const char *bdf, struct pci_dev **pdev_out)
{
    int domain, bus, slot, func;
    struct pci_dev *pdev;

    if (sscanf(bdf, "%x:%x:%x.%x", &domain, &bus, &slot, &func) != 4) {
        pr_err("slash_hotplug: malformed BDF '%s' (expected DDDD:BB:SS.F)\n", bdf);
        return -EINVAL;
    }

    pr_info("slash_hotplug: get_pci_dev: looking up %s (domain=%04x bus=%02x slot=%02x func=%x)\n",
            bdf, domain, bus, slot, func);

    pdev = pci_get_domain_bus_and_slot(domain, bus, PCI_DEVFN(slot, func));
    if (!pdev) {
        pr_err("slash_hotplug: device %s not present in PCI subsystem\n", bdf);
        return -ENODEV;
    }

    pr_info("slash_hotplug: get_pci_dev: found %s\n", pci_name(pdev));
    *pdev_out = pdev;
    return 0;
}

/**
 * slash_hotplug_handle_rescan() - Rescan all PCI root buses.
 *
 * Discovers any new or reconfigured devices on every root bus.  For any
 * SLASH upstream bridge whose subordinate bus is currently empty (after
 * REMOVE / TOGGLE_SBR), releases its 64-bit prefetchable memory window so
 * the kernel can resize it to fit reconfigured BAR layouts (e.g., switching
 * from a 32 GiB single-window shell to a 64 GiB dual-window P2P shell) and
 * programs the bridge's hardware Base/Limit registers before probing drivers.
 *
 * Return: Always 0.
 */
static int slash_hotplug_handle_rescan(void)
{
    struct pci_dev *resized_bridges[SLASH_HOTPLUG_MAX_BRIDGES];
    unsigned int resized_count = 0;
    struct pci_bus *bus;
    int bus_count = 0;
    unsigned int i, keep = 0;

    pr_info("slash_hotplug: rescan: acquiring pci_lock_rescan_remove\n");
    pci_lock_rescan_remove();

    for (i = 0; i < slash_hotplug_pending_bridge_count; ++i) {
        struct pci_bus *sub = pci_find_bus(slash_hotplug_pending_bridges[i].domain,
                                           slash_hotplug_pending_bridges[i].bus_nr);
        struct pci_dev *bridge;
        struct resource *res;

        if (!sub || !sub->self || sub->self->hdr_type != PCI_HEADER_TYPE_BRIDGE)
            continue;

        bridge = sub->self;
        if (!list_empty(&sub->devices) || !list_empty(&sub->children))
            continue;

        res = &bridge->resource[PCI_BRIDGE_PREF_MEM_WINDOW];
        if ((res->flags & (IORESOURCE_MEM | IORESOURCE_PREFETCH)) !=
            (IORESOURCE_MEM | IORESOURCE_PREFETCH))
            continue;
        if (res->child) {
            pr_warn("slash_hotplug: rescan: bridge %s pref mem window still has child resource; skipping resize\n",
                    pci_name(bridge));
            continue;
        }

        if (res->parent) {
            pr_info("slash_hotplug: rescan: releasing pref mem window %pR on empty bridge %s for resize\n",
                    res, pci_name(bridge));
            pci_release_resource(bridge, PCI_BRIDGE_PREF_MEM_WINDOW);
        }

        resized_bridges[resized_count++] = pci_dev_get(bridge);
    }

    if (resized_count > 0) {
        list_for_each_entry(bus, &pci_root_buses, node) {
            pr_info("slash_hotplug: rescan: scanning root bus %04x:%02x (resize path)\n",
                    pci_domain_nr(bus), bus->number);
            pci_scan_child_bus(bus);
            bus_count++;
        }

        list_for_each_entry(bus, &pci_root_buses, node)
            pci_assign_unassigned_bus_resources(bus);

        for (i = 0; i < resized_count; ++i)
            slash_hotplug_program_bridge_pref_mem(resized_bridges[i]);

        list_for_each_entry(bus, &pci_root_buses, node)
            pci_bus_add_devices(bus);
    } else {
        list_for_each_entry(bus, &pci_root_buses, node) {
            pr_info("slash_hotplug: rescan: scanning root bus %04x:%02x\n",
                    pci_domain_nr(bus), bus->number);
            pci_rescan_bus(bus);
            bus_count++;
        }
    }

    /*
     * Retain tracked bridges whose subordinate bus is still empty so a
     * subsequent retry RESCAN still programs the hardware window once the
     * FPGA finishes booting.
     */
    for (i = 0; i < slash_hotplug_pending_bridge_count; ++i) {
        struct pci_bus *sub = pci_find_bus(slash_hotplug_pending_bridges[i].domain,
                                           slash_hotplug_pending_bridges[i].bus_nr);
        if (sub && sub->self && list_empty(&sub->devices) && list_empty(&sub->children))
            slash_hotplug_pending_bridges[keep++] = slash_hotplug_pending_bridges[i];
    }
    slash_hotplug_pending_bridge_count = keep;

    pci_unlock_rescan_remove();

    for (i = 0; i < resized_count; ++i)
        pci_dev_put(resized_bridges[i]);

    pr_info("slash_hotplug: rescan: complete (%d root bus(es) scanned, %u bridge(s) resized)\n",
            bus_count, resized_count);

    return 0;
}

/**
 * slash_hotplug_handle_remove() - Remove a device from the PCI bus.
 * @bdf: BDF string identifying the device to remove.
 *
 * Stops the device, tears down its driver bindings, and removes it
 * from the PCI hierarchy.  The device can be re-discovered later via
 * a bus rescan.
 *
 * Return: 0 on success, negative errno on failure.
 */
static int slash_hotplug_handle_remove(const char *bdf)
{
    struct pci_dev *pdev;
    int ret;

    pr_info("slash_hotplug: remove: starting for BDF %s\n", bdf);

    ret = slash_hotplug_get_pci_dev(bdf, &pdev);
    if (ret) {
        pr_err("slash_hotplug: remove: BDF %s unavailable (%d)\n", bdf, ret);
        return ret;
    }

    if (pdev->bus && pdev->bus->self) {
        u16 bridge_ctrl;
        pci_read_config_word(pdev->bus->self, PCI_BRIDGE_CONTROL, &bridge_ctrl);
        pr_info("slash_hotplug: remove: %s upstream bridge=%s bridge_ctrl=0x%04x before remove\n",
                pci_name(pdev), pci_name(pdev->bus->self), bridge_ctrl);
    }

    pr_info("slash_hotplug: remove: acquiring pci_lock_rescan_remove\n");
    pci_lock_rescan_remove();

    slash_hotplug_track_bridge_locked(pdev->bus);

    pr_info("slash_hotplug: remove: clearing bus master for %s\n", pci_name(pdev));
    pci_clear_master(pdev);

    pr_info("slash_hotplug: remove: calling pci_stop_and_remove_bus_device for %s\n", pci_name(pdev));
    pci_stop_and_remove_bus_device(pdev);

    pci_unlock_rescan_remove();
    pr_info("slash_hotplug: remove: released pci_lock_rescan_remove\n");

    pci_dev_put(pdev);
    pr_info("slash_hotplug: remove: %s complete\n", bdf);

    return 0;
}

/**
 * slash_hotplug_handle_toggle_sbr() - Perform a Secondary Bus Reset.
 * @bdf: BDF string identifying the device (or its former location).
 *
 * Locates the immediate upstream bridge for the given BDF and toggles
 * the PCI_BRIDGE_CTL_BUS_RESET bit in the bridge's PCI_BRIDGE_CONTROL
 * register.  The sequence is:
 *
 *   1. Read the current bridge control register.
 *   2. Assert SBR (set the BUS_RESET bit).
 *   3. Wait 2 ms — the PCIe spec minimum reset hold time.
 *   4. Deassert SBR (clear the BUS_RESET bit).
 *
 * The caller is responsible for waiting an appropriate settle time
 * after this ioctl returns before rescanning the bus.
 *
 * Bridge resolution:
 *   The endpoint is typically removed before SBR is toggled, so we
 *   resolve the bridge via pci_find_bus() using the bus number from
 *   the BDF.  Bus structures survive endpoint removal.  The bridge
 *   is always the immediate parent (bus->self), never the root port.
 *
 * Return: 0 on success, negative errno on failure.
 */
static int slash_hotplug_handle_toggle_sbr(const char *bdf)
{
    struct pci_bus *ep_bus;
    struct pci_dev *bridge;
    int domain, bus_nr, slot, func;
    int ret;

    pr_info("slash_hotplug: toggle_sbr: starting for BDF %s\n", bdf);

    if (sscanf(bdf, "%x:%x:%x.%x", &domain, &bus_nr, &slot, &func) != 4) {
        pr_err("slash_hotplug: toggle_sbr: malformed BDF '%s'\n", bdf);
        return -EINVAL;
    }

    /*
     * Hold pci_lock_rescan_remove() across the pci_find_bus() + pci_dev_get()
     * pair.  pci_find_bus() does not pin the returned pci_bus; without the
     * lock, a concurrent bus removal could free ep_bus between the lookup and
     * the dev_get, turning ep_bus->self into a use-after-free.  The lock is
     * dropped before pci_bridge_secondary_bus_reset() to avoid deadlocking
     * with the PCI slot lock that the reset function acquires internally.
     */
    pr_info("slash_hotplug: toggle_sbr: looking up bus (domain=%04x bus=%02x)\n",
            domain, bus_nr);
    pci_lock_rescan_remove();
    ep_bus = pci_find_bus(domain, bus_nr);
    if (!ep_bus || !ep_bus->self) {
        pci_unlock_rescan_remove();
        pr_err("slash_hotplug: toggle_sbr: no upstream bridge for %s\n", bdf);
        return -ENODEV;
    }
    slash_hotplug_track_bridge_locked(ep_bus);
    bridge = pci_dev_get(ep_bus->self);
    pci_unlock_rescan_remove();

    pr_info("slash_hotplug: toggle_sbr: bridge=%s bus=%02x\n",
            pci_name(bridge), bus_nr);

    /*
     * pci_bridge_secondary_bus_reset() saves and restores bridge config
     * space (memory windows, bus numbers, ACS, ARI) and holds the proper
     * PCI slot lock.  This is essential for root ports whose memory-window
     * configuration would otherwise be lost after an SBR.
     *
     * Available since kernel 5.9; guaranteed present on our minimum targets
     * (RHEL 9 / Ubuntu 22.04, both ship kernel >= 5.14).
     */
    ret = pci_bridge_secondary_bus_reset(bridge);
    if (ret) {
        pr_err("slash_hotplug: toggle_sbr: pci_bridge_secondary_bus_reset failed (%d)\n", ret);
        goto out_put;
    }
    pr_info("slash_hotplug: toggle_sbr: pci_bridge_secondary_bus_reset OK\n");

    /*
     * Post-SBR link training delay.  The PCIe spec requires at minimum
     * 100 ms for link training after SBR deassertion; real FPGA hardware
     * can take longer.  1000 ms provides margin for link instability seen
     * on repeated resets where 300 ms was insufficient.
     * Without this delay, config-space reads on root ports return 0xFFFF
     * because the link is not yet trained.
     *
     * Userspace adds its own ~5 s wait for full FPGA re-initialisation;
     * this 1000 ms covers the kernel-internal window between SBR
     * deassertion and ioctl return.
     */
    pr_info("slash_hotplug: toggle_sbr: waiting 1000 ms for PCIe link training\n");
    msleep(1000);
    pr_info("slash_hotplug: toggle_sbr: post-SBR settle complete (1000 ms)\n");

out_put:
    pci_dev_put(bridge);
    if (!ret)
        pr_info("slash_hotplug: toggle_sbr: %s complete\n", bdf);
    return ret;
}

/**
 * slash_hotplug_handle_hotplug() - Perform a full hot-plug cycle.
 * @bdf: BDF string identifying the device.
 *
 * Removes the device from the bus, then rescans the device's parent
 * bus to re-enumerate it.  This is an atomic remove-then-rescan,
 * useful when the device identity hasn't changed but the kernel needs
 * to rebind drivers.
 *
 * Note: this does **not** include an SBR.  If the FPGA bitstream has
 * changed and a reset is needed, call TOGGLE_SBR separately before
 * HOTPLUG.
 *
 * Return: 0 on success, negative errno on failure.
 */
static int slash_hotplug_handle_hotplug(const char *bdf)
{
    struct pci_dev *pdev;
    struct pci_bus *bus;
    int ret;

    pr_info("slash_hotplug: hotplug: starting for BDF %s\n", bdf);

    ret = slash_hotplug_get_pci_dev(bdf, &pdev);
    if (ret) {
        pr_err("slash_hotplug: hotplug: BDF %s unavailable (%d)\n", bdf, ret);
        return ret;
    }

    bus = pdev->bus;
    if (!bus) {
        pr_err("slash_hotplug: hotplug: no parent bus for %s\n", pci_name(pdev));
        pci_dev_put(pdev);
        return -ENODEV;
    }

    pr_info("slash_hotplug: hotplug: parent bus %04x:%02x\n",
            pci_domain_nr(bus), bus->number);

    pr_info("slash_hotplug: hotplug: acquiring pci_lock_rescan_remove\n");
    pci_lock_rescan_remove();

    pr_info("slash_hotplug: hotplug: clearing bus master for %s\n", pci_name(pdev));
    pci_clear_master(pdev);

    pr_info("slash_hotplug: hotplug: calling pci_stop_and_remove_bus_device for %s\n", pci_name(pdev));
    pci_stop_and_remove_bus_device(pdev);
    pci_dev_put(pdev);

    pr_info("slash_hotplug: hotplug: device removed, rescanning bus %04x:%02x\n",
            pci_domain_nr(bus), bus->number);
    pci_rescan_bus(bus);

    pci_unlock_rescan_remove();
    pr_info("slash_hotplug: hotplug: released pci_lock_rescan_remove\n");
    pr_info("slash_hotplug: hotplug: %s complete\n", bdf);

    return 0;
}

/*
 * Ports whose link this driver has disabled.  Each entry owns a reference on
 * the port and a runtime-PM usage reference that keeps it in D0 until
 * LINK_ENABLE.  Without it, a port left with no children (the endpoint's
 * functions are removed before LINK_DISABLE) is runtime-suspended to D3hot by
 * the PCI core, which saves Link Control *with* Link Disable set.  Its
 * upstream bridges then suspend too and stop forwarding config requests, so a
 * LINK_ENABLE write that does not resume the port is lost (it reads back
 * 0xffff), and the runtime resume that the rescan triggers restores the saved
 * value, keeping the link disabled.  Observed behind a PLX PEX 8747 switch.
 */
struct slash_link_hold {
    struct list_head node;
    struct pci_dev *port;
};

static LIST_HEAD(slash_link_holds);
/* Serialises Link Control updates and protects slash_link_holds. */
static DEFINE_MUTEX(slash_link_lock);

static struct slash_link_hold *slash_link_hold_find(struct pci_dev *port)
{
    struct slash_link_hold *hold;

    list_for_each_entry(hold, &slash_link_holds, node) {
        if (hold->port == port)
            return hold;
    }
    return NULL;
}

/* Let the port runtime-suspend again and drop the references the hold owns. */
static void slash_link_hold_release(struct slash_link_hold *hold)
{
    list_del(&hold->node);
    pm_runtime_mark_last_busy(&hold->port->dev);
    pm_runtime_put_autosuspend(&hold->port->dev);
    pci_dev_put(hold->port);
    kfree(hold);
}

/**
 * slash_hotplug_ioctl() - Dispatch hotplug ioctl commands.
 * @file: Open file for the hotplug character device.
 * @cmd:  ioctl command number.
 * @arg:  Userspace pointer to the request struct (for commands that need one).
 *
 * Return: 0 on success, negative errno on failure.
 */
/**
 * slash_hotplug_handle_link_set() - Disable or re-enable the PCIe link on the
 *                                   upstream port of @bdf.
 * @bdf:     Endpoint BDF string ("DDDD:BB:DD.F").  Only the bus number is used
 *           to find the port, so this works after the endpoint was removed.
 * @disable: true to set PCI_EXP_LNKCTL_LD (Link Disable), false to clear it.
 *
 * Unlike slash_hotplug_handle_toggle_sbr() this does not reset the bus; it
 * only takes the link down, and the caller decides how long it stays down
 * (see the uapi header for why).  On disable we give the LTSSM a moment to
 * reach the Disabled state; on enable we wait 1000 ms for link training,
 * matching slash_hotplug_handle_toggle_sbr().
 *
 * The port is runtime-resumed for the access, and from a successful disable
 * until the matching enable it is kept resumed (see struct slash_link_hold).
 * The write is verified by reading Link Control back.
 *
 * Return: 0 on success, -EIO if Link Disable does not read back in the
 * requested state, other negative errno on failure.
 */
static int slash_hotplug_handle_link_set(const char *bdf, bool disable)
{
    const char *what = disable ? "link_disable" : "link_enable";
    struct slash_link_hold *hold;
    struct slash_link_hold *new_hold = NULL;
    struct pci_bus *ep_bus;
    struct pci_dev *port;
    int domain, bus_nr, slot, func;
    u16 lnkctl = 0;
    int ret;

    if (sscanf(bdf, "%x:%x:%x.%x", &domain, &bus_nr, &slot, &func) != 4) {
        pr_err("slash_hotplug: %s: malformed BDF '%s'\n", what, bdf);
        return -EINVAL;
    }

    pci_lock_rescan_remove();
    ep_bus = pci_find_bus(domain, bus_nr);
    if (!ep_bus || !ep_bus->self) {
        pci_unlock_rescan_remove();
        pr_err("slash_hotplug: %s: no upstream port for %s\n", what, bdf);
        return -ENODEV;
    }
    if (disable)
        slash_hotplug_track_bridge_locked(ep_bus);
    port = pci_dev_get(ep_bus->self);
    pci_unlock_rescan_remove();

    if (!pci_is_pcie(port)) {
        pr_err("slash_hotplug: %s: %s has no PCIe capability\n", what,
               pci_name(port));
        pci_dev_put(port);
        return -ENODEV;
    }

    mutex_lock(&slash_link_lock);

    hold = slash_link_hold_find(port);
    if (disable && !hold) {
        new_hold = kzalloc(sizeof(*new_hold), GFP_KERNEL);
        if (!new_hold) {
            ret = -ENOMEM;
            goto out_unlock;
        }
    }

    /*
     * Bring the port to D0 for the access.  -EACCES means runtime PM is
     * disabled for it, so it cannot be suspended either; the usage count was
     * still taken and is dropped below as usual.
     */
    ret = pm_runtime_get_sync(&port->dev);
    if (ret < 0 && ret != -EACCES) {
        pm_runtime_put_noidle(&port->dev);
        pr_err("slash_hotplug: %s: runtime resume of %s failed (%d)\n", what,
               pci_name(port), ret);
        goto out_unlock;
    }

    if (disable)
        ret = pcie_capability_set_word(port, PCI_EXP_LNKCTL, PCI_EXP_LNKCTL_LD);
    else
        ret = pcie_capability_clear_word(port, PCI_EXP_LNKCTL, PCI_EXP_LNKCTL_LD);
    if (ret) {
        ret = pcibios_err_to_errno(ret);
        pr_err("slash_hotplug: %s: Link Control write on %s failed (%d)\n", what,
               pci_name(port), ret);
        goto out_put_access;
    }

    ret = pcie_capability_read_word(port, PCI_EXP_LNKCTL, &lnkctl);
    pr_info("slash_hotplug: %s: port=%s lnkctl=0x%04x\n", what,
            pci_name(port), lnkctl);
    if (ret || lnkctl == 0xffff || !!(lnkctl & PCI_EXP_LNKCTL_LD) != disable) {
        pr_err("slash_hotplug: %s: Link Disable on %s does not read back %s (lnkctl=0x%04x)\n",
               what, pci_name(port), disable ? "set" : "clear", lnkctl);
        /* Do not leave a half-done disable behind without a hold. */
        if (disable)
            pcie_capability_clear_word(port, PCI_EXP_LNKCTL, PCI_EXP_LNKCTL_LD);
        ret = -EIO;
        goto out_put_access;
    }

    if (disable) {
        /* Let the LTSSM reach Disabled before the caller resets the device. */
        msleep(10);
        if (new_hold) {
            /* The hold takes over the port and runtime-PM references. */
            new_hold->port = port;
            list_add(&new_hold->node, &slash_link_holds);
            mutex_unlock(&slash_link_lock);
            return 0;
        }
        /* Already held by an earlier LINK_DISABLE: one hold per port. */
        ret = 0;
        goto out_put_access;
    }

    /* The port is still in D0 here, so the link trains with it awake. */
    pr_info("slash_hotplug: %s: waiting 1000 ms for PCIe link training\n", what);
    msleep(1000);
    if (hold)
        slash_link_hold_release(hold);
    ret = 0;

out_put_access:
    pm_runtime_mark_last_busy(&port->dev);
    pm_runtime_put_autosuspend(&port->dev);
out_unlock:
    mutex_unlock(&slash_link_lock);
    kfree(new_hold);
    pci_dev_put(port);
    return ret;
}

static long slash_hotplug_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct slash_hotplug_device_request req = {0};
    int ret;

    pr_info("slash_hotplug: ioctl: received cmd=0x%x\n", cmd);

    switch (cmd) {
    case SLASH_HOTPLUG_IOCTL_RESCAN:
        pr_info("slash_hotplug: ioctl: dispatching RESCAN\n");
        ret = slash_hotplug_handle_rescan();
        if (!ret)
            pr_info("slash_hotplug: ioctl: RESCAN succeeded\n");
        break;
    case SLASH_HOTPLUG_IOCTL_REMOVE:
        pr_info("slash_hotplug: ioctl: dispatching REMOVE\n");
        ret = slash_hotplug_copy_request(arg, &req);
        if (ret) {
            pr_err("slash_hotplug: remove: copy_request failed (%d)\n", ret);
            break;
        }
        pr_info("slash_hotplug: remove: BDF %s\n", req.bdf);
        ret = slash_hotplug_handle_remove(req.bdf);
        if (!ret)
            pr_info("slash_hotplug: ioctl: REMOVE succeeded\n");
        break;
    case SLASH_HOTPLUG_IOCTL_TOGGLE_SBR:
        pr_info("slash_hotplug: ioctl: dispatching TOGGLE_SBR\n");
        ret = slash_hotplug_copy_request(arg, &req);
        if (ret) {
            pr_err("slash_hotplug: toggle_sbr: copy_request failed (%d)\n", ret);
            break;
        }
        pr_info("slash_hotplug: toggle_sbr: BDF %s\n", req.bdf);
        ret = slash_hotplug_handle_toggle_sbr(req.bdf);
        if (!ret)
            pr_info("slash_hotplug: ioctl: TOGGLE_SBR succeeded\n");
        break;
    case SLASH_HOTPLUG_IOCTL_HOTPLUG:
        pr_info("slash_hotplug: ioctl: dispatching HOTPLUG\n");
        ret = slash_hotplug_copy_request(arg, &req);
        if (ret) {
            pr_err("slash_hotplug: hotplug: copy_request failed (%d)\n", ret);
            break;
        }
        pr_info("slash_hotplug: hotplug: BDF %s\n", req.bdf);
        ret = slash_hotplug_handle_hotplug(req.bdf);
        if (!ret)
            pr_info("slash_hotplug: ioctl: HOTPLUG succeeded\n");
        break;
    case SLASH_HOTPLUG_IOCTL_LINK_DISABLE:
    case SLASH_HOTPLUG_IOCTL_LINK_ENABLE: {
        const bool disable = (cmd == SLASH_HOTPLUG_IOCTL_LINK_DISABLE);
        const char *what = disable ? "LINK_DISABLE" : "LINK_ENABLE";

        pr_info("slash_hotplug: ioctl: dispatching %s\n", what);
        ret = slash_hotplug_copy_request(arg, &req);
        if (ret) {
            pr_err("slash_hotplug: %s: copy_request failed (%d)\n", what, ret);
            break;
        }
        pr_info("slash_hotplug: %s: BDF %s\n", what, req.bdf);
        ret = slash_hotplug_handle_link_set(req.bdf, disable);
        if (!ret)
            pr_info("slash_hotplug: ioctl: %s succeeded\n", what);
        break;
    }
    default:
        pr_err("slash_hotplug: unknown ioctl cmd 0x%x\n", cmd);
        ret = -ENOTTY;
        break;
    }

    if (ret)
        pr_err("slash_hotplug: ioctl 0x%x returning %d\n", cmd, ret);

    return ret;
}

#ifdef CONFIG_COMPAT
/**
 * slash_hotplug_compat_ioctl() - Handle 32-bit compat ioctls.
 *
 * Converts the 32-bit userspace pointer to a native pointer and
 * delegates to the standard ioctl handler.  The request struct is
 * the same size on 32-bit and 64-bit, so no field translation is
 * needed.
 */
static long slash_hotplug_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    pr_info("slash_hotplug: compat_ioctl: cmd=0x%x (32-bit userspace)\n", cmd);
    return slash_hotplug_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static int slash_hotplug_open(struct inode *inode, struct file *file)
{
    struct slash_hotplug_device *hotplug =
        container_of(inode->i_cdev, struct slash_hotplug_device, cdev);

    file->private_data = hotplug;
    return 0;
}

static const struct file_operations slash_hotplug_fops = {
    .owner = THIS_MODULE,
    .open = slash_hotplug_open,
    .unlocked_ioctl = slash_hotplug_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl = slash_hotplug_compat_ioctl,
#endif
};

int slash_hotplug_init(void)
{
    slash_hotplug_device.device =
        slash_chrdev_add(&slash_hotplug_device.cdev, NULL, &slash_hotplug_fops,
                         SLASH_HOTPLUG_MINOR, NULL, &slash_hotplug_device,
                         SLASH_HOTPLUG_DEVICE_NAME);
    if (IS_ERR(slash_hotplug_device.device)) {
        int err = PTR_ERR(slash_hotplug_device.device);

        slash_hotplug_device.device = NULL;
        pr_err("slash_hotplug: character-device registration failed: %d\n",
               err);
        return err;
    }

    pr_info("slash_hotplug: registered /dev/%s\n",
            SLASH_HOTPLUG_DEVICE_NAME);
    return 0;
}

void slash_hotplug_exit(void)
{
    struct slash_link_hold *hold, *tmp;

    pci_lock_rescan_remove();
    slash_hotplug_pending_bridge_count = 0;
    pci_unlock_rescan_remove();

    slash_chrdev_del(&slash_hotplug_device.cdev,
                     slash_hotplug_device.device);
    slash_hotplug_device.device = NULL;

    /*
     * No ioctl can run any more.  A link still disabled here would be saved
     * as disabled once the port may suspend again, so re-enable it first.
     */
    mutex_lock(&slash_link_lock);
    list_for_each_entry_safe(hold, tmp, &slash_link_holds, node) {
        pr_warn("slash_hotplug: link of %s still disabled at unload; re-enabling it\n",
                pci_name(hold->port));
        pcie_capability_clear_word(hold->port, PCI_EXP_LNKCTL, PCI_EXP_LNKCTL_LD);
        slash_link_hold_release(hold);
    }
    mutex_unlock(&slash_link_lock);
}
