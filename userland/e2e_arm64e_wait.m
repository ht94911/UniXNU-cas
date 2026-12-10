#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <sys/stat.h>
#include <dlfcn.h>
#include <ptrauth.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>

typedef struct { uint32_t IDLength; uint8_t ID[20]; } FairPlayHWInfo;

static uintptr_t find_base(const char *substr) {
    uint32_t cnt = _dyld_image_count();
    for (uint32_t i = 0; i < cnt; i++) {
        const char *nm = _dyld_get_image_name(i);
        if (nm && strstr(nm, substr)) return (uintptr_t)_dyld_get_image_header(i);
    }
    return 0;
}

static void sha8_hex(const void *buf, size_t len, char out[9]) {
    uint8_t d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(buf, (CC_LONG)len, d);
    snprintf(out, 9, "%02x%02x%02x%02x", d[0], d[1], d[2], d[3]);
}

static void write_bin(const char *path, const void *buf, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) { write(fd, buf, len); close(fd); }
}

static void on_alarm(int s) { (void)s; printf("[ALARM] timeout\n"); _exit(0); }

static void *worker_thread(void *arg) {
    (void)arg;
    @autoreleasepool {
        const char *dsid_s = getenv("FP_DSID");
        const char *mh = getenv("FP_MAC_HEX");
        if (!dsid_s || !mh || strlen(mh) != 12) {
            fprintf(stderr, "Usage error: FP_DSID and 12-hex FP_MAC_HEX env vars are required\n");
            _exit(2);
        }
        uint64_t dsid = strtoull(dsid_s, NULL, 10);

        typedef int (*ready_fn_t)(void);
        ready_fn_t is_ready = (ready_fn_t)dlsym(RTLD_DEFAULT, "inproc_fpsd_ready");
        for (int i = 0; i < 40 && !(is_ready && is_ready()); i++) usleep(100000);
        usleep(400000);

        void *h_sdstub = dlopen("/var/containers/Bundle/Application/f.app/libmacstub_sd.dylib", RTLD_NOW | RTLD_GLOBAL);
        if (!h_sdstub) printf("[WAIT] sdstub err: %s\n", dlerror());
        void *h_sd = dlopen("/var/containers/Bundle/Application/f.app/storedownloadd_ios.bundle", RTLD_NOW | RTLD_LOCAL);
        if (!h_sd) printf("[WAIT] sd err: %s\n", dlerror());
        void *h_ampstub = dlopen("/var/containers/Bundle/Application/f.app/libmacstub_amp.dylib", RTLD_NOW | RTLD_GLOBAL);
        if (!h_ampstub) printf("[WAIT] ampstub err: %s\n", dlerror());
        void *h_amp = dlopen("/var/containers/Bundle/Application/f.app/AMPLibraryAgent_ios.bundle", RTLD_NOW | RTLD_LOCAL);
        if (!h_amp) printf("[WAIT] amp err: %s\n", dlerror());
        fflush(stdout);
        if (!h_sd || !h_amp) _exit(11);

        uintptr_t sd_base = find_base("storedownloadd_ios.bundle");
        uintptr_t amp_base = find_base("AMPLibraryAgent_ios.bundle");

        typedef int (*loader_t)(const char *);
        typedef int (*ctx_t)(uint32_t, const FairPlayHWInfo *, const char *, uint32_t *);
        typedef int (*kbsync_t)(uint32_t, uint64_t, uint32_t, uint32_t, uint8_t **, uint32_t *);
        typedef int (*impkb_t)(uint32_t, const void *, uint32_t);
        typedef int (*impdiv_t)(uint32_t, const void *, uint32_t);
        typedef void (*fpfree_t)(void *);

        loader_t sd_load   = (loader_t)ptrauth_sign_unauthenticated((void *)(sd_base + 0x4f0f8), ptrauth_key_asia, 0);
        loader_t amp_load  = (loader_t)ptrauth_sign_unauthenticated((void *)(amp_base + 0x2ef24), ptrauth_key_asia, 0);
        ctx_t    sd_ctx    = (ctx_t)ptrauth_sign_unauthenticated((void *)(sd_base + 0x4f270), ptrauth_key_asia, 0);
        kbsync_t sd_kbsync = (kbsync_t)ptrauth_sign_unauthenticated((void *)(sd_base + 0x805b0), ptrauth_key_asia, 0);
        fpfree_t sd_free   = (fpfree_t)ptrauth_sign_unauthenticated((void *)(sd_base + 0x4f444), ptrauth_key_asia, 0);
        impkb_t  amp_impkb = (impkb_t)ptrauth_sign_unauthenticated((void *)(amp_base + 0xbcfc0), ptrauth_key_asia, 0);
        impdiv_t amp_impdv = (impdiv_t)ptrauth_sign_unauthenticated((void *)(amp_base + 0xd11d0), ptrauth_key_asia, 0);

        int r_sl = sd_load("/var/containers/Bundle/Application/f.app/CoreFP.framework/CoreFP");
        int r_al = amp_load("/var/containers/Bundle/Application/f.app/CoreFP.framework/CoreFP");
        printf("[WAIT] sd_load=%d amp_load=%d\n", r_sl, r_al); fflush(stdout);
        if (r_sl != 0 || r_al != 0) {
            const char *error = dlerror();
            printf("[WAIT] component_load_detail=%s\n", error ? error : "unavailable");
            fflush(stdout);
            _exit(11);
        }

        FairPlayHWInfo hw;
        memset(&hw, 0, sizeof(hw));
        hw.IDLength = 6;
        for (int i = 0; i < 6; i++) { unsigned int v = 0; sscanf(mh + i * 2, "%2x", &v); hw.ID[i] = (uint8_t)v; }

        const char *sc_dir = getenv("FP_SC_DIR") ? getenv("FP_SC_DIR") : "/var/containers/Bundle/Application/f.app/arm64e_enroll/SC Info";
        uint32_t gctx = 0;
        int rc_ctx = sd_ctx(0, &hw, sc_dir, &gctx);
        printf("[WAIT] FPContextCreate rc=%d gctx=0x%x\n", rc_ctx, gctx);
        if (rc_ctx != 0 || !gctx) _exit(12);

        uint8_t *kb2 = NULL; uint32_t kb2_len = 0;
        int rc2 = sd_kbsync(gctx, dsid, 0, 2, &kb2, &kb2_len);
        printf("[WAIT] kbsync(tx=2) rc=%d len=%u\n", rc2, kb2_len);
        if (rc2 == 0 && kb2 && kb2_len > 0) {
            write_bin("/var/containers/Bundle/Application/f.app/arm64e_enroll/kb_tx2.bin", kb2, kb2_len);
            sd_free(kb2);
        }
        printf("READY_FOR_KEYBAG\n");
        fflush(stdout);

        for (int i = 0; i < 2400; i++) {
            struct stat st;
            if (stat("/var/containers/Bundle/Application/f.app/arm64e_enroll/go.flag", &st) == 0) break;
            usleep(100000);
        }

        NSData *dv = [NSData dataWithContentsOfFile:@"/var/containers/Bundle/Application/f.app/arm64e_enroll/server_div.bin"];
        if (dv.length > 0) {
            int rc_dv = amp_impdv(gctx, dv.bytes, (uint32_t)dv.length);
            printf("[WAIT] FPImportDiversityBag rc=%d\n", rc_dv);
        }
        if (getenv("FP_DIVERSITY_ONLY") && strcmp(getenv("FP_DIVERSITY_ONLY"), "1") == 0) {
            printf("[WAIT] DIVERSITY_DIAGNOSTIC_COMPLETE keybag_skipped=1\n");
            fflush(stdout);
            _exit(0);
        }
        NSData *kb = [NSData dataWithContentsOfFile:@"/var/containers/Bundle/Application/f.app/arm64e_enroll/server_kb.bin"];
        if (kb.length > 0) {
            int rc_ik = amp_impkb(gctx, kb.bytes, (uint32_t)kb.length);
            printf("[WAIT] FPImportKeybag rc=%d\n", rc_ik);
            NSString *sidbPath = [NSString stringWithFormat:@"%s/SC Info.sidb", sc_dir];
            NSData *sd = [NSData dataWithContentsOfFile:sidbPath];
            if (sd.length > 0) {
                char s8[9]; sha8_hex(sd.bytes, sd.length, s8);
                printf("[WAIT] WRITTEN SC Info.sidb: %lu B sha8=%s\n", (unsigned long)sd.length, s8);
            }
        }
    }
    _exit(0);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    signal(SIGALRM, on_alarm);
    alarm(300);

    dlopen("/var/containers/Bundle/Application/f.app/libfpdstub.dylib", RTLD_NOW | RTLD_GLOBAL);
    void *h_fpd = dlopen("/var/containers/Bundle/Application/f.app/fairplayd_ios_bypass.bundle", RTLD_NOW | RTLD_LOCAL);
    if (!h_fpd) { printf("dlopen fpd err: %s\n", dlerror()); return 1; }
    uintptr_t fpd_base = find_base("fairplayd_ios_bypass.bundle");
    printf("[WAIT] fpd_base=0x%lx entering fpd_main\n", (unsigned long)fpd_base);

    pthread_t wtid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
    pthread_create(&wtid, &attr, worker_thread, NULL);

    typedef int (*main_fn_t)(int, char **, char **, char **);
    main_fn_t fpd_main = (main_fn_t)ptrauth_sign_unauthenticated((void *)(fpd_base + 0xde18dc), ptrauth_key_asia, 0);
    char *argv[] = {"fairplayd", NULL};
    char *envp[] = {NULL};
    fpd_main(1, argv, envp, envp);
    sleep(5);
    return 0;
}
