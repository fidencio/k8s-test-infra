/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION */

#ifndef MOKKA_H
#define MOKKA_H

#include <linux/pci.h>
#include <linux/xarray.h>

#define MOKKA_MAX_GPUS 16

struct device;

#define MOKKA_VFIO_DRIVER_NAME "mokka-vfio-pci"

int mokka_host_init(struct device *parent, const u16 *device_ids,
		    unsigned int gpus, u64 bar1_size);
void mokka_host_exit(void);
bool mokka_host_owns(struct pci_bus *bus);

/*
 * A GPU's BAR memory: pages by BAR and page index, present only once touched.
 * It belongs to the GPU and not to whoever has the device open, so that it can
 * be reached while nobody has.
 */
struct mokka_store {
	struct xarray pages;
	atomic_t nr_pages;
};

struct mokka_store *mokka_host_store(struct pci_dev *pdev);
void mokka_store_free(struct mokka_store *store);

int mokka_iommu_init(struct device *parent);
void mokka_iommu_exit(void);

int mokka_vfio_init(void);
void mokka_vfio_exit(void);
void mokka_vfio_sysfs_attach(struct pci_dev *pdev);

#endif
