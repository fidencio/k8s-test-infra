// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION

/*
 * Stands in for the NVIDIA driver in a guest that was given simulated GPUs.
 * It has the driver's name and the parts of its kernel interface that the
 * userspace bring-up looks for: the bound PCI devices, the character devices
 * and the /proc/driver/nvidia tree. Nothing behind them does any work; the
 * mock NVML library answers every query in userspace.
 */

#include <linux/acpi.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/utsname.h>
#include <linux/uuid.h>

#define NV_MAJOR 195
#define NV_CTL_MINOR 255
#define NV_MAX_GPUS 32

/*
 * The driver being simulated, which the build can set. The mock
 * NVML library reads it back from /sys/module/nvidia/version, so this is the
 * one place the guest's driver version is decided.
 */
#ifndef MOKKA_DRIVER_VERSION
#define MOKKA_DRIVER_VERSION "615.71.09"
#endif

/* The real driver's options are passed on modprobe's command line; accept them. */
static int NVreg_NvLinkDisable;
module_param(NVreg_NvLinkDisable, int, 0444);
static int NVreg_DeviceFileMode;
module_param(NVreg_DeviceFileMode, int, 0444);

/* Product names as Mokka's profiles report them through NVML. */
static const struct {
	u16 device_id;
	const char *name;
} nv_models[] = {
	{ 0x1eb8, "NVIDIA T4" },
	{ 0x20b0, "NVIDIA A100-SXM4-40GB" },
	{ 0x2330, "NVIDIA H100 80GB HBM3" },
	{ 0x26b9, "NVIDIA L40S" },
	{ 0x2901, "NVIDIA B200" },
	{ 0x2941, "NVIDIA GB200" },
	{ 0x31c2, "NVIDIA GB300 NVL" },
	{ 0x3041, "NVIDIA Graphics Device" },
};

static const char *nv_model_name(const struct pci_dev *pdev)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(nv_models); i++)
		if (nv_models[i].device_id == pdev->device)
			return nv_models[i].name;
	return "NVIDIA Graphics Device";
}

struct nv_gpu {
	struct pci_dev *pdev;
	/* On a Grace board: whether BAR1 is where the host has it. */
	bool host_addr_known;
	bool host_addr_kept;
	int minor;
	struct proc_dir_entry *proc;
};

static DEFINE_IDA(nv_minors);
static struct proc_dir_entry *nv_proc, *nv_proc_gpus;

static int nv_open(struct inode *inode, struct file *file)
{
	return 0;
}

static const struct file_operations nv_fops = {
	.owner = THIS_MODULE,
	.open = nv_open,
	.llseek = noop_llseek,
};

/*
 * The real driver leaves its device nodes to userspace, which creates them
 * world accessible. With no real userspace to do that, devtmpfs has to.
 */
static char *nv_devnode(const struct device *dev, umode_t *mode)
{
	if (mode)
		*mode = 0666;
	return NULL;
}

static const struct class nv_class = {
	.name = "nvidia",
	.devnode = nv_devnode,
};

static int nv_version_show(struct seq_file *m, void *v)
{
	seq_printf(m, "NVRM version: NVIDIA UNIX Open Kernel Module for %s  %s  Release Build  (mokka)\n",
		   utsname()->machine, MOKKA_DRIVER_VERSION);
	seq_printf(m, "GCC version:  %s\n", CONFIG_CC_VERSION_TEXT);
	return 0;
}

static int nv_information_show(struct seq_file *m, void *v)
{
	struct nv_gpu *gpu = m->private;

	seq_printf(m, "Model: \t\t %s\n", nv_model_name(gpu->pdev));
	seq_printf(m, "Bus Type: \t PCIe\n");
	seq_printf(m, "Bus Location: \t %s\n", pci_name(gpu->pdev));
	seq_printf(m, "Device Minor: \t %d\n", gpu->minor);
	if (gpu->host_addr_known)
		seq_printf(m, "Peer-to-peer: \t %s\n", gpu->host_addr_kept ?
			   "BAR1 at host address" : "unusable, BAR1 not at host address");
	seq_printf(m, "GPU Excluded:\t No\n");
	return 0;
}

/*
 * The Rubin GPU is a CXL Type-2 device: its memory is reached through a CXL
 * HDM decoder, not a BAR, and the real driver cannot start without it. In a
 * guest that memory is only there if the VMM mapped it and pointed the
 * decoder at a CXL fixed memory window, so that is what is checked here; a
 * VMM that passes the device through as plain PCI leaves the decoder at the
 * host's address, which is in no window the guest was given.
 */
