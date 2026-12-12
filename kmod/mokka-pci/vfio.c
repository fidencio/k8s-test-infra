// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION

/*
 * vfio-pci for the simulated GPUs. Everything is left to vfio-pci-core except
 * BAR access: the BARs have addresses but no hardware behind them, so what
 * stands behind them here is ordinary memory, allocated a page at a time as
 * it is touched.
 *
 * The memory is there so that a VMM maps the BARs, as it does for a real GPU,
 * rather than trapping every access: mapping hundreds of gigabytes of BAR is
 * where a VMM's work for these devices is.
 */

#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/uaccess.h>
#include <linux/vfio.h>
#include <linux/vfio_pci_core.h>
#include <linux/xarray.h>

#include "mokka.h"

/*
 * Nothing a guest does with a simulated GPU needs more than a few pages of
 * BAR. The limit is for whoever walks a whole mapping instead, such as an
 * IOMMU mapping of the BAR, which would otherwise allocate all of it.
 */
#define MOKKA_BAR_MAX_PAGES (SZ_64M >> PAGE_SHIFT)

/*
 * CXL Type-2 passthrough, as the VFIO series for it defines it. The series is
 * not merged, so these are its values and not yet the kernel's.
 */
#ifndef VFIO_DEVICE_FLAGS_CXL
#define VFIO_DEVICE_FLAGS_CXL (1 << 9)
#define VFIO_DEVICE_INFO_CAP_CXL 6
struct vfio_device_info_cap_cxl {
	struct vfio_info_cap_header header;
	__u8 hdm_regs_bar_index;
	__u8 reserved[3];
	__u32 flags;
#define VFIO_CXL_CAP_FIRMWARE_COMMITTED (1 << 0)
	__u64 hdm_regs_offset;
	__u32 dpa_region_index;
	__u32 comp_regs_region_index;
};
#define VFIO_REGION_SUBTYPE_CXL 1
#define VFIO_REGION_SUBTYPE_CXL_COMP_REGS 2
#endif

#define MOKKA_CXL_VENDOR_ID 0x1e98
#define MOKKA_CXL_REGION_TYPE (VFIO_REGION_TYPE_PCI_VENDOR_TYPE | MOKKA_CXL_VENDOR_ID)

/*
 * Where the CXL component registers sit: in BAR0, on a page of their own for
 * any page size, with the HDM decoder capability a little way in.
 */
#define MOKKA_CXL_REGS_BAR 0
#define MOKKA_CXL_REGS_OFFSET SZ_64K
#define MOKKA_CXL_REGS_SIZE SZ_4K
#define MOKKA_CXL_HDM_OFFSET 0x100

#define MOKKA_CXL_CAP_ARRAY_ID 0x0001
#define MOKKA_CXL_CAP_ID_HDM 0x0005
#define MOKKA_CXL_HDM_GLOBAL_CTRL 0x04
#define MOKKA_CXL_HDM_GLOBAL_ENABLE BIT(1)
#define MOKKA_CXL_HDM0_BASE_LO 0x10
#define MOKKA_CXL_HDM0_BASE_HI 0x14
#define MOKKA_CXL_HDM0_SIZE_LO 0x18
#define MOKKA_CXL_HDM0_SIZE_HI 0x1c
#define MOKKA_CXL_HDM0_CTRL 0x20
#define MOKKA_CXL_HDM_CTRL_LOCK BIT(8)
#define MOKKA_CXL_HDM_CTRL_COMMIT BIT(9)
#define MOKKA_CXL_HDM_CTRL_COMMITTED BIT(10)

/*
 * A Grace board's GPU reaches its NIC peer to peer by host address, so a
 * guest can only use that if it has BAR1 where the host does. A real GPU does
 * not say where the host has it; this one does, in a register block of its
 * own in BAR0, so that a guest can tell whether its VMM arranged it.
 */
#define MOKKA_HOST_ADDR_OFFSET SZ_128K
#define MOKKA_HOST_ADDR_MAGIC 0x41484f4d /* "MOHA" */
#define MOKKA_FRAMEBUFFER_BAR 2
#define MOKKA_FABRIC_OFFSET SZ_128K
#define MOKKA_FABRIC_MAGIC 0x41464f4d /* "MOFA" */

/*
 * Where host firmware is taken to have put the device memory. Nothing is
 * there; what matters is that it is no address a guest has, so a VMM that
 * leaves the decoder alone hands its guest a decoder it cannot use.
 */
#define MOKKA_CXL_HOST_BASE (0x400ULL << 40)

