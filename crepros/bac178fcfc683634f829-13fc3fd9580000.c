// https://syzkaller.appspot.com/bug?id=a0602bd080528984e9c3c59f908d166124b0245c
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <linux/dm-ioctl.h>

static void init_dm_ioctl(struct dm_ioctl *param, size_t size, const char *name)
{
    memset(param, 0, size);
    param->version[0] = DM_VERSION_MAJOR;
    param->version[1] = DM_VERSION_MINOR;
    param->version[2] = DM_VERSION_PATCHLEVEL;
    param->data_size = size;
    param->data_start = sizeof(struct dm_ioctl);
    if (name) {
        strncpy(param->name, name, sizeof(param->name) - 1);
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("[*] Starting reproducer for WARNING in mod_delayed_work_on...\n");

    int fd = open("/dev/mapper/control", O_RDWR);
    if (fd < 0) {
        printf("[-] Failed to open /dev/mapper/control: %s\n", strerror(errno));
        exit(1);
    }
    printf("[+] Successfully opened /dev/mapper/control.\n");

    const char *dev_name = "repro_mpath";
    char buf[4096];

    /* Cleanup device if it already exists from a previous run */
    init_dm_ioctl((struct dm_ioctl *)buf, sizeof(struct dm_ioctl), dev_name);
    ioctl(fd, DM_DEV_REMOVE, buf);

    /* Step 1: Create Initial Device (DM_DEV_CREATE) */
    init_dm_ioctl((struct dm_ioctl *)buf, sizeof(struct dm_ioctl), dev_name);
    int res = ioctl(fd, DM_DEV_CREATE, buf);
    if (res < 0) {
        printf("[-] Failed to DM_DEV_CREATE: %s\n", strerror(errno));
        close(fd);
        exit(1);
    }
    printf("[+] DM_DEV_CREATE successful for device '%s'.\n", dev_name);

    /* Step 2: Load Bio-based Table (DM_TABLE_LOAD) with 'error' target */
    init_dm_ioctl((struct dm_ioctl *)buf, sizeof(buf), dev_name);
    struct dm_ioctl *param = (struct dm_ioctl *)buf;
    param->target_count = 1;

    struct dm_target_spec *spec = (struct dm_target_spec *)(buf + param->data_start);
    spec->sector_start = 0;
    spec->length = 1;
    spec->status = 0;
    spec->next = 0;
    strncpy(spec->target_type, "error", sizeof(spec->target_type) - 1);

    char *target_params = (char *)(spec + 1);
    *target_params = '\0';

    size_t total_size = sizeof(struct dm_ioctl) + sizeof(struct dm_target_spec) + 1;
    total_size = (total_size + 7) & ~7;
    param->data_size = total_size;

    res = ioctl(fd, DM_TABLE_LOAD, param);
    if (res < 0) {
        printf("[-] Failed to DM_TABLE_LOAD (error target): %s\n", strerror(errno));
        close(fd);
        exit(1);
    }
    printf("[+] DM_TABLE_LOAD (error target) successful.\n");

    /* Step 3: Resume Device (DM_DEV_SUSPEND with flags = 0) to swap in error table */
    init_dm_ioctl((struct dm_ioctl *)buf, sizeof(struct dm_ioctl), dev_name);
    param = (struct dm_ioctl *)buf;
    param->flags = 0;

    res = ioctl(fd, DM_DEV_SUSPEND, param);
    if (res < 0) {
        printf("[-] Failed to DM_DEV_SUSPEND (resume error table): %s\n", strerror(errno));
        close(fd);
        exit(1);
    }
    printf("[+] DM_DEV_SUSPEND (resume error table) successful.\n");

    /* Step 4: Reload Table with Empty-Path Multipath (DM_TABLE_LOAD) */
    init_dm_ioctl((struct dm_ioctl *)buf, sizeof(buf), dev_name);
    param = (struct dm_ioctl *)buf;
    param->target_count = 1;

    spec = (struct dm_target_spec *)(buf + param->data_start);
    spec->sector_start = 0;
    spec->length = 1;
    spec->status = 0;
    spec->next = 0;
    strncpy(spec->target_type, "multipath", sizeof(spec->target_type) - 1);

    target_params = (char *)(spec + 1);
    strcpy(target_params, "0 0 0 0");

    total_size = sizeof(struct dm_ioctl) + sizeof(struct dm_target_spec) + strlen("0 0 0 0") + 1;
    total_size = (total_size + 7) & ~7;
    param->data_size = total_size;

    res = ioctl(fd, DM_TABLE_LOAD, param);
    if (res < 0) {
        printf("[-] Failed to DM_TABLE_LOAD (multipath target): %s\n", strerror(errno));
        close(fd);
        exit(1);
    }
    printf("[+] DM_TABLE_LOAD (multipath target) successful.\n");

    /* Step 5: Resume Device to Swap In Multipath Table (DM_DEV_SUSPEND with flags = 0) */
    init_dm_ioctl((struct dm_ioctl *)buf, sizeof(struct dm_ioctl), dev_name);
    param = (struct dm_ioctl *)buf;
    param->flags = 0;

    res = ioctl(fd, DM_DEV_SUSPEND, param);
    if (res < 0) {
        printf("[-] Failed to DM_DEV_SUSPEND (swap in multipath table): %s\n", strerror(errno));
        close(fd);
        exit(1);
    }
    printf("[+] DM_DEV_SUSPEND (swap in multipath table) successful.\n");

    /* Step 6: Trigger Destruction / Presuspend (DM_DEV_REMOVE) */
    init_dm_ioctl((struct dm_ioctl *)buf, sizeof(struct dm_ioctl), dev_name);
    param = (struct dm_ioctl *)buf;
    param->flags = 0;

    printf("[*] Issuing DM_DEV_REMOVE to trigger multipath_presuspend and crash...\n");
    res = ioctl(fd, DM_DEV_REMOVE, param);
    if (res < 0) {
        printf("[-] Failed to DM_DEV_REMOVE: %s\n", strerror(errno));
        close(fd);
        exit(1);
    }
    printf("[+] DM_DEV_REMOVE completed successfully.\n");

    sleep(1);
    close(fd);
    printf("[+] Reproducer finished.\n");
    return 0;
}