#define NV_CXL_DEVICE_ID 0x3041
/* Where the simulated device has its CXL component registers, in BAR0. */
#define NV_CXL_REGS_OFFSET SZ_64K
#define NV_CXL_REGS_SIZE SZ_4K
#define NV_CXL_CAP_ARRAY_ID 0x0001
#define NV_CXL_CAP_ID_HDM 0x0005
#define NV_CXL_HDM0_BASE_LO 0x10
#define NV_CXL_HDM0_BASE_HI 0x14
#define NV_CXL_HDM0_SIZE_LO 0x18
#define NV_CXL_HDM0_SIZE_HI 0x1c
#define NV_CXL_HDM0_CTRL 0x20
#define NV_CXL_HDM_CTRL_COMMITTED BIT(10)

/* Whether a CXL fixed memory window from the ACPI CEDT holds the range. */
static bool nv_cxl_window_holds(u64 base, u64 size)
{
	struct acpi_table_header *cedt;
	struct acpi_cedt_header *entry;
	void *pos, *end;
	bool held = false;

	if (ACPI_FAILURE(acpi_get_table(ACPI_SIG_CEDT, 0, &cedt)))
		return false;

	end = (void *)cedt + cedt->length;
	for (pos = cedt + 1; pos + sizeof(*entry) <= end; pos += entry->length) {
		struct acpi_cedt_cfmws *window = pos;

		entry = pos;
		if (entry->length < sizeof(*entry))
			break;
		if (entry->type != ACPI_CEDT_TYPE_CFMWS ||
		    entry->length < sizeof(*window))
			continue;
		if (base >= window->base_hpa &&
		    base + size <= window->base_hpa + window->window_size) {
			held = true;
			break;
		}
	}
	acpi_put_table(cedt);
	return held;
}

static int nv_cxl_check(struct pci_dev *pdev)
{
	u32 header, entry = 0, ctrl, pattern = 0x4d4f4b41;
	void __iomem *regs, *hdm;
	u32 *mem;
	u64 base, size;
	int i, ret = 0;

	regs = ioremap(pci_resource_start(pdev, 0) + NV_CXL_REGS_OFFSET,
		       NV_CXL_REGS_SIZE);
	if (!regs)
		return -ENOMEM;

	header = readl(regs);
	if ((header & 0xffff) != NV_CXL_CAP_ARRAY_ID) {
		pci_err(pdev, "no CXL component registers\n");
		ret = -ENXIO;
		goto out;
	}
	for (i = 1; i <= header >> 24; i++) {
		entry = readl(regs + 4 * i);
		if ((entry & 0xffff) == NV_CXL_CAP_ID_HDM)
			break;
	}
	if (i > header >> 24) {
		pci_err(pdev, "no CXL HDM decoder\n");
		ret = -ENXIO;
		goto out;
	}

	hdm = regs + (entry >> 20);
	ctrl = readl(hdm + NV_CXL_HDM0_CTRL);
	base = (u64)readl(hdm + NV_CXL_HDM0_BASE_HI) << 32 |
	       readl(hdm + NV_CXL_HDM0_BASE_LO);
	size = (u64)readl(hdm + NV_CXL_HDM0_SIZE_HI) << 32 |
	       readl(hdm + NV_CXL_HDM0_SIZE_LO);

	if (!(ctrl & NV_CXL_HDM_CTRL_COMMITTED) ||
	    !nv_cxl_window_holds(base, size)) {
		pci_err(pdev, "CXL device memory %#llx+%#llx is in no CXL fixed memory window: the VMM did not set up CXL for this device\n",
			base, size);
		ret = -ENXIO;
		goto out;
	}

	/* Only now is the address known to be the guest's to touch. */
	mem = memremap(base, PAGE_SIZE, MEMREMAP_WB);
	if (!mem) {
		ret = -ENOMEM;
		goto out;
	}
	*mem = pattern;
	if (*mem != pattern) {
		pci_err(pdev, "CXL device memory at %#llx does not hold what is written to it\n",
			base);
		ret = -EIO;
	} else {
		pci_info(pdev, "CXL device memory: %llu MiB at %#llx\n",
			 size >> 20, base);
	}
	memunmap(mem);
out:
	iounmap(regs);
	return ret;
}

