// https://syzkaller.appspot.com/bug?id=3714b1918abe1d983ab61346ecf9c4ecc75eaa7b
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
#include <linux/bpf.h>
#include <linux/futex.h>
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

// Lookup a kernel symbol (optionally "sym+0xoffset") via /proc/kallsyms.
static inline uint64_t kallsyms_lookup(const char* spec)
{
	size_t n = strcspn(spec, "+");
	char sym[128];
	if (n == 0 || n >= sizeof(sym))
		return 0;
	memcpy(sym, spec, n);
	sym[n] = '\0';
	uint64_t offset = spec[n] == '+' ? strtoull(spec + n + 1, NULL, 0) : 0;
	FILE* f = fopen("/proc/kallsyms", "r");
	if (!f)
		return 0;
	uint64_t addr = 0;
	char line[512];
	while (fgets(line, sizeof(line), f)) {
		unsigned long long a;
		char name[128];
		if (sscanf(line, "%llx %*c %127s", &a, name) == 2 && a != 0 && strcmp(name, sym) == 0) {
			addr = (uint64_t)a + offset;
			break;
		}
	}
	fclose(f);
	return addr;
}

// Hardware breakpoint delay injector: opens a PERF_TYPE_BREAKPOINT on (pid, addr) and
// attaches a bounded BPF_PROG_TYPE_PERF_EVENT loop that stalls inside the #DB handler for
// delay_us microseconds (capped by the 32768-iteration loop bound, ~1-3 ms per hit in VMs).
// Returns the perf_event fd (close it to detach), or -1 on error.
// Call with pid=0 in main() before pthread_create() so all threads inherit the breakpoint.
// Note: HW_BREAKPOINT_RW / HW_BREAKPOINT_W work on kernel data addresses even when
// CONFIG_KPROBES=n; HW_BREAKPOINT_X requires CONFIG_KPROBES=y for kernel text addresses.
static inline int setup_delay_bp(pid_t pid, uint64_t addr, uint32_t bp_type, uint64_t bp_len, uint32_t delay_us)
{
	uint64_t klong = (addr > 0xffffffffULL || sizeof(long) == 8) ? sizeof(uint64_t) : sizeof(long);
	struct perf_event_attr pe = {
	    .type = PERF_TYPE_BREAKPOINT,
	    .size = sizeof(pe),
	    .bp_type = bp_type,
	    .bp_addr = addr,
	    .bp_len = (bp_type == HW_BREAKPOINT_X) ? klong : bp_len,
	    .sample_period = 1,
	    .disabled = 1,
	    .inherit = 1,
	    .inherit_thread = 1,
	    .remove_on_exec = 1,
	};
	int pfd = syscall(__NR_perf_event_open, &pe, pid, -1, -1, PERF_FLAG_FD_CLOEXEC);
	if (pfd == -1)
		return -1;

	struct bpf_insn insns[] = {
	    // R0 = bpf_ktime_get_ns(); R6 = R0; R7 = 32768 (bounded loop limit);
	    // zero-extend uint32_t delay_us via 32-bit MOV then multiply by 1000 to avoid signed .imm overflow.
	    {.code = BPF_JMP | BPF_CALL, .imm = BPF_FUNC_ktime_get_ns},
	    {.code = BPF_ALU64 | BPF_MOV | BPF_X, .dst_reg = BPF_REG_6, .src_reg = BPF_REG_0},
	    {.code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_7, .imm = 32768},
	    {.code = BPF_ALU | BPF_MOV | BPF_K, .dst_reg = BPF_REG_8, .imm = (int32_t)delay_us},
	    {.code = BPF_ALU64 | BPF_MUL | BPF_K, .dst_reg = BPF_REG_8, .imm = 1000},
	    // loop: if (R7 == 0) goto exit (+4); R7 -= 1;
	    {.code = BPF_JMP | BPF_JEQ | BPF_K, .dst_reg = BPF_REG_7, .off = 4, .imm = 0},
	    {.code = BPF_ALU64 | BPF_SUB | BPF_K, .dst_reg = BPF_REG_7, .imm = 1},
	    // R0 = bpf_ktime_get_ns() - R6; if (R0 < R8) goto loop (-5);
	    {.code = BPF_JMP | BPF_CALL, .imm = BPF_FUNC_ktime_get_ns},
	    {.code = BPF_ALU64 | BPF_SUB | BPF_X, .dst_reg = BPF_REG_0, .src_reg = BPF_REG_6},
	    {.code = BPF_JMP | BPF_JLT | BPF_X, .dst_reg = BPF_REG_0, .src_reg = BPF_REG_8, .off = -5},
	    // exit: R0 = 0; exit
	    {.code = BPF_ALU64 | BPF_MOV | BPF_K, .dst_reg = BPF_REG_0, .imm = 0},
	    {.code = BPF_JMP | BPF_EXIT},
	};
	union bpf_attr attr = {
	    .prog_type = BPF_PROG_TYPE_PERF_EVENT,
	    .insn_cnt = sizeof(insns) / sizeof(insns[0]),
	    .insns = (uintptr_t)insns,
	    .license = (uintptr_t)"GPL",
	};
	int bfd = syscall(__NR_bpf, BPF_PROG_LOAD, &attr, sizeof(attr));
	if (bfd == -1) {
		close(pfd);
		return -1;
	}
	int ok = ioctl(pfd, PERF_EVENT_IOC_SET_BPF, bfd) == 0 &&
		 ioctl(pfd, PERF_EVENT_IOC_ENABLE, 0) == 0;
	close(bfd);
	if (!ok) {
		close(pfd);
		return -1;
	}
	return pfd;
}

