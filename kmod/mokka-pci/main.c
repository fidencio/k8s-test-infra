// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION

#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/string.h>

#include "mokka.h"

/*
 * One entry per slot rather than a count and a model: the PCI device ID is the
 * only identity a GPU keeps when it is passed through, so it is what tells a
 * guest which model it was given.
 */
static char gpus[5 * MOKKA_MAX_GPUS] = "2330";
module_param_string(gpus, gpus, sizeof(gpus), 0444);
MODULE_PARM_DESC(gpus, "Comma-separated hex PCI device IDs, one simulated GPU each; 22a3 is an NVSwitch, 1021 a ConnectX that manages switches");

static ulong bar1_size;
module_param(bar1_size, ulong, 0444);
MODULE_PARM_DESC(bar1_size, "Framebuffer BAR size in bytes for every GPU instead of its model's, a power of two");

static struct platform_device *mokka_pdev;
static DEFINE_MUTEX(mokka_unplug_lock);

/*
 * The IOMMU core holds a module reference for every device it manages, so the
 * module cannot be unloaded while the simulated GPUs exist. Removing them is
 * therefore a separate step that has to come before rmmod.
 */
static int mokka_unplug_set(const char *val, const struct kernel_param *kp)
{
	mutex_lock(&mokka_unplug_lock);
	mokka_host_exit();
	mutex_unlock(&mokka_unplug_lock);
	return 0;
}

static const struct kernel_param_ops mokka_unplug_ops = {
	.set = mokka_unplug_set,
};
module_param_cb(unplug, &mokka_unplug_ops, NULL, 0200);
MODULE_PARM_DESC(unplug, "Write anything to remove the simulated GPUs before unloading");

static int mokka_parse_gpus(u16 *ids)
{
	char buf[sizeof(gpus)];
	char *rest = buf, *tok;
	int n = 0;

	strscpy(buf, gpus, sizeof(buf));
	while ((tok = strsep(&rest, ",")) != NULL) {
		if (n == MOKKA_MAX_GPUS || kstrtou16(tok, 16, &ids[n]))
			return -EINVAL;
		n++;
	}
	return n;
}

static int __init mokka_init(void)
{
	u16 ids[MOKKA_MAX_GPUS];
	int ngpus;
	int ret;

	ngpus = mokka_parse_gpus(ids);
	if (ngpus < 0)
		return ngpus;
	if (bar1_size && (!is_power_of_2(bar1_size) || bar1_size < SZ_1M))
		return -EINVAL;

	mokka_pdev = platform_device_register_simple("mokka-pci", -1, NULL, 0);
	if (IS_ERR(mokka_pdev))
		return PTR_ERR(mokka_pdev);

	/*
	 * The IOMMU has to exist before the bus is scanned: a device only gets
	 * an IOMMU group from the notifier that runs as it is added.
	 */
	ret = mokka_iommu_init(&mokka_pdev->dev);
	if (ret)
		goto err_pdev;

	ret = mokka_host_init(&mokka_pdev->dev, ids, ngpus, bar1_size);
	if (ret)
		goto err_iommu;

	ret = mokka_vfio_init();
	if (ret)
		goto err_host;

	return 0;

err_host:
	mokka_host_exit();
err_iommu:
	mokka_iommu_exit();
err_pdev:
	platform_device_unregister(mokka_pdev);
	return ret;
}
module_init(mokka_init);

static void __exit mokka_exit(void)
{
	mokka_vfio_exit();
	mokka_host_exit();
	mokka_iommu_exit();
	platform_device_unregister(mokka_pdev);
}
module_exit(mokka_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Simulated NVIDIA GPUs as assignable PCI devices");
MODULE_IMPORT_NS("IOMMUFD");
/* Set by a packaged build; DKMS compares it to decide what to replace. */
#ifdef MOKKA_VERSION
MODULE_VERSION(MOKKA_VERSION);
#endif
