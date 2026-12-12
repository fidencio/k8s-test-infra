// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION

#include <linux/module.h>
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
MODULE_PARM_DESC(gpus, "Comma-separated hex PCI device IDs, one simulated GPU each");

static ulong bar1_size;
module_param(bar1_size, ulong, 0444);
MODULE_PARM_DESC(bar1_size, "Framebuffer BAR size in bytes for every GPU instead of its model's, a power of two");

static struct platform_device *mokka_pdev;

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

	ret = mokka_host_init(&mokka_pdev->dev, ids, ngpus, bar1_size);
	if (ret)
		goto err_pdev;

	return 0;

err_pdev:
	platform_device_unregister(mokka_pdev);
	return ret;
}
module_init(mokka_init);

static void __exit mokka_exit(void)
{
	mokka_host_exit();
	platform_device_unregister(mokka_pdev);
}
module_exit(mokka_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Simulated NVIDIA GPUs as assignable PCI devices");