// --- Guidance on Usage ---
// 1. Use WAIT_ON/SIGNAL for tight race conditions to avoid scheduling overhead.
// 2. Use event_t (futexes) for general coordination or when waiting for longer periods.
// 3. Always use PIN_TO_CPU to increase race probability on multi-core systems.
// 4. Use setup_uffd to register a memory range for page fault handling, or setup_delay_bp
//    (with kallsyms_lookup) to inject targeted hardware-breakpoint delays on kernel accesses.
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

#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/if_addr.h>
#include <rdma/rdma_user_cm.h>
#include <rdma/rdma_netlink.h>

#ifndef NETLINK_RDMA
#define NETLINK_RDMA 20
#endif

#ifndef RDMA_NL_NLDEV
#define RDMA_NL_NLDEV 5
#endif

#ifndef RDMA_NL_GET_TYPE
#define RDMA_NL_GET_TYPE(client, op) (((client) << 10) + (op))
#endif

#ifndef NLA_ALIGNTO
#define NLA_ALIGNTO 4
#endif
#ifndef NLA_ALIGN
#define NLA_ALIGN(len) (((len) + NLA_ALIGNTO - 1) & ~(NLA_ALIGNTO - 1))
#endif
#ifndef NLA_HDRLEN
#define NLA_HDRLEN ((int)NLA_ALIGN(sizeof(struct nlattr)))
#endif
#ifndef NLA_TYPE_MASK
#define NLA_TYPE_MASK ~(NLA_F_NESTED | NLA_F_NET_BYTEORDER)
#endif

#define NUM_IDS 32
#define TOTAL_ITERS 100
#define IBDEV_NAME "rxe_rep1"
#define NDEV_NAME "lo"

struct route_cmd_req {
    struct rdma_ucm_cmd_hdr hdr;
    struct rdma_ucm_resolve_route cmd;
};

struct destroy_cmd_req {
    struct rdma_ucm_cmd_hdr hdr;
    struct rdma_ucm_destroy_id cmd;
};

static int g_num_cpus = 1;
static volatile int g_go = 0;
static uint32_t g_dev_index = 0;
static int g_th1_nl_fd = -1;
static int g_ucma_fds[NUM_IDS];
static uint32_t g_cm_ids[NUM_IDS];
static struct route_cmd_req g_route_reqs[NUM_IDS];
static struct destroy_cmd_req g_destroy_reqs[NUM_IDS];
static struct rdma_ucm_destroy_id_resp g_destroy_resps[NUM_IDS];
static int g_initial_delay_us = 0;
static int g_destroy_delay_us = 0;

