// https://syzkaller.appspot.com/bug?id=fed75a71832e1f8fe4a2caf2454dca4712004299
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/if_link.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/if_arp.h>
#include <linux/ip.h>
#include <linux/udp.h>
#include <linux/veth.h>
#include <linux/virtio_net.h>

#ifndef VETH_INFO_PEER
#define VETH_INFO_PEER 1
#endif

static unsigned short ip_checksum(const void *buf, size_t len)
{
    const uint16_t *p = (const uint16_t *)buf;
    uint32_t sum = 0;
    while (len > 1) {
        sum += *p++;
        len -= 2;
    }
    if (len == 1) {
        sum += *(const uint8_t *)p;
    }
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return (uint16_t)(~sum);
}

static int nl_send_msg(int nlfd, struct nlmsghdr *nlh)
{
    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;

    struct iovec iov = {
        .iov_base = nlh,
        .iov_len = nlh->nlmsg_len,
    };
    struct msghdr msg = {
        .msg_name = &sa,
        .msg_namelen = sizeof(sa),
        .msg_iov = &iov,
        .msg_iovlen = 1,
    };

    ssize_t ret = sendmsg(nlfd, &msg, 0);
    if (ret < 0) {
        printf("[-] sendmsg(netlink) failed: %s\n", strerror(errno));
        return -errno;
    }

    char buf[4096];
    iov.iov_base = buf;
    iov.iov_len = sizeof(buf);

    ret = recvmsg(nlfd, &msg, 0);
    if (ret < 0) {
        printf("[-] recvmsg(netlink) failed: %s\n", strerror(errno));
        return -errno;
    }

    struct nlmsghdr *h = (struct nlmsghdr *)buf;
    if (h->nlmsg_type == NLMSG_ERROR) {
        struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(h);
        if (err->error != 0) {
            return err->error;
        }
    }
    return 0;
}

static struct nlattr *add_attr(struct nlmsghdr *n, int maxlen, int type, const void *data, int alen)
{
    int len = RTA_LENGTH(alen);
    if (NLMSG_ALIGN(n->nlmsg_len) + RTA_ALIGN(len) > maxlen)
        return NULL;
    struct nlattr *rta = (struct nlattr *)(((char *)n) + NLMSG_ALIGN(n->nlmsg_len));
    rta->nla_type = type;
    rta->nla_len = len;
    if (alen > 0 && data)
        memcpy(RTA_DATA(rta), data, alen);
    n->nlmsg_len = NLMSG_ALIGN(n->nlmsg_len) + RTA_ALIGN(len);
    return rta;
}

static struct nlattr *add_attr_nest(struct nlmsghdr *n, int maxlen, int type)
{
    return add_attr(n, maxlen, type, NULL, 0);
}

static void end_attr_nest(struct nlmsghdr *n, struct nlattr *nest)
{
    nest->nla_len = (char *)n + NLMSG_ALIGN(n->nlmsg_len) - (char *)nest;
}

static int create_veth_pair(int nlfd, const char *name1, const char *name2)
{
    char buf[2048];
    memset(buf, 0, sizeof(buf));
    struct nlmsghdr *n = (struct nlmsghdr *)buf;
    n->nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
    n->nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK;
    n->nlmsg_type = RTM_NEWLINK;
    n->nlmsg_seq = 10;

    struct ifinfomsg *ifi = (struct ifinfomsg *)NLMSG_DATA(n);
    ifi->ifi_family = AF_UNSPEC;

    add_attr(n, sizeof(buf), IFLA_IFNAME, name1, strlen(name1) + 1);

    struct nlattr *linkinfo = add_attr_nest(n, sizeof(buf), IFLA_LINKINFO);
    add_attr(n, sizeof(buf), IFLA_INFO_KIND, "veth", strlen("veth"));

    struct nlattr *infodata = add_attr_nest(n, sizeof(buf), IFLA_INFO_DATA);

    struct ifinfomsg pi;
    memset(&pi, 0, sizeof(pi));
    pi.ifi_family = AF_UNSPEC;
    pi.ifi_change = 0xFFFFFFFF;

    struct nlattr *peer = add_attr(n, sizeof(buf), VETH_INFO_PEER, &pi, sizeof(pi));
    add_attr(n, sizeof(buf), IFLA_IFNAME, name2, strlen(name2) + 1);
    end_attr_nest(n, peer);

    end_attr_nest(n, infodata);
    end_attr_nest(n, linkinfo);

    return nl_send_msg(nlfd, n);
}