struct mokka_vfio_device {
	struct vfio_pci_core_device core;
	struct mokka_store *store;
	/* Zero for a device that is not CXL. */
	u64 cxl_dpa_size;
	unsigned int cxl_dpa_region;
	unsigned int cxl_regs_region;
	struct mutex cxl_lock;
};

static struct mokka_vfio_device *to_mokka(struct vfio_device *core_vdev)
{
	return container_of(core_vdev, struct mokka_vfio_device, core.vdev);
}

/* BARs are below 2^52 bytes, so a page index leaves the top bits for the BAR. */
static unsigned long mokka_bar_key(unsigned int bar, pgoff_t pgoff)
{
	return ((unsigned long)bar << 56) | pgoff;
}

/*
 * What the page holds before anybody writes to it: zeroes, and in BAR0 what
 * firmware reports once it has booted.
 */
static void mokka_bar_page_init(struct mokka_store *store, unsigned int bar,
				pgoff_t pgoff, struct page *page)
{
	void *va = page_address(page);
	u32 reg;

	clear_page(va);
	if (bar)
		return;

	if (!pgoff)
		*(__le32 *)va = cpu_to_le32(store->boot0);
	/*
	 * A real switch knows what is wired to it. This one says how many GPUs
	 * the board has, for whatever stands in for the fabric manager in the
	 * VM the switch is given to, which sees no GPU.
	 */
	if (store->fabric_gpus && pgoff == MOKKA_FABRIC_OFFSET >> PAGE_SHIFT) {
		__le32 *regs = va + offset_in_page(MOKKA_FABRIC_OFFSET);

		regs[0] = cpu_to_le32(MOKKA_FABRIC_MAGIC);
		regs[1] = cpu_to_le32(store->fabric_gpus);
	}
	if (!store->boot_complete)
		return;
	reg = store->boot_complete;
	if (pgoff == reg >> PAGE_SHIFT)
		*(__le32 *)(va + offset_in_page(reg)) = cpu_to_le32(0xff);
	reg = store->fsp.cc_reg;
	if (pgoff == reg >> PAGE_SHIFT)
		*(__le32 *)(va + offset_in_page(reg)) =
			cpu_to_le32(store->fsp.cc_state);
}

static struct page *mokka_bar_page(struct mokka_store *store, unsigned int bar,
				   pgoff_t pgoff, bool alloc)
{
	unsigned long key = mokka_bar_key(bar, pgoff);
	struct page *page, *old;

	page = xa_load(&store->pages, key);
	if (page || !alloc)
		return page;

	if (atomic_inc_return(&store->nr_pages) > MOKKA_BAR_MAX_PAGES)
		goto err_count;
	page = alloc_page(GFP_KERNEL_ACCOUNT);
	if (!page)
		goto err_count;
	mokka_bar_page_init(store, bar, pgoff, page);

	old = xa_cmpxchg(&store->pages, key, NULL, page, GFP_KERNEL);
	if (old) {
		/* Lost a race to another toucher, or the store failed. */
		__free_page(page);
		atomic_dec(&store->nr_pages);
		return xa_is_err(old) ? NULL : old;
	}
	return page;

err_count:
	atomic_dec(&store->nr_pages);
	return NULL;
}

/*
 * Returns the GPU to its state before the guest had it. Nothing maps the
 * pages of the device file any more, but BAR0 may still be mapped through
 * sysfs, so its pages are wiped where they are.
 */
static void mokka_bar_reset(struct mokka_store *store)
{
	struct page *page;
	unsigned long key;

	xa_for_each(&store->pages, key, page) {
		if (key >> 56) {
			xa_erase(&store->pages, key);
			__free_page(page);
			atomic_dec(&store->nr_pages);
		} else {
			mokka_bar_page_init(store, 0, key, page);
		}
	}
}

/* A BAR0 register as memory, which is all most of them are. */
__le32 *mokka_store_reg(struct mokka_store *store, u32 off)
{
	struct page *page = mokka_bar_page(store, 0, off >> PAGE_SHIFT, true);

	return page ? page_address(page) + offset_in_page(off) : NULL;
}

/*
 * Firmware has come up in a mode that may be a new one. Called with
 * interrupts off, so a page that is not there is left for its first user to
 * fill in.
 */
void mokka_store_show_mode(struct mokka_store *store)
{
	u32 reg = store->fsp.cc_reg;
	struct page *page;

	if (store->fsp.mailbox == MOKKA_FSP_NONE)
		return;
	page = xa_load(&store->pages, mokka_bar_key(0, reg >> PAGE_SHIFT));
	if (page)
		*(__le32 *)(page_address(page) + offset_in_page(reg)) =
			cpu_to_le32(store->fsp.cc_state);
}

