// SPDX-License-Identifier: GPL-2.0-only
/* RouterOS line-oriented log devices. Offsets count framed bytes. */
#include <linux/console.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/kobject.h>
#include <linux/poll.h>
#include <linux/sizes.h>
#include <linux/vmalloc.h>

#define LOG_MAJOR 60
#define SYSLOG_MINOR 240

struct ros_ring {
	struct mutex writer;
	spinlock_t lock;
	wait_queue_head_t wait;
	char *data;
	size_t size;
	loff_t start;
	loff_t end;
	bool newline;
	u32 reads;
};

static struct ros_ring rings[256];
static const struct class log_class = { .name = "logring" };

static struct ros_ring *file_ring(struct file *file)
{
	return &rings[iminor(file_inode(file))];
}

static void append_byte(struct ros_ring *ring, char byte)
{
	ring->data[ring->end % ring->size] = byte;
	ring->end++;
	if (ring->end - ring->start > ring->size)
		ring->start++;
}

static void append_lines(struct ros_ring *ring, const char *buf, size_t len,
			 unsigned int pid)
{
	unsigned long flags;

	spin_lock_irqsave(&ring->lock, flags);
	while (len--) {
		if (ring->newline) {
			u64 now = ktime_get_boottime_ns();
			int shift;

			append_byte(ring, 0x1e);
			for (shift = 42; shift >= 10; shift -= 8)
				append_byte(ring, now >> shift);
			append_byte(ring, pid >> 8);
			append_byte(ring, pid);
			append_byte(ring, raw_smp_processor_id());
		}
		ring->newline = *buf == '\n';
		append_byte(ring, *buf++);
	}
	spin_unlock_irqrestore(&ring->lock, flags);
	wake_up_interruptible(&ring->wait);
}

static void log_console_write(struct console *con, const char *buf, unsigned int len)
{
	append_lines(&rings[SYSLOG_MINOR], buf, len, 0);
}

static struct console log_console = {
	.name = "logring",
	.flags = CON_PRINTBUFFER | CON_ENABLED,
	.write = log_console_write,
	.index = -1,
};

static int resize_ring(struct ros_ring *ring, size_t size)
{
	unsigned long flags;
	char *data, *old;

	if (ring->data && ring->size == size)
		return 0;
	data = vmalloc(size);
	if (!data)
		return -ENOMEM;

	spin_lock_irqsave(&ring->lock, flags);
	old = ring->data;
	ring->data = data;
	ring->size = size;
	ring->start = ring->end;
	ring->newline = true;
	spin_unlock_irqrestore(&ring->lock, flags);
	vfree(old);
	return 0;
}

static long log_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	if (cmd != 0x4c01)
		return -ENOTTY;
	if (!arg || arg > UINT_MAX)
		return -EINVAL;
	guard(mutex)(&file_ring(file)->writer);
	return resize_ring(file_ring(file), max(arg, 4096UL));
}

static ssize_t log_write(struct file *file, const char __user *buf,
			 size_t len, loff_t *pos)
{
	struct ros_ring *ring = file_ring(file);
	char tmp[256];
	size_t done = 0;
	int err;

	guard(mutex)(&ring->writer);
	if (!ring->data) {
		err = resize_ring(ring, SZ_16K);
		if (err)
			return err;
	}
	while (done < len) {
		size_t n = min(len - done, sizeof(tmp));

		if (copy_from_user(tmp, buf + done, n))
			return done ? (ssize_t)done : -EFAULT;
		append_lines(ring, tmp, n, current->pid);
		done += n;
		*pos += n;
	}
	return done;
}

static ssize_t log_read(struct file *file, char __user *buf, size_t len,
			loff_t *pos)
{
	struct ros_ring *ring = file_ring(file);
	unsigned long flags;
	char tmp[256];
	size_t done = 0;
	int err;

	while (done < len) {
		size_t n, index;
		loff_t cursor;

		spin_lock_irqsave(&ring->lock, flags);
		ring->reads++;
		cursor = max(*pos, ring->start);
		if (cursor >= ring->end) {
			spin_unlock_irqrestore(&ring->lock, flags);
			if (done)
				break;
			if (file->f_flags & O_NONBLOCK)
				return -EAGAIN;
			err = wait_event_interruptible(ring->wait,
						       READ_ONCE(ring->end) > *pos);
			if (err)
				return err;
			continue;
		}
		index = cursor % ring->size;
		n = min(len - done, sizeof(tmp));
		n = min_t(size_t, n, ring->end - cursor);
		n = min(n, ring->size - index);
		memcpy(tmp, ring->data + index, n);
		spin_unlock_irqrestore(&ring->lock, flags);

		if (copy_to_user(buf + done, tmp, n))
			return done ? (ssize_t)done : -EFAULT;
		*pos = cursor + n;
		done += n;
	}
	return done;
}

