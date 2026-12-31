// https://syzkaller.appspot.com/bug?id=e490de369f35d24be00dab9c80bbc8890316ed2c
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/mount.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <linux/netlink.h>
#include <linux/genetlink.h>
#include <linux/nl80211.h>
#include <stdint.h>

#define HWSIM_CMD_NEW_RADIO               4
#define HWSIM_CMD_DEL_RADIO               5
#define HWSIM_ATTR_RADIO_ID               10
#define HWSIM_ATTR_DESTROY_RADIO_ON_CLOSE 16
#define HWSIM_ATTR_RADIO_NAME             17
#define HWSIM_ATTR_NO_VIF                 18

static const char *find_tracepoint_enable_path(void) {
    static const char *paths[] = {
        "/sys/kernel/tracing/events/cfg80211/rdev_set_monitor_channel/enable",
        "/sys/kernel/debug/tracing/events/cfg80211/rdev_set_monitor_channel/enable",
        NULL
    };
    for (int i = 0; paths[i]; i++) {
        if (access(paths[i], F_OK) == 0)
            return paths[i];
    }

    mount("tracefs", "/sys/kernel/tracing", "tracefs", 0, NULL);
    if (access(paths[0], F_OK) == 0)
        return paths[0];

    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    if (access(paths[1], F_OK) == 0)
        return paths[1];

    return NULL;
}

static int resolve_genl_family(int nl_fd, const char *family_name) {
    struct {
        struct nlmsghdr n;
        struct genlmsghdr g;
        char buf[256];
    } req;
    memset(&req, 0, sizeof(req));

    req.n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
    req.n.nlmsg_type = GENL_ID_CTRL;
    req.n.nlmsg_flags = NLM_F_REQUEST;
    req.n.nlmsg_seq = 1;
    req.n.nlmsg_pid = getpid();
    req.g.cmd = CTRL_CMD_GETFAMILY;
    req.g.version = 1;

    struct nlattr *nla = (struct nlattr *)((char *)NLMSG_DATA(&req.n) + GENL_HDRLEN);
    int attr_len = strlen(family_name) + 1;
    nla->nla_type = CTRL_ATTR_FAMILY_NAME;
    nla->nla_len = NLA_HDRLEN + attr_len;
    memcpy((char *)nla + NLA_HDRLEN, family_name, attr_len);
    req.n.nlmsg_len += NLA_ALIGN(nla->nla_len);

    struct sockaddr_nl nladdr;
    memset(&nladdr, 0, sizeof(nladdr));
    nladdr.nl_family = AF_NETLINK;

    ssize_t ret = sendto(nl_fd, &req, req.n.nlmsg_len, 0, (struct sockaddr *)&nladdr, sizeof(nladdr));
    if (ret < 0) {
        printf("[-] Failed to sendto in resolve_genl_family(%s): %s\n", family_name, strerror(errno));
        return -1;
    }

    char resp[4096];
    ssize_t len = recv(nl_fd, resp, sizeof(resp), 0);
    if (len < 0) {
        printf("[-] Failed to recv in resolve_genl_family(%s): %s\n", family_name, strerror(errno));
        return -1;
    }

    struct nlmsghdr *nh = (struct nlmsghdr *)resp;
    for (; NLMSG_OK(nh, (unsigned int)len); nh = NLMSG_NEXT(nh, len)) {
        if (nh->nlmsg_type == NLMSG_ERROR) {
            struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(nh);
            printf("[-] Netlink error in resolve_genl_family(%s): %s\n", family_name, strerror(-err->error));
            return -1;
        }
        if (nh->nlmsg_type == GENL_ID_CTRL) {
            struct genlmsghdr *gh = (struct genlmsghdr *)NLMSG_DATA(nh);
            struct nlattr *na = (struct nlattr *)((char *)gh + GENL_HDRLEN);
            int rem = nh->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
            while (rem >= (int)sizeof(struct nlattr) && na->nla_len >= sizeof(struct nlattr) && na->nla_len <= rem) {
                if (na->nla_type == CTRL_ATTR_FAMILY_ID) {
                    uint16_t id = *(uint16_t *)((char *)na + NLA_HDRLEN);
                    return id;
                }
                int advance = NLA_ALIGN(na->nla_len);
                rem -= advance;
                na = (struct nlattr *)((char *)na + advance);
            }
        }
    }
    return -1;
}

