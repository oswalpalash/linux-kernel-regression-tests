// https://syzkaller.appspot.com/bug?id=8a7ceb60628299272fa3853c964c05952abbeb5f
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/sysmacros.h>
#include <sys/mount.h>
#include <linux/ptp_clock.h>

#ifndef CLOCKFD
#define CLOCKFD 3
#endif

#ifndef FD_TO_CLOCKID
#define FD_TO_CLOCKID(fd) ((clockid_t)((((unsigned int)~(fd)) << 3) | CLOCKFD))
#endif

static int set_fail_nth(int fd, unsigned int n)
{
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%u\n", n);
    int res = write(fd, buf, len);
    if (res < 0) {
        printf("[-] Failed to write to fail-nth (%u): %s\n", n, strerror(errno));
        return -1;
    }
    return 0;
}

static void write_nvclocks(int fd, const char *val)
{
    lseek(fd, 0, SEEK_SET);
    (void)write(fd, val, strlen(val));
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("[*] Starting reproducer for possible deadlock in posix_clock_register...\n");

    /* 1. Mount or verify debugfs */
    struct stat debug_st;
    int res = stat("/sys/kernel/debug", &debug_st);
    if (res < 0) {
        printf("[-] Failed to stat /sys/kernel/debug: %s\n", strerror(errno));
        exit(1);
    }
    printf("[+] /sys/kernel/debug exists.\n");

    res = mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    if (res < 0) {
        if (errno == EBUSY) {
            printf("[+] debugfs is already mounted.\n");
        } else {
            printf("[-] Failed to mount debugfs: %s\n", strerror(errno));
            exit(1);
        }
    } else {
        printf("[+] Mounted debugfs successfully.\n");
    }

    /* 2. Configure failslab ignore-gfp-wait to N */
    int fd_failslab = open("/sys/kernel/debug/failslab/ignore-gfp-wait", O_WRONLY);
    if (fd_failslab < 0) {
        printf("[-] Failed to open /sys/kernel/debug/failslab/ignore-gfp-wait: %s\n", strerror(errno));
        exit(1);
    }
    res = write(fd_failslab, "N", 1);
    if (res < 0) {
        printf("[-] Failed to write to /sys/kernel/debug/failslab/ignore-gfp-wait: %s\n", strerror(errno));
        close(fd_failslab);
        exit(1);
    }
    printf("[+] Set failslab ignore-gfp-wait to N.\n");
    res = close(fd_failslab);
    if (res < 0) {
        printf("[-] Failed to close failslab file: %s\n", strerror(errno));
        exit(1);
    }

    /* Configure fail_page_alloc ignore-gfp-wait to N if present */
    int fd_failpage = open("/sys/kernel/debug/fail_page_alloc/ignore-gfp-wait", O_WRONLY);
    if (fd_failpage >= 0) {
        res = write(fd_failpage, "N", 1);
        if (res > 0) {
            printf("[+] Set fail_page_alloc ignore-gfp-wait to N.\n");
        }
        close(fd_failpage);
    }

    /* 3. Open /proc/self/fail-nth and initialize to 0 */
    int fd_fail = open("/proc/self/fail-nth", O_RDWR);
    if (fd_fail < 0) {
        printf("[-] Failed to open /proc/self/fail-nth: %s\n", strerror(errno));
        exit(1);
    }
    printf("[+] Opened /proc/self/fail-nth successfully.\n");

    res = set_fail_nth(fd_fail, 0);
    if (res < 0) {
        printf("[-] Failed to initialize fail-nth to 0.\n");
        exit(1);
    }
    printf("[+] Initialized fail-nth to 0.\n");

    /* 4. Locate PTP clock device */
    DIR *dir = opendir("/sys/class/ptp");
    if (!dir) {
        printf("[-] Failed to opendir /sys/class/ptp: %s\n", strerror(errno));
        exit(1);
    }

    struct dirent *entry;
    char ptp_dev_name[64] = {0};
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, "ptp", 3) == 0) {
            if (strcmp(entry->d_name, "ptp0") == 0) {
                strncpy(ptp_dev_name, entry->d_name, sizeof(ptp_dev_name) - 1);
                break;
            }
            if (ptp_dev_name[0] == '\0') {
                strncpy(ptp_dev_name, entry->d_name, sizeof(ptp_dev_name) - 1);
            }
        }
    }
    closedir(dir);

    if (ptp_dev_name[0] == '\0') {
        printf("[*] No PTP device found in /sys/class/ptp, attempting netdevsim creation...\n");
        int fd_nds = open("/sys/bus/netdevsim/new_device", O_WRONLY);
        if (fd_nds >= 0) {
            (void)write(fd_nds, "0 1\n", 4);
            close(fd_nds);
        }

        dir = opendir("/sys/class/ptp");
        if (dir) {
            while ((entry = readdir(dir)) != NULL) {
                if (strncmp(entry->d_name, "ptp", 3) == 0) {
                    strncpy(ptp_dev_name, entry->d_name, sizeof(ptp_dev_name) - 1);
                    break;
                }
            }
            closedir(dir);
        }
    }

    if (ptp_dev_name[0] == '\0') {
        printf("[-] No PTP clock device available.\n");
        exit(1);
    }
    printf("[+] Target PTP clock device: %s\n", ptp_dev_name);

    /* 5. Ensure /dev/<ptp_dev_name> node exists */
    char dev_path[128];
    snprintf(dev_path, sizeof(dev_path), "/dev/%s", ptp_dev_name);

    struct stat dev_st;
    res = stat(dev_path, &dev_st);
    if (res < 0) {
        printf("[*] Creating device node %s...\n", dev_path);
        char sysfs_dev_path[128];
        snprintf(sysfs_dev_path, sizeof(sysfs_dev_path), "/sys/class/ptp/%s/dev", ptp_dev_name);
        int dev_file = open(sysfs_dev_path, O_RDONLY);
        if (dev_file < 0) {
            printf("[-] Failed to open %s: %s\n", sysfs_dev_path, strerror(errno));
            exit(1);
        }
        char dev_str[32] = {0};
        res = read(dev_file, dev_str, sizeof(dev_str) - 1);
        if (res <= 0) {
            printf("[-] Failed to read %s\n", sysfs_dev_path);
            close(dev_file);
            exit(1);
        }
        close(dev_file);

        int major = 0, minor = 0;
        if (sscanf(dev_str, "%d:%d", &major, &minor) != 2) {
            printf("[-] Failed to parse major:minor from '%s'\n", dev_str);
            exit(1);
        }

        res = mknod(dev_path, S_IFCHR | 0666, makedev(major, minor));
        if (res < 0 && errno != EEXIST) {
            printf("[-] Failed to mknod %s: %s\n", dev_path, strerror(errno));
            exit(1);
        }
        printf("[+] Created character device node %s (%d:%d).\n", dev_path, major, minor);
    } else {
        printf("[+] Device node %s already exists.\n", dev_path);
    }

    /* 6. Open /dev/<ptp_dev_name> with O_RDWR (required for clock_settime) */
    int fd_ptp = open(dev_path, O_RDWR);
    if (fd_ptp < 0) {
        printf("[-] Failed to open %s with O_RDWR: %s\n", dev_path, strerror(errno));
        exit(1);
    }
    printf("[+] Opened %s with O_RDWR.\n", dev_path);

    /* 7. Establish Dependency #1: clk->rwsem -> ptp->n_vclocks_mux via clock_settime */
    clockid_t clkid = FD_TO_CLOCKID(fd_ptp);
    struct timespec ts;
    res = clock_gettime(clkid, &ts);
    if (res < 0) {
        printf("[-] Failed clock_gettime on %s: %s\n", dev_path, strerror(errno));
        close(fd_ptp);
        exit(1);
    }
    printf("[+] clock_gettime succeeded: %ld sec, %ld nsec.\n",
           (long)ts.tv_sec, (long)ts.tv_nsec);

    ts.tv_sec += 1;
    res = clock_settime(clkid, &ts);
    printf("[+] Executed clock_settime(clkid, &ts): res=%d (errno: %s)\n",
           res, (res < 0) ? strerror(errno) : "Success");
    printf("[+] Lock dependency &clk->rwsem -> &ptp->n_vclocks_mux established.\n");

    /* 8. Open sysfs n_vclocks file */
    char nvclocks_path[128];
    snprintf(nvclocks_path, sizeof(nvclocks_path), "/sys/class/ptp/%s/n_vclocks", ptp_dev_name);
    int fd_vclocks = open(nvclocks_path, O_RDWR);
    if (fd_vclocks < 0) {
        printf("[-] Failed to open %s with O_RDWR: %s\n", nvclocks_path, strerror(errno));
        close(fd_ptp);
        exit(1);
    }
    printf("[+] Opened %s with O_RDWR.\n", nvclocks_path);

    /* Ensure virtual clock count is 0 */
    write_nvclocks(fd_vclocks, "0\n");

    /* 9. Trigger Dependency #0: ptp->n_vclocks_mux -> clk->rwsem via fault injection sweep */
    printf("[*] Starting fault-injection sweep (1..120) to trigger deadlock...\n");
    for (int n = 1; n <= 120; n++) {
        /* Ensure 0 virtual clocks before attempt */
        set_fail_nth(fd_fail, 0);
        write_nvclocks(fd_vclocks, "0\n");

        /* Set fail_nth to n */
        set_fail_nth(fd_fail, n);

        /* Trigger virtual clock registration */
        lseek(fd_vclocks, 0, SEEK_SET);
        int wres = write(fd_vclocks, "1\n", 2);

        /* Immediately disable fault injection */
        set_fail_nth(fd_fail, 0);

        /* Clean up virtual clock if it was created */
        write_nvclocks(fd_vclocks, "0\n");

        if (n % 10 == 0 || n <= 5) {
            printf("[*] Swept fail_nth=%d (write res=%d)\n", n, wres);
        }

        usleep(1000);
    }

    /* Also sweep with "2\n" in case multi-vclock registration is needed */
    printf("[*] Sweeping with '2' vclocks (1..120)...\n");
    for (int n = 1; n <= 120; n++) {
        set_fail_nth(fd_fail, 0);
        write_nvclocks(fd_vclocks, "0\n");

        set_fail_nth(fd_fail, n);

        lseek(fd_vclocks, 0, SEEK_SET);
        int wres = write(fd_vclocks, "2\n", 2);

        set_fail_nth(fd_fail, 0);
        write_nvclocks(fd_vclocks, "0\n");

        if (n % 20 == 0) {
            printf("[*] Swept 2-vclocks fail_nth=%d (write res=%d)\n", n, wres);
        }

        usleep(1000);
    }

    printf("[+] Fault-injection sweep completed.\n");

    sleep(1);

    close(fd_vclocks);
    close(fd_ptp);
    close(fd_fail);

    printf("[+] Reproducer finished.\n");
    return 0;
}
