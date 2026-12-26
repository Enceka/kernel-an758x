// SPDX-License-Identifier: GPL-2.0-only
/*
 * RouterOS ARM64 RAMBoot Stage-1 Pre-Init
 *
 * Hydrates /dev/ram0 (Linux brd on-demand RAM block device) sparsely from
 * /ros_disk.img, triggers kernel GPT partition scan (ram0p1 / ram0p2),
 * unlinks /ros_disk.img from rootfs tmpfs to avoid double memory usage,
 * and execs MikroTik's stage-2 /init.ros as PID 1.
 *
 * Author: Enceka <enceka@yeah.net>
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHUNK_SIZE 4096
#define DISK_IMAGE "/ros_disk.img"
#define RAM_DEV    "/dev/ram0"
#define NEXT_INIT  "/init.ros"

static int is_zero_page(const uint64_t *buf, size_t nwords)
{
	for (size_t i = 0; i < nwords; i++) {
		if (buf[i] != 0)
			return 0;
	}
	return 1;
}

static void kmsg(const char *msg)
{
	int fd = open("/dev/kmsg", O_WRONLY);

	if (fd < 0)
		fd = open("/dev/console", O_WRONLY);
	if (fd >= 0) {
		ssize_t unused = write(fd, msg, strlen(msg));
		(void)unused;
		close(fd);
	}
}

int main(int argc, char **argv, char **envp)
{
	uint64_t buf[CHUNK_SIZE / sizeof(uint64_t)];
	int img_fd, ram_fd, flash;
	off_t offset = 0;
	size_t written_pages = 0;
	char logbuf[160];

	(void)argc;
	mkdir("/dev", 0755);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);

	img_fd = open(DISK_IMAGE, O_RDONLY);
	if (img_fd < 0) {
		snprintf(logbuf, sizeof(logbuf),
			 "ros-preinit: missing %s (errno=%d)\n",
			 DISK_IMAGE, errno);
		kmsg(logbuf);
		return 1;
	}

	ram_fd = open(RAM_DEV, O_RDWR);
	if (ram_fd < 0) {
		snprintf(logbuf, sizeof(logbuf),
			 "ros-preinit: open %s failed (errno=%d)\n",
			 RAM_DEV, errno);
		kmsg(logbuf);
		close(img_fd);
		return 1;
	}

	for (;;) {
		ssize_t n = read(img_fd, buf, CHUNK_SIZE);

		if (!n)
			break;
		if (n != CHUNK_SIZE) {
			kmsg("ros-preinit: incomplete disk image read\n");
			return 1;
		}

		if (!is_zero_page(buf, CHUNK_SIZE / sizeof(uint64_t))) {
			if (pwrite(ram_fd, buf, CHUNK_SIZE, offset) != CHUNK_SIZE) {
				snprintf(logbuf, sizeof(logbuf),
					 "ros-preinit: pwrite failed at %lld (errno=%d)\n",
					 (long long)offset, errno);
				kmsg(logbuf);
				return 1;
			}
			written_pages++;
		}
		offset += n;
	}

	if (fsync(ram_fd) || ioctl(ram_fd, BLKRRPART, 0) < 0) {
		snprintf(logbuf, sizeof(logbuf),
			 "ros-preinit: disk sync or partition scan failed (errno=%d)\n", errno);
		kmsg(logbuf);
		return 1;
	}
	close(ram_fd);
	close(img_fd);
	/* The RouterOS disk scanner appends the partition number directly. */
	if (symlink("ram0p1", "/dev/ram01") || symlink("ram0p2", "/dev/ram02"))
		kmsg("ros-preinit: could not create partition aliases\n");

	/* The virtual disk has no RouterBOARD MTD controller. */
	flash = open("/flash-uefi.ko", O_RDONLY);
	if (flash >= 0) {
		if (syscall(SYS_finit_module, flash, "", 0))
			kmsg("ros-preinit: flash-uefi load failed\n");
		close(flash);
		unlink("/flash-uefi.ko");
	}
	/* Free the initramfs copy immediately so RAM holds only one sparse copy. */
	unlink(DISK_IMAGE);

	snprintf(logbuf, sizeof(logbuf),
		 "ros-preinit: hydrated %s (%zu KiB non-zero of %lld KiB), chaining %s\n",
		 RAM_DEV, written_pages * 4, (long long)(offset / 1024), NEXT_INIT);
	kmsg(logbuf);

	/* Stage two re-execs /init when starting its helper processes. */
	if (rename(NEXT_INIT, "/init") < 0) {
		kmsg("ros-preinit: cannot restore /init\n");
		return 1;
	}
	umount2("/dev", MNT_DETACH);
	argv[0] = (char *)"/init";
	execve(argv[0], argv, envp);

	snprintf(logbuf, sizeof(logbuf),
		 "ros-preinit: execve /init failed (errno=%d)\n", errno);
	kmsg(logbuf);
	return 1;
}