/* For when the GPU is gone, and with it every way to reach the pages. */
void mokka_store_free(struct mokka_store *store)
{
	struct page *page;
	unsigned long key;

	xa_for_each(&store->pages, key, page)
		__free_page(page);
	xa_destroy(&store->pages);
	atomic_set(&store->nr_pages, 0);
	mokka_cx_free(store->cx);
	store->cx = NULL;
}

/*
 * Reads or writes within one page of a region of len bytes; returns the bytes
 * done or an error.
 */
static ssize_t mokka_vfio_region_rw(struct mokka_vfio_device *mdev, u64 len,
				    char __user *buf, size_t count, loff_t pos,
				    bool write)
{
	loff_t off = pos & VFIO_PCI_OFFSET_MASK;
	struct page *page;
	void *va;
	int left;
	unsigned int bar = VFIO_PCI_OFFSET_TO_INDEX(pos);

	if (off >= len)
		return -EINVAL;
	count = min_t(u64, count, len - off);
	count = min_t(size_t, count, PAGE_SIZE - offset_in_page(off));

	/* Only BAR0 pages can be allocated as anything but zeroes. */
	page = mokka_bar_page(mdev->store, bar, off >> PAGE_SHIFT,
			      write || !bar);
	if (!page) {
		if (write || !bar)
			return -ENOMEM;
		return clear_user(buf, count) ? -EFAULT : count;
	}

	va = page_address(page) + offset_in_page(off);
	left = write ? copy_from_user(va, buf, count) :
		       copy_to_user(buf, va, count);
	return left ? -EFAULT : count;
}

static vm_fault_t mokka_vfio_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mokka_vfio_device *mdev = vma->vm_private_data;
	unsigned int index = vma->vm_pgoff >> (VFIO_PCI_OFFSET_SHIFT - PAGE_SHIFT);
	pgoff_t pgoff = vmf->pgoff &
			((1UL << (VFIO_PCI_OFFSET_SHIFT - PAGE_SHIFT)) - 1);
	struct page *page;

	page = mokka_bar_page(mdev->store, index, pgoff, true);
	if (!page)
		return VM_FAULT_SIGBUS;
	return vmf_insert_pfn(vma, vmf->address, page_to_pfn(page));
}

static const struct vm_operations_struct mokka_vfio_vm_ops = {
	.fault = mokka_vfio_fault,
};

/* Maps part of a region of len bytes; the region is the one vma addresses. */
static int mokka_vfio_region_mmap(struct mokka_vfio_device *mdev, u64 len,
				  struct vm_area_struct *vma)
{
	u64 pgoff = vma->vm_pgoff &
		    ((1UL << (VFIO_PCI_OFFSET_SHIFT - PAGE_SHIFT)) - 1);

	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;
	if (pgoff + vma_pages(vma) > len >> PAGE_SHIFT)
		return -EINVAL;

	/*
	 * What a real BAR mapping is: I/O memory that is neither pinned nor
	 * dumped, so that users who tell the two apart take the same path.
	 */
	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_private_data = mdev;
	vma->vm_ops = &mokka_vfio_vm_ops;
	return 0;
}

/* The component registers are a page of BAR0, so both views are one memory. */
static __le32 *mokka_cxl_regs(struct mokka_vfio_device *mdev)
{
	struct page *page = mokka_bar_page(mdev->store, MOKKA_CXL_REGS_BAR,
					   MOKKA_CXL_REGS_OFFSET >> PAGE_SHIFT,
					   true);

	return page ? page_address(page) + offset_in_page(MOKKA_CXL_REGS_OFFSET) :
		      NULL;
}

/*
 * The registers as host firmware leaves them: one HDM decoder, committed and
 * locked over the whole of the device memory.
 */
