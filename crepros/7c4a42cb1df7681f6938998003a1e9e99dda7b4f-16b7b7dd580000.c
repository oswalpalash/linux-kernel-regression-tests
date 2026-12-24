// https://syzkaller.appspot.com/bug?id=7c4a42cb1df7681f6938998003a1e9e99dda7b4f
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sched.h>
#include <pthread.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <net/if.h>
#include <netinet/in.h>
#include <linux/if_packet.h>
#include <linux/if_ether.h>
#include <linux/sctp.h>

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


#ifndef IPPROTO_SCTP
#define IPPROTO_SCTP 132
#endif

#ifndef SOL_SCTP
#define SOL_SCTP 132
#endif

#ifndef SOL_IPV6
#define SOL_IPV6 41
#endif

#ifndef IPV6_RECVERR
#define IPV6_RECVERR 25
#endif

#ifndef SCTP_GET_ASSOC_ID_LIST
#define SCTP_GET_ASSOC_ID_LIST 29
#endif

#ifndef SCTP_SOCKOPT_PEELOFF
#define SCTP_SOCKOPT_PEELOFF 102
#endif

#define SERVER_PORT 12345
#define NUM_CACHED_PKTS 8

struct my_sctp_assoc_ids {
    uint32_t gaids_number_of_ids;
    sctp_assoc_t gaids_assoc_id[64];
};

struct my_icmp6hdr {
    uint8_t type;
    uint8_t code;
    uint16_t cksum;
    uint32_t data;
};

struct icmp6_err_packet {
    struct my_icmp6hdr hdr;
    uint8_t orig_pkt[52];
};

struct cached_pkt {
    uint8_t data[52];
    uint16_t client_port;
    volatile int valid;
};

static struct cached_pkt g_pkts[NUM_CACHED_PKTS];
static pthread_mutex_t g_pkt_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_any_pkt_valid = 0;
static volatile int g_running = 1;

static unsigned long g_conns_done = 0;
static unsigned long g_peeloffs_done = 0;
static unsigned long g_icmp_sent = 0;

static int cpu_peel = 0;
static int cpu_inj = 1;

static void *sniffer_thread(void *arg) {
    PIN_TO_CPU(cpu_inj);
    int pkt_fd = (int)(intptr_t)arg;
    uint8_t rx_buf[1024];

    while (__atomic_load_n(&g_running, __ATOMIC_RELAXED)) {
        ssize_t n = recv(pkt_fd, rx_buf, sizeof(rx_buf), 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            }
            break;
        }

        /* An IPv6 packet has at least 40 bytes; SCTP common header is 12 bytes. */
        if (n >= 52 && rx_buf[6] == IPPROTO_SCTP) {
            uint16_t sport = *(uint16_t *)(rx_buf + 40);
            uint16_t dport = *(uint16_t *)(rx_buf + 42);

            /* Match packets sent by the server to any client */
            if (sport == htons(SERVER_PORT)) {
                int idx = (int)(ntohs(dport) % NUM_CACHED_PKTS);
                pthread_mutex_lock(&g_pkt_lock);
                memcpy(g_pkts[idx].data, rx_buf, 52);
                g_pkts[idx].client_port = ntohs(dport);
                g_pkts[idx].valid = 1;
                __atomic_store_n(&g_any_pkt_valid, 1, __ATOMIC_RELEASE);
                pthread_mutex_unlock(&g_pkt_lock);
            }
        }
    }
    return NULL;
}

static void *icmp_injector_thread(void *arg) {
    PIN_TO_CPU(cpu_inj);
    int raw_icmp_fd = (int)(intptr_t)arg;

    struct sockaddr_in6 dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin6_family = AF_INET6;
    dst.sin6_addr = in6addr_loopback;

    struct icmp6_err_packet err_pkt;
    memset(&err_pkt.hdr, 0, sizeof(err_pkt.hdr));
    err_pkt.hdr.type = 1; /* ICMPV6_DEST_UNREACH */
    err_pkt.hdr.code = 3; /* ICMPV6_ADDR_UNREACH */
    err_pkt.hdr.cksum = 0;
    err_pkt.hdr.data = 0;

    while (__atomic_load_n(&g_running, __ATOMIC_RELAXED)) {
        if (!__atomic_load_n(&g_any_pkt_valid, __ATOMIC_ACQUIRE)) {
            usleep(100);
            continue;
        }

        for (int i = 0; i < NUM_CACHED_PKTS && __atomic_load_n(&g_running, __ATOMIC_RELAXED); i++) {
            if (!g_pkts[i].valid)
                continue;

            pthread_mutex_lock(&g_pkt_lock);
            memcpy(err_pkt.orig_pkt, g_pkts[i].data, 52);
            pthread_mutex_unlock(&g_pkt_lock);

            /* Burst send ICMP packets matching this association */
            for (int b = 0; b < 16 && __atomic_load_n(&g_running, __ATOMIC_RELAXED); b++) {
                ssize_t s = sendto(raw_icmp_fd, &err_pkt, sizeof(err_pkt), 0,
                                   (struct sockaddr *)&dst, sizeof(dst));
                if (s >= 0) {
                    __atomic_fetch_add(&g_icmp_sent, 1, __ATOMIC_RELAXED);
                }
            }
        }
        sched_yield();
    }
    return NULL;
}

