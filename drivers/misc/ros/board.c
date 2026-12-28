// SPDX-License-Identifier: GPL-2.0-only
/* RouterOS arm64-UEFI guest: no RouterBOOT storage, buzzer or panic RAM. */
#include <linux/compat.h>
#include <linux/miscdevice.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "flash-uefi.h"

/* flash-uefi reports an available provider with zero-length regions. */
static long rb_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	u32 header[8];

	switch (cmd) {
	case 0x5201: /* soft settings size */
	case 0x5203: /* read soft settings */
		return get_soft_size();
	case 0x5205: /* program zero bytes */
		return program_data(NULL, get_soft_size(), get_soft_ptr(), 1);
	case 0x5202: /* hard settings size */
	case 0x5204: /* read hard settings */
	case 0x520f: /* no board magic for virt */
	case 0x5210: /* clock */
	case 0x5212: /* CF info */
		return 0;
	case 0x5208:
		if (copy_from_user(header, (void __user *)arg, sizeof(header)))
			return -EFAULT;
		/* Both the board magic and the BIOS capacity are zero. */
		return header[0] || header[2] ? -EPERM : 0;
	default:
		return -EINVAL;
	}
}

static long panics_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	/* Soft setting 8 is absent on every RAMBoot. */
	switch (cmd) {
	case 0x5001: /* size */
	case 0x5002: /* read */
		return soft_setting_size(NULL, 8);
	case 0x5003: /* erase */
		erase_soft_setting_from_flash(NULL, 8);
		return 0;
	default:
		return -EINVAL;
	}
}

static long ticker_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *ptr = (void __user *)arg;
	u32 control[4], count;
	void *sequence;

	switch (cmd) {
	case 0x6704:
		if (copy_from_user(control, ptr, sizeof(control)))
			return -EFAULT;
		if (control[0] && control[0] <= control[2])
			return -EINVAL;
		return 0;
	case 0x6705: /* scalar frequency */
	case 0x6706: /* stop */
		return 0;
	case 0x6708:
		if (get_user(count, (u32 __user *)ptr))
			return -EFAULT;
		if (count > (KMALLOC_MAX_SIZE - 12) / 8)
			return -ENOMEM;
		sequence = memdup_user(ptr, 12 + 8 * (size_t)count);
		if (IS_ERR(sequence))
			return PTR_ERR(sequence);
		kfree(sequence);
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations rb_ops = {
	.unlocked_ioctl = rb_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static const struct file_operations panics_ops = {
	.unlocked_ioctl = panics_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static const struct file_operations ticker_ops = {
	.unlocked_ioctl = ticker_ioctl,
	.compat_ioctl = ticker_ioctl,
};

static struct miscdevice board_devices[] = {
	{ .minor = 243, .name = "ticker", .fops = &ticker_ops },
	{ .minor = 246, .name = "panics", .fops = &panics_ops },
	{ .minor = 247, .name = "rb", .fops = &rb_ops },
};

static int __init ros_board_init(void)
{
	int i, err;

	if (!has_flash_driver())
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(board_devices); i++) {
		err = misc_register(&board_devices[i]);
		if (err) {
			while (i--)
				misc_deregister(&board_devices[i]);
			return err;
		}
	}
	return 0;
}
device_initcall(ros_board_init);
