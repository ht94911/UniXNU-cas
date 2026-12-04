/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "NezhaIrisVpu4Ioctl.h"

int main(void)
{
    int fd = open(NEZHA_IRIS_DEV_PATH, O_RDWR);
    if (fd < 0) {
        printf("NEZHA-IRIS-TEST: open(%s) failed errno=%d\n", NEZHA_IRIS_DEV_PATH, errno);
        return 1;
    }
    struct nezha_iris_info info;
    memset(&info, 0, sizeof(info));
    if (ioctl(fd, NEZHA_IRIS_IOCTL_GET_INFO, &info) != 0) {
        printf("NEZHA-IRIS-TEST: GET_INFO ioctl failed errno=%d\n", errno);
        close(fd);
        return 2;
    }
    printf("NEZHA-IRIS-TEST: abi=%u ready=%u stage=%u err=%d codecs=%#x max=%ux%u sessions=%u frames=%llu irqs=%llu fw=%s\n",
           info.abi_version, info.ready, info.boot_stage, info.boot_error,
           info.codecs_mask, info.max_width, info.max_height, info.active_sessions,
           (unsigned long long)info.frames_decoded, (unsigned long long)info.irq_count, info.fw_version);
    close(fd);
    return info.ready ? 0 : 3;
}
