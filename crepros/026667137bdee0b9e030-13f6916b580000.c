// https://syzkaller.appspot.com/bug?id=19c6d94fc9923936fed46efc16188bea21e144a5
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/mount.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <linux/loop.h>

static void write_le16(uint8_t *p, uint16_t val)
{
	p[0] = (uint8_t)(val & 0xff);
	p[1] = (uint8_t)((val >> 8) & 0xff);
}

static void write_le32(uint8_t *p, uint32_t val)
{
	p[0] = (uint8_t)(val & 0xff);
	p[1] = (uint8_t)((val >> 8) & 0xff);
	p[2] = (uint8_t)((val >> 16) & 0xff);
	p[3] = (uint8_t)((val >> 24) & 0xff);
}

static void write_le64(uint8_t *p, uint64_t val)
{
	write_le32(p, (uint32_t)val);
	write_le32(p + 4, (uint32_t)(val >> 32));
}

/*
 * Standard LSB-first IEEE 802.3 CRC-32 (polynomial 0xedb88320U)
 * initialized with F2FS_SUPER_MAGIC (0xF2F52010U) and no inversion,
 * matching Linux kernel crc32(F2FS_SUPER_MAGIC, buf, len).
 */
static uint32_t f2fs_crc32_calc(const void *buf, size_t len)
{
	uint32_t crc = 0xF2F52010U;
	const uint8_t *p = (const uint8_t *)buf;

	while (len--) {
		crc ^= *p++;
		for (int i = 0; i < 8; i++)
			crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
	}
	return crc;
}

