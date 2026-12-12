// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION

/* A PCI host bridge whose devices exist only as emulated configuration space. */

#include <linux/ioport.h>
#include <linux/irqdomain.h>
#include <linux/pci.h>
#include <linux/pci-ecam.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include "mokka.h"

#define MOKKA_CFG_SIZE 256
#define MOKKA_PM_CAP 0x40
#define MOKKA_VPD_CAP 0x48
#define MOKKA_MSIX_CAP 0x50
#define MOKKA_VPD_SIZE 128
#define MOKKA_CLASS_INFINIBAND 0x0207

#define MOKKA_BAR0_SIZE SZ_16M
#define MOKKA_BAR4_SIZE SZ_32M
#define MOKKA_GRACE_MMIO_BASE (96ULL * SZ_1T)

struct mokka_model {
	u16 device_id;
	u16 subsystem_id;
	const char *name;
	u64 bar1_size;
	/* Device memory reached over CXL rather than through a BAR, if any. */
	u64 cxl_dpa_size;
	/*
	 * A Grace board, whose GPU talks to its NIC peer to peer without ATS:
	 * a guest has to see BAR1 at the address the host has it at.
	 */
	bool grace;
	/*
	 * BAR0 offset of the register in which firmware reports that it has
	 * booted, for the models whose confidential computing mode host tools
	 * read from the device. They wait for it before they read anything.
	 */
	u32 boot_complete;
	/* How host tools reach that firmware, and where it reports the mode. */
	enum mokka_fsp_mailbox mailbox;
	u32 cc_reg;
	u32 ppcie_bit;
	/*
	 * Not a GPU but part of what connects a board of them: BAR0 and
	 * nothing else, under the vendor and the class given here.
	 */
	bool fabric;
	u16 vendor;
	u16 class;
	/*
	 * The functions the slot has when more than one, and how many of them,
	 * from the first, say in their vital product data that the board's
	 * switches are managed through them.
	 */
	u8 functions;
	u8 sw_mng;
	u32 boot0;
};

#define MOKKA_HOPPER_FSP \
	.boot_complete = 0x200bc, .mailbox = MOKKA_FSP_EMEM, \
	.cc_reg = 0x1182cc, .ppcie_bit = BIT(5)
#define MOKKA_BLACKWELL_FSP \
	.boot_complete = 0x200bc, .mailbox = MOKKA_FSP_MNOC, .cc_reg = 0x590
#define MOKKA_RUBIN_FSP \
	.boot_complete = 0xad00bc, .mailbox = MOKKA_FSP_MNOC, .cc_reg = 0x590

/*
 * One entry per Mokka GPU profile, with the PCI identity and BAR1 size that
 * the profile declares, so that what a guest sees on the bus agrees with what
 * the mock NVML reports for the same model.
 */
static const struct mokka_model mokka_models[] = {
	/*
	 * The ConnectX of a board from B200 on. Its NVLink switches are not on
	 * the PCI bus: they are managed through this device's first two
	 * functions, and the other two carry data.
	 */
	{ 0x1021, 0, "ConnectX-7", MOKKA_BAR0_SIZE, .fabric = true,
	  .vendor = PCI_VENDOR_ID_MELLANOX, .class = MOKKA_CLASS_INFINIBAND,
	  .functions = 4, .sw_mng = 2 },
	{ 0x1eb8, 0x12a2, "T4", SZ_256G },
	{ 0x20b0, 0x134f, "A100", SZ_64G },
	/*
	 * The NVLink switch of an H100 or H200 board, which has four: a bridge
	 * by its class, with no mode but protected PCIe, which it shares with
	 * the GPUs it connects.
	 */
	{ 0x22a3, 0, "NVSwitch LS10", MOKKA_BAR0_SIZE, .fabric = true,
	  .class = PCI_CLASS_BRIDGE_OTHER,
	  .boot0 = 0x7000a1, .boot_complete = 0x660bc,
	  .mailbox = MOKKA_FSP_EMEM, .cc_reg = 0x28c50, .ppcie_bit = BIT(0) },
	{ 0x2330, 0x16c1, "H100", SZ_256G, MOKKA_HOPPER_FSP },
	{ 0x26b9, 0x1851, "L40S", SZ_256G },
	{ 0x2901, 0x1999, "B200", SZ_256G, MOKKA_BLACKWELL_FSP },
	{ 0x2941, 0x2046, "GB200", SZ_512G, .grace = true,
	  MOKKA_BLACKWELL_FSP },
	/* The profile says 768 GiB, which is not a size a BAR can have. */
	{ 0x31c2, 0x21f1, "GB300", SZ_1T, .grace = true,
	  MOKKA_BLACKWELL_FSP },
	/*
	 * A CXL Type-2 device: its memory, rounded up to the 256 MiB that CXL
	 * decoders work in, is what a VMM has to map for it.
	 */
	{ 0x3041, 0x221a, "VR NVL72", SZ_512G, 280ULL * SZ_1G,
	  MOKKA_RUBIN_FSP },
};