static int wait_netlink_ack(int nl_fd, uint32_t expected_seq) {
    char resp[8192];
    while (1) {
        ssize_t len = recv(nl_fd, resp, sizeof(resp), 0);
        if (len < 0) {
            if (errno == EINTR)
                continue;
            printf("[-] recv failed waiting for netlink ACK (seq %u): %s\n",
                   expected_seq, strerror(errno));
            return -1;
        }
        struct nlmsghdr *nh = (struct nlmsghdr *)resp;
        for (; NLMSG_OK(nh, (unsigned int)len); nh = NLMSG_NEXT(nh, len)) {
            if (nh->nlmsg_type == NLMSG_ERROR) {
                struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(nh);
                if (nh->nlmsg_seq == expected_seq) {
                    if (err->error < 0) {
                        printf("[-] Netlink error response for seq %u: error=%d (%s)\n",
                               expected_seq, err->error, strerror(-err->error));
                        return err->error;
                    }
                    /* Return positive radio ID or 0 for success */
                    return err->error;
                }
            }
        }
    }
}

static int create_hwsim_radio(int nl_fd, int hwsim_id, const char *radio_name) {
    struct {
        struct nlmsghdr n;
        struct genlmsghdr g;
        char buf[512];
    } req;
    memset(&req, 0, sizeof(req));

    uint32_t seq = 100;
    req.n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
    req.n.nlmsg_type = hwsim_id;
    req.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    req.n.nlmsg_seq = seq;
    req.n.nlmsg_pid = getpid();
    req.g.cmd = HWSIM_CMD_NEW_RADIO;
    req.g.version = 1;

    char *ptr = (char *)NLMSG_DATA(&req.n) + GENL_HDRLEN;

    /* Add HWSIM_ATTR_RADIO_NAME */
    struct nlattr *nla = (struct nlattr *)ptr;
    int name_len = strlen(radio_name) + 1;
    nla->nla_type = HWSIM_ATTR_RADIO_NAME;
    nla->nla_len = NLA_HDRLEN + name_len;
    memcpy((char *)nla + NLA_HDRLEN, radio_name, name_len);
    int padded = NLA_ALIGN(nla->nla_len);
    ptr += padded;
    req.n.nlmsg_len += padded;

    /* Add HWSIM_ATTR_NO_VIF (flag) */
    nla = (struct nlattr *)ptr;
    nla->nla_type = HWSIM_ATTR_NO_VIF;
    nla->nla_len = NLA_HDRLEN;
    padded = NLA_ALIGN(nla->nla_len);
    ptr += padded;
    req.n.nlmsg_len += padded;

    /* Add HWSIM_ATTR_DESTROY_RADIO_ON_CLOSE (flag) */
    nla = (struct nlattr *)ptr;
    nla->nla_type = HWSIM_ATTR_DESTROY_RADIO_ON_CLOSE;
    nla->nla_len = NLA_HDRLEN;
    padded = NLA_ALIGN(nla->nla_len);
    ptr += padded;
    req.n.nlmsg_len += padded;

    struct sockaddr_nl nladdr;
    memset(&nladdr, 0, sizeof(nladdr));
    nladdr.nl_family = AF_NETLINK;

    ssize_t ret = sendto(nl_fd, &req, req.n.nlmsg_len, 0, (struct sockaddr *)&nladdr, sizeof(nladdr));
    if (ret < 0) {
        printf("[-] Failed to send HWSIM_CMD_NEW_RADIO: %s\n", strerror(errno));
        return -1;
    }

    int ack = wait_netlink_ack(nl_fd, seq);
    if (ack < 0) {
        printf("[-] HWSIM_CMD_NEW_RADIO failed with ack %d\n", ack);
        return -1;
    }
    printf("[+] HWSIM_CMD_NEW_RADIO returned radio_id=%d\n", ack);
    return ack;
}

