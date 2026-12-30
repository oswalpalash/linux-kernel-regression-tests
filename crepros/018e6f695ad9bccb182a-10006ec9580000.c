// https://syzkaller.appspot.com/bug?id=5b2ce01f75edfe8670bcf976de1014d5b10f4c65
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <linux/loop.h>
#include <linux/falloc.h>
#include <pthread.h>
#include <errno.h>

// Copyright 2026 syzkaller project authors. All rights reserved.
// Use of this source code is governed by Apache 2 LICENSE that can be found in the LICENSE file.

// IMPORTANT: Do not copy the macros or definitions below directly into your reproducer.
// Instead, add the following line to your reproducer:
// #include "race_toolkit.h"

// --- Race Condition Toolkit ---
// Macros and snippets for CPU pinning, memory barriers, and userfaultfd.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

// Unbuffered I/O: Ensure logs are written immediately.
#define SETUP_UNBUFFERED_IO() setvbuf(stdout, NULL, _IONBF, 0)

// CPU Pinning: Pin the current thread to a specific CPU core.
#define PIN_TO_CPU(cpu)                                                \
	do {                                                           \
		cpu_set_t mask;                                        \
		CPU_ZERO(&mask);                                       \
		CPU_SET(cpu, &mask);                                   \
		if (sched_setaffinity(0, sizeof(mask), &mask) == -1) { \
			perror("sched_setaffinity");                   \
		}                                                      \
	} while (0)

// Memory Barrier: Ensure memory ordering.
#define MB() __atomic_thread_fence(__ATOMIC_SEQ_CST)

// Spin-wait Barrier: Wait until a memory location has a specific value.
// Best for tight race windows (low latency, no context switches).
#define WAIT_ON(addr, val)                                               \
	do {                                                             \
		while (__atomic_load_n(addr, __ATOMIC_ACQUIRE) != (val)) \
			;                                                \
	} while (0)

// Signal: Set a memory location to a specific value to release a WAIT_ON.
#define SIGNAL(addr, val) __atomic_store_n(addr, val, __ATOMIC_RELEASE)

// --- Timing Primitives ---
// Robust timing loops in VM environments (using CLOCK_MONOTONIC to avoid time(NULL) jumps).

static inline double timer_elapsed_sec(struct timespec* start)
{
	struct timespec now;
	if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
		perror("clock_gettime(CLOCK_MONOTONIC) elapsed");
		exit(1);
	}
	return (double)(now.tv_sec - start->tv_sec) + (double)(now.tv_nsec - start->tv_nsec) / 1e9;
}

// Initialize a monotonic timer variable.
#define TIMER_START(t)                                          \
	struct timespec t;                                      \
	if (clock_gettime(CLOCK_MONOTONIC, &t) == -1) {         \
		perror("clock_gettime(CLOCK_MONOTONIC) start"); \
		exit(1);                                        \
	}

// Check if the elapsed time since 't' is less than 'sec' seconds.
#define TIMER_NOT_EXPIRED(t, sec) (timer_elapsed_sec(&(t)) < (double)(sec))

// Futex-based Event: Shared with syzkaller executor.
// Best for general synchronization or longer waits to save CPU.
typedef struct {
	int state;
} event_t;

static void event_init(event_t* ev)
{
	ev->state = 0;
}
static void event_reset(event_t* ev)
{
	ev->state = 0;
}

static void event_set(event_t* ev)
{
	if (__atomic_load_n(&ev->state, __ATOMIC_ACQUIRE)) {
		fprintf(stderr, "event already set\n");
		exit(1);
	}
	__atomic_store_n(&ev->state, 1, __ATOMIC_RELEASE);
	syscall(SYS_futex, &ev->state, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1000000);
}

static void event_wait(event_t* ev)
{
	while (!__atomic_load_n(&ev->state, __ATOMIC_ACQUIRE))
		syscall(SYS_futex, &ev->state, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0, 0);
}

// userfaultfd setup: Register a memory range for page fault handling.
static int setup_uffd(void* addr, size_t len)
{
	int uffd = syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK);
	if (uffd == -1)
		return -1;
	struct uffdio_api api = {.api = UFFD_API, .features = 0};
	if (ioctl(uffd, UFFDIO_API, &api) == -1) {
		close(uffd);
		return -1;
	}
	struct uffdio_register reg = {
	    .range = {.start = (uintptr_t)addr, .len = len},
	    .mode = UFFDIO_REGISTER_MODE_MISSING};
	if (ioctl(uffd, UFFDIO_REGISTER, &reg) == -1) {
		close(uffd);
		return -1;
	}
	return uffd;
}

