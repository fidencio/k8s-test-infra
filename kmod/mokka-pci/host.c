// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION

/* A PCI host bridge whose devices exist only as emulated configuration space. */

#include <linux/ioport.h>
#include <linux/pci.h>
#include <linux/pci-ecam.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include "mokka.h"

#define MOKKA_CFG_SIZE 256

#define MOKKA_BAR0_SIZE SZ_16M
#define MOKKA_BAR4_SIZE SZ_32M
#define MOKKA_BAR1_SIZE SZ_256M

struct mokka_gpu {
	u8 cfg[MOKKA_CFG_SIZE];
	u8 wmask[MOKKA_CFG_SIZE];
	u64 bar1_size;
	u8 devfn;
};

struct mokka_host {
	/*
	 * Architecture code reads bus->sysdata as its own type, so that type
	 * has to be what sysdata points at.
	 */
#if defined(CONFIG_X86)
	struct pci_sysdata sysdata;
#else
	struct pci_config_window sysdata;
#endif
	struct pci_host_bridge *bridge;
	struct resource mem;
	struct resource busn;
	int domain;
	spinlock_t lock;
	unsigned int ngpus;
	struct mokka_gpu gpus[];
};

static struct mokka_host *mokka_host;

static struct mokka_gpu *mokka_gpu(struct pci_bus *bus, unsigned int devfn)
{
	struct mokka_host *host = container_of(bus->sysdata, struct mokka_host,
					       sysdata);
	unsigned int i;

	if (bus->number)
		return NULL;
	for (i = 0; i < host->ngpus; i++)
		if (host->gpus[i].devfn == devfn)
			return &host->gpus[i];
	return NULL;
}

static int mokka_cfg_read(struct pci_bus *bus, unsigned int devfn, int where,
			  int size, u32 *val)
{
	struct mokka_gpu *gpu = mokka_gpu(bus, devfn);
	unsigned long flags;
	int i;

	*val = ~0;
	if (!gpu)
		return PCIBIOS_DEVICE_NOT_FOUND;
	if (where < 0 || where + size > MOKKA_CFG_SIZE)
		return PCIBIOS_SUCCESSFUL;

	spin_lock_irqsave(&mokka_host->lock, flags);
	*val = 0;
	for (i = 0; i < size; i++)
		*val |= (u32)gpu->cfg[where + i] << (8 * i);
	spin_unlock_irqrestore(&mokka_host->lock, flags);
	return PCIBIOS_SUCCESSFUL;
}

static int mokka_cfg_write(struct pci_bus *bus, unsigned int devfn, int where,
			   int size, u32 val)
{
	struct mokka_gpu *gpu = mokka_gpu(bus, devfn);
	unsigned long flags;
	int i;

	if (!gpu)
		return PCIBIOS_DEVICE_NOT_FOUND;
	if (where < 0 || where + size > MOKKA_CFG_SIZE)
		return PCIBIOS_SUCCESSFUL;

	spin_lock_irqsave(&mokka_host->lock, flags);
	for (i = 0; i < size; i++) {
		u8 mask = gpu->wmask[where + i];
		u8 byte = val >> (8 * i);

		gpu->cfg[where + i] = (gpu->cfg[where + i] & ~mask) |
				      (byte & mask);
	}
	spin_unlock_irqrestore(&mokka_host->lock, flags);
	return PCIBIOS_SUCCESSFUL;
}

static struct pci_ops mokka_pci_ops = {
	.read = mokka_cfg_read,
	.write = mokka_cfg_write,
};

static void mokka_put_le16(u8 *p, u16 v)
{
	p[0] = v;
	p[1] = v >> 8;
}

static void mokka_put_le32(u8 *p, u32 v)
{
	mokka_put_le16(p, v);
	mokka_put_le16(p + 2, v >> 16);
}

/* A 64-bit memory BAR: sizing works because only the address bits are writable. */
static void mokka_gpu_bar64(struct mokka_gpu *gpu, int bar, u64 size, bool pref)
{
	int reg = PCI_BASE_ADDRESS_0 + 4 * bar;
	u64 mask = ~(size - 1);
	u32 type = PCI_BASE_ADDRESS_MEM_TYPE_64 |
		   (pref ? PCI_BASE_ADDRESS_MEM_PREFETCH : 0);

	mokka_put_le32(&gpu->cfg[reg], type);
	mokka_put_le32(&gpu->wmask[reg], lower_32_bits(mask));
	mokka_put_le32(&gpu->wmask[reg + 4], upper_32_bits(mask));
}