static void *peeloff_thread(void *arg) {
    PIN_TO_CPU(cpu_peel);
    int srv_fd = (int)(intptr_t)arg;

    while (__atomic_load_n(&g_running, __ATOMIC_RELAXED)) {
        struct my_sctp_assoc_ids ids;
        socklen_t len = sizeof(ids);
        memset(&ids, 0, sizeof(ids));

        int ret = getsockopt(srv_fd, SOL_SCTP, SCTP_GET_ASSOC_ID_LIST, &ids, &len);
        if (ret == 0 && ids.gaids_number_of_ids > 0) {
            for (uint32_t i = 0; i < ids.gaids_number_of_ids && i < 64 &&
                 __atomic_load_n(&g_running, __ATOMIC_RELAXED); i++) {
                sctp_peeloff_arg_t peel;
                memset(&peel, 0, sizeof(peel));
                peel.associd = ids.gaids_assoc_id[i];
                peel.sd = 0;
                socklen_t plen = sizeof(peel);

                if (getsockopt(srv_fd, SOL_SCTP, SCTP_SOCKOPT_PEELOFF, &peel, &plen) == 0) {
                    __atomic_fetch_add(&g_peeloffs_done, 1, __ATOMIC_RELAXED);
                    if (peel.sd >= 0) {
                        close(peel.sd);
                    }
                }
            }
        }
        sched_yield();
    }
    return NULL;
}

static void *client_thread(void *arg) {
    (void)arg;
    PIN_TO_CPU(cpu_peel);

    struct sockaddr_in6 srv_addr;
    memset(&srv_addr, 0, sizeof(srv_addr));
    srv_addr.sin6_family = AF_INET6;
    srv_addr.sin6_port = htons(SERVER_PORT);
    srv_addr.sin6_addr = in6addr_loopback;

    char msg_buf[64] = "SCTP_DATA_CHUNK";

    while (__atomic_load_n(&g_running, __ATOMIC_RELAXED)) {
        int cl_fd = socket(AF_INET6, SOCK_SEQPACKET, IPPROTO_SCTP);
        if (cl_fd < 0) {
            usleep(200);
            continue;
        }

        if (connect(cl_fd, (struct sockaddr *)&srv_addr, sizeof(srv_addr)) == 0) {
            __atomic_fetch_add(&g_conns_done, 1, __ATOMIC_RELAXED);
            for (int i = 0; i < 20 && __atomic_load_n(&g_running, __ATOMIC_RELAXED); i++) {
                ssize_t s = send(cl_fd, msg_buf, sizeof(msg_buf), MSG_NOSIGNAL);
                if (s < 0)
                    break;
                usleep(100);
            }
        }
        close(cl_fd);
        usleep(100);
    }
    return NULL;
}

