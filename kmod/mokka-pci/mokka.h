/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION */

#ifndef MOKKA_H
#define MOKKA_H

#include <linux/pci.h>

#define MOKKA_MAX_GPUS 16

struct device;

int mokka_host_init(struct device *parent, const u16 *device_ids,
		    unsigned int gpus, u64 bar1_size);
void mokka_host_exit(void);
bool mokka_host_owns(struct pci_bus *bus);

int mokka_iommu_init(struct device *parent);
void mokka_iommu_exit(void);

#endif