static int create_dummy_dev(int nlfd, const char *name)
{
    char buf[1024];
    memset(buf, 0, sizeof(buf));
    struct nlmsghdr *n = (struct nlmsghdr *)buf;
    n->nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
    n->nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK;
    n->nlmsg_type = RTM_NEWLINK;
    n->nlmsg_seq = 11;

    struct ifinfomsg *ifi = (struct ifinfomsg *)NLMSG_DATA(n);
    ifi->ifi_family = AF_UNSPEC;

    add_attr(n, sizeof(buf), IFLA_IFNAME, name, strlen(name) + 1);

    struct nlattr *linkinfo = add_attr_nest(n, sizeof(buf), IFLA_LINKINFO);
    add_attr(n, sizeof(buf), IFLA_INFO_KIND, "dummy", strlen("dummy"));
    end_attr_nest(n, linkinfo);

    return nl_send_msg(nlfd, n);
}

static int create_tap_dev(int nlfd, const char *kind, const char *name, int link_ifindex)
{
    char buf[1024];
    memset(buf, 0, sizeof(buf));
    struct nlmsghdr *n = (struct nlmsghdr *)buf;
    n->nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
    n->nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK;
    n->nlmsg_type = RTM_NEWLINK;
    n->nlmsg_seq = 12;

    struct ifinfomsg *ifi = (struct ifinfomsg *)NLMSG_DATA(n);
    ifi->ifi_family = AF_UNSPEC;

    add_attr(n, sizeof(buf), IFLA_IFNAME, name, strlen(name) + 1);
    add_attr(n, sizeof(buf), IFLA_LINK, &link_ifindex, sizeof(int));

    struct nlattr *linkinfo = add_attr_nest(n, sizeof(buf), IFLA_LINKINFO);
    add_attr(n, sizeof(buf), IFLA_INFO_KIND, kind, strlen(kind));
    end_attr_nest(n, linkinfo);

    return nl_send_msg(nlfd, n);
}

static int set_link_down(int nlfd, int ifindex)
{
    char buf[1024];
    memset(buf, 0, sizeof(buf));
    struct nlmsghdr *n = (struct nlmsghdr *)buf;
    n->nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
    n->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    n->nlmsg_type = RTM_SETLINK;
    n->nlmsg_seq = 13;

    struct ifinfomsg *ifi = (struct ifinfomsg *)NLMSG_DATA(n);
    ifi->ifi_family = AF_UNSPEC;
    ifi->ifi_index = ifindex;
    ifi->ifi_flags = 0;
    ifi->ifi_change = IFF_UP;

    return nl_send_msg(nlfd, n);
}

static int delete_dev(int nlfd, const char *name)
{
    char buf[1024];
    memset(buf, 0, sizeof(buf));
    struct nlmsghdr *n = (struct nlmsghdr *)buf;
    n->nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
    n->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    n->nlmsg_type = RTM_DELLINK;
    n->nlmsg_seq = 14;

    struct ifinfomsg *ifi = (struct ifinfomsg *)NLMSG_DATA(n);
    ifi->ifi_family = AF_UNSPEC;

    add_attr(n, sizeof(buf), IFLA_IFNAME, name, strlen(name) + 1);

    return nl_send_msg(nlfd, n);
}

static int set_ip_addr(const char *ifname, const char *ip_str, const char *mask_str)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        printf("[-] socket(AF_INET) failed: %s\n", strerror(errno));
        return -1;
    }
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);

    struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
    sin->sin_family = AF_INET;
    if (inet_pton(AF_INET, ip_str, &sin->sin_addr) <= 0) {
        printf("[-] inet_pton(%s) failed\n", ip_str);
        close(s);
        return -1;
    }
    if (ioctl(s, SIOCSIFADDR, &ifr) < 0) {
        printf("[-] ioctl(SIOCSIFADDR, %s) failed: %s\n", ifname, strerror(errno));
        close(s);
        return -1;
    }

    sin = (struct sockaddr_in *)&ifr.ifr_netmask;
    sin->sin_family = AF_INET;
    if (inet_pton(AF_INET, mask_str, &sin->sin_addr) <= 0) {
        printf("[-] inet_pton(%s) failed\n", mask_str);
        close(s);
        return -1;
    }
    if (ioctl(s, SIOCSIFNETMASK, &ifr) < 0) {
        printf("[-] ioctl(SIOCSIFNETMASK, %s) failed: %s\n", ifname, strerror(errno));
        close(s);
        return -1;
    }

    close(s);
    return 0;
}

