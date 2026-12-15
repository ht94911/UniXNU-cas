/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* /dev/nezha_iris0 character device, MACF policy hooks, and nv=1 boot entry for Iris VPU 4.0. */
#include "NezhaIrisVpu4NativeCore.h"
#include "NezhaIrisVpu4Ioctl.h"

#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <miscfs/devfs/devfs.h>

extern void thread_terminate_self(void);
extern bool nezha_vtpv_publish(void);

static int g_iris_major = -1;
static void *g_iris_devnode = NULL;
static bool g_iris_enabled = false;

static int iris_dev_open(dev_t dev, int flags, int devtype, struct proc *p)
{
    (void)dev; (void)flags; (void)devtype; (void)p;
    return 0;
}

static int iris_dev_close(dev_t dev, int flags, int devtype, struct proc *p)
{
    (void)dev; (void)flags; (void)devtype;
    if (p) {
        nezha_iris_core_on_proc_close(proc_pid(p));
    }
    return 0;
}

static int iris_dev_ioctl(dev_t dev, u_long cmd, caddr_t data, int fflag, struct proc *p)
{
    (void)dev; (void)fflag; (void)p;
    if (!data) {
        return EINVAL;
    }
    switch (cmd) {
    case NEZHA_IRIS_IOCTL_GET_INFO:
        nezha_iris_core_get_info((struct nezha_iris_info *)data);
        return 0;
    case NEZHA_IRIS_IOCTL_SESSION_OPEN: {
        int rc = nezha_iris_core_session_open((struct nezha_iris_session_open *)data);
        return rc < 0 ? -rc : rc;
    }
    case NEZHA_IRIS_IOCTL_SESSION_DECODE: {
        int rc = nezha_iris_core_session_decode((struct nezha_iris_decode_req *)data);
        return rc < 0 ? -rc : rc;
    }
    case NEZHA_IRIS_IOCTL_SESSION_FLUSH: {
        int rc = nezha_iris_core_session_flush((struct nezha_iris_session_ctl *)data);
        return rc < 0 ? -rc : rc;
    }
    case NEZHA_IRIS_IOCTL_SESSION_CLOSE: {
        int rc = nezha_iris_core_session_close((struct nezha_iris_session_ctl *)data);
        return rc < 0 ? -rc : rc;
    }
    case NEZHA_IRIS_IOCTL_LOG_DIAG: {
        static uint32_t diag_lines = 0;
        if (diag_lines < 64u) {
            const struct nezha_iris_diag_msg *m = (const struct nezha_iris_diag_msg *)data;
            char buf[121];
            memcpy(buf, m->text, 120);
            buf[120] = '\0';
            diag_lines++;
            printf("NEZHA AVD: [h=%u c=%u] %s\n", m->handle, m->code, buf);
        }
        return 0;
    }
    default:
        return ENOTTY;
    }
}

static const struct cdevsw g_iris_cdevsw = {
    .d_open     = iris_dev_open,
    .d_close    = iris_dev_close,
    .d_read     = eno_rdwrt,
    .d_write    = eno_rdwrt,
    .d_ioctl    = iris_dev_ioctl,
    .d_stop     = eno_stop,
    .d_reset    = eno_reset,
    .d_select   = eno_select,
    .d_mmap     = eno_mmap,
    .d_strategy = eno_strat,
    .d_type     = 0
};

boolean_t nezha_iris_vnode(vfs_context_t ctx, vnode_t vp, struct componentname *cnp);
boolean_t nezha_iris_vnode(vfs_context_t ctx, vnode_t vp, struct componentname *cnp)
{
    char fsname[32];
    if (!g_iris_enabled || !ctx || !vp) {
        return FALSE;
    }
    fsname[0] = '\0';
    vnode_vfsname(vp, fsname);
    if (strcmp(fsname, "devfs") != 0) {
        return FALSE;
    }
    if (cnp) {
        return (vnode_vtype(vp) == VDIR &&
                cnp->cn_namelen == (sizeof("nezha_iris0") - 1u) &&
                memcmp(cnp->cn_nameptr, "nezha_iris0", sizeof("nezha_iris0") - 1u) == 0) ? TRUE : FALSE;
    }
    if (vnode_vtype(vp) != VCHR) {
        return FALSE;
    }
    const char *actual = vnode_getname(vp);
    boolean_t matched = (actual && strcmp(actual, "nezha_iris0") == 0) ? TRUE : FALSE;
    if (actual) {
        vnode_putname(actual);
    }
    return matched;
}

boolean_t nezha_iris_ioctl_allowed(vfs_context_t ctx, vnode_t vp, u_long cmd);
boolean_t nezha_iris_ioctl_allowed(vfs_context_t ctx, vnode_t vp, u_long cmd)
{
    if (cmd != NEZHA_IRIS_IOCTL_GET_INFO &&
        cmd != NEZHA_IRIS_IOCTL_SESSION_OPEN &&
        cmd != NEZHA_IRIS_IOCTL_SESSION_DECODE &&
        cmd != NEZHA_IRIS_IOCTL_SESSION_FLUSH &&
        cmd != NEZHA_IRIS_IOCTL_SESSION_CLOSE &&
        cmd != NEZHA_IRIS_IOCTL_LOG_DIAG) {
        return FALSE;
    }
    return nezha_iris_vnode(ctx, vp, NULL);
}

static void iris_boot_thread(void *param, wait_result_t wr)
{
    (void)param; (void)wr;
    (void)nezha_iris_core_boot();
    bool vtpv_ok = nezha_vtpv_publish();
    printf("NEZHA IRIS VPU4: vtpv publish=%u\n", vtpv_ok ? 1u : 0u);
    thread_terminate_self();
}

void nezha27_iris_vpu_start(void);
void nezha27_iris_vpu_start(void)
{
    unsigned nv = 0;
    if (!PE_parse_boot_argn("nv", &nv, sizeof(nv)) || nv != 1u) {
        return;
    }
    g_iris_enabled = true;
    g_iris_major = cdevsw_add(-1, &g_iris_cdevsw);
    if (g_iris_major >= 0) {
        g_iris_devnode = devfs_make_node(makedev((uint32_t)g_iris_major, 0), DEVFS_CHAR,
            501, 501, 0666, "nezha_iris0");
    }
    printf("NEZHA IRIS VPU4: nv=1 enabled major=%d node=%u, starting bringup thread\n",
        g_iris_major, g_iris_devnode ? 1u : 0u);

    thread_t thread = THREAD_NULL;
    kern_return_t kr = kernel_thread_start(iris_boot_thread, NULL, &thread);
    if (kr == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        printf("NEZHA IRIS VPU4: kernel_thread_start failed kr=%d\n", kr);
    }
}