// --- Guidance on Usage ---
// 1. Use WAIT_ON/SIGNAL for tight race conditions to avoid scheduling overhead.
// 2. Use event_t (futexes) for general coordination or when waiting for longer periods.
// 3. Always use PIN_TO_CPU to increase race probability on multi-core systems.
// 4. Use setup_uffd to register a memory range for page fault handling. This allows you to
//    pause a thread accessing that memory until you handle the fault, creating a reliable
//    and controllable race window.
// 5. Call SETUP_UNBUFFERED_IO() at the start of main() to ensure that logs are printed
//    immediately. This is essential for understanding the exact interleaving of events
//    when debugging race conditions.
// 6. For timing-based loops (e.g., running a race for 10 seconds), do NOT use time(NULL)
//    or loops relying on real-time clocks, as VM clocks are highly unreliable and can fail or drift.
//    Instead, use the robust monotonic timing primitives TIMER_START and TIMER_NOT_EXPIRED:
//        TIMER_START(start);
//        while (TIMER_NOT_EXPIRED(start, 10.0)) {
//            // Your race logic here
//        }


#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif

int fd1, fd2;
volatile int start_flag = 0;
char write_buf[2048];

void *thread1(void *arg) {
    PIN_TO_CPU(0);
    WAIT_ON(&start_flag, 1);
    for (int i = 1; i <= 100; i++) {
        fallocate(fd1, FALLOC_FL_KEEP_SIZE, i * 2048, 2048);
    }
    return NULL;
}

void *thread2(void *arg) {
    PIN_TO_CPU(1);
    WAIT_ON(&start_flag, 1);
    for (int i = 1; i <= 100; i++) {
        if (write(fd2, write_buf, 2048) < 0) {
            // Ignore write errors (e.g., ENOSPC) to keep racing
        }
    }
    return NULL;
}

void create_fat16(const char *filename) {
    int fd = open(filename, O_CREAT | O_RDWR | O_TRUNC, 0666);
    if (fd < 0) {
        printf("[-] Failed to open %s: %s\n", filename, strerror(errno));
        exit(1);
    }
    uint8_t boot[512] = {0};
    boot[11] = 0x00; boot[12] = 0x02; // 512 bytes per sector
    boot[13] = 4; // 4 sectors per cluster (2KB clusters)
    boot[14] = 1; boot[15] = 0; // 1 reserved sector
    boot[16] = 2; // 2 FATs
    boot[17] = 0x00; boot[18] = 0x02; // 512 root dir entries
    boot[19] = 0x00; boot[20] = 0x00; // 0 total sectors (use 32-bit field)
    boot[21] = 0xF8; // media type
    boot[22] = 0x00; boot[23] = 0x01; // 256 sectors per FAT
    boot[32] = 0x00; boot[33] = 0x00; boot[34] = 0x04; boot[35] = 0x00; // 262144 total sectors (128MB)
    boot[510] = 0x55; boot[511] = 0xAA; // boot signature
    
    if (write(fd, boot, 512) != 512) {
        printf("[-] Failed to write boot sector: %s\n", strerror(errno));
        exit(1);
    }

    // Write FAT1 (Mark cluster 0 and 1 as reserved/EOF)
    uint8_t fat[256 * 512] = {0};
    fat[0] = 0xF8; fat[1] = 0xFF; fat[2] = 0xFF; fat[3] = 0xFF;
    if (write(fd, fat, sizeof(fat)) != sizeof(fat)) {
        printf("[-] Failed to write FAT1: %s\n", strerror(errno));
        exit(1);
    }

    // Write FAT2
    if (write(fd, fat, sizeof(fat)) != sizeof(fat)) {
        printf("[-] Failed to write FAT2: %s\n", strerror(errno));
        exit(1);
    }

    // Write Root Directory
    uint8_t root_dir[512 * 32] = {0};
    if (write(fd, root_dir, sizeof(root_dir)) != sizeof(root_dir)) {
        printf("[-] Failed to write root dir: %s\n", strerror(errno));
        exit(1);
    }

    // Pad to 128MB (sparse file)
    if (ftruncate(fd, 262144 * 512) < 0) {
        printf("[-] Failed to ftruncate: %s\n", strerror(errno));
        exit(1);
    }
    close(fd);
    printf("[+] create_fat16 successful.\n");
}