/* Any device ID is accepted, so that a model missing above still works. */
static const struct mokka_model mokka_unknown_model = {
	.name = "unknown",
	.bar1_size = SZ_256M,
};

static const struct mokka_model *mokka_model(u16 device_id)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mokka_models); i++)
		if (mokka_models[i].device_id == device_id)
			return &mokka_models[i];
	return &mokka_unknown_model;
}

struct mokka_gpu {
	u8 cfg[MOKKA_CFG_SIZE];
	u8 wmask[MOKKA_CFG_SIZE];
	u64 bar1_size;
	u64 cxl_dpa_size;
	bool grace;
	bool fabric;
	u8 devfn;
	/* The module slot of a GPU on its board, from 1. */
	u8 module;
	/* Vital product data, where the device has any. */
	u8 vpd[MOKKA_VPD_SIZE];
	const struct mokka_model *model;
	struct mokka_store store;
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
	struct fwnode_handle *msi_fwnode;
	struct irq_domain *msi_domain;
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
	u8 *pm_state, pm_before;
	int i;

	if (!gpu)
		return PCIBIOS_DEVICE_NOT_FOUND;
	if (where < 0 || where + size > MOKKA_CFG_SIZE)
		return PCIBIOS_SUCCESSFUL;
	pm_state = &gpu->cfg[MOKKA_PM_CAP + PCI_PM_CTRL];

	spin_lock_irqsave(&mokka_host->lock, flags);
	pm_before = *pm_state & PCI_PM_CTRL_STATE_MASK;
	for (i = 0; i < size; i++) {
		u8 mask = gpu->wmask[where + i];
		u8 byte = val >> (8 * i);

		gpu->cfg[where + i] = (gpu->cfg[where + i] & ~mask) |
				      (byte & mask);
	}
	/*
	 * The only reset these devices have, and what the kernel does for a
	 * write to the reset file in sysfs: out of D3hot, the GPU starts over.
	 */
	if (pm_before == PCI_D3hot &&
	    (*pm_state & PCI_PM_CTRL_STATE_MASK) == PCI_D0) {
		mokka_fsp_reset(&gpu->store.fsp);
		mokka_store_show_mode(&gpu->store);
	}
	/*
	 * Vital product data is read four bytes at a time: the address goes
	 * in with its top bit clear, and the bit comes back set once the data
	 * is there. A write is the other way round, and stores nothing.
	 */
	if (gpu->cfg[MOKKA_VPD_CAP] == PCI_CAP_ID_VPD &&
	    where < MOKKA_VPD_CAP + PCI_VPD_DATA &&
	    where + size > MOKKA_VPD_CAP + PCI_VPD_ADDR) {
		u8 *reg = &gpu->cfg[MOKKA_VPD_CAP + PCI_VPD_ADDR];
		u16 addr = reg[0] | reg[1] << 8;

		if (addr & PCI_VPD_ADDR_F) {
			addr &= ~PCI_VPD_ADDR_F;
		} else {
			for (i = 0; i < 4; i++)
				reg[2 + i] = addr + i < MOKKA_VPD_SIZE ?
					     gpu->vpd[addr + i] : 0;
			addr |= PCI_VPD_ADDR_F;
		}
		reg[0] = addr;
		reg[1] = addr >> 8;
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
	if (gpu->fabric) {
		mokka_gpu_bar_at(gpu, 0, base);
		return;
	}
	mokka_gpu_bar_at(gpu, 2, base);
	mokka_gpu_bar_at(gpu, 4, base + gpu->bar1_size);
	mokka_gpu_bar_at(gpu, 0, base + gpu->bar1_size + MOKKA_BAR4_SIZE);
}

/*
 * Firmware labels the slots of a board, and the kernel shows the label of a
 * device where ACPI or SMBIOS has one. It is how a host tells which of its
 * GPUs a fabric manager means, which knows them by module slot alone. There is
 * no firmware behind these devices, so the file is made here, in the spelling
 * DGX firmware uses.
 */
static ssize_t label_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct pci_dev *pdev = to_pci_dev(dev);
	struct mokka_gpu *gpu = mokka_gpu(pdev->bus, pdev->devfn);