static int get_wiphy_idx(const char *phy_name, int radio_id, uint32_t *idx_out) {
    char path[256];

    /* Try requested name first */
    snprintf(path, sizeof(path), "/sys/class/ieee80211/%s/index", phy_name);
    FILE *f = NULL;
    for (int retry = 0; retry < 10; retry++) {
        f = fopen(path, "r");
        if (f)
            break;
        usleep(20000);
    }

    /* Fallback to phy<radio_id> if requested name not found */
    if (!f && radio_id >= 0) {
        snprintf(path, sizeof(path), "/sys/class/ieee80211/phy%d/index", radio_id);
        f = fopen(path, "r");
    }

    /* Fallback to scanning /sys/class/ieee80211/ */
    if (!f) {
        DIR *d = opendir("/sys/class/ieee80211");
        if (d) {
            struct dirent *de;
            int max_idx = -1;
            char best_path[256] = {0};
            while ((de = readdir(d)) != NULL) {
                if (de->d_name[0] == '.')
                    continue;
                snprintf(path, sizeof(path), "/sys/class/ieee80211/%s/index", de->d_name);
                FILE *tmp = fopen(path, "r");
                if (tmp) {
                    unsigned int val;
                    if (fscanf(tmp, "%u", &val) == 1) {
                        if ((int)val > max_idx) {
                            max_idx = (int)val;
                            strncpy(best_path, path, sizeof(best_path) - 1);
                        }
                    }
                    fclose(tmp);
                }
            }
            closedir(d);
            if (max_idx >= 0) {
                printf("[*] Found wiphy via sysfs directory scan: %s (idx=%d)\n", best_path, max_idx);
                *idx_out = (uint32_t)max_idx;
                return 0;
            }
        }
    }

    if (!f) {
        printf("[-] Failed to open wiphy index file: %s\n", strerror(errno));
        return -1;
    }

    unsigned int val = 0;
    if (fscanf(f, "%u", &val) != 1) {
        printf("[-] Failed to parse wiphy index from %s\n", path);
        fclose(f);
        return -1;
    }
    fclose(f);
    *idx_out = val;
    return 0;
}

static int create_nl80211_monitor_interface(int nl_fd, int nl80211_id, uint32_t wiphy_idx, const char *ifname) {
    struct {
        struct nlmsghdr n;
        struct genlmsghdr g;
        char buf[512];
    } req;
    memset(&req, 0, sizeof(req));

    uint32_t seq = 200;
    req.n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
    req.n.nlmsg_type = nl80211_id;
    req.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    req.n.nlmsg_seq = seq;
    req.n.nlmsg_pid = getpid();
    req.g.cmd = NL80211_CMD_NEW_INTERFACE;
    req.g.version = 1;

    char *ptr = (char *)NLMSG_DATA(&req.n) + GENL_HDRLEN;

    /* NL80211_ATTR_WIPHY */
    struct nlattr *nla = (struct nlattr *)ptr;
    nla->nla_type = NL80211_ATTR_WIPHY;
    nla->nla_len = NLA_HDRLEN + sizeof(uint32_t);
    memcpy((char *)nla + NLA_HDRLEN, &wiphy_idx, sizeof(uint32_t));
    int padded = NLA_ALIGN(nla->nla_len);
    ptr += padded;
    req.n.nlmsg_len += padded;

    /* NL80211_ATTR_IFNAME */
    nla = (struct nlattr *)ptr;
    int name_len = strlen(ifname) + 1;
    nla->nla_type = NL80211_ATTR_IFNAME;
    nla->nla_len = NLA_HDRLEN + name_len;
    memcpy((char *)nla + NLA_HDRLEN, ifname, name_len);
    padded = NLA_ALIGN(nla->nla_len);
    ptr += padded;
    req.n.nlmsg_len += padded;

    /* NL80211_ATTR_IFTYPE: NL80211_IFTYPE_MONITOR */
    uint32_t iftype = NL80211_IFTYPE_MONITOR;
    nla = (struct nlattr *)ptr;
    nla->nla_type = NL80211_ATTR_IFTYPE;
    nla->nla_len = NLA_HDRLEN + sizeof(uint32_t);
    memcpy((char *)nla + NLA_HDRLEN, &iftype, sizeof(uint32_t));
    padded = NLA_ALIGN(nla->nla_len);
    ptr += padded;
    req.n.nlmsg_len += padded;

    struct sockaddr_nl nladdr;
    memset(&nladdr, 0, sizeof(nladdr));
    nladdr.nl_family = AF_NETLINK;

    ssize_t ret = sendto(nl_fd, &req, req.n.nlmsg_len, 0, (struct sockaddr *)&nladdr, sizeof(nladdr));
    if (ret < 0) {
        printf("[-] Failed to send NL80211_CMD_NEW_INTERFACE: %s\n", strerror(errno));
        return -1;
    }

    int ack = wait_netlink_ack(nl_fd, seq);
    if (ack < 0) {
        printf("[-] NL80211_CMD_NEW_INTERFACE failed with ack %d\n", ack);
        return -1;
    }
    return 0;
}