/* The address space one GPU's BARs take, as a block of its own. */
static u64 mokka_gpu_block(u64 bar1_size)
{
	return ALIGN(bar1_size + MOKKA_BAR0_SIZE + MOKKA_BAR4_SIZE, bar1_size);
}

static void mokka_gpu_bar_at(struct mokka_gpu *gpu, int bar, u64 addr)
{
	int reg = PCI_BASE_ADDRESS_0 + 4 * bar;

	gpu->cfg[reg] |= lower_32_bits(addr) & 0xf0;
	gpu->cfg[reg + 1] = addr >> 8;
	mokka_put_le16(&gpu->cfg[reg + 2], addr >> 16);
	mokka_put_le32(&gpu->cfg[reg + 4], upper_32_bits(addr));
}

/*
 * Puts the BARs where firmware would have: each GPU's together, as behind a
 * port of its own, and not sorted by size across GPUs as the PCI core would
 * lay them out. A VMM that gives a guest the host's addresses needs a GPU's
 * BARs to fit one bridge window without another GPU's in between.
 */
static void mokka_gpu_place(struct mokka_gpu *gpu, u64 base)
{
	mokka_gpu_bar_at(gpu, 2, base);
	mokka_gpu_bar_at(gpu, 4, base + gpu->bar1_size);
	mokka_gpu_bar_at(gpu, 0, base + gpu->bar1_size + MOKKA_BAR4_SIZE);
}

/*
 * pci_host_probe() without the reassignment: the BARs stay where
 * mokka_gpu_place() put them.
 */
static int mokka_host_scan(struct pci_host_bridge *bridge)
{
	struct pci_dev *pdev;
	int ret, i;

	pci_lock_rescan_remove();
	ret = pci_scan_root_bus_bridge(bridge);
	if (ret) {
		pci_unlock_rescan_remove();
		return ret;
	}

	list_for_each_entry(pdev, &bridge->bus->devices, bus_list) {
		for (i = 0; i < PCI_STD_NUM_BARS; i++) {
			if (!pci_resource_flags(pdev, i))
				continue;
			ret = pci_claim_resource(pdev, i);
			if (ret)
				pci_warn(pdev, "BAR %d not claimed: %d\n", i, ret);
		}
	}

	pci_bus_add_devices(bridge->bus);
	pci_unlock_rescan_remove();
	return 0;
}