int main(void) {
    SETUP_UNBUFFERED_IO();
    printf("[+] Starting reproduction candidate for WARNING in sctp_v6_err_handle...\n");

    /* Step 1: Unshare user and network namespaces */
    int res = unshare(CLONE_NEWUSER | CLONE_NEWNET);
    if (res < 0) {
        printf("[-] Failed to unshare(CLONE_NEWUSER | CLONE_NEWNET): %s, trying CLONE_NEWNET alone...\n",
               strerror(errno));
        res = unshare(CLONE_NEWNET);
        if (res < 0) {
            printf("[-] Failed to unshare(CLONE_NEWNET): %s\n", strerror(errno));
            exit(1);
        }
        printf("[+] unshare(CLONE_NEWNET) successful.\n");
    } else {
        printf("[+] unshare(CLONE_NEWUSER | CLONE_NEWNET) successful.\n");
    }

    /* Step 2: Configure loopback interface */
    int lo_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (lo_fd < 0) {
        printf("[-] Failed to open socket for lo configuration: %s\n", strerror(errno));
        exit(1);
    }
    printf("[+] socket(AF_INET, SOCK_DGRAM, 0) successful.\n");

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "lo", IFNAMSIZ - 1);
    ifr.ifr_flags = IFF_UP | IFF_RUNNING;
    res = ioctl(lo_fd, SIOCSIFFLAGS, &ifr);
    if (res < 0) {
        printf("[-] Failed to ioctl(SIOCSIFFLAGS) on lo: %s\n", strerror(errno));
        close(lo_fd);
        exit(1);
    }
    printf("[+] ioctl(SIOCSIFFLAGS) on lo successful.\n");

    res = close(lo_fd);
    if (res < 0) {
        printf("[-] Failed to close lo_fd: %s\n", strerror(errno));
        exit(1);
    }
    printf("[+] close(lo_fd) successful.\n");

    /* Step 3: Determine CPU layout */
    int num_cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (num_cpus > 1) {
        cpu_peel = 0;
        cpu_inj = 1;
    } else {
        cpu_peel = 0;
        cpu_inj = 0;
    }
    printf("[+] CPU layout: peeloff/client on CPU %d, sniffer/injector on CPU %d (total CPUs: %d)\n",
           cpu_peel, cpu_inj, num_cpus);

    /* Step 4: Create 1-to-many SCTP server socket */
    int srv_fd = socket(AF_INET6, SOCK_SEQPACKET, IPPROTO_SCTP);
    if (srv_fd < 0) {
        printf("[-] Failed to create SCTP server socket: %s\n", strerror(errno));
        exit(1);
    }
    printf("[+] socket(AF_INET6, SOCK_SEQPACKET, IPPROTO_SCTP) successful.\n");

    int opt = 1;
    res = setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    if (res < 0) {
        printf("[-] Failed to setsockopt(SO_REUSEADDR) on server socket: %s\n", strerror(errno));
        close(srv_fd);
        exit(1);
    }
    printf("[+] setsockopt(SO_REUSEADDR) on server socket successful.\n");

    res = setsockopt(srv_fd, SOL_IPV6, IPV6_RECVERR, &opt, sizeof(opt));
    if (res < 0) {
        printf("[-] setsockopt(IPV6_RECVERR) returned: %s (continuing)\n", strerror(errno));
    } else {
        printf("[+] setsockopt(IPV6_RECVERR) successful.\n");
    }

    struct sockaddr_in6 srv_addr;
    memset(&srv_addr, 0, sizeof(srv_addr));
    srv_addr.sin6_family = AF_INET6;
    srv_addr.sin6_port = htons(SERVER_PORT);
    srv_addr.sin6_addr = in6addr_loopback;

    res = bind(srv_fd, (struct sockaddr *)&srv_addr, sizeof(srv_addr));
    if (res < 0) {
        printf("[-] Failed to bind server socket to port %d: %s\n", SERVER_PORT, strerror(errno));
        close(srv_fd);
        exit(1);
    }
    printf("[+] bind() server socket to loopback port %d successful.\n", SERVER_PORT);

    res = listen(srv_fd, 128);
    if (res < 0) {
        printf("[-] Failed to listen on server socket: %s\n", strerror(errno));
        close(srv_fd);
        exit(1);
    }
    printf("[+] listen(srv_fd, 128) successful.\n");

    /* Step 5: Create packet sniffer socket */
    int pkt_fd = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_IPV6));
    if (pkt_fd < 0) {
        printf("[-] Failed to create AF_PACKET socket: %s\n", strerror(errno));
        close(srv_fd);
        exit(1);
    }
    printf("[+] socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_IPV6)) successful.\n");

    unsigned int lo_ifindex = if_nametoindex("lo");
    if (lo_ifindex == 0) {
        printf("[-] Failed to get ifindex for lo: %s\n", strerror(errno));
        close(srv_fd);
        close(pkt_fd);
        exit(1);
    }
    printf("[+] if_nametoindex(lo) successful (index %u).\n", lo_ifindex);

    struct sockaddr_ll sll;
    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_ifindex = (int)lo_ifindex;
    sll.sll_protocol = htons(ETH_P_IPV6);

    res = bind(pkt_fd, (struct sockaddr *)&sll, sizeof(sll));
    if (res < 0) {
        printf("[-] Failed to bind AF_PACKET socket to lo: %s\n", strerror(errno));
        close(srv_fd);
        close(pkt_fd);
        exit(1);
    }
    printf("[+] bind(pkt_fd, lo) successful.\n");

    struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
    res = setsockopt(pkt_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (res < 0) {
        printf("[-] setsockopt(SO_RCVTIMEO) on pkt_fd failed: %s\n", strerror(errno));
    } else {
        printf("[+] setsockopt(SO_RCVTIMEO) on pkt_fd successful.\n");
    }

    /* Step 6: Create raw ICMPv6 socket */
    int raw_icmp_fd = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
    if (raw_icmp_fd < 0) {
        printf("[-] Failed to create raw ICMPv6 socket: %s\n", strerror(errno));
        close(srv_fd);
        close(pkt_fd);
        exit(1);
    }
    printf("[+] socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6) successful.\n");

    /* Step 7: Launch worker threads */
    pthread_t sniffer_tid, injector_tid, peeloff_tid, client_tid1, client_tid2;

    res = pthread_create(&sniffer_tid, NULL, sniffer_thread, (void *)(intptr_t)pkt_fd);
    if (res != 0) {
        printf("[-] Failed to create sniffer_thread: %s\n", strerror(res));
        exit(1);
    }
    printf("[+] sniffer_thread created successfully.\n");

    res = pthread_create(&peeloff_tid, NULL, peeloff_thread, (void *)(intptr_t)srv_fd);
    if (res != 0) {
        printf("[-] Failed to create peeloff_thread: %s\n", strerror(res));
        exit(1);
    }
    printf("[+] peeloff_thread created successfully.\n");

    res = pthread_create(&injector_tid, NULL, icmp_injector_thread, (void *)(intptr_t)raw_icmp_fd);
    if (res != 0) {
        printf("[-] Failed to create icmp_injector_thread: %s\n", strerror(res));
        exit(1);
    }
    printf("[+] icmp_injector_thread created successfully.\n");

    res = pthread_create(&client_tid1, NULL, client_thread, NULL);
    if (res != 0) {
        printf("[-] Failed to create client_thread 1: %s\n", strerror(res));
        exit(1);
    }
    printf("[+] client_thread 1 created successfully.\n");

    res = pthread_create(&client_tid2, NULL, client_thread, NULL);
    if (res != 0) {
        printf("[-] Failed to create client_thread 2: %s\n", strerror(res));
        exit(1);
    }
    printf("[+] client_thread 2 created successfully.\n");

    /* Step 8: Verify first SCTP packet capture and initial ICMP injection */
    printf("[*] Waiting for sniffer to capture first SCTP association packet...\n");
    int wait_ms = 0;
    while (!__atomic_load_n(&g_any_pkt_valid, __ATOMIC_ACQUIRE) && wait_ms < 5000) {
        usleep(10000);
        wait_ms += 10;
    }
    if (!__atomic_load_n(&g_any_pkt_valid, __ATOMIC_ACQUIRE)) {
        printf("[-] Timed out waiting for sniffer to capture SCTP packet\n");
        exit(1);
    }
    printf("[+] First SCTP packet captured by sniffer within %d ms.\n", wait_ms);

    struct icmp6_err_packet test_pkt;
    memset(&test_pkt.hdr, 0, sizeof(test_pkt.hdr));
    test_pkt.hdr.type = 1;
    test_pkt.hdr.code = 3;
    pthread_mutex_lock(&g_pkt_lock);
    for (int i = 0; i < NUM_CACHED_PKTS; i++) {
        if (g_pkts[i].valid) {
            memcpy(test_pkt.orig_pkt, g_pkts[i].data, 52);
            break;
        }
    }
    pthread_mutex_unlock(&g_pkt_lock);

    struct sockaddr_in6 dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin6_family = AF_INET6;
    dst.sin6_addr = in6addr_loopback;

    ssize_t sres = sendto(raw_icmp_fd, &test_pkt, sizeof(test_pkt), 0,
                          (struct sockaddr *)&dst, sizeof(dst));
    if (sres < 0) {
        printf("[-] Initial sendto on raw ICMPv6 socket failed: %s\n", strerror(errno));
        exit(1);
    }
    printf("[+] Initial ICMPv6 packet injected successfully (%zd bytes sent).\n", sres);

    /* Step 9: Run racing loop */
    printf("[*] Running race condition loop for 12 seconds...\n");
    TIMER_START(race_timer);
    int elapsed_sec = 0;
    while (TIMER_NOT_EXPIRED(race_timer, 12.0)) {
        sleep(2);
        elapsed_sec += 2;
        printf("[+] Race progress: %d s, connections: %lu, peeloffs: %lu, ICMP sent: %lu\n",
               elapsed_sec,
               __atomic_load_n(&g_conns_done, __ATOMIC_RELAXED),
               __atomic_load_n(&g_peeloffs_done, __ATOMIC_RELAXED),
               __atomic_load_n(&g_icmp_sent, __ATOMIC_RELAXED));
    }

    /* Step 10: Teardown */
    printf("[*] Stopping worker threads...\n");
    __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);

    pthread_join(client_tid1, NULL);
    pthread_join(client_tid2, NULL);
    pthread_join(peeloff_tid, NULL);
    pthread_join(injector_tid, NULL);
    pthread_join(sniffer_tid, NULL);

    close(srv_fd);
    close(pkt_fd);
    close(raw_icmp_fd);
    printf("[+] Clean shutdown complete.\n");

    return 0;
}