static void add_nla(struct nlmsghdr *nlh, size_t maxlen, uint16_t type, const void *data, uint16_t len)
{
    size_t alen = NLMSG_ALIGN(nlh->nlmsg_len);
    struct nlattr *nla = (struct nlattr *)((char *)nlh + alen);
    uint16_t nla_len = sizeof(struct nlattr) + len;
    size_t total_len = alen + NLA_ALIGN(nla_len);
    if (total_len > maxlen)
        return;
    nla->nla_type = type;
    nla->nla_len = nla_len;
    if (data && len > 0)
        memcpy((char *)nla + sizeof(struct nlattr), data, len);
    nlh->nlmsg_len = total_len;
}

static int recv_nl_ack(int nl_fd, uint32_t seq)
{
    char buf[4096];
    struct iovec iov = { .iov_base = buf, .iov_len = sizeof(buf) };
    struct sockaddr_nl sa;
    struct msghdr msg = {
        .msg_name = &sa,
        .msg_namelen = sizeof(sa),
        .msg_iov = &iov,
        .msg_iovlen = 1
    };

    while (1) {
        ssize_t ret = recvmsg(nl_fd, &msg, 0);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }

        struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
        while (NLMSG_OK(nlh, (size_t)ret)) {
            if (nlh->nlmsg_seq == seq) {
                if (nlh->nlmsg_type == NLMSG_ERROR) {
                    struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(nlh);
                    return err->error;
                }
                if (nlh->nlmsg_type == NLMSG_DONE)
                    return 0;
            }
            nlh = NLMSG_NEXT(nlh, ret);
        }
    }
}

static int open_rdma_nl(void)
{
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_RDMA);
    if (fd < 0) {
        printf("[-] Failed to open NETLINK_RDMA socket: %s\n", strerror(errno));
        return -errno;
    }
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        printf("[-] Failed to set SO_RCVTIMEO on NETLINK_RDMA socket: %s\n", strerror(errno));
        close(fd);
        return -errno;
    }
    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        printf("[-] Failed to bind NETLINK_RDMA socket: %s\n", strerror(errno));
        close(fd);
        return -errno;
    }
    return fd;
}

static int add_ip_addr(const char *ifname, const char *ip_str, int prefixlen)
{
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    if (fd < 0) {
        printf("[-] Failed to open NETLINK_ROUTE socket: %s\n", strerror(errno));
        return -errno;
    }
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        printf("[-] Failed to set SO_RCVTIMEO on NETLINK_ROUTE socket: %s\n", strerror(errno));
        close(fd);
        return -errno;
    }

    unsigned int ifindex = if_nametoindex(ifname);
    if (ifindex == 0) {
        printf("[-] Failed to get ifindex for %s: %s\n", ifname, strerror(errno));
        close(fd);
        return -ENODEV;
    }

    struct {
        struct nlmsghdr nlh;
        struct ifaddrmsg ifa;
        char buf[256];
    } req;
    memset(&req, 0, sizeof(req));
    req.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg));
    req.nlh.nlmsg_type = RTM_NEWADDR;
    req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_ACK;
    req.nlh.nlmsg_seq = 1;

    req.ifa.ifa_family = AF_INET;
    req.ifa.ifa_prefixlen = prefixlen;
    req.ifa.ifa_flags = IFA_F_PERMANENT;
    req.ifa.ifa_scope = RT_SCOPE_UNIVERSE;
    req.ifa.ifa_index = ifindex;

    struct in_addr addr;
    if (inet_pton(AF_INET, ip_str, &addr) != 1) {
        printf("[-] Invalid IP address %s\n", ip_str);
        close(fd);
        return -EINVAL;
    }

    add_nla(&req.nlh, sizeof(req), IFA_LOCAL, &addr, sizeof(addr));
    add_nla(&req.nlh, sizeof(req), IFA_ADDRESS, &addr, sizeof(addr));

    if (send(fd, &req, req.nlh.nlmsg_len, 0) < 0) {
        printf("[-] Failed to send RTM_NEWADDR: %s\n", strerror(errno));
        close(fd);
        return -errno;
    }

    int ret = recv_nl_ack(fd, 1);
    close(fd);
    return ret;
}