/*
 * On a Grace board the GPU and the NIC exchange data peer to peer by host
 * address, with no ATS to translate for a guest, so a guest can only take
 * part with BAR1 at the address the host has it at. The simulated GPU says
 * where that is; the rest of the driver does not depend on it, so the result
 * is reported and not enforced.
 */
#define NV_HOST_ADDR_OFFSET SZ_128K
#define NV_HOST_ADDR_MAGIC 0x41484f4d
#define NV_FRAMEBUFFER_BAR 2

static void nv_host_addr_check(struct nv_gpu *gpu)
{
	struct pci_dev *pdev = gpu->pdev;
	void __iomem *regs;
	u64 host, guest = pci_resource_start(pdev, NV_FRAMEBUFFER_BAR);

	regs = ioremap(pci_resource_start(pdev, 0) + NV_HOST_ADDR_OFFSET, 12);
	if (!regs)
		return;
	if (readl(regs) == NV_HOST_ADDR_MAGIC) {
		host = (u64)readl(regs + 8) << 32 | readl(regs + 4);
		gpu->host_addr_known = true;
		gpu->host_addr_kept = host == guest;
		if (gpu->host_addr_kept)
			pci_info(pdev, "BAR1 at the host's address %#llx\n", host);
		else
			pci_warn(pdev, "BAR1 is at %#llx here and %#llx on the host: peer-to-peer with the NIC cannot work\n",
				 guest, host);
	}
	iounmap(regs);
}

static int nv_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct nv_gpu *gpu;
	struct device *dev;
	int ret;

	gpu = devm_kzalloc(&pdev->dev, sizeof(*gpu), GFP_KERNEL);
	if (!gpu)
		return -ENOMEM;
	gpu->pdev = pdev;

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	if (pdev->device == NV_CXL_DEVICE_ID) {
		ret = nv_cxl_check(pdev);
		if (ret)
			return ret;
	}
	nv_host_addr_check(gpu);

	gpu->minor = ida_alloc_max(&nv_minors, NV_MAX_GPUS - 1, GFP_KERNEL);
	if (gpu->minor < 0)
		return gpu->minor;

	dev = device_create(&nv_class, &pdev->dev, MKDEV(NV_MAJOR, gpu->minor),
			    NULL, "nvidia%d", gpu->minor);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto err_minor;
	}

	gpu->proc = proc_mkdir(pci_name(pdev), nv_proc_gpus);
	if (!gpu->proc ||
	    !proc_create_single_data("information", 0444, gpu->proc,
				     nv_information_show, gpu)) {
		ret = -ENOMEM;
		goto err_dev;
	}

	pci_set_drvdata(pdev, gpu);
	return 0;

err_dev:
	proc_remove(gpu->proc);
	device_destroy(&nv_class, MKDEV(NV_MAJOR, gpu->minor));
err_minor:
	ida_free(&nv_minors, gpu->minor);
	return ret;
}

static void nv_remove(struct pci_dev *pdev)
{
	struct nv_gpu *gpu = pci_get_drvdata(pdev);

	proc_remove(gpu->proc);
	device_destroy(&nv_class, MKDEV(NV_MAJOR, gpu->minor));
	ida_free(&nv_minors, gpu->minor);
}

static const struct pci_device_id nv_ids[] = {
	{ PCI_DEVICE_CLASS(PCI_CLASS_DISPLAY_3D << 8, ~0xff),
	  .vendor = PCI_VENDOR_ID_NVIDIA, .device = PCI_ANY_ID,
	  .subvendor = PCI_ANY_ID, .subdevice = PCI_ANY_ID },
	{ PCI_DEVICE_CLASS(PCI_CLASS_DISPLAY_VGA << 8, ~0xff),
	  .vendor = PCI_VENDOR_ID_NVIDIA, .device = PCI_ANY_ID,
	  .subvendor = PCI_ANY_ID, .subdevice = PCI_ANY_ID },
	{ }
};
MODULE_DEVICE_TABLE(pci, nv_ids);

static struct pci_driver nv_driver = {
	.name = "nvidia",
	.id_table = nv_ids,
	.probe = nv_probe,
	.remove = nv_remove,
};

/*
 * The NVLink switches of an H100 board are PCI functions of their own, and the
 * same module drives them under a second name, for the fabric manager that
 * runs in the VM the switches are given to. As with the GPUs, what is here is
 * what userspace looks for before it asks anything: the bound devices, their
 * character devices and their entries in /proc. Nothing answers an ioctl.
 */