static int set_interface_up(const char *ifname) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        printf("[-] Failed to create socket for SIOCSIFFLAGS: %s\n", strerror(errno));
        return -1;
    }

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);

    if (ioctl(s, SIOCGIFFLAGS, &ifr) < 0) {
        printf("[-] Failed to ioctl(SIOCGIFFLAGS) for %s: %s\n", ifname, strerror(errno));
        close(s);
        return -1;
    }

    ifr.ifr_flags |= IFF_UP;

    if (ioctl(s, SIOCSIFFLAGS, &ifr) < 0) {
        printf("[-] Failed to ioctl(SIOCSIFFLAGS) for %s: %s\n", ifname, strerror(errno));
        close(s);
        return -1;
    }

    close(s);
    return 0;
}

static int trigger_null_deref(int nl_fd, int nl80211_id, uint32_t wiphy_idx, uint32_t freq_mhz) {
    struct {
        struct nlmsghdr n;
        struct genlmsghdr g;
        char buf[512];
    } req;
    memset(&req, 0, sizeof(req));

    uint32_t seq = 300;
    req.n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
    req.n.nlmsg_type = nl80211_id;
    req.n.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    req.n.nlmsg_seq = seq;
    req.n.nlmsg_pid = getpid();
    req.g.cmd = NL80211_CMD_SET_WIPHY;
    req.g.version = 1;

    char *ptr = (char *)NLMSG_DATA(&req.n) + GENL_HDRLEN;

    /* NL80211_ATTR_WIPHY */
    struct nlattr *nla = (struct nlattr *)ptr;
    nla->nla_type = NL80211_ATTR_WIPHY;
    nla->nla_len = NLA_HDRLEN + sizeof(uint32_t);
    memcpy((char *)nla + NLA_HDRLEN, &wiphy_idx, sizeof(uint32_t));
    int padded = NLA_ALIGN(nla->nla_len);
    ptr += padded;
    req.n.nlmsg_len += padded;

    /* NL80211_ATTR_WIPHY_FREQ */
    nla = (struct nlattr *)ptr;
    nla->nla_type = NL80211_ATTR_WIPHY_FREQ;
    nla->nla_len = NLA_HDRLEN + sizeof(uint32_t);
    memcpy((char *)nla + NLA_HDRLEN, &freq_mhz, sizeof(uint32_t));
    padded = NLA_ALIGN(nla->nla_len);
    ptr += padded;
    req.n.nlmsg_len += padded;

    /* CRITICAL: Do NOT include NL80211_ATTR_IFINDEX or NL80211_ATTR_WDEV */

    struct sockaddr_nl nladdr;
    memset(&nladdr, 0, sizeof(nladdr));
    nladdr.nl_family = AF_NETLINK;

    ssize_t ret = sendto(nl_fd, &req, req.n.nlmsg_len, 0, (struct sockaddr *)&nladdr, sizeof(nladdr));
    if (ret < 0) {
        printf("[-] Failed to send NL80211_CMD_SET_WIPHY: %s\n", strerror(errno));
        return -1;
    }

    printf("[*] Sent NL80211_CMD_SET_WIPHY (freq=%u MHz), waiting for response or crash...\n", freq_mhz);
    int ack = wait_netlink_ack(nl_fd, seq);
    printf("[+] NL80211_CMD_SET_WIPHY response: ack=%d\n", ack);
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("[*] Starting Phase 2 Bug Reproducer...\n");

    /* Step 1: Enable the faulting tracepoint */
    const char *tp_path = find_tracepoint_enable_path();
    if (!tp_path) {
        printf("[-] Failed to locate tracepoint enable file.\n");
        exit(1);
    }
    printf("[+] Located tracepoint enable file: %s\n", tp_path);

    int tp_fd = open(tp_path, O_WRONLY);
    if (tp_fd < 0) {
        printf("[-] Failed to open tracepoint enable file: %s\n", strerror(errno));
        exit(1);
    }
    ssize_t bytes_written = write(tp_fd, "1\n", 2);
    if (bytes_written < 0) {
        printf("[-] Failed to write '1' to tracepoint enable file: %s\n", strerror(errno));
        close(tp_fd);
        exit(1);
    }
    close(tp_fd);
    printf("[+] Successfully enabled tracepoint rdev_set_monitor_channel.\n");

    /* Also ensure global tracing is on */
    int tr_fd = open("/sys/kernel/tracing/tracing_on", O_WRONLY);
    if (tr_fd >= 0) {
        write(tr_fd, "1\n", 2);
        close(tr_fd);
    } else {
        tr_fd = open("/sys/kernel/debug/tracing/tracing_on", O_WRONLY);
        if (tr_fd >= 0) {
            write(tr_fd, "1\n", 2);
            close(tr_fd);
        }
    }

    /* Step 2: Open AF_NETLINK socket (NETLINK_GENERIC) */
    int nl_fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
    if (nl_fd < 0) {
        printf("[-] Failed to create NETLINK_GENERIC socket: %s\n", strerror(errno));
        exit(1);
    }
    printf("[+] NETLINK_GENERIC socket created successfully.\n");

    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    int b_res = bind(nl_fd, (struct sockaddr *)&sa, sizeof(sa));
    if (b_res < 0) {
        printf("[-] Failed to bind netlink socket: %s\n", strerror(errno));
        close(nl_fd);
        exit(1);
    }
    printf("[+] Netlink socket bound successfully.\n");

    /* Step 3: Resolve "nl80211" and "MAC80211_HWSIM" family IDs */
    int nl80211_id = resolve_genl_family(nl_fd, "nl80211");
    if (nl80211_id < 0) {
        printf("[-] Failed to resolve nl80211 family.\n");
        close(nl_fd);
        exit(1);
    }
    printf("[+] Resolved nl80211 family ID: %d\n", nl80211_id);

    int hwsim_id = resolve_genl_family(nl_fd, "MAC80211_HWSIM");
    if (hwsim_id < 0) {
        printf("[-] Failed to resolve MAC80211_HWSIM family.\n");
        close(nl_fd);
        exit(1);
    }
    printf("[+] Resolved MAC80211_HWSIM family ID: %d\n", hwsim_id);

    /* Step 4: Create dedicated radio with unique name, no default vif, destroy on close */
    char radio_name[32];
    snprintf(radio_name, sizeof(radio_name), "repro%d", (int)(getpid() % 10000));
    int radio_id = create_hwsim_radio(nl_fd, hwsim_id, radio_name);
    if (radio_id < 0) {
        printf("[-] Failed to create hwsim radio '%s'.\n", radio_name);
        close(nl_fd);
        exit(1);
    }
    printf("[+] Created hwsim radio '%s' (id=%d) with HWSIM_ATTR_NO_VIF.\n", radio_name, radio_id);

    /* Step 5: Read wiphy index from sysfs */
    uint32_t wiphy_idx = 0;
    int gres = get_wiphy_idx(radio_name, radio_id, &wiphy_idx);
    if (gres != 0) {
        printf("[-] Failed to get wiphy index for '%s'.\n", radio_name);
        close(nl_fd);
        exit(1);
    }
    printf("[+] Resolved radio '%s' to wiphy index: %u\n", radio_name, wiphy_idx);

    /* Step 6: Create monitor interface on the new radio */
    char mon_name[IFNAMSIZ];
    snprintf(mon_name, sizeof(mon_name), "mon%d", (int)(getpid() % 10000));
    int mres = create_nl80211_monitor_interface(nl_fd, nl80211_id, wiphy_idx, mon_name);
    if (mres != 0) {
        printf("[-] Failed to create monitor interface '%s' on wiphy %u.\n", mon_name, wiphy_idx);
        close(nl_fd);
        exit(1);
    }
    printf("[+] Created monitor interface '%s' on wiphy %u.\n", mon_name, wiphy_idx);

    /* Step 7: Bring monitor interface UP */
    int upres = set_interface_up(mon_name);
    if (upres != 0) {
        printf("[-] Failed to bring '%s' UP: %s\n", mon_name, strerror(errno));
        close(nl_fd);
        exit(1);
    }
    printf("[+] Monitor interface '%s' brought UP successfully.\n", mon_name);

    /* Step 8: Trigger the NULL-pointer dereference via NL80211_CMD_SET_WIPHY */
    printf("[*] Triggering NULL-pointer dereference in trace_rdev_set_monitor_channel...\n");
    int tres = trigger_null_deref(nl_fd, nl80211_id, wiphy_idx, 2412);
    if (tres != 0) {
        printf("[-] Failed to send trigger request: %s\n", strerror(errno));
        close(nl_fd);
        exit(1);
    }

    /* Wait a moment to ensure asynchronous kernel events have processed */
    sleep(1);
    close(nl_fd);
    printf("[+] Reproducer completed execution.\n");
    return 0;
}