	return sysfs_emit(buf, "GPU%u, SMX%u\n", gpu->module - 1, gpu->module);
}
static DEVICE_ATTR_RO(label);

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
	list_for_each_entry(pdev, &bridge->bus->devices, bus_list) {
		struct mokka_gpu *gpu = mokka_gpu(pdev->bus, pdev->devfn);

		mokka_vfio_sysfs_attach(pdev);
		if (gpu && gpu->module &&
		    device_create_file(&pdev->dev, &dev_attr_label))
			pci_warn(pdev, "no slot label\n");
	}
	pci_unlock_rescan_remove();
	return 0;
}

/*
 * What a ConnectX says about itself, as much of it as tells the functions that
 * manage switches from the ones that carry data: a name, and one read-only
 * field.
 */
static void mokka_gpu_vpd(struct mokka_gpu *gpu, const char *name, bool sw_mng,
			  unsigned int board_gpus)
{
	char v1[16];
	const char *va = sw_mng ?
		"MLX:MN=MLNX:CSKU=V2:UUID=V3:PCI=V0:SMDL=SW_MNG:MODL=C7010Z" :
		"MLX:MN=MLNX:CSKU=V2:UUID=V3:PCI=V0";
	u8 *p = gpu->vpd;

	BUILD_BUG_ON(MOKKA_VPD_SIZE < 96);
	*p++ = 0x82;
	mokka_put_le16(p, strlen(name));
	p = memcpy(p + 2, name, strlen(name)) + strlen(name);
	*p++ = 0x90;
	snprintf(v1, sizeof(v1), "MOKKA:GPUS=%u", board_gpus);
	mokka_put_le16(p, 3 + strlen(va) + 3 + strlen(v1));
	p += 2;
	*p++ = 'V';
	*p++ = 'A';
	*p++ = strlen(va);
	p = memcpy(p, va, strlen(va)) + strlen(va);
	/*
	 * A real one knows what is wired to its switches. This says how many
	 * GPUs the board has, in a field left to the vendor, for whatever
	 * stands in for the fabric manager in a VM that sees no GPU.
	 */
	*p++ = 'V';
	*p++ = '1';
	*p++ = strlen(v1);
	p = memcpy(p, v1, strlen(v1)) + strlen(v1);
	*p = 0x78;

	gpu->cfg[MOKKA_PM_CAP + PCI_CAP_LIST_NEXT] = MOKKA_VPD_CAP;
	gpu->cfg[MOKKA_VPD_CAP + PCI_CAP_LIST_ID] = PCI_CAP_ID_VPD;
	mokka_put_le16(&gpu->wmask[MOKKA_VPD_CAP + PCI_VPD_ADDR], 0xffff);

	/*
	 * The mlx5 driver takes its commands' completions as interrupts, so
	 * the device has to have some. See connectx.c.
	 */
	gpu->cfg[MOKKA_VPD_CAP + PCI_CAP_LIST_NEXT] = MOKKA_MSIX_CAP;
	gpu->cfg[MOKKA_MSIX_CAP + PCI_CAP_LIST_ID] = PCI_CAP_ID_MSIX;
	mokka_put_le16(&gpu->cfg[MOKKA_MSIX_CAP + PCI_MSIX_FLAGS],
		       MOKKA_CX_VECTORS - 1);
	mokka_put_le16(&gpu->wmask[MOKKA_MSIX_CAP + PCI_MSIX_FLAGS],
		       PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL);
	mokka_put_le32(&gpu->cfg[MOKKA_MSIX_CAP + PCI_MSIX_TABLE],
		       MOKKA_CX_MSIX_TABLE);
	mokka_put_le32(&gpu->cfg[MOKKA_MSIX_CAP + PCI_MSIX_PBA],
		       MOKKA_CX_MSIX_PBA);
}