#define NVSW_NAME "nvidia-nvswitch"
#define NVSW_CTL_MINOR 255
#define NVSW_MAX 64

struct nvsw {
	struct pci_dev *pdev;
	int minor;
	u32 board_gpus;
	struct proc_dir_entry *proc;
};

static DEFINE_IDA(nvsw_minors);
static int nvsw_major;
static struct proc_dir_entry *nvsw_proc, *nvsw_proc_devices;

static int nvsw_permissions_show(struct seq_file *m, void *v)
{
	seq_printf(m, "DeviceFileMode: %u\n", 0666);
	return 0;
}

static int nvsw_information_show(struct seq_file *m, void *v)
{
	struct nvsw *sw = m->private;
	struct pci_dev *pdev = sw->pdev;
	uuid_t uuid = {};

	/* No firmware to ask: the address is what tells two switches apart. */
	uuid.b[12] = pci_domain_nr(pdev->bus) >> 8;
	uuid.b[13] = pci_domain_nr(pdev->bus);
	uuid.b[14] = pdev->bus->number;
	uuid.b[15] = pdev->devfn;

	seq_puts(m, "BIOS Version: N/A\n");
	seq_printf(m, "UUID: SWX-%pUB\n", &uuid);
	seq_printf(m, "Physical location ID: %04x\n", 0);
	return 0;
}

/*
 * The real fabric manager learns the board from the switches, by ioctl. The
 * stand-in for it has no such path, so what the simulated switch says about
 * its board is put where a program can read it.
 */
#define NVSW_BOARD_OFFSET SZ_128K
#define NVSW_BOARD_MAGIC 0x41464f4d

static int nvsw_board_show(struct seq_file *m, void *v)
{
	struct nvsw *sw = m->private;

	seq_printf(m, "GPUs: %u\n", sw->board_gpus);
	return 0;
}

static void nvsw_read_board(struct nvsw *sw)
{
	void __iomem *regs;

	regs = ioremap(pci_resource_start(sw->pdev, 0) + NVSW_BOARD_OFFSET, 8);
	if (!regs)
		return;
	if (readl(regs) == NVSW_BOARD_MAGIC)
		sw->board_gpus = readl(regs + 4);
	iounmap(regs);
}

/* The generations the real driver knows; it refuses any other switch. */
static bool nvsw_known(u16 device)
{
	return device == 0x1ae8 || (device >= 0x1af0 && device <= 0x1aff) ||
	       (device >= 0x22a0 && device <= 0x22af);
}

static int nvsw_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device *dev;
	struct nvsw *sw;
	int ret;

	if (!nvsw_known(pdev->device))
		return -EINVAL;

	sw = devm_kzalloc(&pdev->dev, sizeof(*sw), GFP_KERNEL);
	if (!sw)
		return -ENOMEM;
	sw->pdev = pdev;

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	sw->minor = ida_alloc_max(&nvsw_minors, NVSW_MAX - 1, GFP_KERNEL);
	if (sw->minor < 0)
		return sw->minor;

	dev = device_create(&nv_class, &pdev->dev, MKDEV(nvsw_major, sw->minor),
			    NULL, NVSW_NAME "%d", sw->minor);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto err_minor;
	}

	nvsw_read_board(sw);

	sw->proc = proc_mkdir(pci_name(pdev), nvsw_proc_devices);
	if (!sw->proc ||
	    !proc_create_single_data("information", 0444, sw->proc,
				     nvsw_information_show, sw) ||
	    !proc_create_single_data("mokka-board", 0444, sw->proc,
				     nvsw_board_show, sw)) {
		ret = -ENOMEM;
		goto err_dev;
	}

	pci_set_drvdata(pdev, sw);
	return 0;

err_dev:
	proc_remove(sw->proc);
	device_destroy(&nv_class, MKDEV(nvsw_major, sw->minor));
err_minor:
	ida_free(&nvsw_minors, sw->minor);
	return ret;
}

static void nvsw_remove(struct pci_dev *pdev)
{
	struct nvsw *sw = pci_get_drvdata(pdev);

	proc_remove(sw->proc);
	device_destroy(&nv_class, MKDEV(nvsw_major, sw->minor));
	ida_free(&nvsw_minors, sw->minor);
}

