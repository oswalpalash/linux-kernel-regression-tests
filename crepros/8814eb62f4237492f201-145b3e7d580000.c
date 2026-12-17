// https://syzkaller.appspot.com/bug?id=8a7ceb60628299272fa3853c964c05952abbeb5f
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>

#define CLOCKFD 3
#define FD_TO_CLOCKID(fd) ((clockid_t)((((unsigned int)~(fd)) << 3) | CLOCKFD))

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("[*] Starting reproducer for circular locking dependency in ptp_clock_settime...\n");

	/* Step 1: Ensure debugfs is mounted */
	int res = access("/sys/kernel/debug/failslab/ignore-gfp-wait", F_OK);
	if (res < 0) {
		res = mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
		if (res < 0 && errno != EBUSY) {
			printf("[-] Failed to mount debugfs at /sys/kernel/debug: %s\n", strerror(errno));
			exit(1);
		}
		printf("[+] Mounted debugfs at /sys/kernel/debug.\n");
	} else {
		printf("[+] debugfs is already accessible.\n");
	}

	/* Step 2: Configure failslab fault injection */
	int gfp_fd = open("/sys/kernel/debug/failslab/ignore-gfp-wait", O_WRONLY);
	if (gfp_fd < 0) {
		printf("[-] Failed to open /sys/kernel/debug/failslab/ignore-gfp-wait: %s\n", strerror(errno));
		exit(1);
	}
	res = write(gfp_fd, "N\n", 2);
	if (res < 0) {
		printf("[-] Failed to write to /sys/kernel/debug/failslab/ignore-gfp-wait: %s\n", strerror(errno));
		exit(1);
	}
	res = close(gfp_fd);
	if (res < 0) {
		printf("[-] Failed to close failslab ignore-gfp-wait fd: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Configured failslab ignore-gfp-wait to N successfully.\n");

	int verbose_fd = open("/sys/kernel/debug/failslab/verbose", O_WRONLY);
	if (verbose_fd >= 0) {
		res = write(verbose_fd, "0\n", 2);
		if (res < 0) {
			printf("[-] Failed to write to /sys/kernel/debug/failslab/verbose: %s\n", strerror(errno));
			exit(1);
		}
		res = close(verbose_fd);
		if (res < 0) {
			printf("[-] Failed to close failslab verbose fd: %s\n", strerror(errno));
			exit(1);
		}
		printf("[+] Configured failslab verbose to 0 successfully.\n");
	}

	/* Step 3: Open thread-specific fail-nth interface */
	int fail_fd = open("/proc/self/fail-nth", O_RDWR);
	if (fail_fd < 0) {
		fail_fd = open("/proc/thread-self/fail-nth", O_RDWR);
		if (fail_fd < 0) {
			printf("[-] Failed to open /proc/self/fail-nth or /proc/thread-self/fail-nth: %s\n", strerror(errno));
			exit(1);
		}
	}
	printf("[+] Opened fail-nth interface successfully.\n");

	/* Step 4: Dynamically locate physical PTP clock exposing n_vclocks */
	DIR *dir = opendir("/sys/class/ptp");
	if (!dir) {
		printf("[-] Failed to opendir /sys/class/ptp: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Opened /sys/class/ptp directory successfully.\n");

	struct dirent *entry;
	char ptp_name[64] = {0};
	char nv_path[256] = {0};
	while ((entry = readdir(dir)) != NULL) {
		if (strncmp(entry->d_name, "ptp", 3) != 0)
			continue;

		char test_path[256];
		snprintf(test_path, sizeof(test_path), "/sys/class/ptp/%s/n_vclocks", entry->d_name);
		int tfd = open(test_path, O_RDWR);
		if (tfd >= 0) {
			res = close(tfd);
			if (res < 0) {
				printf("[-] Failed to close test fd: %s\n", strerror(errno));
				exit(1);
			}
			strncpy(ptp_name, entry->d_name, sizeof(ptp_name) - 1);
			snprintf(nv_path, sizeof(nv_path), "%s", test_path);
			break;
		}
	}
	res = closedir(dir);
	if (res < 0) {
		printf("[-] Failed to closedir /sys/class/ptp: %s\n", strerror(errno));
		exit(1);
	}

	if (ptp_name[0] == '\0') {
		printf("[-] Failed to find physical PTP clock with n_vclocks in /sys/class/ptp\n");
		exit(1);
	}
	printf("[+] Found physical PTP device '%s' at %s.\n", ptp_name, nv_path);

	/* Step 5: Ensure /dev/<ptpX> exists and open it */
	char dev_path[64];
	snprintf(dev_path, sizeof(dev_path), "/dev/%s", ptp_name);
	if (access(dev_path, F_OK) < 0) {
		char dev_info_path[256];
		snprintf(dev_info_path, sizeof(dev_info_path), "/sys/class/ptp/%s/dev", ptp_name);
		int dfd = open(dev_info_path, O_RDONLY);
		if (dfd < 0) {
			printf("[-] Failed to open %s: %s\n", dev_info_path, strerror(errno));
			exit(1);
		}
		char dev_buf[32] = {0};
		ssize_t dr = read(dfd, dev_buf, sizeof(dev_buf) - 1);
		if (dr < 0) {
			printf("[-] Failed to read %s: %s\n", dev_info_path, strerror(errno));
			exit(1);
		}
		res = close(dfd);
		if (res < 0) {
			printf("[-] Failed to close %s: %s\n", dev_info_path, strerror(errno));
			exit(1);
		}

		unsigned int maj = 0, min = 0;
		if (sscanf(dev_buf, "%u:%u", &maj, &min) != 2) {
			printf("[-] Failed to parse major:minor from %s: '%s'\n", dev_info_path, dev_buf);
			exit(1);
		}
		res = mknod(dev_path, S_IFCHR | 0666, makedev(maj, min));
		if (res < 0 && errno != EEXIST) {
			printf("[-] Failed to mknod %s: %s\n", dev_path, strerror(errno));
			exit(1);
		}
		printf("[+] Created character device node %s (%u:%u).\n", dev_path, maj, min);
	} else {
		printf("[+] Character device node %s already exists.\n", dev_path);
	}

	int ptp_fd = open(dev_path, O_RDWR);
	if (ptp_fd < 0) {
		printf("[-] Failed to open %s: %s\n", dev_path, strerror(errno));
		exit(1);
	}
	printf("[+] Opened %s successfully.\n", dev_path);

	int nvclocks_fd = open(nv_path, O_RDWR);
	if (nvclocks_fd < 0) {
		printf("[-] Failed to open %s: %s\n", nv_path, strerror(errno));
		exit(1);
	}
	printf("[+] Opened %s successfully.\n", nv_path);

	/* Ensure n_vclocks starts at 0 */
	res = pwrite(nvclocks_fd, "0\n", 2, 0);
	if (res < 0) {
		printf("[-] Failed to initialize n_vclocks to 0: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Initialized n_vclocks to 0.\n");

	clockid_t clkid = FD_TO_CLOCKID(ptp_fd);
	printf("[+] Computed POSIX clockid: 0x%x\n", (unsigned int)clkid);

	struct timespec ts = { .tv_sec = 1, .tv_nsec = 0 };

	/* Establish the initial pc_clock_settime dependency (&clk->rwsem -> &ptp->n_vclocks_mux) */
	syscall(SYS_clock_settime, clkid, &ts);
	printf("[+] Executed initial clock_settime call.\n");

	/* Step 6: Sweep fail-nth to trigger cdev_device_add failure in posix_clock_register */
	printf("[*] Starting fault-injection sweep from nth=1 to nth=150...\n");
	for (int nth = 1; nth <= 150; nth++) {
		char nth_buf[32];
		int nlen = snprintf(nth_buf, sizeof(nth_buf), "%d\n", nth);

		/* Test transition 0 -> 1 with fault injection */
		res = pwrite(fail_fd, nth_buf, nlen, 0);
		if (res < 0) {
			printf("[-] Failed to write %d to fail-nth: %s\n", nth, strerror(errno));
			exit(1);
		}

		ssize_t ret1 = pwrite(nvclocks_fd, "1\n", 2, 0);

		res = pwrite(fail_fd, "0\n", 2, 0);
		if (res < 0) {
			printf("[-] Failed to reset fail-nth: %s\n", strerror(errno));
			exit(1);
		}

		/* Trigger clock_settime to detect circular lock dependency */
		syscall(SYS_clock_settime, clkid, &ts);

		/* If 0 -> 1 succeeded, ptp->n_vclocks is 1 */
		if (ret1 > 0) {
			/* Test transition 1 -> 2 with fault injection */
			res = pwrite(fail_fd, nth_buf, nlen, 0);
			if (res < 0) {
				printf("[-] Failed to write %d to fail-nth: %s\n", nth, strerror(errno));
				exit(1);
			}

			ssize_t ret2 = pwrite(nvclocks_fd, "2\n", 2, 0);
			(void)ret2;

			res = pwrite(fail_fd, "0\n", 2, 0);
			if (res < 0) {
				printf("[-] Failed to reset fail-nth: %s\n", strerror(errno));
				exit(1);
			}

			/* Trigger clock_settime with freerun vclock in use */
			syscall(SYS_clock_settime, clkid, &ts);

			/* Reset n_vclocks back to 0 */
			res = pwrite(nvclocks_fd, "0\n", 2, 0);
			if (res < 0) {
				printf("[-] Failed to reset n_vclocks to 0: %s\n", strerror(errno));
				exit(1);
			}
		}

		if (nth % 25 == 0) {
			printf("[+] Completed nth=%d iterations.\n", nth);
		}
	}
	printf("[+] Completed fault-injection sweep.\n");

	/* Step 7: Clean up resources */
	res = pwrite(fail_fd, "0\n", 2, 0);
	if (res < 0) {
		printf("[-] Failed to clean up fail-nth: %s\n", strerror(errno));
		exit(1);
	}
	res = pwrite(nvclocks_fd, "0\n", 2, 0);
	if (res < 0) {
		printf("[-] Failed to clean up n_vclocks: %s\n", strerror(errno));
		exit(1);
	}

	res = close(fail_fd);
	if (res < 0) {
		printf("[-] Failed to close fail_fd: %s\n", strerror(errno));
		exit(1);
	}
	res = close(nvclocks_fd);
	if (res < 0) {
		printf("[-] Failed to close nvclocks_fd: %s\n", strerror(errno));
		exit(1);
	}
	res = close(ptp_fd);
	if (res < 0) {
		printf("[-] Failed to close ptp_fd: %s\n", strerror(errno));
		exit(1);
	}

	sleep(1);
	printf("[+] Reproducer finished successfully.\n");
	return 0;
}
