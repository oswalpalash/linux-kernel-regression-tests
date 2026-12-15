// https://syzkaller.appspot.com/bug?id=e61e9e8d498a75af01add72f0e26255034bc236e
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <net/if.h>
#include <netinet/in.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/if_link.h>

#ifndef IFLA_VRF_TABLE
#define IFLA_VRF_TABLE 1
#endif

#ifndef SO_BINDTOIFINDEX
#define SO_BINDTOIFINDEX 62
#endif

static void add_attr(struct nlmsghdr *n, int maxlen, int type, const void *data, int alen)
{
	int len = RTA_LENGTH(alen);
	struct rtattr *rta;

	if (NLMSG_ALIGN(n->nlmsg_len) + RTA_ALIGN(len) > (unsigned int)maxlen)
		return;

	rta = (struct rtattr *)(((char *)n) + NLMSG_ALIGN(n->nlmsg_len));
	rta->rta_type = type;
	rta->rta_len = len;
	if (alen)
		memcpy(RTA_DATA(rta), data, alen);
	n->nlmsg_len = NLMSG_ALIGN(n->nlmsg_len) + RTA_ALIGN(len);
}

static struct rtattr *add_attr_nest(struct nlmsghdr *n, int maxlen, int type)
{
	struct rtattr *nest = (struct rtattr *)(((char *)n) + NLMSG_ALIGN(n->nlmsg_len));
	add_attr(n, maxlen, type, NULL, 0);
	return nest;
}

static void end_attr_nest(struct nlmsghdr *n, struct rtattr *nest)
{
	nest->rta_len = (char *)(((char *)n) + NLMSG_ALIGN(n->nlmsg_len)) - (char *)nest;
}

static void create_vrf_device(const char *name, unsigned int table_id)
{
	int nlfd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (nlfd < 0) {
		printf("[-] Failed to create netlink socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Created netlink route socket.\n");

	struct {
		struct nlmsghdr n;
		struct ifinfomsg ifi;
		char buf[512];
	} req;

	memset(&req, 0, sizeof(req));
	req.n.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
	req.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK;
	req.n.nlmsg_type = RTM_NEWLINK;
	req.n.nlmsg_seq = 1;
	req.ifi.ifi_family = AF_UNSPEC;
	req.ifi.ifi_flags = IFF_UP;
	req.ifi.ifi_change = IFF_UP;

	add_attr(&req.n, sizeof(req), IFLA_IFNAME, name, strlen(name) + 1);

	struct rtattr *linkinfo = add_attr_nest(&req.n, sizeof(req), IFLA_LINKINFO);
	add_attr(&req.n, sizeof(req), IFLA_INFO_KIND, "vrf", strlen("vrf") + 1);

	struct rtattr *data = add_attr_nest(&req.n, sizeof(req), IFLA_INFO_DATA);
	add_attr(&req.n, sizeof(req), IFLA_VRF_TABLE, &table_id, sizeof(table_id));
	end_attr_nest(&req.n, data);

	end_attr_nest(&req.n, linkinfo);

	struct sockaddr_nl nladdr;
	memset(&nladdr, 0, sizeof(nladdr));
	nladdr.nl_family = AF_NETLINK;

	int res = sendto(nlfd, &req, req.n.nlmsg_len, 0, (struct sockaddr *)&nladdr, sizeof(nladdr));
	if (res < 0) {
		printf("[-] Failed to send netlink RTM_NEWLINK request: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Sent netlink RTM_NEWLINK request for %s.\n", name);

	char recvbuf[4096];
	res = recv(nlfd, recvbuf, sizeof(recvbuf), 0);
	if (res < 0) {
		printf("[-] Failed to receive netlink response: %s\n", strerror(errno));
		exit(1);
	}

	struct nlmsghdr *nlh = (struct nlmsghdr *)recvbuf;
	if (nlh->nlmsg_type == NLMSG_ERROR) {
		struct nlmsgerr *errmsg = (struct nlmsgerr *)NLMSG_DATA(nlh);
		if (errmsg->error != 0) {
			printf("[-] Netlink returned error creating VRF %s: %s\n", name, strerror(-errmsg->error));
			exit(1);
		}
	}

	res = close(nlfd);
	if (res < 0) {
		printf("[-] Failed to close netlink socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] VRF device %s created successfully.\n", name);
}

static int get_ifindex(const char *name)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0) {
		printf("[-] Failed to create datagram socket: %s\n", strerror(errno));
		exit(1);
	}

	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);

	int res = ioctl(s, SIOCGIFINDEX, &ifr);
	if (res < 0) {
		printf("[-] Failed ioctl(SIOCGIFINDEX) for %s: %s\n", name, strerror(errno));
		exit(1);
	}

	res = close(s);
	if (res < 0) {
		printf("[-] Failed to close socket: %s\n", strerror(errno));
		exit(1);
	}

	printf("[+] Interface %s has ifindex %d.\n", name, ifr.ifr_ifindex);
	return ifr.ifr_ifindex;
}