static int mokka_cxl_reset_regs(struct mokka_vfio_device *mdev)
{
	__le32 *regs = mokka_cxl_regs(mdev);
	__le32 *hdm;

	if (!regs)
		return -ENOMEM;
	hdm = (void *)regs + MOKKA_CXL_HDM_OFFSET;

	memset(regs, 0, MOKKA_CXL_REGS_SIZE);
	/* Capability array header: one capability follows. */
	regs[0] = cpu_to_le32(MOKKA_CXL_CAP_ARRAY_ID | 1 << 16 | 1 << 20 | 1 << 24);
	regs[1] = cpu_to_le32(MOKKA_CXL_CAP_ID_HDM | 1 << 16 |
			      MOKKA_CXL_HDM_OFFSET << 20);
	/* A decoder count field of zero means one decoder. */
	hdm[MOKKA_CXL_HDM_GLOBAL_CTRL / 4] = cpu_to_le32(MOKKA_CXL_HDM_GLOBAL_ENABLE);
	hdm[MOKKA_CXL_HDM0_BASE_LO / 4] = cpu_to_le32(lower_32_bits(MOKKA_CXL_HOST_BASE));
	hdm[MOKKA_CXL_HDM0_BASE_HI / 4] = cpu_to_le32(upper_32_bits(MOKKA_CXL_HOST_BASE));
	hdm[MOKKA_CXL_HDM0_SIZE_LO / 4] = cpu_to_le32(lower_32_bits(mdev->cxl_dpa_size));
	hdm[MOKKA_CXL_HDM0_SIZE_HI / 4] = cpu_to_le32(upper_32_bits(mdev->cxl_dpa_size));
	hdm[MOKKA_CXL_HDM0_CTRL / 4] = cpu_to_le32(MOKKA_CXL_HDM_CTRL_COMMITTED |
						    MOKKA_CXL_HDM_CTRL_LOCK);
	return 0;
}

/* A register write through the shadow region, with a decoder's rules. */
static void mokka_cxl_reg_write(__le32 *regs, unsigned int off, u32 val)
{
	__le32 *hdm = (void *)regs + MOKKA_CXL_HDM_OFFSET;
	bool locked = le32_to_cpu(hdm[MOKKA_CXL_HDM0_CTRL / 4]) &
		      MOKKA_CXL_HDM_CTRL_LOCK;

	switch (off) {
	case MOKKA_CXL_HDM_OFFSET + MOKKA_CXL_HDM0_BASE_LO:
		val &= 0xf0000000;
		fallthrough;
	case MOKKA_CXL_HDM_OFFSET + MOKKA_CXL_HDM0_BASE_HI:
		if (!locked)
			regs[off / 4] = cpu_to_le32(val);
		break;
	case MOKKA_CXL_HDM_OFFSET + MOKKA_CXL_HDM0_CTRL:
		/* Committing takes effect at once; there is nothing to wait for. */
		val &= MOKKA_CXL_HDM_CTRL_LOCK | MOKKA_CXL_HDM_CTRL_COMMIT;
		if (val & MOKKA_CXL_HDM_CTRL_COMMIT)
			val |= MOKKA_CXL_HDM_CTRL_COMMITTED;
		regs[off / 4] = cpu_to_le32(val);
		break;
	default:
		/* Everything else is as firmware left it. */
		break;
	}
}

static ssize_t mokka_cxl_regs_rw(struct vfio_pci_core_device *vdev,
				 char __user *buf, size_t count, loff_t *ppos,
				 bool iswrite)
{
	struct mokka_vfio_device *mdev = to_mokka(&vdev->vdev);
	loff_t off = *ppos & VFIO_PCI_OFFSET_MASK;
	__le32 *regs;
	__le32 val;
	int ret = 0;

	/* Registers are 32 bits wide and accessed whole. */
	if (count != sizeof(val) || off % sizeof(val) ||
	    off + sizeof(val) > MOKKA_CXL_REGS_SIZE)
		return -EINVAL;

	mutex_lock(&mdev->cxl_lock);
	regs = mokka_cxl_regs(mdev);
	if (!regs) {
		ret = -ENOMEM;
	} else if (iswrite) {
		if (copy_from_user(&val, buf, sizeof(val)))
			ret = -EFAULT;
		else
			mokka_cxl_reg_write(regs, off, le32_to_cpu(val));
	} else {
		val = regs[off / 4];
		if (copy_to_user(buf, &val, sizeof(val)))
			ret = -EFAULT;
	}
	mutex_unlock(&mdev->cxl_lock);
	if (ret)
		return ret;

	*ppos += count;
	return count;
}

static ssize_t mokka_cxl_dpa_rw(struct vfio_pci_core_device *vdev,
				char __user *buf, size_t count, loff_t *ppos,
				bool iswrite)
{
	struct mokka_vfio_device *mdev = to_mokka(&vdev->vdev);
	ssize_t done;

	done = mokka_vfio_region_rw(mdev, mdev->cxl_dpa_size, buf, count,
				    *ppos, iswrite);
	if (done > 0)
		*ppos += done;
	return done;
}