static void mokka_gpu_init(struct mokka_gpu *gpu,
			   const struct mokka_model *model, u16 device_id,
			   u64 bar1_size)
{
	u16 vendor = model->vendor ?: PCI_VENDOR_ID_NVIDIA;

	mokka_put_le16(&gpu->cfg[PCI_VENDOR_ID], vendor);
	mokka_put_le16(&gpu->cfg[PCI_DEVICE_ID], device_id);
	gpu->cfg[PCI_REVISION_ID] = 0xa1;
	mokka_put_le16(&gpu->cfg[PCI_CLASS_DEVICE],
		       model->class ?: PCI_CLASS_DISPLAY_3D);
	gpu->cfg[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_NORMAL;
	/* Without this in its first function, the others are never looked for. */
	if (model->functions > 1)
		gpu->cfg[PCI_HEADER_TYPE] |= PCI_HEADER_TYPE_MFD;
	mokka_put_le16(&gpu->cfg[PCI_SUBSYSTEM_VENDOR_ID], vendor);
	mokka_put_le16(&gpu->cfg[PCI_SUBSYSTEM_ID],
		       model->subsystem_id ?: device_id);

	mokka_put_le16(&gpu->wmask[PCI_COMMAND],
		       PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER |
		       PCI_COMMAND_PARITY | PCI_COMMAND_SERR |
		       PCI_COMMAND_INTX_DISABLE);
	gpu->wmask[PCI_CACHE_LINE_SIZE] = 0xff;
	gpu->wmask[PCI_LATENCY_TIMER] = 0xff;
	gpu->wmask[PCI_INTERRUPT_LINE] = 0xff;

	mokka_gpu_bar64(gpu, 0, MOKKA_BAR0_SIZE, false);
	if (!gpu->fabric) {
		mokka_gpu_bar64(gpu, 2, bar1_size, true);
		mokka_gpu_bar64(gpu, 4, MOKKA_BAR4_SIZE, true);
	}

	/*
	 * VFIO users expect to be able to reset the device. A power management
	 * capability that does not claim to keep state across D3hot gives the
	 * PCI core a reset method that needs nothing more than a writable
	 * power state.
	 */
	mokka_put_le16(&gpu->cfg[PCI_STATUS], PCI_STATUS_CAP_LIST);
	gpu->cfg[PCI_CAPABILITY_LIST] = MOKKA_PM_CAP;
	gpu->cfg[MOKKA_PM_CAP + PCI_CAP_LIST_ID] = PCI_CAP_ID_PM;
	mokka_put_le16(&gpu->cfg[MOKKA_PM_CAP + PCI_PM_PMC], 3);
	mokka_put_le16(&gpu->wmask[MOKKA_PM_CAP + PCI_PM_CTRL],
		       PCI_PM_CTRL_STATE_MASK);
}

static const struct irq_domain_ops mokka_msi_domain_ops = {
};

/*
 * The devices cannot raise interrupts at all, so their MSIs are trivially
 * isolated. Saying so through an MSI domain is what lets them be handed to
 * userspace without allow_unsafe_interrupts.
 */
static int mokka_msi_domain_init(struct mokka_host *host)
{
	struct irq_domain_info info = {
		.size = 1,
		.hwirq_max = 1,
		.ops = &mokka_msi_domain_ops,
		.domain_flags = IRQ_DOMAIN_FLAG_ISOLATED_MSI,
	};
	struct irq_domain *domain;

	host->msi_fwnode = irq_domain_alloc_named_fwnode("mokka-msi");
	if (!host->msi_fwnode)
		return -ENOMEM;

	info.fwnode = host->msi_fwnode;
	domain = irq_domain_instantiate(&info);
	if (IS_ERR(domain)) {
		irq_domain_free_fwnode(host->msi_fwnode);
		return PTR_ERR(domain);
	}
	host->msi_domain = domain;
	return 0;
}

static void mokka_msi_domain_exit(struct mokka_host *host)
{
	irq_domain_remove(host->msi_domain);
	irq_domain_free_fwnode(host->msi_fwnode);
}

bool mokka_host_owns(struct pci_bus *bus)
{
	return mokka_host && bus->ops == &mokka_pci_ops;
}

bool mokka_host_is_grace(struct pci_dev *pdev)
{
	struct mokka_gpu *gpu = mokka_gpu(pdev->bus, pdev->devfn);

	return gpu && gpu->grace;
}

u64 mokka_host_cxl_dpa_size(struct pci_dev *pdev)
{
	struct mokka_gpu *gpu = mokka_gpu(pdev->bus, pdev->devfn);

	return gpu ? gpu->cxl_dpa_size : 0;
}

struct mokka_store *mokka_host_store(struct pci_dev *pdev)
{
	struct mokka_gpu *gpu = mokka_gpu(pdev->bus, pdev->devfn);

	return gpu ? &gpu->store : NULL;
}

/*
 * Any driver that matches NVIDIA's vendor ID would otherwise get to probe the
 * simulated GPUs first. nouveau does, fails, and leaves the device enabled,
 * which a VMM launcher reads as the device being in use. Devices are added to
 * the bus before drivers are matched, so the override set here is in time.
 */
static int mokka_claim_device(struct notifier_block *nb, unsigned long action,
			      void *data)
{
	struct device *dev = data;

	if (action == BUS_NOTIFY_ADD_DEVICE && mokka_host &&
	    pci_domain_nr(to_pci_dev(dev)->bus) == mokka_host->domain)
		device_set_driver_override(dev, MOKKA_VFIO_DRIVER_NAME);
	return NOTIFY_DONE;
}

static struct notifier_block mokka_claim_nb = {
	.notifier_call = mokka_claim_device,
};

int mokka_host_init(struct device *parent, const u16 *device_ids,
		    unsigned int gpus, u64 bar1_size)
{
	struct pci_host_bridge *bridge;
	struct mokka_host *host;
	u64 window = 0, align = MOKKA_BAR4_SIZE, lowest = SZ_4G;
	unsigned int i, n = 0, ndev = 0, modules = 0;
	int ret;

	for (i = 0; i < gpus; i++)
		ndev += mokka_model(device_ids[i])->functions ?: 1;

	host = kzalloc(struct_size(host, gpus, ndev), GFP_KERNEL);
	if (!host)
		return -ENOMEM;

	spin_lock_init(&host->lock);
	host->ngpus = ndev;
	for (i = 0; i < gpus; i++) {
		const struct mokka_model *model = mokka_model(device_ids[i]);
		/* Its one BAR stands in for the block a GPU's BARs take. */
		u64 bar1 = model->fabric ? model->bar1_size :
					   bar1_size ?: model->bar1_size;
		unsigned int fn;

		if (model->fabric)
			dev_info(parent, "slot %u: %04x (%s)\n", i + 1,
				 device_ids[i], model->name);
		else
			dev_info(parent,
				 "slot %u: %04x (%s), %llu MiB framebuffer BAR\n",
				 i + 1, device_ids[i], model->name, bar1 >> 20);

		for (fn = 0; fn < (model->functions ?: 1); fn++) {
			struct mokka_gpu *gpu = &host->gpus[n++];

			gpu->devfn = PCI_DEVFN(i + 1, fn);
			gpu->fabric = model->fabric;
			if (!model->fabric)
				gpu->module = ++modules;
			mokka_gpu_init(gpu, model, device_ids[i], bar1);
			gpu->model = model;
			gpu->bar1_size = bar1;
			gpu->cxl_dpa_size = model->cxl_dpa_size;
			gpu->grace = model->grace;
			xa_init(&gpu->store.pages);
			gpu->store.boot_complete = model->boot_complete;
			gpu->store.boot0 = model->boot0;
			mokka_fsp_init(&gpu->store.fsp, model->mailbox,
				       model->cc_reg, !model->fabric,
				       model->ppcie_bit);
		}
		/*
		 * A VMM that gives a guest the host's addresses on Grace keeps
		 * the upper half of the guest's PCI window, from 96 TiB up,
		 * for them and lets firmware allocate below. It leaves a host
		 * address outside that half to the guest to reassign.
		 */
		if (model->grace)
			lowest = MOKKA_GRACE_MMIO_BASE;
		align = max(align, bar1);
	}
	gpus = ndev;
	for (i = 0; i < gpus; i++) {
		struct mokka_gpu *gpu = &host->gpus[i];

		if (!gpu->fabric)
			continue;
		gpu->store.fabric_gpus = modules;
		if (!gpu->model->sw_mng)
			continue;
		mokka_gpu_vpd(gpu, gpu->model->name,
			      PCI_FUNC(gpu->devfn) < gpu->model->sw_mng, modules);
		/* A port GUID nobody else has: Mellanox's prefix, and the address. */
		gpu->store.cx = mokka_cx_alloc(0x0002c90300a1b200ULL | gpu->devfn);
		if (!gpu->store.cx) {
			ret = -ENOMEM;
			goto err_free;
		}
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
	ret = allocate_resource(&iomem_resource, &host->mem, window, lowest,
				iomem_resource.end, align, NULL, NULL);
	if (ret && lowest == MOKKA_GRACE_MMIO_BASE) {
		/*
		 * Not a Grace machine: its address space ends below where
		 * Grace has its PCIe memory. The GPUs still work, they only
		 * cannot be given their host addresses in a guest.
		 */
		dev_notice(parent,
			   "no room at %llu TiB, the GPUs are not at Grace addresses\n",
			   MOKKA_GRACE_MMIO_BASE >> 40);
		ret = allocate_resource(&iomem_resource, &host->mem, window,
					SZ_4G, iomem_resource.end, align, NULL,
					NULL);
	}
	if (ret) {
		dev_err(parent,
			"no room for %llu MiB of BARs, try a smaller bar1_size\n",
			window >> 20);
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

	ret = mokka_msi_domain_init(host);
	if (ret)
		goto err_mem;

	/*
	 * Kata, among others, parses the domain of a PCI address as 16 bits.
	 * Stay within that, and at the top of it, away from the segments that
	 * firmware numbers from zero.
	 */
	host->domain = pci_bus_find_emul_domain_nr(0, 0xff00, U16_MAX);
	if (host->domain < 0) {
		ret = host->domain;
		goto err_msi;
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
	dev_set_msi_domain(&bridge->dev, host->msi_domain);
	bridge->sysdata = &host->sysdata;
	bridge->ops = &mokka_pci_ops;
	pci_add_resource(&bridge->windows, &host->busn);
	pci_add_resource(&bridge->windows, &host->mem);
	host->bridge = bridge;

	mokka_host = host;
	bus_register_notifier(&pci_bus_type, &mokka_claim_nb);
	ret = mokka_host_scan(bridge);
	bus_unregister_notifier(&pci_bus_type, &mokka_claim_nb);
	if (ret) {
		mokka_host = NULL;
		pci_free_host_bridge(bridge);
		goto err_domain_x86;
	}
	return 0;

err_domain_x86:
#if !defined(CONFIG_X86)
	/* The bridge owned the domain number and released it. */
	goto err_msi;
#endif
err_domain:
	pci_bus_release_emul_domain_nr(host->domain);
err_msi:
	mokka_msi_domain_exit(host);
err_mem:
	release_resource(&host->mem);
err_free:
	for (i = 0; i < host->ngpus; i++)
		mokka_store_free(&host->gpus[i].store);
	kfree(host);
	return ret;
}

void mokka_host_exit(void)
{
	struct mokka_host *host = mokka_host;
	unsigned int i;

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
	mokka_msi_domain_exit(host);
	release_resource(&host->mem);
	for (i = 0; i < host->ngpus; i++)
		mokka_store_free(&host->gpus[i].store);
	mokka_host = NULL;
	kfree(host);
}
