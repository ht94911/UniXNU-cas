/* SPDX-License-Identifier: MIT */
#include "NezhaCameraFlash.h"
#include "NezhaLightProtocol.h"
#include "NezhaCameraLightControl.h"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/kauth.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <miscfs/devfs/devfs.h>
extern volatile uint32_t nezha_cpu_bat_stage;
extern volatile int32_t nezha_power_battery_centi_c;
extern volatile uint64_t nezha_power_battery_updated_ms;
extern uint32_t system_inshutdown;
extern kern_return_t kernel_thread_start(thread_continue_t,void *,thread_t *);
extern void thread_terminate_self(void);
void nz_light_publish(const Sm8850SpmiOps *);
void nz_light_suspend(int);
int nz_light_retire(void);
static LCK_GRP_DECLARE(light_group,"nezha-light");
static LCK_MTX_DECLARE(light_mutex,&light_group);
static Sm8850SpmiV8 light_bus;
static struct NzLight lamp;
static dev_t light_dev;
static bool made,blocked,watching,retired;

static uint64_t now_ms(void)
{
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000000;
}
static bool thermal_permits(uint64_t now)
{
    uint64_t stamp=__atomic_load_n(&nezha_power_battery_updated_ms,__ATOMIC_ACQUIRE);
    int32_t v=__atomic_load_n(&nezha_power_battery_centi_c,__ATOMIC_RELAXED);
    uint32_t stage=__atomic_load_n(&nezha_cpu_bat_stage,__ATOMIC_ACQUIRE);
    return nz_light_thermal_permits(stage,v,stamp,now);
}
static void nz_light_watchdog(void *cookie,wait_result_t result)
{
    (void)cookie; (void)result;
    lck_mtx_lock(&light_mutex);
    while (lamp.armed) {
        uint64_t now=now_ms();
        if (blocked || system_inshutdown) (void)nz_light_off(&lamp);
        else (void)nz_light_tick(&lamp,now,thermal_permits(now));
        if (!lamp.armed) break;
        unsigned delay=lamp.owner==NzPhotoPulse ? 5:80;
        lck_mtx_unlock(&light_mutex);
        IOSleep(delay);
        lck_mtx_lock(&light_mutex);
    }
    watching=false;
    lck_mtx_unlock(&light_mutex);
    thread_terminate_self();
}
/* Secondary filter on top of normal device permissions. Never expose
 * strobe to the Control Center client or raw SPMI access to either. */