static int mokka_cxl_dpa_mmap(struct vfio_pci_core_device *vdev,
			      struct vfio_pci_region *region,
			      struct vm_area_struct *vma)
{
	struct mokka_vfio_device *mdev = to_mokka(&vdev->vdev);

	return mokka_vfio_region_mmap(mdev, mdev->cxl_dpa_size, vma);
}

static void mokka_cxl_region_release(struct vfio_pci_core_device *vdev,
				     struct vfio_pci_region *region)
{
}

static const struct vfio_pci_regops mokka_cxl_dpa_ops = {
	.rw = mokka_cxl_dpa_rw,
	.mmap = mokka_cxl_dpa_mmap,
	.release = mokka_cxl_region_release,
};

static const struct vfio_pci_regops mokka_cxl_regs_ops = {
	.rw = mokka_cxl_regs_rw,
	.release = mokka_cxl_region_release,
};

static int mokka_host_addr_open(struct mokka_vfio_device *mdev)
{
	struct pci_dev *pdev = mdev->core.pdev;
	u64 addr = pci_resource_start(pdev, MOKKA_FRAMEBUFFER_BAR);
	struct page *page;
	__le32 *regs;

	if (!mokka_host_is_grace(pdev))
		return 0;

	page = mokka_bar_page(mdev->store, 0,
			      MOKKA_HOST_ADDR_OFFSET >> PAGE_SHIFT, true);
	if (!page)
		return -ENOMEM;
	regs = page_address(page) + offset_in_page(MOKKA_HOST_ADDR_OFFSET);
	regs[0] = cpu_to_le32(MOKKA_HOST_ADDR_MAGIC);
	regs[1] = cpu_to_le32(lower_32_bits(addr));
	regs[2] = cpu_to_le32(upper_32_bits(addr));
	return 0;
}

/* The device regions vfio-pci-core drops on close, so they are set up on open. */
static int mokka_cxl_open(struct mokka_vfio_device *mdev)
{
	struct vfio_pci_core_device *vdev = &mdev->core;
	int ret;

	mdev->cxl_dpa_size = mokka_host_cxl_dpa_size(vdev->pdev);
	if (!mdev->cxl_dpa_size)
		return 0;

	ret = mokka_cxl_reset_regs(mdev);
	if (ret)
		return ret;

	mdev->cxl_dpa_region = VFIO_PCI_NUM_REGIONS + vdev->num_regions;
	ret = vfio_pci_core_register_dev_region(vdev, MOKKA_CXL_REGION_TYPE,
			VFIO_REGION_SUBTYPE_CXL, &mokka_cxl_dpa_ops,
			mdev->cxl_dpa_size,
			VFIO_REGION_INFO_FLAG_READ | VFIO_REGION_INFO_FLAG_WRITE |
			VFIO_REGION_INFO_FLAG_MMAP, NULL);
	if (ret)
		return ret;

	mdev->cxl_regs_region = VFIO_PCI_NUM_REGIONS + vdev->num_regions;
	return vfio_pci_core_register_dev_region(vdev, MOKKA_CXL_REGION_TYPE,
			VFIO_REGION_SUBTYPE_CXL_COMP_REGS, &mokka_cxl_regs_ops,
			MOKKA_CXL_REGS_SIZE,
			VFIO_REGION_INFO_FLAG_READ | VFIO_REGION_INFO_FLAG_WRITE,
			NULL);
}

/*
 * The device info, with what marks a CXL device added to it: the flag, and
 * the capability that says where its memory and its decoder are.
 */
static long mokka_cxl_get_info(struct mokka_vfio_device *mdev,
			       unsigned long arg)
{
	struct vfio_device_info_cap_cxl cap = {
		.header.id = VFIO_DEVICE_INFO_CAP_CXL,
		.header.version = 1,
		.hdm_regs_bar_index = MOKKA_CXL_REGS_BAR,
		.flags = VFIO_CXL_CAP_FIRMWARE_COMMITTED,
		.hdm_regs_offset = MOKKA_CXL_REGS_OFFSET,
		.dpa_region_index = mdev->cxl_dpa_region,
		.comp_regs_region_index = mdev->cxl_regs_region,
	};
	void __user *uarg = (void __user *)arg;
	struct vfio_device_info info;
	u32 argsz, need = sizeof(info) + sizeof(cap);
	long ret;

	if (get_user(argsz, (u32 __user *)uarg))
		return -EFAULT;

	ret = vfio_pci_core_ioctl(&mdev->core.vdev, VFIO_DEVICE_GET_INFO, arg);
	if (ret)
		return ret;

	/* A caller that only wants the fixed part learns how much there is. */
	memset(&info, 0, sizeof(info));
	if (copy_from_user(&info, uarg, min_t(u32, argsz, sizeof(info))))
		return -EFAULT;
	info.flags |= VFIO_DEVICE_FLAGS_CXL | VFIO_DEVICE_FLAGS_CAPS;
	if (argsz < need) {
		info.argsz = need;
		info.cap_offset = 0;
	} else {
		info.argsz = need;
		info.cap_offset = sizeof(info);
		if (copy_to_user(uarg + sizeof(info), &cap, sizeof(cap)))
			return -EFAULT;
	}
	if (copy_to_user(uarg, &info, min_t(u32, argsz, sizeof(info))))
		return -EFAULT;
	return 0;
}