static void create_f2fs_image(const char *img_path, int *out_fd)
{
	int fd = open(img_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		printf("[-] Failed to open %s: %s\n", img_path, strerror(errno));
		exit(1);
	}
	printf("[+] Created raw image file %s.\n", img_path);

	/* 8192 blocks of 4096 bytes = 32 MiB */
	int res = ftruncate(fd, 8192 * 4096);
	if (res < 0) {
		printf("[-] Failed to ftruncate %s: %s\n", img_path, strerror(errno));
		close(fd);
		exit(1);
	}
	printf("[+] ftruncate to 32 MiB successful.\n");

	/* Construct superblock (3072 bytes) */
	uint8_t sb[3072];
	memset(sb, 0, sizeof(sb));

	write_le32(sb + 0, 0xF2F52010U);  /* magic: F2FS_SUPER_MAGIC */
	write_le16(sb + 4, 1);            /* major_ver = 1 */
	write_le16(sb + 6, 15);           /* minor_ver = 15 */
	write_le32(sb + 8, 9);            /* log_sectorsize = 9 (512 B) */
	write_le32(sb + 12, 3);           /* log_sectors_per_block = 3 */
	write_le32(sb + 16, 12);          /* log_blocksize = 12 (4096 B) */
	write_le32(sb + 20, 9);           /* log_blocks_per_seg = 9 (512 blocks) */
	write_le32(sb + 24, 1);           /* segs_per_sec = 1 */
	write_le32(sb + 28, 1);           /* secs_per_zone = 1 */
	write_le64(sb + 36, 8192);        /* block_count = 8192 */
	write_le32(sb + 44, 8);           /* section_count = 8 */
	write_le32(sb + 48, 15);          /* segment_count = 15 */
	write_le32(sb + 52, 2);           /* segment_count_ckpt = 2 */
	write_le32(sb + 56, 2);           /* segment_count_sit = 2 */
	write_le32(sb + 60, 2);           /* segment_count_nat = 2 */
	write_le32(sb + 64, 1);           /* segment_count_ssa = 1 */
	write_le32(sb + 68, 8);           /* segment_count_main = 8 */
	write_le32(sb + 72, 512);         /* segment0_blkaddr = 512 */
	write_le32(sb + 76, 512);         /* cp_blkaddr = 512 */
	write_le32(sb + 80, 1536);        /* sit_blkaddr = 1536 */
	write_le32(sb + 84, 2560);        /* nat_blkaddr = 2560 */
	write_le32(sb + 88, 3584);        /* ssa_blkaddr = 3584 */
	write_le32(sb + 92, 4096);        /* main_blkaddr = 4096 */
	write_le32(sb + 96, 3);           /* root_ino = 3 */
	write_le32(sb + 100, 1);          /* node_ino = 1 */
	write_le32(sb + 104, 2);          /* meta_ino = 2 */
	write_le32(sb + 1664, 0);         /* cp_payload = 0 */
	write_le32(sb + 2180, 0);         /* feature = 0 */

	/* Write primary superblock at byte offset 1024 */
	ssize_t written = pwrite(fd, sb, sizeof(sb), 1024);
	if (written != sizeof(sb)) {
		printf("[-] Failed to pwrite superblock at 1024: %s\n", strerror(errno));
		close(fd);
		exit(1);
	}
	/* Write duplicate superblock at byte offset 5120 */
	written = pwrite(fd, sb, sizeof(sb), 5120);
	if (written != sizeof(sb)) {
		printf("[-] Failed to pwrite superblock at 5120: %s\n", strerror(errno));
		close(fd);
		exit(1);
	}
	printf("[+] Wrote superblocks at offsets 1024 and 5120.\n");

	/* Construct checkpoint block (4096 bytes) */
	uint8_t cp[4096];
	memset(cp, 0, sizeof(cp));

	write_le64(cp + 0, 1);            /* checkpoint_ver = 1 */
	write_le64(cp + 8, 3584);         /* user_block_count = 3584 */
	write_le64(cp + 16, 0);           /* valid_block_count = 0 */
	write_le32(cp + 24, 1);           /* rsvd_segment_count = 1 */
	write_le32(cp + 28, 1);           /* overprov_segment_count = 1 */
	write_le32(cp + 32, 2);           /* free_segment_count = 2 */

	/* cur_node_segno = {0, 1, 2} at offset 36 */
	write_le32(cp + 36, 0);
	write_le32(cp + 40, 1);
	write_le32(cp + 44, 2);

	/* cur_node_blkoff = {0, 0, 0} at offset 68 */
	write_le16(cp + 68, 0);
	write_le16(cp + 70, 0);
	write_le16(cp + 72, 0);

	/* cur_data_segno = {3, 4, 5} at offset 84 */
	write_le32(cp + 84, 3);
	write_le32(cp + 88, 4);
	write_le32(cp + 92, 5);

	/* cur_data_blkoff = {0, 0, 0} at offset 116 */
	write_le16(cp + 116, 0);
	write_le16(cp + 118, 0);
	write_le16(cp + 120, 0);

	write_le32(cp + 132, 1);          /* ckpt_flags = 1 (CP_UMOUNT_FLAG) */
	write_le32(cp + 136, 8);          /* cp_pack_total_block_count = 8 */
	write_le32(cp + 140, 1);          /* cp_pack_start_sum = 1 */
	write_le32(cp + 144, 0);          /* valid_node_count = 0 */
	write_le32(cp + 148, 0);          /* valid_inode_count = 0 */
	write_le32(cp + 152, 4);          /* next_free_nid = 4 */
	write_le32(cp + 156, 64);         /* sit_ver_bitmap_bytesize = 64 */
	write_le32(cp + 160, 64);         /* nat_ver_bitmap_bytesize = 64 */
	write_le32(cp + 164, 4092);       /* checksum_offset = 4092 */

	/* Calculate CRC-32 over bytes [0, 4092) and store at offset 4092 */
	uint32_t cp_crc = f2fs_crc32_calc(cp, 4092);
	write_le32(cp + 4092, cp_crc);

	/* Write checkpoint block at block 512 (byte offset 512 * 4096) */
	written = pwrite(fd, cp, sizeof(cp), 512 * 4096);
	if (written != sizeof(cp)) {
		printf("[-] Failed to pwrite checkpoint header at block 512: %s\n", strerror(errno));
		close(fd);
		exit(1);
	}
	/* Write duplicate checkpoint block at footer block 519 ((512 + 8 - 1) * 4096) */
	written = pwrite(fd, cp, sizeof(cp), 519 * 4096);
	if (written != sizeof(cp)) {
		printf("[-] Failed to pwrite checkpoint footer at block 519: %s\n", strerror(errno));
		close(fd);
		exit(1);
	}
	printf("[+] Wrote checkpoint blocks at blocks 512 and 519.\n");

	res = fsync(fd);
	if (res < 0) {
		printf("[-] Failed to fsync image file: %s\n", strerror(errno));
		close(fd);
		exit(1);
	}
	printf("[+] fsync image file successful.\n");

	*out_fd = fd;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("[+] Starting reproducer for KMSAN uninit-value in trace_lock_elapsed_time_end...\n");

	/* Step 1: Ensure task_delayacct is 0 so newly forked tasks have current->delays == NULL */
	int fd_da = open("/proc/sys/kernel/task_delayacct", O_RDWR);
	if (fd_da >= 0) {
		char val = 0;
		if (read(fd_da, &val, 1) > 0) {
			printf("[+] Read /proc/sys/kernel/task_delayacct: '%c'.\n", val);
			if (val != '0') {
				if (pwrite(fd_da, "0\n", 2, 0) < 0) {
					printf("[-] Failed to write 0 to /proc/sys/kernel/task_delayacct: %s\n", strerror(errno));
				} else {
					printf("[+] Wrote '0' to /proc/sys/kernel/task_delayacct successfully.\n");
				}
			}
		}
		int res = close(fd_da);
		if (res < 0) {
			printf("[-] Failed to close /proc/sys/kernel/task_delayacct: %s\n", strerror(errno));
		}
	} else {
		printf("[*] /proc/sys/kernel/task_delayacct not accessible (%s), proceeding...\n", strerror(errno));
	}

	/* Fork child process to guarantee delayacct_tsk_init() leaves current->delays == NULL */
	pid_t pid = fork();
	if (pid < 0) {
		printf("[-] fork failed: %s\n", strerror(errno));
		exit(1);
	}

	if (pid > 0) {
		int status = 0;
		pid_t w = waitpid(pid, &status, 0);
		if (w < 0) {
			printf("[-] waitpid failed: %s\n", strerror(errno));
			exit(1);
		}
		printf("[+] Child process completed with status %d.\n", status);
		return 0;
	}

	/* Child process continues execution */
	printf("[+] Child process started (PID=%d).\n", getpid());

	/* Step 2: Enable the f2fs_lock_elapsed_time tracepoint */
	const char *trace_enable_path = "/sys/kernel/tracing/events/f2fs/f2fs_lock_elapsed_time/enable";
	int trace_fd = open(trace_enable_path, O_WRONLY);
	if (trace_fd < 0) {
		/* Try mounting tracefs if not yet mounted */
		mount("tracefs", "/sys/kernel/tracing", "tracefs", 0, NULL);
		trace_fd = open(trace_enable_path, O_WRONLY);
	}
	if (trace_fd < 0) {
		/* Try debugfs tracing directory */
		trace_enable_path = "/sys/kernel/debug/tracing/events/f2fs/f2fs_lock_elapsed_time/enable";
		trace_fd = open(trace_enable_path, O_WRONLY);
	}
	if (trace_fd < 0) {
		printf("[-] Failed to open %s: %s\n", trace_enable_path, strerror(errno));
		exit(1);
	}
	ssize_t written = write(trace_fd, "1\n", 2);
	if (written < 0) {
		printf("[-] Failed to write '1' to %s: %s\n", trace_enable_path, strerror(errno));
		close(trace_fd);
		exit(1);
	}
	int res = close(trace_fd);
	if (res < 0) {
		printf("[-] Failed to close %s: %s\n", trace_enable_path, strerror(errno));
		exit(1);
	}
	printf("[+] Successfully enabled f2fs:f2fs_lock_elapsed_time tracepoint.\n");

	/* Step 3: Build the minimal raw F2FS image */
	const char *img_path = "/tmp/f2fs.img";
	int img_fd = -1;
	create_f2fs_image(img_path, &img_fd);

	/* Step 4: Attach loop device and mount with FAULT_LOCK_TIMEOUT */
	int loop_ctl_fd = open("/dev/loop-control", O_RDWR);
	if (loop_ctl_fd < 0) {
		printf("[-] Failed to open /dev/loop-control: %s\n", strerror(errno));
		close(img_fd);
		unlink(img_path);
		exit(1);
	}
	int loop_idx = ioctl(loop_ctl_fd, LOOP_CTL_GET_FREE);
	if (loop_idx < 0) {
		printf("[-] Failed to ioctl LOOP_CTL_GET_FREE: %s\n", strerror(errno));
		close(loop_ctl_fd);
		close(img_fd);
		unlink(img_path);
		exit(1);
	}
	res = close(loop_ctl_fd);
	if (res < 0) {
		printf("[-] Failed to close /dev/loop-control: %s\n", strerror(errno));
	}
	printf("[+] Allocated loop device index %d.\n", loop_idx);

	char loop_path[32];
	snprintf(loop_path, sizeof(loop_path), "/dev/loop%d", loop_idx);
	int loop_fd = open(loop_path, O_RDWR);
	if (loop_fd < 0) {
		printf("[-] Failed to open %s: %s\n", loop_path, strerror(errno));
		close(img_fd);
		unlink(img_path);
		exit(1);
	}
	res = ioctl(loop_fd, LOOP_SET_FD, img_fd);
	if (res < 0) {
		printf("[-] Failed to ioctl LOOP_SET_FD on %s: %s\n", loop_path, strerror(errno));
		close(loop_fd);
		close(img_fd);
		unlink(img_path);
		exit(1);
	}
	printf("[+] Attached %s to %s successfully.\n", loop_path, img_path);

	/*
	 * Close loop_fd and img_fd BEFORE calling mount().
	 * Keeping loop_fd open for write causes bdev_may_open() to reject
	 * BLK_OPEN_RESTRICT_WRITES with -EBUSY ("Can't open blockdev").
	 * Closing loop_fd drops bd_writers to 0 while leaving the backing file
	 * bound because LO_FLAGS_AUTOCLEAR is not set.
	 */
	res = close(loop_fd);
	if (res < 0) {
		printf("[-] Failed to close loop_fd: %s\n", strerror(errno));
		close(img_fd);
		unlink(img_path);
		exit(1);
	}
	printf("[+] Closed loop_fd prior to mount.\n");

	res = close(img_fd);
	if (res < 0) {
		printf("[-] Failed to close img_fd: %s\n", strerror(errno));
		unlink(img_path);
		exit(1);
	}
	printf("[+] Closed img_fd prior to mount.\n");

	const char *mnt_dir = "/tmp/f2fs_mnt";
	res = mkdir(mnt_dir, 0755);
	if (res < 0 && errno != EEXIST) {
		printf("[-] Failed to mkdir %s: %s\n", mnt_dir, strerror(errno));
	} else {
		printf("[+] Created mount directory %s.\n", mnt_dir);
	}

	/*
	 * FAULT_LOCK_TIMEOUT is enum 24 (BIT(24) = 16777216).
	 * inject_rate = 1 forces time_to_inject(sbi, FAULT_LOCK_TIMEOUT) to return true
	 * on the first lock release during __f2fs_build_free_nids(), injecting 1000ms sleep.
	 * Since elapsed time (1000ms) > max_lock_elapsed_time (500ms),
	 * trace_lock_elapsed_time_end() accesses uninitialized lc.ts.io_sleep_time
	 * and tts.io_sleep_time, triggering KMSAN.
	 */
	printf("[+] Mounting %s with fault_injection=1,fault_type=16777216...\n", loop_path);
	int mnt_res = mount(loop_path, mnt_dir, "f2fs", 0, "fault_injection=1,fault_type=16777216");
	printf("[*] mount() returned %d (errno=%d: %s).\n", mnt_res, errno, strerror(errno));

	/* Give kernel asynchronous processing a moment */
	sleep(1);

	/* Clean up */
	if (mnt_res == 0) {
		res = umount(mnt_dir);
		if (res < 0) {
			printf("[-] Failed to umount %s: %s\n", mnt_dir, strerror(errno));
		} else {
			printf("[+] Successfully unmounted %s.\n", mnt_dir);
		}
	}

	int cleanup_fd = open(loop_path, O_RDWR);
	if (cleanup_fd >= 0) {
		res = ioctl(cleanup_fd, LOOP_CLR_FD, 0);
		if (res < 0) {
			printf("[-] Failed to ioctl LOOP_CLR_FD on %s: %s\n", loop_path, strerror(errno));
		} else {
			printf("[+] Detached loop device %s.\n", loop_path);
		}
		close(cleanup_fd);
	} else {
		printf("[-] Failed to open %s for cleanup: %s\n", loop_path, strerror(errno));
	}

	unlink(img_path);
	rmdir(mnt_dir);

	printf("[+] Reproducer finished.\n");
	return 0;
}
