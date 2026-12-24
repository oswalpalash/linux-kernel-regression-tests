// https://syzkaller.appspot.com/bug?id=b2d1f9db0ed20e6e436416bff0a1e05740fda8cc
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sched.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <linux/ip.h>
#include <linux/udp.h>
#include <linux/mroute.h>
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


#define MAX_INJECT_THREADS 8

static volatile int running = 1;
static int mroute_sk = -1;
static int tun0_fd = -1;
static int tun0_ifindex = 0;

static unsigned short ip_checksum(void *vdata, size_t length)
{
	char *data = (char *)vdata;
	uint32_t acc = 0;
	for (size_t i = 0; i + 1 < length; i += 2) {
		uint16_t word;
		memcpy(&word, data + i, 2);
		acc += word;
	}
	while (acc >> 16)
		acc = (acc & 0xffff) + (acc >> 16);
	return ~acc;
}

static int create_tun(const char *name, const char *ip_addr, const char *netmask, int *out_ifindex)
{
	int fd = open("/dev/net/tun", O_RDWR);
	if (fd < 0) {
		printf("[-] Failed to open(/dev/net/tun) for %s: %s\n", name, strerror(errno));
		exit(1);
	}
	printf("[+] open(/dev/net/tun) for %s successful.\n", name);

	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
	strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
	int res = ioctl(fd, TUNSETIFF, &ifr);
	if (res < 0) {
		printf("[-] Failed to ioctl(TUNSETIFF) for %s: %s\n", name, strerror(errno));
		exit(1);
	}
	printf("[+] ioctl(TUNSETIFF) for %s successful.\n", name);

	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0) {
		printf("[-] Failed to socket(AF_INET, SOCK_DGRAM) for %s: %s\n", name, strerror(errno));
		exit(1);
	}

	res = ioctl(s, SIOCGIFFLAGS, &ifr);
	if (res < 0) {
		printf("[-] Failed to ioctl(SIOCGIFFLAGS) for %s: %s\n", name, strerror(errno));
		exit(1);
	}

	ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
	res = ioctl(s, SIOCSIFFLAGS, &ifr);
	if (res < 0) {
		printf("[-] Failed to ioctl(SIOCSIFFLAGS) for %s: %s\n", name, strerror(errno));
		exit(1);
	}

	struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = inet_addr(ip_addr);
	res = ioctl(s, SIOCSIFADDR, &ifr);
	if (res < 0) {
		printf("[-] Failed to ioctl(SIOCSIFADDR) for %s: %s\n", name, strerror(errno));
		exit(1);
	}

	sin->sin_addr.s_addr = inet_addr(netmask);
	res = ioctl(s, SIOCSIFNETMASK, &ifr);
	if (res < 0) {
		printf("[-] Failed to ioctl(SIOCSIFNETMASK) for %s: %s\n", name, strerror(errno));
		exit(1);
	}

	res = ioctl(s, SIOCGIFINDEX, &ifr);
	if (res < 0) {
		printf("[-] Failed to ioctl(SIOCGIFINDEX) for %s: %s\n", name, strerror(errno));
		exit(1);
	}
	*out_ifindex = ifr.ifr_ifindex;

	res = close(s);
	if (res < 0) {
		printf("[-] Failed to close socket for %s: %s\n", name, strerror(errno));
		exit(1);
	}

	printf("[+] %s configured successfully with ifindex %d.\n", name, *out_ifindex);
	return fd;
}

static void disable_rp_filter(const char *path)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0) {
		printf("[-] Failed to open %s: %s\n", path, strerror(errno));
		exit(1);
	}
	int res = write(fd, "0", 1);
	if (res < 0) {
		printf("[-] Failed to write 0 to %s: %s\n", path, strerror(errno));
		exit(1);
	}
	res = close(fd);
	if (res < 0) {
		printf("[-] Failed to close %s: %s\n", path, strerror(errno));
		exit(1);
	}
	printf("[+] Successfully disabled rp_filter via %s.\n", path);
}

static void *vif_toggle_thread(void *arg)
{
	(void)arg;
	PIN_TO_CPU(0);

	struct vifctl vif_add;
	memset(&vif_add, 0, sizeof(vif_add));
	vif_add.vifc_vifi = 1;
	vif_add.vifc_flags = VIFF_USE_IFINDEX;
	vif_add.vifc_threshold = 1;
	vif_add.vifc_lcl_ifindex = tun0_ifindex;

	struct vifctl vif_del;
	memset(&vif_del, 0, sizeof(vif_del));
	vif_del.vifc_vifi = 1;

	while (__atomic_load_n(&running, __ATOMIC_RELAXED)) {
		setsockopt(mroute_sk, IPPROTO_IP, MRT_ADD_VIF, &vif_add, sizeof(vif_add));
		setsockopt(mroute_sk, IPPROTO_IP, MRT_DEL_VIF, &vif_del, sizeof(vif_del));
	}
	return NULL;
}

