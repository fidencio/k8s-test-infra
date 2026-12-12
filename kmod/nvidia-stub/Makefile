# SPDX-License-Identifier: GPL-2.0-only
# SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION

obj-m += nvidia.o nvidia-uvm.o

KERNEL_BUILD ?= /lib/modules/$(shell uname -r)/build

# The driver version the stubs claim to be.
DRIVER_VERSION ?= 615.71.09
ccflags-y += -DMOKKA_DRIVER_VERSION='"$(DRIVER_VERSION)"'

all:
	$(MAKE) -C $(KERNEL_BUILD) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KERNEL_BUILD) M=$(CURDIR) clean