static int find_dev_index(int nl_fd, const char *target_name, uint32_t *out_index)
{
    static uint32_t seq = 1000;
    uint32_t req_seq = ++seq;

    struct {
        struct nlmsghdr nlh;
    } req;
    memset(&req, 0, sizeof(req));
    req.nlh.nlmsg_len = sizeof(req);
    req.nlh.nlmsg_type = RDMA_NL_GET_TYPE(RDMA_NL_NLDEV, RDMA_NLDEV_CMD_GET);
    req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    req.nlh.nlmsg_seq = req_seq;

    if (send(nl_fd, &req, sizeof(req), 0) < 0)
        return -errno;

    int found = 0;
    char buf[8192];
    int done = 0;
    while (!done) {
        ssize_t ret = recv(nl_fd, buf, sizeof(buf), 0);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }

        struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
        while (NLMSG_OK(nlh, (size_t)ret)) {
            if (nlh->nlmsg_seq == req_seq) {
                if (nlh->nlmsg_type == NLMSG_DONE) {
                    done = 1;
                    break;
                }
                if (nlh->nlmsg_type == NLMSG_ERROR) {
                    struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(nlh);
                    return err->error;
                }

                struct nlattr *nla = (struct nlattr *)NLMSG_DATA(nlh);
                int len = NLMSG_PAYLOAD(nlh, 0);
                uint32_t idx = 0;
                char name[64] = {0};

                while (len >= (int)sizeof(struct nlattr)) {
                    uint16_t nla_len = nla->nla_len;
                    uint16_t nla_type = nla->nla_type & NLA_TYPE_MASK;
                    if (nla_len < sizeof(struct nlattr) || nla_len > len)
                        break;
                    if (nla_type == RDMA_NLDEV_ATTR_DEV_INDEX && nla_len >= sizeof(struct nlattr) + sizeof(uint32_t)) {
                        memcpy(&idx, (char *)nla + NLA_HDRLEN, sizeof(uint32_t));
                    } else if (nla_type == RDMA_NLDEV_ATTR_DEV_NAME) {
                        int str_len = nla_len - NLA_HDRLEN;
                        if (str_len > 0 && str_len < (int)sizeof(name)) {
                            memcpy(name, (char *)nla + NLA_HDRLEN, str_len);
                            name[str_len] = '\0';
                        }
                    }
                    int aligned_len = NLA_ALIGN(nla_len);
                    nla = (struct nlattr *)((char *)nla + aligned_len);
                    len -= aligned_len;
                }

                if (name[0] && strcmp(name, target_name) == 0) {
                    if (out_index)
                        *out_index = idx;
                    found = 1;
                }
            }
            nlh = NLMSG_NEXT(nlh, ret);
        }
    }
    return found ? 0 : -ENOENT;
}

static int rdma_dellink(int nl_fd, uint32_t dev_index)
{
    static uint32_t seq = 2000;
    uint32_t req_seq = ++seq;

    struct {
        struct nlmsghdr nlh;
        char buf[256];
    } req;
    memset(&req, 0, sizeof(req));
    req.nlh.nlmsg_len = NLMSG_LENGTH(0);
    req.nlh.nlmsg_type = RDMA_NL_GET_TYPE(RDMA_NL_NLDEV, RDMA_NLDEV_CMD_DELLINK);
    req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    req.nlh.nlmsg_seq = req_seq;

    add_nla(&req.nlh, sizeof(req), RDMA_NLDEV_ATTR_DEV_INDEX, &dev_index, sizeof(dev_index));

    if (send(nl_fd, &req, req.nlh.nlmsg_len, 0) < 0)
        return -errno;

    return recv_nl_ack(nl_fd, req_seq);
}