static void *packet_inject_thread(void *arg)
{
	int cpu = (int)(intptr_t)arg;
	PIN_TO_CPU(cpu);

	char pkt[64];
	int payload_len = 16;
	int total_len = sizeof(struct iphdr) + sizeof(struct udphdr) + payload_len;

	memset(pkt, 0, sizeof(pkt));
	struct iphdr *iph = (struct iphdr *)pkt;
	struct udphdr *udph = (struct udphdr *)(pkt + sizeof(struct iphdr));

	iph->version = 4;
	iph->ihl = 5;
	iph->tos = 0;
	iph->tot_len = htons(total_len);
	iph->id = htons(0x1337);
	iph->frag_off = 0;
	iph->ttl = 64;
	iph->protocol = IPPROTO_UDP;
	iph->saddr = inet_addr("10.0.0.2");
	iph->daddr = inet_addr("224.1.2.3");
	iph->check = ip_checksum(iph, sizeof(struct iphdr));

	udph->source = htons(1234);
	udph->dest = htons(5678);
	udph->len = htons(sizeof(struct udphdr) + payload_len);
	udph->check = 0;

	while (__atomic_load_n(&running, __ATOMIC_RELAXED)) {
		ssize_t ret = write(tun0_fd, pkt, total_len);
		(void)ret;
	}
	return NULL;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("[+] Starting reproduction of ipmr array-index-out-of-bounds...\n");

	int res = unshare(CLONE_NEWNET);
	if (res < 0) {
		printf("[-] Failed to unshare(CLONE_NEWNET): %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] unshare(CLONE_NEWNET) successful.\n");

	disable_rp_filter("/proc/sys/net/ipv4/conf/all/rp_filter");
	disable_rp_filter("/proc/sys/net/ipv4/conf/default/rp_filter");

	int lo_sk = socket(AF_INET, SOCK_DGRAM, 0);
	if (lo_sk < 0) {
		printf("[-] Failed to socket(AF_INET, SOCK_DGRAM) for lo: %s\n", strerror(errno));
		exit(1);
	}
	struct ifreq ifr_lo;
	memset(&ifr_lo, 0, sizeof(ifr_lo));
	strncpy(ifr_lo.ifr_name, "lo", IFNAMSIZ - 1);
	res = ioctl(lo_sk, SIOCGIFFLAGS, &ifr_lo);
	if (res < 0) {
		printf("[-] Failed to ioctl(SIOCGIFFLAGS) for lo: %s\n", strerror(errno));
		exit(1);
	}
	ifr_lo.ifr_flags |= IFF_UP | IFF_RUNNING;
	res = ioctl(lo_sk, SIOCSIFFLAGS, &ifr_lo);
	if (res < 0) {
		printf("[-] Failed to ioctl(SIOCSIFFLAGS) for lo: %s\n", strerror(errno));
		exit(1);
	}
	res = close(lo_sk);
	if (res < 0) {
		printf("[-] Failed to close(lo_sk): %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Loopback interface brought UP successfully.\n");

	int tun1_ifindex = 0;
	tun0_fd = create_tun("tun0", "10.0.0.1", "255.255.255.0", &tun0_ifindex);
	int tun1_fd = create_tun("tun1", "10.0.1.1", "255.255.255.0", &tun1_ifindex);

	disable_rp_filter("/proc/sys/net/ipv4/conf/tun0/rp_filter");
	disable_rp_filter("/proc/sys/net/ipv4/conf/tun1/rp_filter");

	mroute_sk = socket(AF_INET, SOCK_RAW, IPPROTO_IGMP);
	if (mroute_sk < 0) {
		printf("[-] Failed to socket(AF_INET, SOCK_RAW, IPPROTO_IGMP): %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] socket(AF_INET, SOCK_RAW, IPPROTO_IGMP) successful.\n");

	int opt = 1;
	res = setsockopt(mroute_sk, IPPROTO_IP, MRT_INIT, &opt, sizeof(opt));
	if (res < 0) {
		printf("[-] Failed to setsockopt(MRT_INIT): %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] setsockopt(MRT_INIT) successful.\n");

	/* VIF 0 on tun1 (egress) */
	struct vifctl vif0;
	memset(&vif0, 0, sizeof(vif0));
	vif0.vifc_vifi = 0;
	vif0.vifc_flags = VIFF_USE_IFINDEX;
	vif0.vifc_threshold = 1;
	vif0.vifc_lcl_ifindex = tun1_ifindex;
	res = setsockopt(mroute_sk, IPPROTO_IP, MRT_ADD_VIF, &vif0, sizeof(vif0));
	if (res < 0) {
		printf("[-] Failed to setsockopt(MRT_ADD_VIF, vif0): %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Added persistent VIF 0 on tun1 successfully.\n");

	/* Static multicast route: ingress VIF 1 -> egress VIF 0 */
	struct mfcctl mfc;
	memset(&mfc, 0, sizeof(mfc));
	mfc.mfcc_origin.s_addr = inet_addr("10.0.0.2");
	mfc.mfcc_mcastgrp.s_addr = inet_addr("224.1.2.3");
	mfc.mfcc_parent = 1;
	mfc.mfcc_ttls[0] = 1;
	res = setsockopt(mroute_sk, IPPROTO_IP, MRT_ADD_MFC, &mfc, sizeof(mfc));
	if (res < 0) {
		printf("[-] Failed to setsockopt(MRT_ADD_MFC): %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Added static MFC entry (10.0.0.2 -> 224.1.2.3, parent 1, oif 0) successfully.\n");

	/* Test ADD/DEL VIF 1 */
	struct vifctl vif1_test;
	memset(&vif1_test, 0, sizeof(vif1_test));
	vif1_test.vifc_vifi = 1;
	vif1_test.vifc_flags = VIFF_USE_IFINDEX;
	vif1_test.vifc_threshold = 1;
	vif1_test.vifc_lcl_ifindex = tun0_ifindex;
	res = setsockopt(mroute_sk, IPPROTO_IP, MRT_ADD_VIF, &vif1_test, sizeof(vif1_test));
	if (res < 0) {
		printf("[-] Failed test setsockopt(MRT_ADD_VIF, vif1): %s\n", strerror(errno));
		exit(1);
	}
	res = setsockopt(mroute_sk, IPPROTO_IP, MRT_DEL_VIF, &vif1_test, sizeof(vif1_test));
	if (res < 0) {
		printf("[-] Failed test setsockopt(MRT_DEL_VIF, vif1): %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Test MRT_ADD_VIF / MRT_DEL_VIF on tun0 successful.\n");

	/* Test packet write to tun0 */
	char test_pkt[64];
	int payload_len = 16;
	int total_len = sizeof(struct iphdr) + sizeof(struct udphdr) + payload_len;
	memset(test_pkt, 0, sizeof(test_pkt));
	struct iphdr *iph = (struct iphdr *)test_pkt;
	struct udphdr *udph = (struct udphdr *)(test_pkt + sizeof(struct iphdr));
	iph->version = 4;
	iph->ihl = 5;
	iph->tot_len = htons(total_len);
	iph->id = htons(0x1337);
	iph->ttl = 64;
	iph->protocol = IPPROTO_UDP;
	iph->saddr = inet_addr("10.0.0.2");
	iph->daddr = inet_addr("224.1.2.3");
	iph->check = ip_checksum(iph, sizeof(struct iphdr));
	udph->source = htons(1234);
	udph->dest = htons(5678);
	udph->len = htons(sizeof(struct udphdr) + payload_len);
	udph->check = 0;

	res = write(tun0_fd, test_pkt, total_len);
	if (res < 0) {
		printf("[-] Failed test write to tun0: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Test packet written to tun0 successfully (%d bytes).\n", res);

	int ncpus = sysconf(_SC_NPROCESSORS_ONLN);
	if (ncpus < 1)
		ncpus = 1;
	printf("[+] Detected %d online CPUs.\n", ncpus);

	int num_inject_threads = (ncpus > 1) ? (ncpus - 1) : 2;
	if (num_inject_threads > MAX_INJECT_THREADS)
		num_inject_threads = MAX_INJECT_THREADS;
	printf("[+] Launching 1 toggle thread and %d packet injection threads...\n", num_inject_threads);

	pthread_t th_toggle;
	pthread_t th_inject[MAX_INJECT_THREADS];

	res = pthread_create(&th_toggle, NULL, vif_toggle_thread, NULL);
	if (res != 0) {
		printf("[-] Failed to create vif_toggle_thread: %s\n", strerror(res));
		exit(1);
	}

	for (int i = 0; i < num_inject_threads; i++) {
		int target_cpu = (ncpus > 1) ? ((i % (ncpus - 1)) + 1) : 0;
		res = pthread_create(&th_inject[i], NULL, packet_inject_thread, (void *)(intptr_t)target_cpu);
		if (res != 0) {
			printf("[-] Failed to create packet_inject_thread %d: %s\n", i, strerror(res));
			exit(1);
		}
	}
	printf("[+] All threads created and running race...\n");

	TIMER_START(t);
	while (TIMER_NOT_EXPIRED(t, 12.0)) {
		usleep(100000);
	}

	printf("[+] Race duration elapsed, stopping threads...\n");
	__atomic_store_n(&running, 0, __ATOMIC_RELEASE);
	pthread_join(th_toggle, NULL);
	for (int i = 0; i < num_inject_threads; i++) {
		pthread_join(th_inject[i], NULL);
	}
	printf("[+] Threads stopped.\n");

	close(tun0_fd);
	close(tun1_fd);
	close(mroute_sk);
	printf("[+] Cleanup complete. Exiting.\n");
	return 0;
}
