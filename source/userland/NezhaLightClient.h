/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_LIGHT_CLIENT_H
#define NEZHA_LIGHT_CLIENT_H
#include <fcntl.h>
#include <stdbool.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "NezhaLightProtocol.h"

static inline bool nz_light_command(unsigned op,unsigned level,unsigned ms,struct NzLightRequest *state)
{
    int fd=open(NZ_LIGHT_DEVICE,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if (fd<0) return false;
    struct NzLightRequest q={1,op,level,ms,0,0};
    int rc=ioctl(fd,NZ_LIGHT_IO,&q);
    close(fd);
    if (rc || q.version!=1 || q.owner>NzShutterLight || q.active_level>1000) return false;
    if (state) *state=q;
    return !op || (level ? q.owner==op && q.active_level : !q.active_level);
}
#endif