static int rdma_newlink(int nl_fd, const char *ibdev_name, const char *ndev_name)
{
    static uint32_t seq = 4000;
    uint32_t req_seq = ++seq;

    struct {
        struct nlmsghdr nlh;
        char buf[256];
    } req;
    memset(&req, 0, sizeof(req));
    req.nlh.nlmsg_len = NLMSG_LENGTH(0);
    req.nlh.nlmsg_type = RDMA_NL_GET_TYPE(RDMA_NL_NLDEV, RDMA_NLDEV_CMD_NEWLINK);
    req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    req.nlh.nlmsg_seq = req_seq;

    const char link_type[] = "rxe";

    add_nla(&req.nlh, sizeof(req), RDMA_NLDEV_ATTR_DEV_NAME, ibdev_name, strlen(ibdev_name) + 1);
    add_nla(&req.nlh, sizeof(req), RDMA_NLDEV_ATTR_LINK_TYPE, link_type, strlen(link_type) + 1);
    add_nla(&req.nlh, sizeof(req), RDMA_NLDEV_ATTR_NDEV_NAME, ndev_name, strlen(ndev_name) + 1);

    if (send(nl_fd, &req, req.nlh.nlmsg_len, 0) < 0)
        return -errno;

    return recv_nl_ack(nl_fd, req_seq);
}

static void cleanup_existing_devices(int nl_fd)
{
    static uint32_t seq = 5000;
    uint32_t req_seq = ++seq;

    struct {
        struct nlmsghdr nlh;
    } req;
    memset(&req, 0, sizeof(req));
    req.nlh.nlmsg_len = sizeof(req);
    req.nlh.nlmsg_type = RDMA_NL_GET_TYPE(RDMA_NL_NLDEV, RDMA_NLDEV_CMD_GET);
    req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    req.nlh.nlmsg_seq = req_seq;

    if (send(nl_fd, &req, sizeof(req), 0) < 0) {
        printf("[-] Failed to send dump for cleanup: %s\n", strerror(errno));
        return;
    }

    uint32_t to_delete[32];
    char names[32][64];
    int count = 0;

    char buf[8192];
    int done = 0;
    while (!done) {
        ssize_t ret = recv(nl_fd, buf, sizeof(buf), 0);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
        while (NLMSG_OK(nlh, (size_t)ret)) {
            if (nlh->nlmsg_seq == req_seq) {
                if (nlh->nlmsg_type == NLMSG_DONE || nlh->nlmsg_type == NLMSG_ERROR) {
                    done = 1;
                    break;
                }

                struct nlattr *nla = (struct nlattr *)NLMSG_DATA(nlh);
                int len = NLMSG_PAYLOAD(nlh, 0);
                uint32_t idx = 0;
                char name[64] = {0};

                while (len >= (int)sizeof(struct nlattr)) {
                    uint16_t nla_len = nla->nla_len;
                    uint16_t nla_type = nla->nla_type & NLA_TYPE_MASK;
                    if (nla_len < sizeof(struct nlattr) || nla_len > len)
                        break;
                    if (nla_type == RDMA_NLDEV_ATTR_DEV_INDEX && nla_len >= sizeof(struct nlattr) + sizeof(uint32_t)) {
                        memcpy(&idx, (char *)nla + NLA_HDRLEN, sizeof(uint32_t));
                    } else if (nla_type == RDMA_NLDEV_ATTR_DEV_NAME) {
                        int str_len = nla_len - NLA_HDRLEN;
                        if (str_len > 0 && str_len < (int)sizeof(name)) {
                            memcpy(name, (char *)nla + NLA_HDRLEN, str_len);
                            name[str_len] = '\0';
                        }
                    }
                    int aligned_len = NLA_ALIGN(nla_len);
                    nla = (struct nlattr *)((char *)nla + aligned_len);
                    len -= aligned_len;
                }

                if (name[0] && count < 32) {
                    to_delete[count] = idx;
                    strncpy(names[count], name, sizeof(names[count]) - 1);
                    count++;
                }
            }
            nlh = NLMSG_NEXT(nlh, ret);
        }
    }

    for (int i = 0; i < count; i++) {
        printf("[*] Deleting pre-existing RDMA device '%s' (index %u)...\n", names[i], to_delete[i]);
        int res = rdma_dellink(nl_fd, to_delete[i]);
        if (res < 0) {
            printf("[-] Failed to delete '%s': %s (code %d)\n", names[i], strerror(-res), res);
        } else {
            printf("[+] Deleted '%s' successfully.\n", names[i]);
        }
    }
    if (count > 0) {
        usleep(20000);
    }
}