static long mokka_vfio_ioctl(struct vfio_device *core_vdev, unsigned int cmd,
			     unsigned long arg)
{
	struct mokka_vfio_device *mdev = to_mokka(core_vdev);
	long ret;

	if (cmd == VFIO_DEVICE_GET_INFO && mdev->cxl_dpa_size)
		return mokka_cxl_get_info(mdev, arg);
	if (cmd == VFIO_DEVICE_SET_IRQS && mdev->store->cx) {
		ret = mokka_cx_set_irqs(mdev->store->cx, arg);
		if (ret != -ENOTTY)
			return ret;
	}
	return vfio_pci_core_ioctl(core_vdev, cmd, arg);
}

static int mokka_vfio_init_dev(struct vfio_device *core_vdev)
{
	struct mokka_vfio_device *mdev = to_mokka(core_vdev);

	mdev->store = mokka_host_store(to_pci_dev(core_vdev->dev));
	if (!mdev->store)
		return -ENODEV;
	mutex_init(&mdev->cxl_lock);
	return vfio_pci_core_init_dev(core_vdev);
}

static int mokka_vfio_open_device(struct vfio_device *core_vdev)
{
	struct mokka_vfio_device *mdev = to_mokka(core_vdev);
	int ret;

	ret = vfio_pci_core_enable(&mdev->core);
	if (ret)
		return ret;

	ret = mokka_host_addr_open(mdev) ?: mokka_cxl_open(mdev);
	if (ret) {
		vfio_pci_core_disable(&mdev->core);
		mokka_bar_reset(mdev->store);
		return ret;
	}

	/* So that a VMM does not offer its guest a mapping it will not get. */
	if (mdev->store->cx)
		mdev->core.bar_mmap_supported[0] = false;

	vfio_pci_core_finish_enable(&mdev->core);
	return 0;
}

static void mokka_vfio_close_device(struct vfio_device *core_vdev)
{
	struct mokka_store *store = to_mokka(core_vdev)->store;

	vfio_pci_core_close_device(core_vdev);
	mokka_bar_reset(store);
	if (store->cx)
		mokka_cx_reset(store->cx);
}

/*
 * Host tools reach BAR0 through the resource0 file in sysfs, whoever the GPU
 * is bound to. The PCI core's file maps the BAR's address, which has nothing
 * behind it, so the file is served from the same pages the guest sees.
 */
static struct mokka_store *mokka_sysfs_store(struct kobject *kobj)
{
	return mokka_host_store(to_pci_dev(kobj_to_dev(kobj)));
}

static ssize_t mokka_sysfs_rw(struct kobject *kobj, char *buf, loff_t off,
			      size_t count, bool write)
{
	struct mokka_store *store = mokka_sysfs_store(kobj);
	size_t done = 0;

	while (done < count) {
		size_t n = min_t(size_t, count - done,
				 PAGE_SIZE - offset_in_page(off));
		struct page *page = mokka_bar_page(store, 0, off >> PAGE_SHIFT,
						   true);

		if (!page)
			return done ?: -ENOMEM;
		if (write)
			memcpy(page_address(page) + offset_in_page(off),
			       buf + done, n);
		else
			memcpy(buf + done,
			       page_address(page) + offset_in_page(off), n);
		done += n;
		off += n;
	}
	return done;
}

static ssize_t mokka_sysfs_read(struct file *file, struct kobject *kobj,
				const struct bin_attribute *attr, char *buf,
				loff_t off, size_t count)
{
	return mokka_sysfs_rw(kobj, buf, off, count, false);
}

static ssize_t mokka_sysfs_write(struct file *file, struct kobject *kobj,
				 const struct bin_attribute *attr, char *buf,
				 loff_t off, size_t count)
{
	return mokka_sysfs_rw(kobj, buf, off, count, true);
}