static void mokka_gpu_init(struct mokka_gpu *gpu, u16 device_id)
{
	u16 vendor = PCI_VENDOR_ID_NVIDIA;

	mokka_put_le16(&gpu->cfg[PCI_VENDOR_ID], vendor);
	mokka_put_le16(&gpu->cfg[PCI_DEVICE_ID], device_id);
	gpu->cfg[PCI_REVISION_ID] = 0xa1;
	mokka_put_le16(&gpu->cfg[PCI_CLASS_DEVICE], PCI_CLASS_DISPLAY_3D);
	gpu->cfg[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_NORMAL;
	mokka_put_le16(&gpu->cfg[PCI_SUBSYSTEM_VENDOR_ID], vendor);
	mokka_put_le16(&gpu->cfg[PCI_SUBSYSTEM_ID], device_id);

	mokka_put_le16(&gpu->wmask[PCI_COMMAND],
		       PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER |
		       PCI_COMMAND_PARITY | PCI_COMMAND_SERR |
		       PCI_COMMAND_INTX_DISABLE);
	gpu->wmask[PCI_CACHE_LINE_SIZE] = 0xff;
	gpu->wmask[PCI_LATENCY_TIMER] = 0xff;
	gpu->wmask[PCI_INTERRUPT_LINE] = 0xff;

	mokka_gpu_bar64(gpu, 0, MOKKA_BAR0_SIZE, false);
	mokka_gpu_bar64(gpu, 2, MOKKA_BAR1_SIZE, true);
	mokka_gpu_bar64(gpu, 4, MOKKA_BAR4_SIZE, true);
}

int mokka_host_init(struct device *parent, const u16 *device_ids,
		    unsigned int gpus)
{
	struct pci_host_bridge *bridge;
	struct mokka_host *host;
	u64 window = 0, align = MOKKA_BAR1_SIZE;
	unsigned int i;
	int ret;

	host = kzalloc(struct_size(host, gpus, gpus), GFP_KERNEL);
	if (!host)
		return -ENOMEM;

	spin_lock_init(&host->lock);
	host->ngpus = gpus;
	for (i = 0; i < gpus; i++) {
		struct mokka_gpu *gpu = &host->gpus[i];

		gpu->devfn = PCI_DEVFN(i + 1, 0);
		mokka_gpu_init(gpu, device_ids[i]);
		gpu->bar1_size = MOKKA_BAR1_SIZE;
	}

	/*
	 * The BARs need addresses for the device to be enabled, but nothing
	 * decodes them. Take a range the machine does not use and leave it
	 * unbusy so that a driver can still request the BARs inside it.
	 */
	for (i = 0; i < gpus; i++)
		window = ALIGN(window, host->gpus[i].bar1_size) +
			 mokka_gpu_block(host->gpus[i].bar1_size);
	window = ALIGN(window, align);
	host->mem.name = "mokka-pci";
	host->mem.flags = IORESOURCE_MEM;
	ret = allocate_resource(&iomem_resource, &host->mem, window, SZ_4G,
				iomem_resource.end, align, NULL, NULL);
	if (ret) {
		dev_err(parent, "no room for %llu MiB of BARs\n", window >> 20);
		goto err_free;
	}

	window = host->mem.start;
	for (i = 0; i < gpus; i++) {
		window = ALIGN(window, host->gpus[i].bar1_size);
		mokka_gpu_place(&host->gpus[i], window);
		window += mokka_gpu_block(host->gpus[i].bar1_size);
	}

	host->busn.name = "mokka-pci";
	host->busn.flags = IORESOURCE_BUS;
	host->busn.start = 0;
	host->busn.end = 0;

	/*
	 * Kata, among others, parses the domain of a PCI address as 16 bits.
	 * Stay within that, and at the top of it, away from the segments that
	 * firmware numbers from zero.
	 */
	host->domain = pci_bus_find_emul_domain_nr(0, 0xff00, U16_MAX);
	if (host->domain < 0) {
		ret = host->domain;
		goto err_mem;
	}

	bridge = pci_alloc_host_bridge(0);
	if (!bridge) {
		ret = -ENOMEM;
		goto err_domain;
	}

#if defined(CONFIG_X86)
	host->sysdata.domain = host->domain;
	host->sysdata.node = NUMA_NO_NODE;
#else
	bridge->domain_nr = host->domain;
#endif
	bridge->dev.parent = parent;
	/* Keep the BARs where mokka_gpu_place() put them. */
	bridge->preserve_config = 1;
	bridge->sysdata = &host->sysdata;
	bridge->ops = &mokka_pci_ops;
	pci_add_resource(&bridge->windows, &host->busn);
	pci_add_resource(&bridge->windows, &host->mem);
	host->bridge = bridge;

	mokka_host = host;
	ret = mokka_host_scan(bridge);
	if (ret) {
		mokka_host = NULL;
		pci_free_host_bridge(bridge);
		goto err_domain_x86;
	}
	return 0;

err_domain_x86:
#if !defined(CONFIG_X86)
	/* The bridge owned the domain number and released it. */
	goto err_mem;
#endif
err_domain:
	pci_bus_release_emul_domain_nr(host->domain);
err_mem:
	release_resource(&host->mem);
err_free:
	kfree(host);
	return ret;
}

void mokka_host_exit(void)
{
	struct mokka_host *host = mokka_host;

	if (!host)
		return;

	pci_lock_rescan_remove();
	pci_stop_root_bus(host->bridge->bus);
	pci_remove_root_bus(host->bridge->bus);
	pci_unlock_rescan_remove();
	/* Removing the bus only unregisters the bridge; the reference is ours. */
	pci_free_host_bridge(host->bridge);
#if defined(CONFIG_X86)
	pci_bus_release_emul_domain_nr(host->domain);
#endif
	release_resource(&host->mem);
	mokka_host = NULL;
	kfree(host);
}