static int setup_rxe_dev(int nl_fd, const char *ibdev_name, const char *ndev_name, uint32_t *out_idx)
{
    for (int retry = 0; retry < 5; retry++) {
        uint32_t existing_idx = 0;
        if (find_dev_index(nl_fd, ibdev_name, &existing_idx) == 0) {
            rdma_dellink(nl_fd, existing_idx);
            usleep(10000);
        }
        int err = rdma_newlink(nl_fd, ibdev_name, ndev_name);
        if (err == 0) {
            if (find_dev_index(nl_fd, ibdev_name, out_idx) == 0)
                return 0;
        }
        usleep(15000);
    }
    return -1;
}

static void *thread1_func(void *arg)
{
    (void)arg;
    PIN_TO_CPU(0);

    WAIT_ON(&g_go, 1);

    rdma_dellink(g_th1_nl_fd, g_dev_index);
    return NULL;
}

static void *thread2_func(void *arg)
{
    (void)arg;
    int cpu = (g_num_cpus > 1) ? 1 : 0;
    PIN_TO_CPU(cpu);

    WAIT_ON(&g_go, 1);

    if (g_initial_delay_us > 0)
        usleep(g_initial_delay_us);

    for (int i = 0; i < NUM_IDS; i++) {
        ssize_t ret = write(g_ucma_fds[i], &g_route_reqs[i], sizeof(g_route_reqs[i]));
        (void)ret;
        usleep(1000);
    }
    return NULL;
}