static int set_if_flags(const char *ifname, short flags)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        printf("[-] socket(AF_INET) failed: %s\n", strerror(errno));
        return -1;
    }
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
    ifr.ifr_flags = flags;
    int ret = ioctl(s, SIOCSIFFLAGS, &ifr);
    if (ret < 0) {
        printf("[-] ioctl(SIOCSIFFLAGS, %s, 0x%x) failed: %s\n", ifname, flags, strerror(errno));
    }
    close(s);
    return ret;
}

static int open_tap_node(const char *ifname, unsigned int ifindex)
{
    char path[256];
    snprintf(path, sizeof(path), "/dev/tap%u", ifindex);
    int fd = open(path, O_RDWR | O_NONBLOCK);
    if (fd >= 0) {
        printf("[+] Successfully opened '%s'.\n", path);
        return fd;
    }

    /* Fallback: read major/minor from sysfs and mknod */
    snprintf(path, sizeof(path), "/sys/class/net/%s/tap%u/dev", ifname, ifindex);
    int sfd = open(path, O_RDONLY);
    if (sfd < 0) {
        snprintf(path, sizeof(path), "/sys/class/ipvtap/tap%u/dev", ifindex);
        sfd = open(path, O_RDONLY);
    }
    if (sfd < 0) {
        snprintf(path, sizeof(path), "/sys/class/macvtap/tap%u/dev", ifindex);
        sfd = open(path, O_RDONLY);
    }
    if (sfd < 0) {
        printf("[-] Failed to find sysfs device path for tap%u: %s\n", ifindex, strerror(errno));
        return -1;
    }

    char buf[64] = {0};
    ssize_t n = read(sfd, buf, sizeof(buf) - 1);
    close(sfd);
    if (n <= 0) {
        printf("[-] Failed to read dev file for tap%u\n", ifindex);
        return -1;
    }

    int maj = 0, min = 0;
    if (sscanf(buf, "%d:%d", &maj, &min) != 2) {
        printf("[-] Failed to parse major:minor from '%s'\n", buf);
        return -1;
    }

    snprintf(path, sizeof(path), "/tmp/tap%u", ifindex);
    unlink(path);
    if (mknod(path, S_IFCHR | 0666, makedev(maj, min)) < 0) {
        printf("[-] mknod('%s', %d, %d) failed: %s\n", path, maj, min, strerror(errno));
        return -1;
    }

    fd = open(path, O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        printf("[-] Failed to open '%s': %s\n", path, strerror(errno));
        return -1;
    }
    printf("[+] Successfully opened newly created node '%s'.\n", path);
    return fd;
}

struct __attribute__((packed)) arp_packet {
    struct ethhdr eth;
    struct arphdr arp;
    unsigned char ar_sha[ETH_ALEN];
    uint32_t ar_sip;
    unsigned char ar_tha[ETH_ALEN];
    uint32_t ar_tip;
};

