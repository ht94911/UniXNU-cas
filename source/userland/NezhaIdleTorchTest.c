#include "NezhaIdleTorch.h"
#include <stdio.h>
#include <assert.h>
static int opens,closes,calls,error;
static int reserve(void){++opens;return 15;}
static int release(int fd){assert(fd==15);++closes;return 0;}
static int command(int fd,unsigned op,unsigned level)
{
    assert(fd==15 && (op==NzViewfinderLight || op==NzQueryLight) && level<=100);
    ++calls;
    return error;
}
int main(void)
{
    struct NzTorchIo io={reserve,command,release};
    int fd=-1;
    assert(!nz_idle_torch(&fd,&io,NzQueryLight,0,0) && !opens);
    assert(nz_idle_torch(&fd,&io,NzShutterLight,400,100)==EINVAL && !opens);
    assert(nz_idle_torch(&fd,&io,NzSystemLight,100,0)==EINVAL && !opens);
    for (unsigned i=0;i<74;i++) assert(!nz_idle_torch(&fd,&io,NzViewfinderLight,100,0));
    assert(opens==1 && calls==74 && !closes && fd==15);
    error=EALREADY;
    assert(nz_idle_torch(&fd,&io,NzQueryLight,0,0)==EALREADY && fd==15);
    error=0;
    assert(!nz_idle_torch(&fd,&io,NzViewfinderLight,0,0) && closes==1 && fd<0);
    error=EAGAIN;
    assert(nz_idle_torch(&fd,&io,NzViewfinderLight,100,0)==EAGAIN && fd<0 && closes==2);
    error=0;
    assert(!nz_idle_torch(&fd,&io,NzViewfinderLight,100,0));
    assert(!nz_idle_end(&fd,&io) && !nz_idle_end(&fd,&io) && closes==3 && opens==3);
    puts("PASS 74 idle torch requests, one reservation, refusal, release and camera handoff");
}