static void *thread3_func(void *arg)
{
    (void)arg;
    int cpu = (g_num_cpus >= 3) ? 2 : ((g_num_cpus > 1) ? 1 : 0);
    PIN_TO_CPU(cpu);

    WAIT_ON(&g_go, 1);

    if (g_initial_delay_us > 0)
        usleep(g_initial_delay_us);

    if (g_destroy_delay_us > 0)
        usleep(g_destroy_delay_us);

    for (int i = 0; i < NUM_IDS; i++) {
        ssize_t ret = write(g_ucma_fds[i], &g_destroy_reqs[i], sizeof(g_destroy_reqs[i]));
        (void)ret;
        usleep(1000);
    }
    return NULL;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    SETUP_UNBUFFERED_IO();
    printf("[*] Starting reproducer for GPF in cma_process_remove...\n");

    g_num_cpus = sysconf(_SC_NPROCESSORS_ONLN);
    printf("[+] Online CPUs: %d\n", g_num_cpus);

    /* 1. Interface 'lo' UP */
    int sock_inet = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock_inet < 0) {
        printf("[-] Failed to create AF_INET socket: %s\n", strerror(errno));
        exit(1);
    }
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "lo", IFNAMSIZ - 1);
    if (ioctl(sock_inet, SIOCGIFFLAGS, &ifr) < 0) {
        printf("[-] Failed to get ifflags for lo: %s\n", strerror(errno));
        close(sock_inet);
        exit(1);
    }
    ifr.ifr_flags |= (IFF_UP | IFF_RUNNING);
    if (ioctl(sock_inet, SIOCSIFFLAGS, &ifr) < 0) {
        printf("[-] Failed to set ifflags for lo: %s\n", strerror(errno));
        close(sock_inet);
        exit(1);
    }
    close(sock_inet);
    printf("[+] Interface 'lo' configured UP.\n");

    /* 2. Add IPv4 address 10.0.0.1/24 to 'lo' */
    int addr_res = add_ip_addr("lo", "10.0.0.1", 24);
    if (addr_res == 0 || addr_res == -EEXIST) {
        printf("[+] IPv4 address 10.0.0.1/24 configured on 'lo'.\n");
    } else {
        printf("[-] Failed to add IP to lo: %s (code %d)\n", strerror(-addr_res), addr_res);
        exit(1);
    }

    /* 3. Open NETLINK_RDMA sockets */
    int main_nl_fd = open_rdma_nl();
    if (main_nl_fd < 0) {
        printf("[-] Failed to create main NETLINK_RDMA socket: %s\n", strerror(-main_nl_fd));
        exit(1);
    }

    g_th1_nl_fd = open_rdma_nl();
    if (g_th1_nl_fd < 0) {
        printf("[-] Failed to create thread1 NETLINK_RDMA socket: %s\n", strerror(-g_th1_nl_fd));
        close(main_nl_fd);
        exit(1);
    }
    printf("[+] NETLINK_RDMA sockets created and bound successfully.\n");

    /* 4. Cleanup existing RDMA devices to avoid collision */
    cleanup_existing_devices(main_nl_fd);

    printf("[+] Starting reproduction race loop (%d iterations)...\n", TOTAL_ITERS);

    for (int iter = 0; iter < TOTAL_ITERS; iter++) {
        if (iter % 10 == 0 || iter == TOTAL_ITERS - 1) {
            printf("[*] Running iteration %d/%d...\n", iter + 1, TOTAL_ITERS);
        }

        /* Sweep timing parameters across iterations */
        g_initial_delay_us = (iter % 2 == 0) ? 0 : 15000;
        g_destroy_delay_us = 100 + ((iter / 2) % 8) * 50;

        /* A. Ensure RDMA device exists */
        uint32_t dev_index = 0;
        int sres = setup_rxe_dev(main_nl_fd, IBDEV_NAME, NDEV_NAME, &dev_index);
        if (sres < 0) {
            printf("[-] Failed to setup RDMA device %s on iteration %d\n", IBDEV_NAME, iter);
            exit(1);
        }
        g_dev_index = dev_index;

        /* B. Create NUM_IDS CM IDs and resolve address */
        for (int i = 0; i < NUM_IDS; i++) {
            g_ucma_fds[i] = open("/dev/infiniband/rdma_cm", O_RDWR);
            if (g_ucma_fds[i] < 0) {
                printf("[-] Failed to open /dev/infiniband/rdma_cm (iter %d, idx %d): %s\n",
                       iter, i, strerror(errno));
                exit(1);
            }

            /* Create ID */
            struct rdma_ucm_create_id_resp create_resp;
            memset(&create_resp, 0, sizeof(create_resp));
            struct {
                struct rdma_ucm_cmd_hdr hdr;
                struct rdma_ucm_create_id cmd;
            } create_req;
            memset(&create_req, 0, sizeof(create_req));

            create_req.hdr.cmd = RDMA_USER_CM_CMD_CREATE_ID;
            create_req.hdr.in = sizeof(create_req.cmd);
            create_req.hdr.out = sizeof(create_resp);
            create_req.cmd.uid = i + 1;
            create_req.cmd.response = (uintptr_t)&create_resp;
            create_req.cmd.ps = RDMA_PS_TCP;
            create_req.cmd.qp_type = 2; /* IB_QPT_RC */

            ssize_t w = write(g_ucma_fds[i], &create_req, sizeof(create_req));
            if (w < 0) {
                printf("[-] Failed to write CREATE_ID (iter %d, idx %d): %s\n", iter, i, strerror(errno));
                exit(1);
            }
            g_cm_ids[i] = create_resp.id;

            /* Resolve Address */
            struct sockaddr_in src = {
                .sin_family = AF_INET,
                .sin_addr.s_addr = inet_addr("10.0.0.1"),
                .sin_port = htons(0)
            };
            struct sockaddr_in dst = {
                .sin_family = AF_INET,
                .sin_addr.s_addr = inet_addr("10.0.0.1"),
                .sin_port = htons(2000 + (iter * NUM_IDS + i) % 50000)
            };
            struct {
                struct rdma_ucm_cmd_hdr hdr;
                struct rdma_ucm_resolve_addr cmd;
            } addr_req;
            memset(&addr_req, 0, sizeof(addr_req));
            addr_req.hdr.cmd = RDMA_USER_CM_CMD_RESOLVE_ADDR;
            addr_req.hdr.in = sizeof(addr_req.cmd);
            addr_req.hdr.out = 0;
            addr_req.cmd.id = g_cm_ids[i];
            addr_req.cmd.timeout_ms = 1000;
            addr_req.cmd.src_size = sizeof(src);
            addr_req.cmd.dst_size = sizeof(dst);
            memcpy(&addr_req.cmd.src_addr, &src, sizeof(src));
            memcpy(&addr_req.cmd.dst_addr, &dst, sizeof(dst));

            w = write(g_ucma_fds[i], &addr_req, sizeof(addr_req));
            if (w < 0) {
                printf("[-] Failed to write RESOLVE_ADDR (iter %d, idx %d): %s\n", iter, i, strerror(errno));
                exit(1);
            }

            /* Wait for RDMA_CM_EVENT_ADDR_RESOLVED (0) */
            struct {
                struct rdma_ucm_cmd_hdr hdr;
                struct rdma_ucm_get_event cmd;
            } event_req;
            struct rdma_ucm_event_resp event_resp;
            memset(&event_req, 0, sizeof(event_req));
            memset(&event_resp, 0, sizeof(event_resp));
            event_req.hdr.cmd = RDMA_USER_CM_CMD_GET_EVENT;
            event_req.hdr.in = sizeof(event_req.cmd);
            event_req.hdr.out = sizeof(event_resp);
            event_req.cmd.response = (uintptr_t)&event_resp;

            w = write(g_ucma_fds[i], &event_req, sizeof(event_req));
            if (w < 0) {
                printf("[-] Failed to get event (iter %d, idx %d): %s\n", iter, i, strerror(errno));
                exit(1);
            }
            if (event_resp.event != 0 /* RDMA_CM_EVENT_ADDR_RESOLVED */) {
                printf("[-] Unexpected event %u (status %d) for idx %d\n",
                       event_resp.event, event_resp.status, i);
                exit(1);
            }

            /* Prepare Route Resolve Command */
            memset(&g_route_reqs[i], 0, sizeof(g_route_reqs[i]));
            g_route_reqs[i].hdr.cmd = RDMA_USER_CM_CMD_RESOLVE_ROUTE;
            g_route_reqs[i].hdr.in = sizeof(g_route_reqs[i].cmd);
            g_route_reqs[i].hdr.out = 0;
            g_route_reqs[i].cmd.id = g_cm_ids[i];
            g_route_reqs[i].cmd.timeout_ms = 2000;

            /* Prepare Destroy ID Command */
            memset(&g_destroy_resps[i], 0, sizeof(g_destroy_resps[i]));
            memset(&g_destroy_reqs[i], 0, sizeof(g_destroy_reqs[i]));
            g_destroy_reqs[i].hdr.cmd = RDMA_USER_CM_CMD_DESTROY_ID;
            g_destroy_reqs[i].hdr.in = sizeof(g_destroy_reqs[i].cmd);
            g_destroy_reqs[i].hdr.out = sizeof(g_destroy_resps[i]);
            g_destroy_reqs[i].cmd.id = g_cm_ids[i];
            g_destroy_reqs[i].cmd.response = (uintptr_t)&g_destroy_resps[i];
            g_destroy_reqs[i].cmd.reserved = 0;
        }

        /* C. Start 3-way race */
        g_go = 0;

        pthread_t th1, th2, th3;
        int pret = pthread_create(&th1, NULL, thread1_func, NULL);
        if (pret != 0) {
            printf("[-] Failed to create thread1: %s\n", strerror(pret));
            exit(1);
        }
        pret = pthread_create(&th2, NULL, thread2_func, NULL);
        if (pret != 0) {
            printf("[-] Failed to create thread2: %s\n", strerror(pret));
            exit(1);
        }
        pret = pthread_create(&th3, NULL, thread3_func, NULL);
        if (pret != 0) {
            printf("[-] Failed to create thread3: %s\n", strerror(pret));
            exit(1);
        }

        /* Let threads settle into WAIT_ON */
        usleep(200);

        /* Trigger simultaneous execution */
        SIGNAL(&g_go, 1);

        pthread_join(th1, NULL);
        pthread_join(th2, NULL);
        pthread_join(th3, NULL);

        /* D. Teardown and Cleanup for this iteration */
        for (int i = 0; i < NUM_IDS; i++) {
            if (g_ucma_fds[i] >= 0) {
                close(g_ucma_fds[i]);
                g_ucma_fds[i] = -1;
            }
        }

        usleep(20000);

        uint32_t rem_idx = 0;
        if (find_dev_index(main_nl_fd, IBDEV_NAME, &rem_idx) == 0) {
            rdma_dellink(main_nl_fd, rem_idx);
            usleep(10000);
        }
    }

    close(main_nl_fd);
    close(g_th1_nl_fd);
    printf("[+] Completed %d iterations without crashing.\n", TOTAL_ITERS);
    return 0;
}