static void send_arp_req(const char *tx_ifname, unsigned int tx_ifindex,
                         const char *sip_str, const char *tip_str)
{
    int s = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
    if (s < 0) {
        printf("[-] socket(AF_PACKET) failed: %s\n", strerror(errno));
        return;
    }

    struct arp_packet pkt;
    memset(&pkt, 0, sizeof(pkt));

    memset(pkt.eth.h_dest, 0xff, ETH_ALEN);
    pkt.eth.h_source[0] = 0x02;
    pkt.eth.h_source[1] = 0x00;
    pkt.eth.h_source[2] = 0x00;
    pkt.eth.h_source[3] = 0x00;
    pkt.eth.h_source[4] = 0x00;
    pkt.eth.h_source[5] = 0x02;
    pkt.eth.h_proto = htons(ETH_P_ARP);

    pkt.arp.ar_hrd = htons(ARPHRD_ETHER);
    pkt.arp.ar_pro = htons(ETH_P_IP);
    pkt.arp.ar_hln = ETH_ALEN;
    pkt.arp.ar_pln = 4;
    pkt.arp.ar_op = htons(ARPOP_REQUEST);

    memcpy(pkt.ar_sha, pkt.eth.h_source, ETH_ALEN);
    pkt.ar_sip = inet_addr(sip_str);
    memset(pkt.ar_tha, 0, ETH_ALEN);
    pkt.ar_tip = inet_addr(tip_str);

    struct sockaddr_ll sll;
    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_ifindex = tx_ifindex;
    sll.sll_protocol = htons(ETH_P_ARP);

    for (int i = 0; i < 3; i++) {
        ssize_t ret = sendto(s, &pkt, sizeof(pkt), 0, (struct sockaddr *)&sll, sizeof(sll));
        if (ret < 0) {
            printf("[-] sendto(ARP) on %s failed: %s\n", tx_ifname, strerror(errno));
        } else {
            printf("[+] Sent ARP request on %s (%zd bytes) to trigger softirq neigh_update.\n",
                   tx_ifname, ret);
        }
        usleep(15000);
    }
    close(s);
}

struct __attribute__((packed)) tap_tx_packet {
    struct virtio_net_hdr vhdr;
    struct ethhdr eth;
    struct iphdr ip;
    struct udphdr udp;
    char payload[16];
};