static vm_fault_t mokka_sysfs_fault(struct vm_fault *vmf)
{
	struct mokka_store *store = vmf->vma->vm_private_data;
	struct page *page;

	if (mokka_fsp_traps(&store->fsp, vmf->pgoff))
		return mokka_fsp_fault(store, vmf);

	page = mokka_bar_page(store, 0, vmf->pgoff, true);
	if (!page)
		return VM_FAULT_SIGBUS;
	return vmf_insert_pfn(vmf->vma, vmf->address, page_to_pfn(page));
}

static const struct vm_operations_struct mokka_sysfs_vm_ops = {
	.fault = mokka_sysfs_fault,
};

static int mokka_sysfs_mmap(struct file *file, struct kobject *kobj,
			    const struct bin_attribute *attr,
			    struct vm_area_struct *vma)
{
	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;
	if (vma->vm_pgoff + vma_pages(vma) > attr->size >> PAGE_SHIFT)
		return -EINVAL;

	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_private_data = mokka_sysfs_store(kobj);
	vma->vm_ops = &mokka_sysfs_vm_ops;
	return 0;
}

/*
 * The attribute stays the PCI core's, which removes and frees it with the
 * device; only what backs it changes.
 */
void mokka_vfio_sysfs_attach(struct pci_dev *pdev)
{
	struct bin_attribute *attr = pdev->res_attr[0];

	if (!attr)
		return;

	sysfs_remove_bin_file(&pdev->dev.kobj, attr);
	attr->f_mapping = NULL;
	attr->read = mokka_sysfs_read;
	attr->write = mokka_sysfs_write;
	attr->mmap = mokka_sysfs_mmap;
	if (sysfs_create_bin_file(&pdev->dev.kobj, attr)) {
		pci_warn(pdev, "no resource0 file, host tools cannot read the GPU\n");
		pdev->res_attr[0] = NULL;
		kfree(attr);
	}
}

/* Returns the BAR length when pos addresses a BAR, 0 otherwise. */
static resource_size_t mokka_vfio_bar_len(struct mokka_vfio_device *mdev,
					   loff_t pos)
{
	unsigned int index = VFIO_PCI_OFFSET_TO_INDEX(pos);

	if (index > VFIO_PCI_BAR5_REGION_INDEX)
		return 0;
	return pci_resource_len(mdev->core.pdev, index);
}

static ssize_t mokka_vfio_rw(struct vfio_device *core_vdev, char __user *buf,
			     size_t count, loff_t *ppos, bool write)
{
	struct mokka_vfio_device *mdev = to_mokka(core_vdev);
	resource_size_t len = mokka_vfio_bar_len(mdev, *ppos);
	ssize_t done;

	/* Configuration space and the device's own regions are the core's. */
	if (!len)
		return write ? vfio_pci_core_write(core_vdev, buf, count, ppos) :
			       vfio_pci_core_read(core_vdev, buf, count, ppos);

	if (mdev->store->cx && !VFIO_PCI_OFFSET_TO_INDEX(*ppos))
		done = mokka_cx_rw(mdev->store->cx, core_vdev->dev, buf, count,
				   *ppos & VFIO_PCI_OFFSET_MASK, write);
	else
		done = mokka_vfio_region_rw(mdev, len, buf, count, *ppos, write);
	if (done > 0)
		*ppos += done;
	return done;
}

static ssize_t mokka_vfio_read(struct vfio_device *core_vdev, char __user *buf,
			       size_t count, loff_t *ppos)
{
	return mokka_vfio_rw(core_vdev, buf, count, ppos, false);
}

static ssize_t mokka_vfio_write(struct vfio_device *core_vdev,
				const char __user *buf, size_t count,
				loff_t *ppos)
{
	return mokka_vfio_rw(core_vdev, (char __user *)buf, count, ppos, true);
}

static int mokka_vfio_mmap(struct vfio_device *core_vdev,
			   struct vm_area_struct *vma)
{
	struct mokka_vfio_device *mdev = to_mokka(core_vdev);
	resource_size_t len = mokka_vfio_bar_len(mdev,
						 (loff_t)vma->vm_pgoff << PAGE_SHIFT);

	if (!len)
		return vfio_pci_core_mmap(core_vdev, vma);
	if (mdev->store->cx && !VFIO_PCI_OFFSET_TO_INDEX((loff_t)vma->vm_pgoff << PAGE_SHIFT))
		return -EINVAL;
	return mokka_vfio_region_mmap(mdev, len, vma);
}

