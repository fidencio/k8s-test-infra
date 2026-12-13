# SPDX-License-Identifier: GPL-2.0-only
# SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION

ifneq ($(KERNELRELEASE),)
obj-m += mokka_pci.o
mokka_pci-y := main.o host.o iommu.o vfio.o fsp.o connectx.o
ifneq ($(MOKKA_VERSION),)
ccflags-y += -DMOKKA_VERSION='"$(MOKKA_VERSION)"'
endif
else
KERNEL_BUILD ?= /lib/modules/$(shell uname -r)/build

.PHONY: all clean
all:
	$(MAKE) -C $(KERNEL_BUILD) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KERNEL_BUILD) M=$(CURDIR) clean
endif