static void run_deadlock_trigger(int nlfd, const char *base_dev, unsigned int base_ifindex,
                                const char *src_ip, const char *dst_ip)
{
    printf("[*] Setting up ipvtap on base device '%s' (ifindex %u)...\n", base_dev, base_ifindex);

    const char *tap_dev_name = "taprepro0";
    int res = create_tap_dev(nlfd, "ipvtap", tap_dev_name, base_ifindex);
    if (res < 0) {
        printf("[-] Failed to create ipvtap device '%s': %s\n", tap_dev_name, strerror(-res));
        return;
    }
    printf("[+] Created ipvtap device '%s' successfully.\n", tap_dev_name);

    unsigned int tap_ifindex = if_nametoindex(tap_dev_name);
    if (tap_ifindex == 0) {
        printf("[-] Failed to resolve ifindex for '%s': %s\n", tap_dev_name, strerror(errno));
        delete_dev(nlfd, tap_dev_name);
        return;
    }
    printf("[+] Resolved '%s' ifindex: %u.\n", tap_dev_name, tap_ifindex);

    res = set_if_flags(tap_dev_name, IFF_UP | IFF_BROADCAST | IFF_RUNNING);
    if (res < 0) {
        printf("[-] Failed to bring '%s' UP.\n", tap_dev_name);
        delete_dev(nlfd, tap_dev_name);
        return;
    }
    printf("[+] Brought '%s' UP.\n", tap_dev_name);

    /* Step A: Open and immediately close tap device.
     * This destroys the tap socket in normal process context with softirqs enabled,
     * ensuring that ptr_ring consumer_lock is marked SOFTIRQ-ON-W (SOFTIRQ-unsafe).
     */
    printf("[*] Pre-opening and closing tap device to initialize consumer_lock as SOFTIRQ-ON-W...\n");
    int tap_fd_warmup = open_tap_node(tap_dev_name, tap_ifindex);
    if (tap_fd_warmup >= 0) {
        close(tap_fd_warmup);
        printf("[+] Warmup tap fd closed. consumer_lock registered in process context.\n");
    }

    /* Step B: Reopen tap device for the actual reproduction packet */
    printf("[*] Reopening tap device '%s'...\n", tap_dev_name);
    int tap_fd = open_tap_node(tap_dev_name, tap_ifindex);
    if (tap_fd < 0) {
        printf("[-] Failed to reopen tap device '%s'.\n", tap_dev_name);
        delete_dev(nlfd, tap_dev_name);
        return;
    }

    /* Step C: Transmit IPv4 UDP packet destined to an unresolved neighbor IP on the subnet.
     * In IPVLAN_MODE_L3:
     * - The frame's destination MAC must be a unicast MAC (otherwise ipvlan_process_outbound drops it).
     * - ipvlan_process_v4_outbound routes the packet via the master device.
     * - neigh_resolve_output creates an incomplete neighbor entry and enqueues the skb into neigh->arp_queue.
     * - The skb retains its tap socket association (sk_wmem_alloc).
     */
    struct tap_tx_packet pkt;
    memset(&pkt, 0, sizeof(pkt));

    pkt.eth.h_dest[0] = 0x00;
    pkt.eth.h_dest[1] = 0x11;
    pkt.eth.h_dest[2] = 0x22;
    pkt.eth.h_dest[3] = 0x33;
    pkt.eth.h_dest[4] = 0x44;
    pkt.eth.h_dest[5] = 0x55;

    pkt.eth.h_source[0] = 0x00;
    pkt.eth.h_source[1] = 0xaa;
    pkt.eth.h_source[2] = 0xbb;
    pkt.eth.h_source[3] = 0xcc;
    pkt.eth.h_source[4] = 0xdd;
    pkt.eth.h_source[5] = 0xee;

    pkt.eth.h_proto = htons(ETH_P_IP);

    pkt.ip.ihl = 5;
    pkt.ip.version = 4;
    pkt.ip.tos = 0;
    pkt.ip.tot_len = htons(sizeof(struct iphdr) + sizeof(struct udphdr) + sizeof(pkt.payload));
    pkt.ip.id = htons(0x5678);
    pkt.ip.frag_off = 0;
    pkt.ip.ttl = 64;
    pkt.ip.protocol = IPPROTO_UDP;
    pkt.ip.saddr = inet_addr(src_ip);
    pkt.ip.daddr = inet_addr(dst_ip);
    pkt.ip.check = 0;
    pkt.ip.check = ip_checksum(&pkt.ip, sizeof(pkt.ip));

    pkt.udp.source = htons(12345);
    pkt.udp.dest = htons(12345);
    pkt.udp.len = htons(sizeof(struct udphdr) + sizeof(pkt.payload));
    pkt.udp.check = 0;
    memcpy(pkt.payload, "REPRO_DEADLOCK!!", 16);

    for (int i = 0; i < 3; i++) {
        ssize_t w = write(tap_fd, &pkt, sizeof(pkt));
        if (w < 0) {
            printf("[-] Failed to write packet to tap_fd: %s\n", strerror(errno));
        } else {
            printf("[+] Wrote packet (%zd bytes) to tap_fd (queued into neigh->arp_queue).\n", w);
        }
    }

    /* Step D: Close the tap fd.
     * tap_release drops the file and device socket references, but tap_sock_destruct is
     * deferred because sk->sk_wmem_alloc is held by the skb in neigh->arp_queue.
     */
    printf("[*] Closing tap_fd; socket ref held by neigh->arp_queue...\n");
    res = close(tap_fd);
    if (res < 0) {
        printf("[-] close(tap_fd) failed: %s\n", strerror(errno));
    } else {
        printf("[+] tap_fd closed cleanly.\n");
    }

    /* Step E: Bring the master device DOWN.
     * NETDEV_DOWN -> fib_disable_ip -> arp_ifdown -> neigh_ifdown -> neigh_destroy.
     * neigh_destroy holds write_lock_bh(&neigh->lock) (SOFTIRQ-safe) while calling
     * __skb_queue_purge(&neigh->arp_queue).
     * Purging drops the skb -> sock_wfree drops sk_wmem_alloc -> tap_sock_destruct ->
     * ptr_ring_cleanup -> spin_lock(&r->consumer_lock) (SOFTIRQ-unsafe).
     * Lockdep immediately detects the deadlock!
     */
    printf("[*] Bringing master device '%s' DOWN via netlink RTM_SETLINK and ioctl...\n", base_dev);
    set_if_flags(base_dev, 0);
    set_link_down(nlfd, base_ifindex);
    printf("[+] Master device '%s' brought DOWN.\n", base_dev);

    /* Allow kernel cleanup */
    usleep(100000);

    /* Clean up ipvtap device */
    delete_dev(nlfd, tap_dev_name);
    printf("[+] Deleted ipvtap device '%s'.\n", tap_dev_name);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("[*] Starting reproducer for possible deadlock in __neigh_update...\n");

    /* Step 1: Create isolated network namespace */
    if (unshare(CLONE_NEWNET) < 0) {
        printf("[*] unshare(CLONE_NEWNET) failed: %s, trying CLONE_NEWUSER | CLONE_NEWNET\n", strerror(errno));
        if (unshare(CLONE_NEWUSER | CLONE_NEWNET) < 0) {
            printf("[-] unshare failed: %s\n", strerror(errno));
        } else {
            printf("[+] unshare(CLONE_NEWUSER | CLONE_NEWNET) successful.\n");
            int fd = open("/proc/self/setgroups", O_WRONLY);
            if (fd >= 0) {
                write(fd, "deny", 4);
                close(fd);
            }
            fd = open("/proc/self/uid_map", O_WRONLY);
            if (fd >= 0) {
                write(fd, "0 0 1\n", 6);
                close(fd);
            }
            fd = open("/proc/self/gid_map", O_WRONLY);
            if (fd >= 0) {
                write(fd, "0 0 1\n", 6);
                close(fd);
            }
        }
    } else {
        printf("[+] unshare(CLONE_NEWNET) successful.\n");
    }

    /* Bring loopback interface UP */
    set_if_flags("lo", IFF_UP | IFF_LOOPBACK | IFF_RUNNING);

    /* Step 2: Open netlink route socket */
    int nlfd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    if (nlfd < 0) {
        printf("[-] Failed to open netlink socket: %s\n", strerror(errno));
        exit(1);
    }
    printf("[+] Opened netlink route socket successfully.\n");

    /* Step 3: Create veth pair (veth0 <-> veth1) */
    int res = create_veth_pair(nlfd, "veth0", "veth1");
    if (res == 0) {
        printf("[+] Created veth pair 'veth0' <-> 'veth1'.\n");
        unsigned int veth0_ifindex = if_nametoindex("veth0");
        unsigned int veth1_ifindex = if_nametoindex("veth1");

        /* Configure IP addresses and bring UP */
        set_ip_addr("veth0", "10.0.0.1", "255.255.255.0");
        set_ip_addr("veth1", "10.0.0.2", "255.255.255.0");
        set_if_flags("veth0", IFF_UP | IFF_BROADCAST | IFF_RUNNING);
        set_if_flags("veth1", IFF_UP | IFF_BROADCAST | IFF_RUNNING);
        printf("[+] Configured and brought UP 'veth0' (10.0.0.1) and 'veth1' (10.0.0.2).\n");

        /* Transmit ARP request from veth1 to veth0 to trigger softirq neigh_update */
        send_arp_req("veth1", veth1_ifindex, "10.0.0.2", "10.0.0.1");

        /* Run the ipvtap lock inversion trigger on veth0 */
        run_deadlock_trigger(nlfd, "veth0", veth0_ifindex, "10.0.0.1", "10.0.0.99");

        delete_dev(nlfd, "veth0");
    } else {
        printf("[*] create_veth_pair returned %d (%s), falling back to dummy0\n",
               res, strerror(-res));
    }

    /* Step 4: Also execute on dummy0 (clearing IFF_NOARP to enable ARP) */
    printf("[*] Setting up dummy device 'dummy0'...\n");
    res = create_dummy_dev(nlfd, "dummy0");
    if (res == 0) {
        printf("[+] Created dummy network device 'dummy0'.\n");
        unsigned int dummy_ifindex = if_nametoindex("dummy0");

        set_ip_addr("dummy0", "10.1.0.1", "255.255.255.0");
        /* Set flags without IFF_NOARP, enabling neighbor ARP resolution */
        set_if_flags("dummy0", IFF_UP | IFF_BROADCAST | IFF_RUNNING);
        printf("[+] Configured 'dummy0' (10.1.0.1) with IFF_NOARP cleared.\n");

        run_deadlock_trigger(nlfd, "dummy0", dummy_ifindex, "10.1.0.1", "10.1.0.99");

        delete_dev(nlfd, "dummy0");
    } else {
        printf("[-] Failed to create dummy0: %s\n", strerror(-res));
    }

    close(nlfd);
    printf("[+] Reproducer execution finished.\n");
    return 0;
}