static const struct vfio_device_ops mokka_vfio_ops = {
	.name = MOKKA_VFIO_DRIVER_NAME,
	.init = mokka_vfio_init_dev,
	.release = vfio_pci_core_release_dev,
	.open_device = mokka_vfio_open_device,
	.close_device = mokka_vfio_close_device,
	.ioctl = mokka_vfio_ioctl,
	.get_region_info_caps = vfio_pci_ioctl_get_region_info,
	.device_feature = vfio_pci_core_ioctl_feature,
	.read = mokka_vfio_read,
	.write = mokka_vfio_write,
	.mmap = mokka_vfio_mmap,
	.request = vfio_pci_core_request,
	.match = vfio_pci_core_match,
	.match_token_uuid = vfio_pci_core_match_token_uuid,
	.bind_iommufd = vfio_iommufd_physical_bind,
	.unbind_iommufd = vfio_iommufd_physical_unbind,
	.attach_ioas = vfio_iommufd_physical_attach_ioas,
	.detach_ioas = vfio_iommufd_physical_detach_ioas,
};

static int mokka_vfio_probe(struct pci_dev *pdev,
			    const struct pci_device_id *id)
{
	struct mokka_vfio_device *mdev;
	int ret;

	/* The ID table matches real devices of these models too; they are not ours. */
	if (!mokka_host_owns(pdev->bus))
		return -ENODEV;

	mdev = vfio_alloc_device(mokka_vfio_device, core.vdev, &pdev->dev,
				 &mokka_vfio_ops);
	if (IS_ERR(mdev))
		return PTR_ERR(mdev);

	/* vfio-pci-core finds its own device here. */
	dev_set_drvdata(&pdev->dev, &mdev->core);
	ret = vfio_pci_core_register_device(&mdev->core);
	if (ret)
		vfio_put_device(&mdev->core.vdev);
	return ret;
}

static void mokka_vfio_remove(struct pci_dev *pdev)
{
	struct vfio_pci_core_device *vdev = dev_get_drvdata(&pdev->dev);

	vfio_pci_core_unregister_device(vdev);
	vfio_put_device(&vdev->vdev);
}

/*
 * Named one by one and override-only, as a vfio variant driver's are: tools
 * that pick a device's vfio driver look it up by device ID in modules.alias.
 * Keep in step with the model table in host.c.
 */
static const struct pci_device_id mokka_vfio_ids[] = {
	{ PCI_DRIVER_OVERRIDE_DEVICE_VFIO(PCI_VENDOR_ID_NVIDIA, 0x1eb8) },
	{ PCI_DRIVER_OVERRIDE_DEVICE_VFIO(PCI_VENDOR_ID_NVIDIA, 0x22a3) },
	{ PCI_DRIVER_OVERRIDE_DEVICE_VFIO(PCI_VENDOR_ID_MELLANOX, 0x1021) },
	{ PCI_DRIVER_OVERRIDE_DEVICE_VFIO(PCI_VENDOR_ID_NVIDIA, 0x20b0) },
	{ PCI_DRIVER_OVERRIDE_DEVICE_VFIO(PCI_VENDOR_ID_NVIDIA, 0x2330) },
	{ PCI_DRIVER_OVERRIDE_DEVICE_VFIO(PCI_VENDOR_ID_NVIDIA, 0x26b9) },
	{ PCI_DRIVER_OVERRIDE_DEVICE_VFIO(PCI_VENDOR_ID_NVIDIA, 0x2901) },
	{ PCI_DRIVER_OVERRIDE_DEVICE_VFIO(PCI_VENDOR_ID_NVIDIA, 0x2941) },
	{ PCI_DRIVER_OVERRIDE_DEVICE_VFIO(PCI_VENDOR_ID_NVIDIA, 0x31c2) },
	{ PCI_DRIVER_OVERRIDE_DEVICE_VFIO(PCI_VENDOR_ID_NVIDIA, 0x3041) },
	{}
};
MODULE_DEVICE_TABLE(pci, mokka_vfio_ids);

static struct pci_driver mokka_vfio_driver = {
	.name = MOKKA_VFIO_DRIVER_NAME,
	.id_table = mokka_vfio_ids,
	.probe = mokka_vfio_probe,
	.remove = mokka_vfio_remove,
	.err_handler = &vfio_pci_core_err_handlers,
	.driver_managed_dma = true,
};

int mokka_vfio_init(void)
{
	return pci_register_driver(&mokka_vfio_driver);
}

void mokka_vfio_exit(void)
{
	pci_unregister_driver(&mokka_vfio_driver);
}