static bool allowed(struct proc *p,unsigned op)
{
    if (!p || kauth_getuid()!=501) return false;
    char name[32]={0};
    proc_name(proc_pid(p),name,sizeof(name));
    if (!strcmp(name,"SpringBoard")) return op==NzQueryLight || op==NzSystemLight;
    return !strcmp(name,"cameracaptured") && op!=NzSystemLight;
}
static int light_open(dev_t d,int flags,int type,struct proc *p)
{
    (void)flags;(void)type;
    if (!allowed(p,NzQueryLight)) return EACCES;
    return __atomic_load_n(&made,__ATOMIC_ACQUIRE) && d==light_dev ? 0:ENXIO;
}
static int light_close(dev_t d,int flags,int type,struct proc *p)
{
    (void)d;(void)flags;(void)type;(void)p;
    return 0;
}
int nz_capture_light(struct proc *,const struct hakios_camera_command *);
void nz_capture_light_close(struct proc *);
static int light_ioctl(dev_t d,u_long code,caddr_t data,int flags,struct proc *proc)
{
    (void)flags;
    if (!__atomic_load_n(&made,__ATOMIC_ACQUIRE) || d!=light_dev || code!=NZ_LIGHT_IO) return ENOTTY;
    struct NzLightRequest *q=(void *)data;
    if (!q || q->version!=1 || q->op>NzShutterLight || q->level>1000 ||
        (q->op!=NzShutterLight && q->duration_ms)) return EINVAL;
    if (!allowed(proc,q->op)) return EACCES;
    int err=0;
    lck_mtx_lock(&light_mutex);
    if (retired) err=ENXIO;
    else if (q->op) {
        uint64_t now=now_ms();
        bool permitted=thermal_permits(now);
        if (q->level && (system_inshutdown || blocked || lamp.fault)) err=ENXIO;
        else if (q->level && !lamp.armed && !permitted) {
            /* No pending timer, no PMIC transaction, no queued retry.
             * A subsequent user request needs its own fresh sample. */
            err=EAGAIN;
            printf("NEZHA CAMERA: light rejected op=%u thermal stage or unavailable sample\n",q->op);
        }
        else if (lamp.armed && (unsigned)lamp.owner!=q->op) err=EBUSY;
        else {
            if (q->level && !watching) {
                thread_t t=THREAD_NULL;
                if (kernel_thread_start(nz_light_watchdog,NULL,&t)!=KERN_SUCCESS) err=EIO;
                else { watching=true; thread_deallocate(t); }
            }
            /* Android minimum: white=0 yellow=6 amber=0. 6/255 of
             * 500 mA split two ways rounds down to 5 mA on each string.
             * Keep first torch trials at this verified low level. */
            bool pulse=q->op==NzShutterLight;
            unsigned level=pulse?q->level:(q->level?100:0);
            /* All three qcom,camera-flash nodes reference PMH0101
             * led-0 (sources 1 and 4), also the measured torch pair. */
            if (!err && !nz_light_set(&lamp,(enum NzLightUser)q->op,NzCameraEmitter,
                level,q->duration_ms,now,thermal_permits(now))) err=EIO;
        }
    }
    q->owner=lamp.owner;
    q->active_level=lamp.level;
    if (lamp.fault && !err) err=EIO;
    lck_mtx_unlock(&light_mutex);
    return err;
}
int nz_capture_light(struct proc *proc,const struct hakios_camera_command *c)
{
    if (!nz_stream_light_valid(c) || !allowed(proc,NzViewfinderLight)) return EACCES;
    struct NzLightRequest q={1,c->a,c->b,c->c,0,0};
    int rc=light_ioctl(light_dev,NZ_LIGHT_IO,(caddr_t)&q,0,proc);
    if (c->a==NzQueryLight) {
        if (rc) return rc;
        if (q.owner==NzViewfinderLight && q.active_level) return EALREADY;
        return q.owner==0 ? 0 : EBUSY;
    }
    printf("NEZHA CAMERA: capture light op=%u requested=%u owner=%u active=%u status=%d\n",
        c->a,c->b,q.owner,q.active_level,rc);
    return rc;
}
void nz_capture_light_close(struct proc *proc)
{
    (void)proc;
    lck_mtx_lock(&light_mutex);
    if (lamp.armed && lamp.owner==NzCameraTorch) (void)nz_light_off(&lamp);
    lck_mtx_unlock(&light_mutex);
}

static const struct cdevsw methods={
    .d_open=light_open,.d_close=light_close,.d_read=eno_rdwrt,.d_write=eno_rdwrt,
    .d_ioctl=light_ioctl,.d_stop=eno_stop,.d_reset=eno_reset,.d_select=eno_select,
    .d_mmap=eno_mmap,.d_strategy=eno_strat,.d_type=0
};
/* Use the board's existing serialized v8 transport. Do not create a second
 * mapping cache, derive APIDs from old boots, or share camera open state. */
void nz_light_publish(const Sm8850SpmiOps *ops)
{
    if (made || !ops || sm8850_spmi_v8_init(&light_bus,ops,0)) return;
    if (!nz_light_probe(&lamp,&light_bus)) {
        printf("NEZHA CAMERA: PMH0101 light unavailable owner=%u status=%d\n",
            (unsigned)lamp.channel.owner,light_bus.last_error);
        return;
    }
    int major=cdevsw_add(-1,&methods);
    if (major<0) return;
    light_dev=makedev(major,0);
    if (devfs_make_node(light_dev,DEVFS_CHAR,501,501,0600,"nezha-light"))
        __atomic_store_n(&made,true,__ATOMIC_RELEASE);
    printf("NEZHA CAMERA: PMH0101 probe=%u APID=%u ready=%u\n",
        (unsigned)lamp.probed,(unsigned)lamp.channel.apid,(unsigned)made);
}
void nz_light_suspend(int sleep)
{
    lck_mtx_lock(&light_mutex);
    blocked=sleep!=0;
    if (!retired && blocked && lamp.armed) (void)nz_light_off(&lamp);
    lck_mtx_unlock(&light_mutex);
}

int nz_light_retire(void)
{
    lck_mtx_lock(&light_mutex);
    blocked=retired=true;
    __atomic_store_n(&made,false,__ATOMIC_RELEASE);
    if (lamp.armed) (void)nz_light_off(&lamp);
    int err=(lamp.armed || light_bus.pending)?EIO:0;
    lck_mtx_unlock(&light_mutex);
    return err;
}