static void test_v4_bind_then_dev(const char *devname, int port)
{
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) {
		printf("[-] Failed to create AF_INET socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Created AF_INET socket for test (port %d).\n", port);

	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(port);
	sin.sin_addr.s_addr = htonl(INADDR_ANY);

	int res = bind(s, (struct sockaddr *)&sin, sizeof(sin));
	if (res < 0) {
		printf("[-] Failed to bind socket to port %d: %s\n", port, strerror(errno));
		exit(1);
	}
	printf("[+] Bound socket to port %d.\n", port);

	res = setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, devname, strlen(devname) + 1);
	if (res < 0) {
		printf("[-] Failed setsockopt(SO_BINDTODEVICE) to %s: %s\n", devname, strerror(errno));
		exit(1);
	}
	printf("[+] setsockopt(SO_BINDTODEVICE) to %s successful.\n", devname);

	res = listen(s, 3);
	if (res < 0) {
		printf("[-] Failed to listen on socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] listen(s, 3) successful (trigger point).\n");

	res = close(s);
	if (res < 0) {
		printf("[-] Failed to close socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Socket closed.\n");
}

static void test_v4_dev_then_bind_then_clear(const char *devname, int port)
{
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) {
		printf("[-] Failed to create AF_INET socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Created AF_INET socket for test (dev -> bind -> clear).\n");

	int res = setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, devname, strlen(devname) + 1);
	if (res < 0) {
		printf("[-] Failed setsockopt(SO_BINDTODEVICE) to %s: %s\n", devname, strerror(errno));
		exit(1);
	}
	printf("[+] setsockopt(SO_BINDTODEVICE) to %s successful.\n", devname);

	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(port);
	sin.sin_addr.s_addr = htonl(INADDR_ANY);

	res = bind(s, (struct sockaddr *)&sin, sizeof(sin));
	if (res < 0) {
		printf("[-] Failed to bind socket to port %d: %s\n", port, strerror(errno));
		exit(1);
	}
	printf("[+] Bound socket to port %d.\n", port);

	res = setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, "", 0);
	if (res < 0) {
		printf("[-] Failed setsockopt(SO_BINDTODEVICE) clear: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Cleared SO_BINDTODEVICE.\n");

	res = listen(s, 3);
	if (res < 0) {
		printf("[-] Failed to listen on socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] listen(s, 3) successful (trigger point).\n");

	res = close(s);
	if (res < 0) {
		printf("[-] Failed to close socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Socket closed.\n");
}

static void test_v4_dev_switch(const char *dev1, const char *dev2, int port)
{
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) {
		printf("[-] Failed to create AF_INET socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Created AF_INET socket for test (VRF switch).\n");

	int res = setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, dev1, strlen(dev1) + 1);
	if (res < 0) {
		printf("[-] Failed setsockopt(SO_BINDTODEVICE) to %s: %s\n", dev1, strerror(errno));
		exit(1);
	}
	printf("[+] setsockopt(SO_BINDTODEVICE) to %s successful.\n", dev1);

	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(port);
	sin.sin_addr.s_addr = htonl(INADDR_ANY);

	res = bind(s, (struct sockaddr *)&sin, sizeof(sin));
	if (res < 0) {
		printf("[-] Failed to bind socket to port %d: %s\n", port, strerror(errno));
		exit(1);
	}
	printf("[+] Bound socket to port %d.\n", port);

	res = setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, dev2, strlen(dev2) + 1);
	if (res < 0) {
		printf("[-] Failed setsockopt(SO_BINDTODEVICE) to %s: %s\n", dev2, strerror(errno));
		exit(1);
	}
	printf("[+] Switched SO_BINDTODEVICE to %s.\n", dev2);

	res = listen(s, 3);
	if (res < 0) {
		printf("[-] Failed to listen on socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] listen(s, 3) successful (trigger point).\n");

	res = close(s);
	if (res < 0) {
		printf("[-] Failed to close socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Socket closed.\n");
}

static void test_v4_ifindex(int ifindex, int port)
{
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) {
		printf("[-] Failed to create AF_INET socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Created AF_INET socket for test (SO_BINDTOIFINDEX).\n");

	struct sockaddr_in sin;
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(port);
	sin.sin_addr.s_addr = htonl(INADDR_ANY);

	int res = bind(s, (struct sockaddr *)&sin, sizeof(sin));
	if (res < 0) {
		printf("[-] Failed to bind socket to port %d: %s\n", port, strerror(errno));
		exit(1);
	}
	printf("[+] Bound socket to port %d.\n", port);

	res = setsockopt(s, SOL_SOCKET, SO_BINDTOIFINDEX, &ifindex, sizeof(ifindex));
	if (res < 0) {
		printf("[-] Failed setsockopt(SO_BINDTOIFINDEX) to %d: %s\n", ifindex, strerror(errno));
		exit(1);
	}
	printf("[+] setsockopt(SO_BINDTOIFINDEX) to %d successful.\n", ifindex);

	res = listen(s, 3);
	if (res < 0) {
		printf("[-] Failed to listen on socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] listen(s, 3) successful (trigger point).\n");

	res = close(s);
	if (res < 0) {
		printf("[-] Failed to close socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Socket closed.\n");
}

static void test_v6_bind_then_dev(const char *devname, int port)
{
	int s = socket(AF_INET6, SOCK_STREAM, 0);
	if (s < 0) {
		printf("[-] Failed to create AF_INET6 socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] Created AF_INET6 socket for test.\n");

	struct sockaddr_in6 sin6;
	memset(&sin6, 0, sizeof(sin6));
	sin6.sin6_family = AF_INET6;
	sin6.sin6_port = htons(port);

	int res = bind(s, (struct sockaddr *)&sin6, sizeof(sin6));
	if (res < 0) {
		printf("[-] Failed to bind AF_INET6 socket to port %d: %s\n", port, strerror(errno));
		exit(1);
	}
	printf("[+] Bound AF_INET6 socket to port %d.\n", port);

	res = setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, devname, strlen(devname) + 1);
	if (res < 0) {
		printf("[-] Failed setsockopt(SO_BINDTODEVICE) on AF_INET6: %s\n", devname, strerror(errno));
		exit(1);
	}
	printf("[+] setsockopt(SO_BINDTODEVICE) on AF_INET6 successful.\n");

	res = listen(s, 3);
	if (res < 0) {
		printf("[-] Failed to listen on AF_INET6 socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] listen(s, 3) on AF_INET6 successful (trigger point).\n");

	res = close(s);
	if (res < 0) {
		printf("[-] Failed to close AF_INET6 socket: %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] AF_INET6 socket closed.\n");
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("[*] Starting reproducer for WARNING in inet_csk_get_port...\n");

	int res = unshare(CLONE_NEWUSER | CLONE_NEWNET);
	if (res < 0) {
		printf("[-] Failed to unshare(CLONE_NEWUSER | CLONE_NEWNET): %s\n", strerror(errno));
		exit(1);
	}
	printf("[+] unshare(CLONE_NEWUSER | CLONE_NEWNET) successful.\n");

	create_vrf_device("vrf0", 10);
	create_vrf_device("vrf1", 20);

	int vrf0_idx = get_ifindex("vrf0");

	printf("[*] Executing test case 1: IPv4 bind then SO_BINDTODEVICE to vrf0...\n");
	test_v4_bind_then_dev("vrf0", 10001);

	printf("[*] Executing test case 2: IPv4 bind ephemeral port then SO_BINDTODEVICE to vrf0...\n");
	test_v4_bind_then_dev("vrf0", 0);

	printf("[*] Executing test case 3: IPv4 SO_BINDTODEVICE to vrf0 then bind then clear device...\n");
	test_v4_dev_then_bind_then_clear("vrf0", 10002);

	printf("[*] Executing test case 4: IPv4 switch from vrf0 to vrf1...\n");
	test_v4_dev_switch("vrf0", "vrf1", 10003);

	printf("[*] Executing test case 5: IPv4 bind then SO_BINDTOIFINDEX...\n");
	test_v4_ifindex(vrf0_idx, 10004);

	printf("[*] Executing test case 6: IPv6 bind then SO_BINDTODEVICE to vrf0...\n");
	test_v6_bind_then_dev("vrf0", 10005);

	printf("[*] Waiting for kernel messages to flush...\n");
	sleep(1);
	printf("[+] Reproducer finished.\n");
	return 0;
}
