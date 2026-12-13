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

# The module is versioned with the Mokka release it ships in.
VERSION ?= $(shell sed -n 's/^version: //p' ../../deployments/nvml-mock/helm/nvml-mock/Chart.yaml)
DKMS_NAME := mokka-pci
DKMS_SOURCE := $(DKMS_NAME)-$(VERSION)
DKMS_TARBALL := $(DKMS_SOURCE).dkms.tar.gz
DKMS_TREE ?= /usr/src
DKMS_FILES := Makefile $(wildcard *.c *.h)

.PHONY: all clean dkms-tarball dkms-install dkms-uninstall
all:
	$(MAKE) -C $(KERNEL_BUILD) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KERNEL_BUILD) M=$(CURDIR) clean
	rm -rf $(DKMS_NAME)-*/ $(DKMS_NAME)-*.dkms.tar.gz

# The source tree DKMS expects: the sources, the licence they are under and a
# dkms.conf that carries the version.
$(DKMS_SOURCE): $(DKMS_FILES) dkms.conf.in ../../LICENSES/GPL-2.0-only.txt
	rm -rf $@ && mkdir $@
	cp $(DKMS_FILES) $@/
	cp ../../LICENSES/GPL-2.0-only.txt $@/COPYING
	sed 's/@VERSION@/$(VERSION)/' dkms.conf.in > $@/dkms.conf

# Unpacked under /usr/src, this is what "dkms install mokka-pci/<version>"
# builds from.
dkms-tarball: $(DKMS_SOURCE)
	tar -czf $(DKMS_TARBALL) --owner=0 --group=0 $(DKMS_SOURCE)

dkms-install: $(DKMS_SOURCE)
	rm -rf $(DKMS_TREE)/$(DKMS_SOURCE)
	cp -r $(DKMS_SOURCE) $(DKMS_TREE)/
	dkms install $(DKMS_NAME)/$(VERSION)

dkms-uninstall:
	-dkms remove $(DKMS_NAME)/$(VERSION) --all
	rm -rf $(DKMS_TREE)/$(DKMS_SOURCE)
endif
