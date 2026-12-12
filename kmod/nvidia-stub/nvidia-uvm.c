// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: Copyright 2026 NVIDIA CORPORATION

/*
 * Stands in for nvidia-uvm next to the stand-in NVIDIA driver: it registers
 * the character device under the name and with the dynamic major that the
 * guest bring-up looks up in /proc/devices.
 */

#include <linux/device.h>
#include <linux/fs.h>
#include <linux/module.h>

static int uvm_major;

static int uvm_open(struct inode *inode, struct file *file)
{
	return 0;
}

static const struct file_operations uvm_fops = {
	.owner = THIS_MODULE,
	.open = uvm_open,
	.llseek = noop_llseek,
};

static char *uvm_devnode(const struct device *dev, umode_t *mode)
{
	if (mode)
		*mode = 0666;
	return NULL;
}

static const struct class uvm_class = {
	.name = "nvidia-uvm",
	.devnode = uvm_devnode,
};

static int __init uvm_init(void)
{
	struct device *dev;
	int ret;

	uvm_major = register_chrdev(0, "nvidia-uvm", &uvm_fops);
	if (uvm_major < 0)
		return uvm_major;

	ret = class_register(&uvm_class);
	if (ret)
		goto err_chrdev;

	/*
	 * Only the main node. Whoever brings the guest up creates
	 * nvidia-uvm-tools itself, as it does with the real driver, and treats
	 * finding one already there as an error.
	 */
	dev = device_create(&uvm_class, NULL, MKDEV(uvm_major, 0), NULL,
			    "nvidia-uvm");
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto err_class;
	}
	return 0;

err_class:
	class_unregister(&uvm_class);
err_chrdev:
	unregister_chrdev(uvm_major, "nvidia-uvm");
	return ret;
}
module_init(uvm_init);

static void __exit uvm_exit(void)
{
	device_destroy(&uvm_class, MKDEV(uvm_major, 0));
	class_unregister(&uvm_class);
	unregister_chrdev(uvm_major, "nvidia-uvm");
}
module_exit(uvm_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Stand-in for nvidia-uvm on simulated GPUs");
MODULE_SOFTDEP("pre: nvidia");
