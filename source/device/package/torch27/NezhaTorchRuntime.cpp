/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* XNU runtime wrapper for Xiaomi 17 Ultra (nezha) PMH0101 Torch/Flashlight.
 * Exposes /dev/nezha-torch (4-byte uint32_t permille 0..1000) with dedicated
 * watchdog thread, battery/PMIC thermal guard, sandbox allow-hook, and
 * guaranteed shutdown turn-off. */
#include "NezhaTorchRuntime.h"
#include "NezhaTorchCore.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/codesign.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-volatile"
#include <sys/namei.h>
#pragma clang diagnostic pop
#include <sys/vnode.h>
#include <sys/systm.h>
#include <sys/uio.h>

extern "C" int nezha_spmi_bus_acquire(void);
extern "C" void nezha_spmi_bus_release(void);
extern "C" void thread_terminate_self(void);
extern "C" uint64_t proc_getcsflags(proc_t);
extern "C" volatile int32_t nezha_power_battery_centi_c __attribute__((weak_import));

namespace {

constexpr uint64_t kSpmiWindowBase = 0x0c400000ull;
constexpr uint64_t kSpmiWindowEnd  = 0x0d100000ull;
constexpr uid_t kMobileUid = 501;
constexpr gid_t kMobileGid = 501;

LCK_GRP_DECLARE(gTorchLckGrp, "nezha-torch");
LCK_MTX_DECLARE(gTorchMtx, &gTorchLckGrp);

struct SpmiMmioRegion {
    uint64_t phys;
    uint64_t size;
    IOMemoryDescriptor *desc;
    IOMemoryMap *map;
    volatile uint8_t *virt;
};

/* Map only the exact SM8850 SPMI v8 EE0 windows used by Sm8850SpmiV8.c. */
SpmiMmioRegion gSpmiRegions[] = {
    {0x0c400000ull, 0x00010000ull, nullptr, nullptr, nullptr}, /* CORE + MAP (8192*4=0x8000) */
    {0x0c42a000ull, 0x00020000ull, nullptr, nullptr, nullptr}, /* OWNER bus0 (0x0c42a000) + bus1 (0x0c43b000) */
    {0x0c4c0000ull, 0x00040000ull, nullptr, nullptr, nullptr}, /* OBSERVER EE0 (8192*0x20=0x40000) */
    {0x0c900000ull, 0x00400000ull, nullptr, nullptr, nullptr}, /* WRITER (8192*0x200=0x400000) */
};

Sm8850SpmiV8 gSpmi;
NezhaTorchCore gCore;
bool gStarted = false;
bool gStopping = false;
bool gWorkerAlive = false;
uint32_t gWantedLevel = 0;
uint32_t gWantedSeq = 0;
uint32_t gAppliedSeq = 0;
dev_t gTorchDev = 0;
void *gDevfsNode = nullptr;
int gTorchMode = 0;

volatile uint32_t *resolveMmio(uint64_t pa)
{
    if (pa < kSpmiWindowBase || pa >= kSpmiWindowEnd || (pa & 3u) != 0) return nullptr;
    for (auto &r : gSpmiRegions) {
        if (r.virt && pa >= r.phys && (pa - r.phys) + 4u <= r.size) {
            return reinterpret_cast<volatile uint32_t *>(r.virt + (pa - r.phys));
        }
    }
    return nullptr;
}

bool mapSpmiRegions()
{
    for (auto &r : gSpmiRegions) {
        r.desc = IOMemoryDescriptor::withPhysicalAddress(
            static_cast<IOPhysicalAddress>(r.phys), r.size, kIODirectionInOut);
        if (!r.desc) return false;
        r.map = r.desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        if (!r.map) return false;
        r.virt = reinterpret_cast<volatile uint8_t *>(r.map->getVirtualAddress());
    }
    return true;
}

int spmiRead32(void *, uint64_t pa, uint32_t *out)
{
    volatile uint32_t *p = resolveMmio(pa);
    if (!p || !out) return -EFAULT;
    __asm__ volatile("dsb sy" ::: "memory");
    *out = *p;
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

int spmiWrite32(void *, uint64_t pa, uint32_t val)
{
    volatile uint32_t *p = resolveMmio(pa);
    if (!p) return -EFAULT;
    __asm__ volatile("dsb sy" ::: "memory");
    *p = val;
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

void spmiPauseUs(void *, unsigned us)
{
    IODelay(us);
}

int spmiAcquire(void *)
{
    if (gStopping) return 0;
    return nezha_spmi_bus_acquire();
}

void spmiRelease(void *)
{
    if (gStopping) return;
    nezha_spmi_bus_release();
}

uint64_t hostNowMs(void *)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

void hostSleepMs(void *, unsigned ms)
{
    if (gStopping) {
        IODelay(ms * 1000u);
    } else {
        IOSleep(ms);
    }
}

bool hostReadBatteryTemp(void *, int *temp_c10)
{
    if (!temp_c10 || &nezha_power_battery_centi_c == nullptr) return false;
    const int32_t cc = __atomic_load_n(&nezha_power_battery_centi_c, __ATOMIC_RELAXED);
    if (cc <= -2000 || cc >= 9000) return false;
    *temp_c10 = static_cast<int>(cc / 10);
    return true;
}

int torchOpen(dev_t, int, int, struct proc *p)
{
    static unsigned open_logs = 0;
    if (open_logs < 8u) {
        ++open_logs;
        char cname[32] = {};
        if (p) proc_name(proc_pid(p), cname, sizeof(cname));
        printf("NEZHA TORCH: open #%u by %s(pid=%d) broken=%u\n",
            open_logs, cname[0] ? cname : "?", p ? proc_pid(p) : -1, (unsigned)gCore.broken);
    }
    return gCore.broken ? ENXIO : 0;
}

int torchClose(dev_t, int, int, struct proc *)
{
    return 0;
}

int torchRead(dev_t, struct uio *uio, int)
{
    if (uio_offset(uio) != 0) return 0;
    lck_mtx_lock(&gTorchMtx);
    uint32_t level = gCore.active_permille;
    lck_mtx_unlock(&gTorchMtx);
    int n = static_cast<int>(uio_resid(uio) < static_cast<user_ssize_t>(sizeof(level))
        ? uio_resid(uio) : static_cast<user_ssize_t>(sizeof(level)));
    return uiomove(reinterpret_cast<caddr_t>(&level), n, uio);
}

int torchWrite(dev_t, struct uio *uio, int)
{
    if (gCore.broken || gStopping) return ENXIO;
    if (uio_resid(uio) < static_cast<user_ssize_t>(sizeof(uint32_t))) return EINVAL;
    uint32_t val = 0;
    while (uio_resid(uio) >= static_cast<user_ssize_t>(sizeof(val))) {
        int err = uiomove(reinterpret_cast<caddr_t>(&val), static_cast<int>(sizeof(val)), uio);
        if (err) return err;
        if (val > 1000u) val = 1000u;
        lck_mtx_lock(&gTorchMtx);
        gWantedLevel = val;
        gWantedSeq++;
        wakeup(reinterpret_cast<void *>(&gWantedSeq));
        lck_mtx_unlock(&gTorchMtx);
    }
    return 0;
}

const struct cdevsw gTorchCdevsw = {
    .d_open     = torchOpen,
    .d_close    = torchClose,
    .d_read     = torchRead,
    .d_write    = torchWrite,
    .d_ioctl    = eno_ioctl,
    .d_stop     = eno_stop,
    .d_reset    = eno_reset,
    .d_ttys     = nullptr,
    .d_select   = eno_select,
    .d_mmap     = eno_mmap,
    .d_strategy = eno_strat,
    .d_type     = 0,
};

void torchWorker(void *, wait_result_t)
{
    if (gTorchMode == 2) {
        printf("NEZHA TORCH: self-test pulse 2s (level=500)\n");
        lck_mtx_lock(&gTorchMtx);
        NezhaTorchStatus st = nezha_torch_core_set_level(&gCore, 500u);
        lck_mtx_unlock(&gTorchMtx);
        if (st == NEZHA_TORCH_OK) {
            for (unsigned i = 0; i < 20u && !gStopping; ++i) {
                IOSleep(100);
                lck_mtx_lock(&gTorchMtx);
                st = nezha_torch_core_watchdog(&gCore);
                lck_mtx_unlock(&gTorchMtx);
                if (st != NEZHA_TORCH_OK) break;
            }
            lck_mtx_lock(&gTorchMtx);
            (void)nezha_torch_core_off(&gCore);
            lck_mtx_unlock(&gTorchMtx);
        }
        printf("NEZHA TORCH: self-test complete st=%d broken=%u\n", (int)st, (unsigned)gCore.broken);
        lck_mtx_lock(&gTorchMtx);
        gWorkerAlive = false;
        wakeup(reinterpret_cast<void *>(&gWorkerAlive));
        lck_mtx_unlock(&gTorchMtx);
        thread_terminate_self();
        return;
    }

    while (true) {
        lck_mtx_lock(&gTorchMtx);
        if (gStopping) {
            if (gCore.lit) (void)nezha_torch_core_off(&gCore);
            gWorkerAlive = false;
            wakeup(reinterpret_cast<void *>(&gWorkerAlive));
            lck_mtx_unlock(&gTorchMtx);
            thread_terminate_self();
            return;
        }
        if (gWantedSeq != gAppliedSeq) {
            uint32_t req = gWantedLevel;
            gAppliedSeq = gWantedSeq;
            NezhaTorchStatus st = nezha_torch_core_set_level(&gCore, req);
            printf("NEZHA TORCH: level=%u st=%d lit=%u broken=%u s1=%#x s2=%#x alarm=%u bat=%d\n",
                req, (int)st, (unsigned)gCore.lit, (unsigned)gCore.broken,
                gCore.last_status1, gCore.last_status2, gCore.last_alarm_stage, gCore.last_battery_c10);
            lck_mtx_unlock(&gTorchMtx);
            continue;
        }
        if (gCore.lit) {
            NezhaTorchStatus wst = nezha_torch_core_watchdog(&gCore);
            if (wst != NEZHA_TORCH_OK) {
                printf("NEZHA TORCH: watchdog off st=%d s1=%#x s2=%#x alarm=%u bat=%d\n",
                    (int)wst, gCore.last_status1, gCore.last_status2,
                    gCore.last_alarm_stage, gCore.last_battery_c10);
            }
        }
        struct timespec ts = {0, gCore.lit ? 100000000 : 500000000};
        (void)msleep(reinterpret_cast<void *>(&gWantedSeq), &gTorchMtx, PZERO, "nezha-torch", &ts);
        lck_mtx_unlock(&gTorchMtx);
    }
}

bool allowedTorchCaller(vfs_context_t ctx)
{
    if (!ctx) return false;
    uid_t uid = kauth_cred_getuid(vfs_context_ucred(ctx));
    if (uid == 0) return true;
    proc_t p = vfs_context_proc(ctx);
    if (!p || !(proc_getcsflags(p) & CS_VALID)) return false;
    char name[64] = {};
    proc_name(proc_pid(p), name, sizeof(name));
    return strcmp(name, "SpringBoard") == 0 ||
           strcmp(name, "cameracaptured") == 0 ||
           strcmp(name, "mediaserverd") == 0 ||
           strcmp(name, "Camera") == 0;
}

} // namespace

extern "C" void nezha_torch_start(void)
{
    if (gStarted) return;
    uint32_t mode = 3u;
    (void)PE_parse_boot_argn("nezha-torch", &mode, sizeof(mode));
    gTorchMode = static_cast<int>(mode);
    if (mode == 0u) return;

    uint32_t mask = 0x09u; /* DTB led-0: led-sources = <1 4> -> channels 0 & 3 */
    (void)PE_parse_boot_argn("nezha-torch-mask", &mask, sizeof(mask));
    uint32_t max_secs = NEZHA_TORCH_DEFAULT_MAX_SECS;
    (void)PE_parse_boot_argn("nezha-torch-max-s", &max_secs, sizeof(max_secs));

    if (!mapSpmiRegions()) {
        printf("NEZHA TORCH: SPMI MMIO map failed\n");
        return;
    }

    Sm8850SpmiOps spmi_ops = {
        .context  = nullptr,
        .read32   = spmiRead32,
        .write32  = spmiWrite32,
        .pause_us = spmiPauseUs,
        .acquire  = spmiAcquire,
        .release  = spmiRelease,
    };
    int rc = sm8850_spmi_v8_init(&gSpmi, &spmi_ops, 0u);
    if (rc != 0) {
        printf("NEZHA TORCH: SPMI v8 init failed rc=%d\n", rc);
        return;
    }

    NezhaTorchHostOps host_ops = {
        .context = nullptr,
        .read_battery_temp_c10 = hostReadBatteryTemp,
        .now_ms = hostNowMs,
        .sleep_ms = hostSleepMs,
    };
    NezhaTorchStatus st = nezha_torch_core_init(&gCore, &gSpmi, &host_ops,
        static_cast<uint8_t>(mask & 0x0fu), max_secs);
    printf("NEZHA TORCH: init mode=%u mask=%#x st=%d flash_apid=%u writable=%u type=%#x/%#x alarm=%u(sub=%#x)\n",
        mode, (unsigned)gCore.channel_mask, (int)st, (unsigned)gCore.flash_ch.apid,
        (unsigned)gCore.flash_writable, (unsigned)gCore.flash_type, (unsigned)gCore.flash_subtype,
        (unsigned)gCore.alarm_found, (unsigned)gCore.alarm_subtype);
    gStarted = true;
    if (mode == 1u || st != NEZHA_TORCH_OK) return;

    if (mode >= 3u) {
        int major = cdevsw_add(-1, &gTorchCdevsw);
        if (major < 0) {
            printf("NEZHA TORCH: cdevsw_add failed\n");
            return;
        }
        gTorchDev = makedev(static_cast<uint32_t>(major), 0u);
        gDevfsNode = devfs_make_node(gTorchDev, DEVFS_CHAR, kMobileUid, kMobileGid, 0666, "nezha-torch");
        if (!gDevfsNode) {
            printf("NEZHA TORCH: devfs_make_node failed\n");
            return;
        }
    }

    thread_t thr = nullptr;
    lck_mtx_lock(&gTorchMtx);
    gWorkerAlive = true;
    lck_mtx_unlock(&gTorchMtx);
    if (kernel_thread_start(torchWorker, nullptr, &thr) != KERN_SUCCESS) {
        lck_mtx_lock(&gTorchMtx);
        gWorkerAlive = false;
        lck_mtx_unlock(&gTorchMtx);
        printf("NEZHA TORCH: worker start failed\n");
        return;
    }
    thread_deallocate(thr);
    printf("NEZHA TORCH: /dev/nezha-torch ready (max_s=%u)\n", max_secs);
}

extern "C" int nezha_torch_prepare_shutdown(void)
{
    if (!gStarted) return 0;
    lck_mtx_lock(&gTorchMtx);
    gStopping = true;
    wakeup(reinterpret_cast<void *>(&gWantedSeq));
    for (unsigned i = 0; i < 20u && gWorkerAlive; ++i) {
        struct timespec ts = {0, 50000000};
        (void)msleep(reinterpret_cast<void *>(&gWorkerAlive), &gTorchMtx, PZERO, "nezha-torch-stop", &ts);
    }
    if (gCore.lit) {
        (void)nezha_torch_core_off(&gCore);
    }
    lck_mtx_unlock(&gTorchMtx);
    return 0;
}

extern "C" boolean_t nezha_torch_vnode(vfs_context_t ctx, vnode_t vp, struct componentname *cnp)
{
    if (!gStarted || gTorchDev == 0 || !ctx || !vp) return FALSE;
    char fsname[32] = {0};
    vnode_vfsname(vp, fsname);
    if (strcmp(fsname, "devfs") != 0) return FALSE;
    if (cnp) {
        if (vnode_vtype(vp) == VDIR && cnp->cn_nameptr &&
            cnp->cn_namelen == 11 && memcmp(cnp->cn_nameptr, "nezha-torch", 11) == 0) {
            return allowedTorchCaller(ctx) ? TRUE : FALSE;
        }
        return FALSE;
    }
    if (vnode_vtype(vp) != VCHR) return FALSE;
    if (vnode_specrdev(vp) == gTorchDev) {
        return allowedTorchCaller(ctx) ? TRUE : FALSE;
    }
    return FALSE;
}