static const struct pci_device_id nvsw_ids[] = {
	{ PCI_DEVICE_CLASS(PCI_CLASS_BRIDGE_OTHER << 8, ~0),
	  .vendor = PCI_VENDOR_ID_NVIDIA, .device = PCI_ANY_ID,
	  .subvendor = PCI_ANY_ID, .subdevice = PCI_ANY_ID },
	{ }
};
MODULE_DEVICE_TABLE(pci, nvsw_ids);

static struct pci_driver nvsw_driver = {
	.name = NVSW_NAME,
	.id_table = nvsw_ids,
	.probe = nvsw_probe,
	.remove = nvsw_remove,
};

static int nvsw_init(void)
{
	struct device *ctl;
	int ret;

	nvsw_major = register_chrdev(0, NVSW_NAME, &nv_fops);
	if (nvsw_major < 0)
		return nvsw_major;

	ctl = device_create(&nv_class, NULL, MKDEV(nvsw_major, NVSW_CTL_MINOR),
			    NULL, NVSW_NAME "ctl");
	if (IS_ERR(ctl)) {
		ret = PTR_ERR(ctl);
		goto err_chrdev;
	}

	ret = -ENOMEM;
	nvsw_proc = proc_mkdir("driver/" NVSW_NAME, NULL);
	if (!nvsw_proc)
		goto err_ctl;
	nvsw_proc_devices = proc_mkdir("devices", nvsw_proc);
	if (!nvsw_proc_devices ||
	    !proc_create_single("permissions", 0444, nvsw_proc,
				nvsw_permissions_show))
		goto err_proc;

	ret = pci_register_driver(&nvsw_driver);
	if (ret)
		goto err_proc;
	return 0;

err_proc:
	proc_remove(nvsw_proc);
err_ctl:
	device_destroy(&nv_class, MKDEV(nvsw_major, NVSW_CTL_MINOR));
err_chrdev:
	unregister_chrdev(nvsw_major, NVSW_NAME);
	return ret;
}

static void nvsw_exit(void)
{
	pci_unregister_driver(&nvsw_driver);
	proc_remove(nvsw_proc);
	device_destroy(&nv_class, MKDEV(nvsw_major, NVSW_CTL_MINOR));
	unregister_chrdev(nvsw_major, NVSW_NAME);
}

static int __init nv_init(void)
{
	struct device *ctl;
	int ret;

	ret = register_chrdev(NV_MAJOR, "nvidia", &nv_fops);
	if (ret)
		return ret;

	ret = class_register(&nv_class);
	if (ret)
		goto err_chrdev;

	ctl = device_create(&nv_class, NULL, MKDEV(NV_MAJOR, NV_CTL_MINOR), NULL,
			    "nvidiactl");
	if (IS_ERR(ctl)) {
		ret = PTR_ERR(ctl);
		goto err_class;
	}

	ret = -ENOMEM;
	nv_proc = proc_mkdir("driver/nvidia", NULL);
	if (!nv_proc)
		goto err_ctl;
	nv_proc_gpus = proc_mkdir("gpus", nv_proc);
	if (!nv_proc_gpus ||
	    !proc_create_single("version", 0444, nv_proc, nv_version_show))
		goto err_proc;

	ret = nvsw_init();
	if (ret)
		goto err_proc;

	ret = pci_register_driver(&nv_driver);
	if (ret)
		goto err_nvsw;
	return 0;

err_nvsw:
	nvsw_exit();
err_proc:
	proc_remove(nv_proc);
err_ctl:
	device_destroy(&nv_class, MKDEV(NV_MAJOR, NV_CTL_MINOR));
err_class:
	class_unregister(&nv_class);
err_chrdev:
	unregister_chrdev(NV_MAJOR, "nvidia");
	return ret;
}
module_init(nv_init);

static void __exit nv_exit(void)
{
	pci_unregister_driver(&nv_driver);
	nvsw_exit();
	proc_remove(nv_proc);
	device_destroy(&nv_class, MKDEV(NV_MAJOR, NV_CTL_MINOR));
	class_unregister(&nv_class);
	unregister_chrdev(NV_MAJOR, "nvidia");
}
module_exit(nv_exit);

MODULE_LICENSE("GPL");
MODULE_VERSION(MOKKA_DRIVER_VERSION);
MODULE_DESCRIPTION("Stand-in for the NVIDIA driver on simulated GPUs");
