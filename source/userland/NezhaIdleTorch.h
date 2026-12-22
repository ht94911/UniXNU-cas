/* SPDX-License-Identifier: MIT
 * Control Center uses the same Fig TorchLevel setter as a viewfinder,
 * before starting a graph. Keep its descriptor separate from capture. */
#ifndef NEZHA_IDLE_TORCH_H
#define NEZHA_IDLE_TORCH_H
#include "NezhaLightProtocol.h"
#include <stdbool.h>
#include <errno.h>
/* 10 mA combined steps up to the established 100 mA cap. Round to
 * nearest and keep every positive slider value distinct from Off. */
static inline unsigned nz_torch_level(double value)
{
    if (!(value>0 && value<=1)) return 0;
    unsigned code=(unsigned)(value*10.0+0.5);
    return code ? 100*code : 100;
}
struct NzTorchIo {
    int (*reserve)(void);
    int (*command)(int,unsigned,unsigned);
    int (*release)(int);
};
static inline int nz_idle_end(int *fd,const struct NzTorchIo *io)
{
    if (*fd<0) return 0;
    int old=*fd; *fd=-1;
    return io->release(old);
}
static inline int nz_idle_torch(int *fd,const struct NzTorchIo *io,unsigned op,
                                unsigned level,unsigned duration)
{
    if (!fd || !io || !io->reserve || !io->command || !io->release || duration ||
        (op!=NzQueryLight && op!=NzViewfinderLight) || (level>1000 || level%100) ||
        (op==NzQueryLight && level)) return EINVAL;
    if (*fd<0) {
        if (!level) return 0;
        *fd=io->reserve();
        if (*fd<0) return ENODEV;
    }
    int rc=io->command(*fd,op,level);
    if (op==NzQueryLight && rc==EALREADY) return rc;
    if (rc || !level) {
        int err=nz_idle_end(fd,io);
        if (!rc) rc=err;
    }
    return rc;
}
#endif