int setup_loop(const char *file, char *dev_name) {
    int loop_ctl = open("/dev/loop-control", O_RDWR);
    if (loop_ctl < 0) {
        printf("[-] Failed to open /dev/loop-control: %s\n", strerror(errno));
        exit(1);
    }
    int dev_nr = ioctl(loop_ctl, LOOP_CTL_GET_FREE);
    if (dev_nr < 0) {
        printf("[-] Failed to get free loop device: %s\n", strerror(errno));
        exit(1);
    }
    close(loop_ctl);
    
    sprintf(dev_name, "/dev/loop%d", dev_nr);
    int loop_fd = open(dev_name, O_RDWR);
    if (loop_fd < 0) {
        printf("[-] Failed to open %s: %s\n", dev_name, strerror(errno));
        exit(1);
    }
    
    int file_fd = open(file, O_RDWR);
    if (file_fd < 0) {
        printf("[-] Failed to open %s: %s\n", file, strerror(errno));
        exit(1);
    }
    
    if (ioctl(loop_fd, LOOP_SET_FD, file_fd) < 0) {
        printf("[-] Failed to LOOP_SET_FD: %s\n", strerror(errno));
        exit(1);
    }
    close(file_fd);
    close(loop_fd); // MUST close before mounting
    printf("[+] setup_loop successful.\n");
    return dev_nr;
}

int main() {
    SETUP_UNBUFFERED_IO();
    
    const char *img_name = "image.fat";
    create_fat16(img_name);
    
    char dev_name[64];
    int dev_nr = setup_loop(img_name, dev_name);
    
    if (mkdir("/mnt/fat", 0777) < 0 && errno != EEXIST) {
        printf("[-] Failed to mkdir /mnt/fat: %s\n", strerror(errno));
        exit(1);
    }
    
    int retries = 0;
    while (mount(dev_name, "/mnt/fat", "vfat", 0, "") < 0) {
        if (errno == EBUSY && retries < 10000) {
            usleep(1000);
            retries++;
        } else {
            printf("[-] Failed to mount vfat: %s\n", strerror(errno));
            exit(1);
        }
    }
    printf("[+] mount vfat successful.\n");
    
    TIMER_START(start);
    int i = 0;
    
    while (TIMER_NOT_EXPIRED(start, 5.0)) {
        char name1[64], name2[64];
        sprintf(name1, "/mnt/fat/file1_%d", i);
        sprintf(name2, "/mnt/fat/file2_%d", i);
        
        fd1 = open(name1, O_CREAT | O_RDWR | O_TRUNC, 0666);
        if (fd1 < 0) {
            printf("[-] Failed to open %s: %s\n", name1, strerror(errno));
            exit(1);
        }
        fd2 = open(name2, O_CREAT | O_RDWR | O_TRUNC, 0666);
        if (fd2 < 0) {
            printf("[-] Failed to open %s: %s\n", name2, strerror(errno));
            exit(1);
        }
        
        if (write(fd1, "A", 1) != 1) {
            printf("[-] Failed to write to %s: %s\n", name1, strerror(errno));
            exit(1);
        }
        if (write(fd2, "B", 1) != 1) {
            printf("[-] Failed to write to %s: %s\n", name2, strerror(errno));
            exit(1);
        }
        
        start_flag = 0;
        pthread_t t1, t2;
        pthread_create(&t1, NULL, thread1, NULL);
        pthread_create(&t2, NULL, thread2, NULL);
        
        SIGNAL(&start_flag, 1);
        
        pthread_join(t1, NULL);
        pthread_join(t2, NULL);
        
        close(fd1);
        close(fd2);
        
        unlink(name1);
        unlink(name2);
        i++;
    }
    
    if (umount("/mnt/fat") < 0) {
        printf("[-] Failed to umount: %s\n", strerror(errno));
        exit(1);
    }
    printf("[+] umount successful.\n");
    
    int loop_fd = open(dev_name, O_RDWR);
    if (loop_fd >= 0) {
        if (ioctl(loop_fd, LOOP_CLR_FD) < 0) {
            printf("[-] Failed to LOOP_CLR_FD: %s\n", strerror(errno));
        } else {
            printf("[+] LOOP_CLR_FD successful.\n");
        }
        close(loop_fd);
    }
    
    unlink(img_name);
    rmdir("/mnt/fat");
    
    printf("[+] All done.\n");
    return 0;
}