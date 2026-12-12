/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION */

#ifndef MOKKA_H
#define MOKKA_H

#include <linux/mm_types.h>
#include <linux/pci.h>
#include <linux/spinlock.h>
#include <linux/xarray.h>

#define MOKKA_MAX_GPUS 16

struct device;
struct mokka_cx;

#define MOKKA_VFIO_DRIVER_NAME "mokka-vfio-pci"

int mokka_host_init(struct device *parent, const u16 *device_ids,
		    unsigned int gpus, u64 bar1_size);
void mokka_host_exit(void);
bool mokka_host_owns(struct pci_bus *bus);
u64 mokka_host_cxl_dpa_size(struct pci_dev *pdev);
bool mokka_host_is_grace(struct pci_dev *pdev);

enum mokka_fsp_mailbox {
	MOKKA_FSP_NONE,
	MOKKA_FSP_EMEM,
	MOKKA_FSP_MNOC,
};

#define MOKKA_FSP_KNOBS 7
#define MOKKA_FSP_EMEM_WORDS 256
#define MOKKA_FSP_MSG_WORDS 8

/* See fsp.c. The settings last as long as the module stays loaded. */
struct mokka_fsp {
	spinlock_t lock;
	enum mokka_fsp_mailbox mailbox;
	/* BAR0 offset of the register firmware reports the mode in. */
	u32 cc_reg;
	/* Whether there is a mode at all, which an NVSwitch has not. */
	bool cc;
	/* The bit of that register that says protected PCIe is on, if any. */
	u32 ppcie_bit;
	/* The mode firmware came up in at the last reset. */
	u32 cc_state;
	u16 knobs[MOKKA_FSP_KNOBS];

	u32 emem[MOKKA_FSP_EMEM_WORDS];
	u32 ememc;
	u32 emem_at;
	u32 queue_head;
	u32 queue_tail;
	u32 msgq_head;
	u32 msgq_tail;

	u32 cmd[MOKKA_FSP_MSG_WORDS];
	unsigned int cmd_len;
	unsigned int cmd_expected;
	u32 resp[MOKKA_FSP_MSG_WORDS];
	unsigned int resp_len;
	unsigned int resp_at;
	u32 info_send;
};

/*
 * A GPU's BAR memory: pages by BAR and page index, present only once touched.
 * It belongs to the GPU and not to whoever has the device open, so that it can
 * be reached while nobody has.
 */
struct mokka_store {
	struct xarray pages;
	atomic_t nr_pages;
	/* BAR0 offset of the register that says firmware has booted, or 0. */
	u32 boot_complete;
	/* What the first register reads as, where a tool tells chips apart by it. */
	u32 boot0;
	/* On a switch or a switch-management device, the GPUs of its board. */
	u32 fabric_gpus;
	struct mokka_fsp fsp;
	/* Set for a ConnectX, whose BAR0 is its firmware and not memory. */
	struct mokka_cx *cx;
};

/* See connectx.c. */
#define MOKKA_CX_VECTORS 32
#define MOKKA_CX_MSIX_TABLE SZ_8M
#define MOKKA_CX_MSIX_PBA (SZ_8M + SZ_4K)

struct mokka_cx *mokka_cx_alloc(u64 guid);
void mokka_cx_reset(struct mokka_cx *cx);
void mokka_cx_free(struct mokka_cx *cx);
ssize_t mokka_cx_rw(struct mokka_cx *cx, struct device *dev, char __user *buf,
		    size_t count, loff_t off, bool write);
long mokka_cx_set_irqs(struct mokka_cx *cx, unsigned long arg);

struct mokka_store *mokka_host_store(struct pci_dev *pdev);
void mokka_store_free(struct mokka_store *store);
__le32 *mokka_store_reg(struct mokka_store *store, u32 off);
void mokka_store_show_mode(struct mokka_store *store);

void mokka_fsp_init(struct mokka_fsp *fsp, enum mokka_fsp_mailbox mailbox,
		    u32 cc_reg, bool cc, u32 ppcie_bit);
void mokka_fsp_reset(struct mokka_fsp *fsp);
bool mokka_fsp_traps(const struct mokka_fsp *fsp, pgoff_t pgoff);
vm_fault_t mokka_fsp_fault(struct mokka_store *store, struct vm_fault *vmf);

int mokka_iommu_init(struct device *parent);
void mokka_iommu_exit(void);
struct page *mokka_iommu_page(struct device *dev, u64 iova);

int mokka_vfio_init(void);
void mokka_vfio_exit(void);
void mokka_vfio_sysfs_attach(struct pci_dev *pdev);

#endif