static loff_t log_seek(struct file *file, loff_t off, int whence)
{
	struct ros_ring *ring = file_ring(file);
	loff_t base;

	switch (whence) {
	case SEEK_SET:
		base = READ_ONCE(ring->start);
		break;
	case SEEK_CUR:
		base = file->f_pos;
		break;
	case SEEK_END:
		base = READ_ONCE(ring->end);
		break;
	default:
		return -EINVAL;
	}
	if (check_add_overflow(base, off, &off))
		return -EINVAL;
	return vfs_setpos(file, off, MAX_LFS_FILESIZE);
}

static __poll_t log_poll(struct file *file, poll_table *wait)
{
	struct ros_ring *ring = file_ring(file);

	poll_wait(file, &ring->wait, wait);
	return EPOLLOUT | (file->f_pos < READ_ONCE(ring->end) ? EPOLLIN : 0);
}

static const struct file_operations log_ops = {
	.read = log_read,
	.write = log_write,
	.llseek = log_seek,
	.poll = log_poll,
	.unlocked_ioctl = log_ioctl,
	.compat_ioctl = log_ioctl,
};

static bool stashed;

static ssize_t logring_stash_show(struct kobject *kobj,
				  struct kobj_attribute *attr, char *buf)
{
	struct ros_ring *ring = &rings[SYSLOG_MINOR];

	guard(spinlock_irqsave)(&ring->lock);
	return sysfs_emit(buf, "have stashed consoles:%u\n"
			  "syslog buf:%p buf_size:%zu start:%zu end:%zu empty:%u write_bytes:%u reads:%u\n",
			  READ_ONCE(stashed), ring->data, ring->size,
			  (size_t)ring->start % ring->size,
			  (size_t)ring->end % ring->size,
			  ring->start == ring->end, (u32)ring->end, ring->reads);
}

static ssize_t logring_stash_store(struct kobject *kobj,
				   struct kobj_attribute *attr,
				   const char *buf, size_t count)
{
	struct console *con;
	unsigned int value;

	if (kstrtouint(buf, 10, &value))
		return -EINVAL;
	console_list_lock();
	for_each_console(con) {
		if (strcmp(con->name, "ttyAMA") || con->index != 0)
			continue;
		if (value && (con->flags & CON_ENABLED)) {
			console_srcu_write_flags(con, con->flags & ~CON_ENABLED);
			WRITE_ONCE(stashed, true);
		} else if (!value && stashed) {
			console_srcu_write_flags(con, con->flags | CON_ENABLED);
			WRITE_ONCE(stashed, false);
		}
	}
	console_list_unlock();
	return count;
}

static struct kobj_attribute stash_attr = __ATTR(logring_stash, 0600,
						logring_stash_show,
						logring_stash_store);

static int __init ros_log_init(void)
{
	struct device *dev;
	int i, err;

	for (i = 0; i < ARRAY_SIZE(rings); i++) {
		mutex_init(&rings[i].writer);
		spin_lock_init(&rings[i].lock);
		init_waitqueue_head(&rings[i].wait);
	}
	err = register_chrdev(LOG_MAJOR, log_class.name, &log_ops);
	if (err < 0)
		return err;
	err = class_register(&log_class);
	if (err)
		goto unregister;
	for (i = 0; i < ARRAY_SIZE(rings); i++) {
		dev = device_create(&log_class, NULL, MKDEV(LOG_MAJOR, i),
				    NULL, "log%u", i);
		if (IS_ERR(dev)) {
			err = PTR_ERR(dev);
			goto destroy;
		}
	}
	err = resize_ring(&rings[SYSLOG_MINOR], SZ_128K);
	if (err)
		goto destroy;
	err = sysfs_create_file(kernel_kobj, &stash_attr.attr);
	if (err) {
		vfree(rings[SYSLOG_MINOR].data);
		goto destroy;
	}
	register_console(&log_console);
	return 0;

destroy:
	while (i--)
		device_destroy(&log_class, MKDEV(LOG_MAJOR, i));
	class_unregister(&log_class);
unregister:
	unregister_chrdev(LOG_MAJOR, log_class.name);
	return err;
}
device_initcall(ros_log_init);
