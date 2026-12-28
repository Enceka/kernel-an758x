// SPDX-License-Identifier: GPL-2.0-only
/* Shared RouterOS clock page and per-open notification sequence. */
#include <linux/compat.h>
#include <linux/hrtimer.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/poll.h>
#include <linux/slab.h>

static u8 *clock_page;
static struct hrtimer clock_timer;
static DEFINE_MUTEX(clock_lock);
static DECLARE_WAIT_QUEUE_HEAD(clock_wait);
static atomic_t events = ATOMIC_INIT(0);

static enum hrtimer_restart clock_tick(struct hrtimer *timer)
{
	WRITE_ONCE(*(u32 *)clock_page, (u32)jiffies);
	hrtimer_forward_now(timer, ms_to_ktime(10));
	return HRTIMER_RESTART;
}

static int clock_open(struct inode *inode, struct file *file)
{
	int *seen = kmalloc_obj(*seen);

	if (!seen)
		return -ENOMEM;
	*seen = atomic_read(&events);
	file->private_data = seen;
	return 0;
}

static int clock_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);
	return 0;
}

static __poll_t clock_poll(struct file *file, poll_table *wait)
{
	int *seen = file->private_data;
	int seq;

	poll_wait(file, &clock_wait, wait);
	seq = atomic_read(&events);
	return xchg(seen, seq) == seq ? 0 : EPOLLIN;
}

static int clock_mmap(struct file *file, struct vm_area_struct *vma)
{
	if (vma->vm_end - vma->vm_start != PAGE_SIZE)
		return -EINVAL;
	if (vma->vm_flags & VM_WRITE)
		return -EPERM;
	vm_flags_clear(vma, VM_MAYWRITE);
	return vm_insert_page(vma, vma->vm_start, virt_to_page(clock_page));
}

static long clock_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	u32 flag;
	u8 mask;

	switch (cmd) {
	case 0x40017801:
		WRITE_ONCE(clock_page[136], 1);
		return 0;
	case 0x40017802:
		/* The request encodes one byte but consumes a full word. */
		if (get_user(flag, (u32 __user *)arg) || flag >= 16)
			return -EFAULT;
		mask = BIT(flag >> 1);
		mutex_lock(&clock_lock);
		if (flag & 1)
			clock_page[41] |= mask;
		else
			clock_page[41] &= ~mask;
		atomic_inc(&events);
		mutex_unlock(&clock_lock);
		wake_up_interruptible(&clock_wait);
		return 0;
	default:
		return -ENOTTY;
	}
}

static ssize_t clock_write(struct file *file, const char __user *buf,
			   size_t len, loff_t *pos)
{
	loff_t off = *pos;
	u32 next;

	if (off == 4) {
		if (len != 8)
			return -EFAULT;
	} else if (off < 16 || off >= PAGE_SIZE || len > PAGE_SIZE - off ||
		   (off < 136 && off + len > 136)) {
		return -EFAULT;
	}

	guard(mutex)(&clock_lock);
	if (off == 100 && len == 4) {
		u32 *counter = (u32 *)(clock_page + 100);

		if (get_user(next, (u32 __user *)buf) ||
		    !next || next != *counter + 1)
			return -EFAULT;
		*counter = next;
	} else {
		if (off >= 16 && off < 136 && clock_page[16])
			return -EFAULT;
		if (copy_from_user(clock_page + off, buf, len))
			return -EFAULT;
	}
	/* The ABI advances one position per successful write. */
	(*pos)++;
	return len;
}

static const struct file_operations clock_ops = {
	.open = clock_open,
	.release = clock_release,
	.llseek = default_llseek,
	.write = clock_write,
	.poll = clock_poll,
	.mmap = clock_mmap,
	.unlocked_ioctl = clock_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice clock_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "jiffies",
	.fops = &clock_ops,
};

static int __init ros_clock_init(void)
{
	int err;

	clock_page = (u8 *)get_zeroed_page(GFP_KERNEL);
	if (!clock_page)
		return -ENOMEM;
	err = misc_register(&clock_dev);
	if (err) {
		free_page((unsigned long)clock_page);
		return err;
	}
	hrtimer_setup(&clock_timer, clock_tick, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	hrtimer_start(&clock_timer, ms_to_ktime(10), HRTIMER_MODE_REL);
	return 0;
}
device_initcall(ros_clock_init);
