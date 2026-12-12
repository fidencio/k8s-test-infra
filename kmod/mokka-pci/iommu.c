// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION

/*
 * An IOMMU that translates nothing. VFIO and IOMMUFD only assign a device that
 * sits behind an IOMMU, and the simulated GPUs never perform DMA, so recording
 * the mappings is all that is needed.
 */

#include <linux/iommu.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/xarray.h>

#include "mokka.h"

struct mokka_domain {
	struct iommu_domain domain;
	struct xarray pfns;
};

static struct iommu_device mokka_iommu;
/* The domain each device is attached to, by the device's address. */
static DEFINE_XARRAY(mokka_attached);

static struct mokka_domain *to_mokka_domain(struct iommu_domain *domain)
{
	return container_of(domain, struct mokka_domain, domain);
}

static int mokka_attach_dev(struct iommu_domain *domain, struct device *dev,
			    struct iommu_domain *old)
{
	return xa_err(xa_store(&mokka_attached, (unsigned long)dev,
			       to_mokka_domain(domain), GFP_KERNEL));
}

static int mokka_block_dev(struct iommu_domain *domain, struct device *dev,
			   struct iommu_domain *old)
{
	xa_erase(&mokka_attached, (unsigned long)dev);
	return 0;
}

/*
 * The page a device's owner has mapped at an address, for the one kind of
 * device here that reads and writes its driver's memory. The owner keeps the
 * page pinned for as long as it is mapped.
 */
struct page *mokka_iommu_page(struct device *dev, u64 iova)
{
	struct mokka_domain *md = xa_load(&mokka_attached, (unsigned long)dev);
	void *entry;

	if (!md)
		return NULL;
	entry = xa_load(&md->pfns, iova >> PAGE_SHIFT);
	if (!entry || !pfn_valid(xa_to_value(entry)))
		return NULL;
	return pfn_to_page(xa_to_value(entry));
}

static int mokka_map_pages(struct iommu_domain *domain, unsigned long iova,
			   phys_addr_t paddr, size_t pgsize, size_t pgcount,
			   int prot, gfp_t gfp, size_t *mapped)
{
	struct mokka_domain *md = to_mokka_domain(domain);
	void *old;

	for (; pgcount; pgcount--) {
		old = xa_store(&md->pfns, iova >> PAGE_SHIFT,
			       xa_mk_value(paddr >> PAGE_SHIFT), gfp);
		if (xa_is_err(old))
			return xa_err(old);
		iova += PAGE_SIZE;
		paddr += PAGE_SIZE;
		*mapped += PAGE_SIZE;
	}
	return 0;
}

static size_t mokka_unmap_pages(struct iommu_domain *domain, unsigned long iova,
				size_t pgsize, size_t pgcount,
				struct iommu_iotlb_gather *gather)
{
	struct mokka_domain *md = to_mokka_domain(domain);
	size_t unmapped = 0;

	for (; pgcount; pgcount--) {
		if (!xa_erase(&md->pfns, iova >> PAGE_SHIFT))
			break;
		iova += PAGE_SIZE;
		unmapped += PAGE_SIZE;
	}
	return unmapped;
}

/* IOMMUFD and VFIO read the pinned pages back from here to unpin them. */
static phys_addr_t mokka_iova_to_phys(struct iommu_domain *domain,
				      dma_addr_t iova)
{
	void *entry = xa_load(&to_mokka_domain(domain)->pfns, iova >> PAGE_SHIFT);

	if (!entry)
		return 0;
	return ((phys_addr_t)xa_to_value(entry) << PAGE_SHIFT) |
	       (iova & ~PAGE_MASK);
}

static void mokka_domain_free(struct iommu_domain *domain)
{
	struct mokka_domain *md = to_mokka_domain(domain);

	xa_destroy(&md->pfns);
	kfree(md);
	module_put(THIS_MODULE);
}

static const struct iommu_domain_ops mokka_paging_ops = {
	.attach_dev = mokka_attach_dev,
	.map_pages = mokka_map_pages,
	.unmap_pages = mokka_unmap_pages,
	.iova_to_phys = mokka_iova_to_phys,
	.free = mokka_domain_free,
};

static const struct iommu_domain_ops mokka_blocking_ops = {
	.attach_dev = mokka_block_dev,
};

static struct iommu_domain mokka_blocking_domain = {
	.type = IOMMU_DOMAIN_BLOCKED,
	.ops = &mokka_blocking_ops,
};

static struct iommu_domain *
mokka_domain_alloc_paging_flags(struct device *dev, u32 flags,
				const struct iommu_user_data *user_data)
{
	struct mokka_domain *md;

	if (flags || user_data)
		return ERR_PTR(-EOPNOTSUPP);

	/*
	 * An IOMMUFD file descriptor keeps its domains alive after the device
	 * is gone, and the core's module reference is per device, not per
	 * domain.
	 */
	if (!try_module_get(THIS_MODULE))
		return ERR_PTR(-ENODEV);

	md = kzalloc(sizeof(*md), GFP_KERNEL);
	if (!md) {
		module_put(THIS_MODULE);
		return ERR_PTR(-ENOMEM);
	}

	xa_init(&md->pfns);
	/* IOMMUFD calls this directly, so the core never fills the type in. */
	md->domain.type = IOMMU_DOMAIN_UNMANAGED;
	md->domain.ops = &mokka_paging_ops;
	md->domain.pgsize_bitmap = PAGE_SIZE;
	md->domain.geometry.aperture_start = 0;
	md->domain.geometry.aperture_end = DMA_BIT_MASK(48);
	md->domain.geometry.force_aperture = true;
	return &md->domain;
}

static bool mokka_capable(struct device *dev, enum iommu_cap cap)
{
	return cap == IOMMU_CAP_CACHE_COHERENCY;
}

/* Called for every device without an IOMMU; only the simulated ones are ours. */
static struct iommu_device *mokka_probe_device(struct device *dev)
{
	if (!dev_is_pci(dev) || !mokka_host_owns(to_pci_dev(dev)->bus))
		return ERR_PTR(-ENODEV);
	return &mokka_iommu;
}

static const struct iommu_ops mokka_iommu_ops = {
	.owner = THIS_MODULE,
	.default_domain = &mokka_blocking_domain,
	.blocked_domain = &mokka_blocking_domain,
	.domain_alloc_paging_flags = mokka_domain_alloc_paging_flags,
	.capable = mokka_capable,
	.probe_device = mokka_probe_device,
	.device_group = generic_device_group,
};

int mokka_iommu_init(struct device *parent)
{
	int ret;

	ret = iommu_device_sysfs_add(&mokka_iommu, parent, NULL, "mokka");
	if (ret)
		return ret;

	/*
	 * No hardware device is passed: devices without firmware IOMMU
	 * description are only offered to an IOMMU that has no fwnode.
	 */
	ret = iommu_device_register(&mokka_iommu, &mokka_iommu_ops, NULL);
	if (ret)
		iommu_device_sysfs_remove(&mokka_iommu);
	return ret;
}

void mokka_iommu_exit(void)
{
	iommu_device_unregister(&mokka_iommu);
	iommu_device_sysfs_remove(&mokka_iommu);
	xa_destroy(&mokka_attached);
}
