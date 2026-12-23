/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <ptrauth.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <os/log.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* Original24A446 LSDatabaseBuilder is called inside
 * LSDBExecutionContext.beginServerDBBootstrap:, with the real server's
 * mutable database and per-thread context. LSApplicationWorkspace's
 * registerApplication: calls LSRegisterURL directly in this context.
 * Camera074's client-side modifydb service was absent. Camera075's class
 * LSDefaults accessor is forbidden;076 uses the original C singleton getter. Register only
 * the existing Camera here; keep the original database seed and jobs.
 * Camera077 supplies the original LSInstallInfo used by the native
 * post-install registrar. The BOOL workspace wrapper supplied nil and
 * discarded NSError. */
@interface NSObject (NezhaCameraLSOriginal)
+ (id)defaultWorkspace;
+ (id)applicationProxyForIdentifier:(NSString *)identifier;
- (BOOL)isServer;
- (BOOL)hasServer;
- (BOOL)isInSyncBubble;
- (BOOL)isLightweightSystemServer;
- (BOOL)isInstalled;
- (BOOL)isPlaceholder;
- (NSString *)applicationIdentifier;
- (NSURL *)bundleURL;
- (BOOL)registerApplication:(NSURL *)url;
- (id)initWithLegacyDictionaries:(NSArray *)dictionaries personasWithAttributes:(id)personas;
- (BOOL)hasInfoForBundleIdentifier:(NSString *)identifier;
- (NSString *)serviceName;
- (int)processIdentifier;
- (id)XPCConnection;
+ (unsigned short)connectionType;
- (BOOL)getFileSystemRepresentation:(char *)buffer error:(NSError *__autoreleasing *)error;
- (NSString *)canonicalPathWithError:(NSError *__autoreleasing *)error;
- (BOOL)getVolumeIdentifier:(uint64_t *)outVolumeIdentifier error:(NSError *__autoreleasing *)error;
- (NSURL *)URL;
@end

static IMP original_seed,original_completion,original_listener_init,original_listener_accept,original_listener_resume;
static IMP original_read_queries,original_read_store,original_rebuilt,original_fsnode_isEqual;
static IMP original_fsnode_initWithPath,original_fsnode_initWithFSR,original_fsnode_getVolumeIdentifier;
static intptr_t ls_slide;
static bool ls_present, installed,listener_observer_installed,listener_accept_installed,listener_resume_installed;
static bool read_observers_installed,fsnode_guard_installed,fsnode_coretypes_guard_installed,fsnode_union_volid_guard_installed;
static unsigned registration_attempted,completion_registration_attempted;
static id (*original_defaults)(void);
static bool (*original_register_url)(void *,NSURL *,uint32_t,id,NSError *__autoreleasing *);
static const uint8_t ls_uuid[16] = {
    0x51,0xe9,0xd1,0x4e,0x5d,0xb6,0x37,0x4f,
    0x99,0x08,0xc9,0x53,0x86,0xd5,0x4c,0x0d
};
typedef id (*LSListenerInit)(id __attribute__((ns_consumed)),SEL,id)
    __attribute__((ns_returns_retained));

static BOOL camera_installed(id proxy)
{
    return [proxy respondsToSelector:@selector(applicationIdentifier)] &&
        [[proxy applicationIdentifier] isEqualToString:@"com.apple.camera"] &&
        [proxy respondsToSelector:@selector(isInstalled)] && [proxy isInstalled] &&
        [proxy respondsToSelector:@selector(isPlaceholder)] && ![proxy isPlaceholder];
}

static BOOL register_camera(id configuration, Class install_info, Class proxies, NSURL *url,unsigned *attempted)
{
    if (__atomic_exchange_n(attempted,1u,__ATOMIC_RELAXED)) return NO;
    id before=[proxies applicationProxyForIdentifier:@"com.apple.camera"];
    const BOOL server=[configuration respondsToSelector:@selector(isServer)] && [configuration isServer];
    fprintf(stderr,"nezha-camera-ls: native bootstrap uid=%u server=%u installed_before=%u\n",
        (unsigned)geteuid(),(unsigned)server,(unsigned)camera_installed(before));
    if (!server || camera_installed(before)) return NO;
    NSError *error=nil;
    NSData *data=[NSData dataWithContentsOfURL:[url URLByAppendingPathComponent:@"Info.plist"]
        options:0 error:&error];
    NSDictionary *info=data ? [NSPropertyListSerialization propertyListWithData:data
        options:NSPropertyListImmutable format:NULL error:&error]:nil;
    if (![info isKindOfClass:[NSDictionary class]] ||
        ![info[@"CFBundleIdentifier"] isEqualToString:@"com.apple.camera"] ||
        ![info[@"CFBundleExecutable"] isEqualToString:@"Camera"] ||
        access([url URLByAppendingPathComponent:@"Camera"].fileSystemRepresentation,R_OK)) {
        fprintf(stderr,"nezha-camera-ls: original bundle unavailable error=%ld\n",(long)error.code);
        return NO;
    }
    NSDictionary *record=@{@"ApplicationType":@"System",@"BundleNameIsLocalized":@1,
        @"CFBundleIdentifier":@"com.apple.camera",@"CompatibilityState":@0,
        @"IsDeletable":@0,@"Path":url.path};
    id installation=[[install_info alloc] initWithLegacyDictionaries:@[record] personasWithAttributes:nil];
    if (![installation respondsToSelector:@selector(hasInfoForBundleIdentifier:)] ||
        ![installation hasInfoForBundleIdentifier:@"com.apple.camera"] || !original_register_url) {
        fputs("nezha-camera-ls: original Camera install info unavailable\n",stderr);
        return NO;
    }
    error=nil;
    /* LSMIResultRegistrantTrueDatabaseContext uses 0x02000001 with the
     * native install info for this same FindOrRegisterBundleNode path.
     * The URL registrar resolves the real mutable server database in the
     * original bootstrap context. */
    const bool accepted=original_register_url(NULL,url,0x02000001u,installation,&error);
    id after=[proxies applicationProxyForIdentifier:@"com.apple.camera"];
    NSURL *registered=[after respondsToSelector:@selector(bundleURL)] ? [after bundleURL]:nil;
    fprintf(stderr,"nezha-camera-ls: original Camera registration=%u installed_after=%u path=%s error=%ld domain=%s\n",
        (unsigned)accepted,(unsigned)camera_installed(after),registered.path.UTF8String ?: "<absent>",
        (long)error.code,error.domain.UTF8String ?: "<none>");
    if (error) {
        fprintf(stderr,"nezha-camera-ls: registration-detail=%s\n",error.description.UTF8String ?: "<absent>");
        NSError *underlying=error.userInfo[NSUnderlyingErrorKey];
        if ([underlying isKindOfClass:[NSError class]])
            fprintf(stderr,"nezha-camera-ls: registration-underlying=%s\n",
                underlying.description.UTF8String ?: "<absent>");
    }
    return accepted;
}

static void report_server_state(const char *stage)
{
    id configuration=original_defaults ? original_defaults():nil;
    fprintf(stderr,"nezha-camera-ls: %s uid=%u server=%u hasServer=%u syncBubble=%u lightweight=%u\n",
        stage,(unsigned)geteuid(),(unsigned)[configuration isServer],
        (unsigned)[configuration hasServer],(unsigned)[configuration isInSyncBubble],
        (unsigned)[configuration isLightweightSystemServer]);
}

/* Actual080 has real incoming LS clients and a locally installed Camera.
 * Record the original read replies and rebuilt publication; do not send a
 * second notification, synthesize a record, or change database selection. */
static int read_client_pid(id client)
{
    id connection=[client respondsToSelector:@selector(XPCConnection)] ? [client XPCConnection]:nil;
    return [connection respondsToSelector:@selector(processIdentifier)] ? [connection processIdentifier]:0;
}

static void read_queries(id self,SEL selector,id queries,BOOL legacy,id completion)
{
    static unsigned reported,board_reported;
    const int pid=read_client_pid(self);
    const bool report=__atomic_fetch_add(pid==30 ? &board_reported:&reported,1u,__ATOMIC_RELAXED)<12;
    if (report) fprintf(stderr,"nezha-camera-ls: original read query entered pid=%d queries=%lu legacy=%u completion=%u\n",
        pid,(unsigned long)[queries count],(unsigned)legacy,(unsigned)(completion!=nil));
    /* The original resolveQueries reply passes its dictionary and NSError
     * in x1/x2. The copied native callback remains owned by the wrapper. */
    id reply=report && completion ? (id)^(id results,NSError *error) {
        fprintf(stderr,"nezha-camera-ls: original read query reply pid=%d results=%u count=%lu error=%ld domain=%s\n",
            pid,(unsigned)(results!=nil),(unsigned long)[results count],(long)error.code,
            error.domain.UTF8String ?: "<none>");
        ((void (^)(id,NSError *))completion)(results,error);
    }:completion;
    ((void (*)(id,SEL,id,BOOL,id))original_read_queries)(self,selector,queries,legacy,reply);
}

static void read_store(id self,SEL selector,id completion)
{
    static unsigned reported,board_reported;
    const int pid=read_client_pid(self);
    const bool report=__atomic_fetch_add(pid==30 ? &board_reported:&reported,1u,__ATOMIC_RELAXED)<12;
    if (report) fprintf(stderr,"nezha-camera-ls: original read store entered pid=%d completion=%u\n",
        pid,(unsigned)(completion!=nil));
    /* Native callback forwards store, catalogue, blocking endpoint, manual
     * rebuild BOOL and NSError. Preserve all five values and nil callback. */
    id reply=report && completion ? (id)^(id store,id catalogue,id endpoint,BOOL manual,NSError *error) {
        fprintf(stderr,"nezha-camera-ls: original read store reply pid=%d store=%u catalogue=%u endpoint=%u manual=%u error=%ld domain=%s\n",
            pid,(unsigned)(store!=nil),(unsigned)(catalogue!=nil),(unsigned)(endpoint!=nil),
            (unsigned)manual,(long)error.code,error.domain.UTF8String ?: "<none>");
        ((void (^)(id,id,id,BOOL,NSError *))completion)(store,catalogue,endpoint,manual,error);
    }:completion;
    ((void (*)(id,SEL,id))original_read_store)(self,selector,reply);
}

static void database_rebuilt(id self,SEL selector)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<4;
    if (report) fputs("nezha-camera-ls: original database rebuilt notification entered\n",stderr);
    ((void (*)(id,SEL))original_rebuilt)(self,selector);
    if (report) fputs("nezha-camera-ls: original database rebuilt notification request returned\n",stderr);
}

static void install_read_observers(void)
{
    if (!ls_present || read_observers_installed) return;
    Class reader=objc_getClass("_LSDReadClient"),progress=objc_getClass("_LSInstallProgressService");
    struct {Class type;const char *selector,*encoding;uintptr_t address;IMP replacement;IMP *original;} rows[]={
        {reader,"resolveQueries:legacySPI:completionHandler:","v36@0:8@16B24@?28",0x186ef40e0ULL,(IMP)read_queries,&original_read_queries},
        {reader,"getServerStoreNonBlockingWithCompletionHandler:","v24@0:8@?16",0x186df65b0ULL,(IMP)read_store,&original_read_store},
        {progress,"sendDatabaseRebuiltNotification","v16@0:8",0x186f74180ULL,(IMP)database_rebuilt,&original_rebuilt},
    };
    Method methods[3];
    for (unsigned i=0;i<3;++i) {
        methods[i]=rows[i].type ? class_getInstanceMethod(rows[i].type,sel_registerName(rows[i].selector)):NULL;
        IMP current=methods[i] ? method_getImplementation(methods[i]):NULL;
        const char *encoding=methods[i] ? method_getTypeEncoding(methods[i]):NULL;
        if (!current || !encoding || strcmp(encoding,rows[i].encoding) ||
            (uintptr_t)ptrauth_strip(current,ptrauth_key_function_pointer)!=(uintptr_t)(rows[i].address+ls_slide)) return;
    }
    for (unsigned i=0;i<3;++i) {
        *rows[i].original=method_getImplementation(methods[i]);
        method_setImplementation(methods[i],rows[i].replacement);
    }
    read_observers_installed=true;
    fputs("nezha-camera-ls: original read/rebuilt observers installed\n",stderr);
}

/* 24A446 CoreServices.framework (UUID 51e9d14e-5db6-374f-9908-c95386d54c0d):
 * Inside "Cleaning ephemeral mobile containers" (0x186f488a0), enumeration
 * block 0x186f48a98 checks each persisted Container FSNode against 4 hardcoded
 * APFS volumes via -[FSNode isEqual:] starting at 0x186f48b2c (return address
 * 0x186f48b30). On UniXNU iOS 27, /System/Library/CoreServices and
 * /Applications are persistent system bindfs overlays whose distinct f_fsid
 * fails all 4 APFS volume comparisons, causing _LSContainerRemove to wipe
 * SpringBoard.app and all staged apps whenever .csstore persists across boots.
 *
 * Preserve ONLY real bindfs containers at that exact call site while leaving
 * every other -[FSNode isEqual:] caller and non-bindfs ephemeral container
 * cleanup untouched. */
static const uintptr_t kLSContainerCleanupIsEqualReturnOffset = 0x186f48b30ULL;

static bool nezha_is_preserved_bindfs_path(const char *path,
                                           int (*statfs_fn)(const char *, struct statfs *),
                                           int *out_errno,
                                           char *out_fstype,
                                           size_t out_fstype_size)
{
    if (out_errno) *out_errno = 0;
    if (out_fstype && out_fstype_size) out_fstype[0] = '\0';
    if (!path || path[0] != '/') return false;
    struct statfs sfs;
    memset(&sfs, 0, sizeof(sfs));
    if (statfs_fn && statfs_fn(path, &sfs) == 0) {
        if (out_fstype && out_fstype_size) {
            strlcpy(out_fstype, sfs.f_fstypename, out_fstype_size);
        }
        return strcmp(sfs.f_fstypename, "bindfs") == 0;
    }
    const int err = errno;
    if (out_errno) *out_errno = err;
    /* Sandbox-only fallback if statfs is explicitly denied on system overlays. */
    if (err == EPERM || err == EACCES) {
        return strcmp(path, "/System/Library/CoreServices") == 0 ||
               strcmp(path, "/Applications") == 0;
    }
    return false;
}

static BOOL nezha_fsnode_isEqual(id self, SEL selector, id other)
{
    if (ls_present) {
        const uintptr_t lr = (uintptr_t)ptrauth_strip(
            __builtin_return_address(0), ptrauth_key_return_address);
        const uintptr_t expected = (uintptr_t)(kLSContainerCleanupIsEqualReturnOffset + (uintptr_t)ls_slide);
        if (lr == expected) {
            char pathbuf[PATH_MAX];
            memset(pathbuf, 0, sizeof(pathbuf));
            bool got_path = false;
            if ([self respondsToSelector:@selector(getFileSystemRepresentation:error:)] &&
                [self getFileSystemRepresentation:pathbuf error:nil] && pathbuf[0] == '/') {
                got_path = true;
            } else if ([self respondsToSelector:@selector(URL)]) {
                NSURL *url = [self URL];
                const char *fsr = url ? url.fileSystemRepresentation : NULL;
                if (fsr && fsr[0] == '/') {
                    strlcpy(pathbuf, fsr, sizeof(pathbuf));
                    got_path = true;
                }
            }
            if (got_path) {
                int st_err = 0;
                char fstype[32];
                const bool preserve = nezha_is_preserved_bindfs_path(
                    pathbuf, statfs, &st_err, fstype, sizeof(fstype));
                os_log(OS_LOG_DEFAULT,
                       "nezha-camera-ls: container-check path=%{public}s fstype=%{public}s err=%d preserve=%u",
                       pathbuf, fstype[0] ? fstype : "<none>", st_err, (unsigned)preserve);
                fprintf(stderr,
                        "nezha-camera-ls: container-check path=%s fstype=%s err=%d preserve=%u\n",
                        pathbuf, fstype[0] ? fstype : "<none>", st_err, (unsigned)preserve);
                if (preserve) return YES;
            }
        }
    }
    return ((BOOL (*)(id, SEL, id))original_fsnode_isEqual)(self, selector, other);
}

static void install_fsnode_bindfs_guard(void)
{
    if (!ls_present || fsnode_guard_installed) return;
    Class fsnode = objc_getClass("FSNode");
    if (!fsnode) return;
    Method method = class_getInstanceMethod(fsnode, @selector(isEqual:));
    if (!method) return;
    IMP current = method_getImplementation(method);
    IMP base_imp = class_getMethodImplementation([NSObject class], @selector(isEqual:));
    const char *encoding = method_getTypeEncoding(method);
    if (!current || current == base_imp || !encoding ||
        (encoding[0] != 'B' && encoding[0] != 'c')) return;
    unsigned int mcount = 0;
    Method *mlist = class_copyMethodList(fsnode, &mcount);
    bool owned = false;
    for (unsigned int i = 0; i < mcount; ++i) {
        if (mlist[i] == method) { owned = true; break; }
    }
    free(mlist);
    if (!owned) return;
    original_fsnode_isEqual = current;
    method_setImplementation(method, (IMP)nezha_fsnode_isEqual);
    fsnode_guard_installed = true;
    os_log(OS_LOG_DEFAULT, "nezha-camera-ls: FSNode bindfs container guard installed (slide=%p)",
           (void *)(uintptr_t)ls_slide);
    fputs("nezha-camera-ls: FSNode bindfs container guard installed\n", stderr);
}
/* 24A446 CoreServices.framework (UUID 51e9d14e-5db6-374f-9908-c95386d54c0d):
 * Inside _LSDatabaseClean (0x186eba88c), after updating existing containers in
 * enumeration block 0x186ebe92c (-[FSNode initWithPath:flags:error:] return
 * address 0x186ebe998), LaunchServices calls -[FSNode
 * initWithFileSystemRepresentation:"/System/Library/CoreServices/MobileCoreTypes.bundle"
 * flags:0 error:0] at 0x186eba9c4 (return address 0x186eba9c8), followed by
 * `cbz x0, #0x186ebaa28` and _LSRegisterBundleNode at 0x186eba9f4.
 *
 * Across reboots on UniXNU iOS 27, _LSRegisterBundleNode deletes Boot 1's
 * MobileCoreTypes.bundle (2,037 UTType units, including all 26 Settings
 * com.apple.graphic-icon.* units) and re-allocates them at +2,359 higher unit
 * IDs, causing iconservicesagent collectGarbage to delete all 26 Settings
 * .isdata cache files on every boot while leaving stale store.index nodes
 * (107x "Store Unit not found on match 1" in Preferences).
 *
 * Guard ONLY that exact call site (0x186eba9c8 + ls_slide), and ONLY when ALL
 * four safety gates pass:
 *   1. Exact return address & exact MobileCoreTypes.bundle path;
 *   2. _LSDatabaseClean's container loop (0x186ebe998) just refreshed "/" on
 *      this thread (proves a persisted non-empty DB was loaded; false on Boot 1
 *      fresh DB or runtime rebuild);
 *   3. Persisted .csstore on disk (>= 1 MiB, magic 0x6c736462) matches the
 *      running OS build (kern.osversion);
 *   4. That persisted .csstore already contains both the MobileCoreTypes.bundle
 *      alias and com.apple.graphic-icon.wifi UTType.
 * Returning nil at 0x186eba9c8 branches cleanly to 0x186ebaa28 (identical target
 * and register state as _LSRegisterBundleNode returning 0 no-op). */
static const uintptr_t kLSCleanContainerInitWithPathReturnOffset = 0x186ebe998ULL;
static const uintptr_t kLSCleanCoreTypesInitWithFSRReturnOffset = 0x186eba9c8ULL;
static const uintptr_t kFSNodeInitWithPathIMPOffset = 0x186e4a4b0ULL;
static const uintptr_t kFSNodeInitWithFSRIMPOffset = 0x186df2370ULL;
static const char kMobileCoreTypesPath[] = "/System/Library/CoreServices/MobileCoreTypes.bundle";
static const char kMobileCoreTypesAlias[] = "/System/Library/CoreServices/MobileCoreTypes.bundle/";
static const char kMobileCoreTypesGraphicUTType[] = "com.apple.graphic-icon.wifi";

static _Thread_local bool tls_clean_saw_root_container;
static _Thread_local unsigned tls_clean_container_count;

typedef id __attribute__((ns_returns_retained)) (*NezhaInitPathIMP)(
    id __attribute__((ns_consumed)), SEL, NSString *, uint32_t, NSError *__autoreleasing *);
typedef id __attribute__((ns_returns_retained)) (*NezhaInitFSRIMP)(
    id __attribute__((ns_consumed)), SEL, const char *, uint32_t, NSError *__autoreleasing *);

static bool nezha_read_os_build(char *out, size_t out_size)
{
    if (!out || out_size < 4) return false;
    out[0] = '\0';
    size_t len = out_size;
    if (sysctlbyname("kern.osversion", out, &len, NULL, 0) == 0 && len > 1 && out[0] != '\0') {
        out[out_size - 1] = '\0';
        return true;
    }
    NSDictionary *sv = [NSDictionary dictionaryWithContentsOfFile:
        @"/System/Library/CoreServices/SystemVersion.plist"];
    NSString *b = [sv isKindOfClass:[NSDictionary class]] ? sv[@"ProductBuildVersion"] : nil;
    if ([b isKindOfClass:[NSString class]] && b.length > 0 && b.UTF8String) {
        strlcpy(out, b.UTF8String, out_size);
        return out[0] != '\0';
    }
    return false;
}

enum {
    kNezhaCSReasonOK = 0u,
    kNezhaCSReasonNoFile = 1u,
    kNezhaCSReasonBadSize = 2u,
    kNezhaCSReasonBadMagic = 3u,
    kNezhaCSReasonNoBuild = 4u,
    kNezhaCSReasonNoAliasOrUTType = 5u,
};

static bool nezha_csstore_name_matches(const char *name)
{
    if (!name) return false;
    const size_t nlen = strlen(name);
    if (nlen < 34) return false;
    if (strncmp(name, "com.apple.LaunchServices-", 25) != 0) return false;
    return strcmp(name + nlen - 8, ".csstore") == 0;
}

static bool nezha_csstore_file_has_coretypes_detail(const char *path,
                                                    const char *os_build,
                                                    uint64_t *out_size,
                                                    unsigned *out_reason)
{
    if (out_size) *out_size = 0;
    if (out_reason) *out_reason = kNezhaCSReasonNoFile;
    if (!path || path[0] != '/' || !os_build || os_build[0] == '\0') return false;
    const size_t build_len = strlen(os_build);
    if (build_len == 0 || build_len > 31) return false;

    const int fd = open(path, O_RDONLY);
    if (fd < 0) return false;

    bool ok = false;
    unsigned reason = kNezhaCSReasonBadSize;
    uint8_t *buf = NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) goto done;
    if (out_size) *out_size = (uint64_t)st.st_size;
    if (st.st_size < (off_t)(1024 * 1024) || st.st_size > (off_t)(256 * 1024 * 1024)) goto done;

    const size_t chunk = 65536;
    const size_t overlap = 128;
    buf = (uint8_t *)malloc(chunk + overlap);
    if (!buf) {
        reason = kNezhaCSReasonNoFile;
        goto done;
    }

    const ssize_t hdr_n = pread(fd, buf, chunk, 0);
    if (hdr_n < 0x100) {
        reason = kNezhaCSReasonBadMagic;
        goto done;
    }
    uint32_t magic = 0;
    memcpy(&magic, buf, sizeof(magic));
    if (magic != 0x6c736462U) {
        reason = kNezhaCSReasonBadMagic;
        goto done;
    }

    char build_z[32];
    memcpy(build_z, os_build, build_len);
    build_z[build_len] = '\0';
    if (!memmem(buf, (size_t)hdr_n, build_z, build_len + 1)) {
        reason = kNezhaCSReasonNoBuild;
        goto done;
    }

    const size_t alias_len = sizeof(kMobileCoreTypesAlias) - 1;
    const size_t uttype_len = sizeof(kMobileCoreTypesGraphicUTType) - 1;
    bool found_alias = (memmem(buf, (size_t)hdr_n, kMobileCoreTypesAlias, alias_len) != NULL);
    bool found_uttype = (memmem(buf, (size_t)hdr_n, kMobileCoreTypesGraphicUTType, uttype_len) != NULL);
    size_t carry = 0;
    off_t off = hdr_n;
    if ((size_t)hdr_n >= overlap) {
        memmove(buf, buf + ((size_t)hdr_n - overlap), overlap);
        carry = overlap;
    } else {
        carry = (size_t)hdr_n;
    }

    while (off < st.st_size && !(found_alias && found_uttype)) {
        const ssize_t n = pread(fd, buf + carry, chunk, off);
        if (n <= 0) break;
        const size_t total = carry + (size_t)n;
        if (!found_alias && memmem(buf, total, kMobileCoreTypesAlias, alias_len) != NULL) {
            found_alias = true;
        }
        if (!found_uttype && memmem(buf, total, kMobileCoreTypesGraphicUTType, uttype_len) != NULL) {
            found_uttype = true;
        }
        off += n;
        if (total >= overlap) {
            memmove(buf, buf + (total - overlap), overlap);
            carry = overlap;
        } else {
            carry = total;
        }
    }
    ok = (found_alias && found_uttype);
    reason = ok ? kNezhaCSReasonOK : kNezhaCSReasonNoAliasOrUTType;

done:
    if (out_reason) *out_reason = reason;
    free(buf);
    close(fd);
    return ok;
}

__attribute__((unused)) static bool nezha_csstore_file_has_coretypes(const char *path,
                                             const char *os_build,
                                             uint64_t *out_size)
{
    return nezha_csstore_file_has_coretypes_detail(path, os_build, out_size, NULL);
}

static void nezha_record_best_csstore_attempt(uint64_t cand_sz, unsigned cand_reason,
                                              uint64_t *best_sz, unsigned *best_reason)
{
    if (!best_sz || !best_reason) return;
    if (cand_sz > *best_sz || (*best_sz == 0 && cand_reason != kNezhaCSReasonNoFile)) {
        *best_sz = cand_sz;
        *best_reason = cand_reason;
    }
}

static bool nezha_find_valid_csstore_in_caches_dir(const char *caches_dir,
                                                   const char *os_build,
                                                   uint64_t *best_size,
                                                   unsigned *best_reason)
{
    if (!caches_dir || caches_dir[0] != '/') return false;
    DIR *dir = opendir(caches_dir);
    if (!dir) return false;
    bool found = false;
    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL) {
        if (!nezha_csstore_name_matches(ent->d_name)) continue;
        char full[PATH_MAX];
        const int written = snprintf(full, sizeof(full), "%s/%s", caches_dir, ent->d_name);
        if (written <= 0 || (size_t)written >= sizeof(full)) continue;
        uint64_t cand_sz = 0;
        unsigned cand_reason = kNezhaCSReasonNoFile;
        if (nezha_csstore_file_has_coretypes_detail(full, os_build, &cand_sz, &cand_reason)) {
            if (best_size) *best_size = cand_sz;
            if (best_reason) *best_reason = kNezhaCSReasonOK;
            found = true;
            break;
        }
        nezha_record_best_csstore_attempt(cand_sz, cand_reason, best_size, best_reason);
    }
    closedir(dir);
    return found;
}

static bool nezha_find_valid_persisted_csstore_detail(const char *os_build,
                                                      const char *home_dir,
                                                      uint64_t *out_size,
                                                      unsigned *out_reason)
{
    uint64_t best_sz = 0;
    unsigned best_reason = kNezhaCSReasonNoFile;
    if (out_size) *out_size = 0;
    if (out_reason) *out_reason = kNezhaCSReasonNoFile;
    if (!os_build || os_build[0] == '\0') return false;

    if (home_dir && home_dir[0] == '/') {
        char caches[PATH_MAX];
        const int w = snprintf(caches, sizeof(caches), "%s/Library/Caches", home_dir);
        if (w > 0 && (size_t)w < sizeof(caches) &&
            nezha_find_valid_csstore_in_caches_dir(caches, os_build, &best_sz, &best_reason)) {
            if (out_size) *out_size = best_sz;
            if (out_reason) *out_reason = best_reason;
            return true;
        }
    }

#ifdef F_GETPATH
    for (int fd = 3; fd < 256; ++fd) {
        char fd_path[MAXPATHLEN];
        fd_path[0] = '\0';
        if (fcntl(fd, F_GETPATH, fd_path) != 0 || fd_path[0] != '/') continue;
        const char *slash = strrchr(fd_path, '/');
        if (!slash || !nezha_csstore_name_matches(slash + 1)) continue;
        uint64_t cand_sz = 0;
        unsigned cand_reason = kNezhaCSReasonNoFile;
        if (nezha_csstore_file_has_coretypes_detail(fd_path, os_build, &cand_sz, &cand_reason)) {
            if (out_size) *out_size = cand_sz;
            if (out_reason) *out_reason = kNezhaCSReasonOK;
            return true;
        }
        nezha_record_best_csstore_attempt(cand_sz, cand_reason, &best_sz, &best_reason);
    }
#endif

    static const char *const parents[] = {
        "/private/var/mobile/Containers/Data/InternalDaemon",
        "/private/var/containers/Data/InternalDaemon",
        "/private/var/containers/Data/System"
    };
    for (size_t i = 0; i < sizeof(parents) / sizeof(parents[0]); ++i) {
        DIR *pdir = opendir(parents[i]);
        if (!pdir) continue;
        struct dirent *ent = NULL;
        while ((ent = readdir(pdir)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            char caches[PATH_MAX];
            const int w = snprintf(caches, sizeof(caches), "%s/%s/Library/Caches",
                                   parents[i], ent->d_name);
            if (w <= 0 || (size_t)w >= sizeof(caches)) continue;
            if (nezha_find_valid_csstore_in_caches_dir(caches, os_build, &best_sz, &best_reason)) {
                closedir(pdir);
                if (out_size) *out_size = best_sz;
                if (out_reason) *out_reason = best_reason;
                return true;
            }
        }
        closedir(pdir);
    }
    if (out_size) *out_size = best_sz;
    if (out_reason) *out_reason = best_reason;
    return false;
}

static id __attribute__((ns_returns_retained)) nezha_fsnode_initWithPath(
    id __attribute__((ns_consumed)) self, SEL selector,
    NSString *path, uint32_t flags, NSError *__autoreleasing *error)
{
    if (ls_present) {
        const uintptr_t lr = (uintptr_t)ptrauth_strip(
            __builtin_return_address(0), ptrauth_key_return_address);
        const uintptr_t expected = (uintptr_t)(kLSCleanContainerInitWithPathReturnOffset + (uintptr_t)ls_slide);
        if (lr == expected) {
            tls_clean_container_count += 1u;
            if ([path isKindOfClass:[NSString class]] && [path isEqualToString:@"/"]) {
                tls_clean_saw_root_container = true;
            }
        }
    }
    return ((NezhaInitPathIMP)original_fsnode_initWithPath)(self, selector, path, flags, error);
}

static bool nezha_should_skip_coretypes_clean_detail(bool saw_root,
                                                     unsigned container_count,
                                                     const char *os_build,
                                                     const char *home_dir,
                                                     uint64_t *out_csstore_size,
                                                     unsigned *out_reason)
{
    if (out_csstore_size) *out_csstore_size = 0;
    if (out_reason) *out_reason = kNezhaCSReasonNoFile;
    if (!saw_root || container_count == 0u) return false;
    return nezha_find_valid_persisted_csstore_detail(os_build, home_dir, out_csstore_size, out_reason);
}

__attribute__((unused)) static bool nezha_should_skip_coretypes_clean(bool saw_root,
                                              unsigned container_count,
                                              const char *os_build,
                                              const char *home_dir,
                                              uint64_t *out_csstore_size)
{
    return nezha_should_skip_coretypes_clean_detail(saw_root, container_count, os_build, home_dir, out_csstore_size, NULL);
}

static id __attribute__((ns_returns_retained)) nezha_fsnode_initWithFSR(
    id __attribute__((ns_consumed)) self, SEL selector,
    const char *fsr, uint32_t flags, NSError *__autoreleasing *error)
{
    const uintptr_t lr = ls_present
        ? (uintptr_t)ptrauth_strip(__builtin_return_address(0), ptrauth_key_return_address)
        : 0u;
    id node = ((NezhaInitFSRIMP)original_fsnode_initWithFSR)(self, selector, fsr, flags, error);
    if (!ls_present || !fsr) return node;
    const uintptr_t expected = (uintptr_t)(kLSCleanCoreTypesInitWithFSRReturnOffset + (uintptr_t)ls_slide);
    if (lr != expected || strcmp(fsr, kMobileCoreTypesPath) != 0) return node;

    const bool saw_root = tls_clean_saw_root_container;
    const unsigned cont_cnt = tls_clean_container_count;
    tls_clean_saw_root_container = false;
    tls_clean_container_count = 0u;

    uint64_t vol_id = 0;
    BOOL vol_ok = NO;
    NSString *canon = nil;
    if (node) {
        if ([node respondsToSelector:@selector(getVolumeIdentifier:error:)]) {
            vol_ok = [node getVolumeIdentifier:&vol_id error:nil];
        }
        if ([node respondsToSelector:@selector(canonicalPathWithError:)]) {
            canon = [node canonicalPathWithError:nil];
        }
    }

    char os_build[32];
    const bool got_build = nezha_read_os_build(os_build, sizeof(os_build));
    const char *home_env = getenv("HOME");
    NSString *ns_home = (!home_env || home_env[0] != '/') ? NSHomeDirectory() : nil;
    const char *home_dir = (home_env && home_env[0] == '/')
        ? home_env : (ns_home ? ns_home.UTF8String : NULL);
    uint64_t csstore_sz = 0;
    unsigned cs_reason = kNezhaCSReasonNoFile;
    const bool skip = got_build && nezha_should_skip_coretypes_clean_detail(
        saw_root, cont_cnt, os_build, home_dir, &csstore_sz, &cs_reason);

    const char *canon_str = (canon && canon.UTF8String) ? canon.UTF8String : "<nil>";
    os_log(OS_LOG_DEFAULT,
           "nezha-camera-ls: coretypes-clean saw_root=%u containers=%u vol_ok=%u vol=0x%llx canon=%{public}s build=%{public}s csstore_sz=%llu reason=%u skip=%u",
           (unsigned)saw_root, cont_cnt, (unsigned)vol_ok, (unsigned long long)vol_id,
           canon_str, got_build ? os_build : "<none>",
           (unsigned long long)csstore_sz, cs_reason, (unsigned)skip);
    fprintf(stderr,
            "nezha-camera-ls: coretypes-clean saw_root=%u containers=%u vol_ok=%u vol=0x%llx canon=%s build=%s csstore_sz=%llu reason=%u skip=%u\n",
            (unsigned)saw_root, cont_cnt, (unsigned)vol_ok, (unsigned long long)vol_id,
            canon_str, got_build ? os_build : "<none>",
            (unsigned long long)csstore_sz, cs_reason, (unsigned)skip);

    if (skip) return nil;
    return node;
}

static void install_fsnode_coretypes_guard(void)
{
    if (!ls_present || fsnode_coretypes_guard_installed) return;
    Class fsnode = objc_getClass("FSNode");
    if (!fsnode) return;
    Method m_path = class_getInstanceMethod(fsnode, sel_registerName("initWithPath:flags:error:"));
    Method m_fsr = class_getInstanceMethod(fsnode, sel_registerName("initWithFileSystemRepresentation:flags:error:"));
    if (!m_path || !m_fsr) return;
    IMP imp_path = method_getImplementation(m_path);
    IMP imp_fsr = method_getImplementation(m_fsr);
    const char *enc_path = method_getTypeEncoding(m_path);
    const char *enc_fsr = method_getTypeEncoding(m_fsr);
    if (!imp_path || !imp_fsr || !enc_path || !enc_fsr || enc_path[0] != '@' || enc_fsr[0] != '@') return;
    if ((uintptr_t)ptrauth_strip(imp_path, ptrauth_key_function_pointer) !=
            (uintptr_t)(kFSNodeInitWithPathIMPOffset + (uintptr_t)ls_slide) ||
        (uintptr_t)ptrauth_strip(imp_fsr, ptrauth_key_function_pointer) !=
            (uintptr_t)(kFSNodeInitWithFSRIMPOffset + (uintptr_t)ls_slide)) return;
    unsigned int mcount = 0;
    Method *mlist = class_copyMethodList(fsnode, &mcount);
    bool own_path = false, own_fsr = false;
    for (unsigned int i = 0; i < mcount; ++i) {
        if (mlist[i] == m_path) own_path = true;
        if (mlist[i] == m_fsr) own_fsr = true;
    }
    free(mlist);
    if (!own_path || !own_fsr) return;
    original_fsnode_initWithPath = imp_path;
    original_fsnode_initWithFSR = imp_fsr;
    method_setImplementation(m_path, (IMP)nezha_fsnode_initWithPath);
    method_setImplementation(m_fsr, (IMP)nezha_fsnode_initWithFSR);
    fsnode_coretypes_guard_installed = true;
    os_log(OS_LOG_DEFAULT, "nezha-camera-ls: FSNode CoreTypes persisted-DB guard installed (slide=%p)",
           (void *)(uintptr_t)ls_slide);
    fputs("nezha-camera-ls: FSNode CoreTypes persisted-DB guard installed\n", stderr);
}

/* 24A446 CoreServices.framework (UUID 51e9d14e-5db6-374f-9908-c95386d54c0d):
 * Inside __LSBundleFindWithNode (0x186dea878), LaunchServices fetches the
 * lookup node's volume identifier via -[FSNode getVolumeIdentifier:error:] at
 * 0x186dea93c (return address 0x186dea940) and compares it in
 * _LSAliasAndInodeOnContainerMatchesNode (0x186deaf30, `cmp x21, x8` at
 * 0x186deafb8) against the container's volume identifier cached by
 * _LSContainerCheckState.
 *
 * On UniXNU iOS 27, `/` (D16SystemCryptex union-mounted over D16OS) and
 * `/Applications` (addon bindfs overlays union-mounted over staged_system_apps
 * bindfs) are stacked MNT_UNION mounts. A container created for `/` or
 * `/Applications` caches the TOP union layer's st_dev, whereas bundles living
 * on lower union layers report their own layer's st_dev. That single mismatch
 * causes __LSBundleFindWithNode to fail for every built-in system .app/ during
 * __LSServerItemInfoRegistration (0x186f3f4fc), leaving all 301 built-in
 * system plugins (including CalendarWidgetExtension and WeatherWidget) with
 * containingBundle == 0 so chronod and SpringBoard drop every system widget.
 *
 * Scope strictly to the exact __LSBundleFindWithNode call site (0x186dea940 +
 * ls_slide), where the returned volID is used ONLY for container volID
 * equality (never passed to fsgetpath), and only normalize lower-layer paths
 * whose statfs mountpoint is a system union mountpoint (`/`, `/Applications`,
 * or `/System/Library/CoreServices`). */
static const uintptr_t kLSBundleFindGetVolIDReturnOffset = 0x186dea940ULL;

typedef BOOL (*NezhaGetVolIDIMP)(id, SEL, uint64_t *, NSError *__autoreleasing *);

static bool nezha_is_system_union_mountpoint(const char *mnt)
{
    if (!mnt || mnt[0] != '/') return false;
    return strcmp(mnt, "/") == 0 ||
           strcmp(mnt, "/Applications") == 0 ||
           strcmp(mnt, "/System/Library/CoreServices") == 0;
}

static bool nezha_resolve_union_top_volid(const char *path,
                                          uint64_t orig_vol,
                                          int (*statfs_fn)(const char *, struct statfs *),
                                          int (*stat_fn)(const char *, struct stat *),
                                          uint64_t *out_top_vol,
                                          char *out_mnt,
                                          size_t out_mnt_size)
{
    if (out_top_vol) *out_top_vol = orig_vol;
    if (out_mnt && out_mnt_size) out_mnt[0] = '\0';
    if (!path || path[0] != '/' || !statfs_fn || !stat_fn) return false;
    struct statfs sfs;
    memset(&sfs, 0, sizeof(sfs));
    if (statfs_fn(path, &sfs) != 0) return false;
    if (!nezha_is_system_union_mountpoint(sfs.f_mntonname)) return false;
    if (out_mnt && out_mnt_size) strlcpy(out_mnt, sfs.f_mntonname, out_mnt_size);
    struct stat mnt_st;
    memset(&mnt_st, 0, sizeof(mnt_st));
    if (stat_fn(sfs.f_mntonname, &mnt_st) != 0) return false;
    const uint64_t top_vol = (uint64_t)(uint32_t)mnt_st.st_dev;
    if (top_vol == 0 || top_vol == orig_vol) return false;
    if (out_top_vol) *out_top_vol = top_vol;
    return true;
}

/* Keep the large PATH_MAX / struct statfs stack buffers out of the wrapper
 * function so arm64e clang never emits ___chkstk_darwin before capturing x30
 * for __builtin_return_address(0). */
__attribute__((noinline))
static void nezha_fsnode_normalize_union_volid_slow(id self, uint64_t *outVolumeIdentifier)
{
    char pathbuf[PATH_MAX];
    memset(pathbuf, 0, sizeof(pathbuf));
    bool got_path = false;
    if ([self respondsToSelector:@selector(getFileSystemRepresentation:error:)] &&
        [self getFileSystemRepresentation:pathbuf error:nil] && pathbuf[0] == '/') {
        got_path = true;
    } else if ([self respondsToSelector:@selector(URL)]) {
        NSURL *url = [self URL];
        const char *fsr = url ? url.fileSystemRepresentation : NULL;
        if (fsr && fsr[0] == '/') {
            strlcpy(pathbuf, fsr, sizeof(pathbuf));
            got_path = true;
        }
    }
    if (!got_path) return;

    const uint64_t orig_vol = *outVolumeIdentifier;
    uint64_t top_vol = orig_vol;
    char mntbuf[PATH_MAX];
    if (nezha_resolve_union_top_volid(pathbuf, orig_vol, statfs, stat,
                                      &top_vol, mntbuf, sizeof(mntbuf))) {
        *outVolumeIdentifier = top_vol;
        static unsigned reported;
        const unsigned n = __atomic_fetch_add(&reported, 1u, __ATOMIC_RELAXED);
        if (n < 16u) {
            os_log(OS_LOG_DEFAULT,
                   "nezha-camera-ls: union-volid-norm #%u path=%{public}s mnt=%{public}s orig=0x%llx top=0x%llx",
                   n + 1u, pathbuf, mntbuf,
                   (unsigned long long)orig_vol, (unsigned long long)top_vol);
            fprintf(stderr,
                    "nezha-camera-ls: union-volid-norm #%u path=%s mnt=%s orig=0x%llx top=0x%llx\n",
                    n + 1u, pathbuf, mntbuf,
                    (unsigned long long)orig_vol, (unsigned long long)top_vol);
        }
    } else {
        static unsigned skipped;
        const unsigned s = __atomic_fetch_add(&skipped, 1u, __ATOMIC_RELAXED);
        if (s < 8u) {
            os_log(OS_LOG_DEFAULT,
                   "nezha-camera-ls: union-volid-skip #%u path=%{public}s mnt=%{public}s orig=0x%llx top=0x%llx",
                   s + 1u, pathbuf, mntbuf[0] ? mntbuf : "<none>",
                   (unsigned long long)orig_vol, (unsigned long long)top_vol);
        }
    }
}

static BOOL nezha_fsnode_getVolumeIdentifier(id self, SEL selector,
                                             uint64_t *outVolumeIdentifier,
                                             NSError *__autoreleasing *error)
{
    const uintptr_t lr = (uintptr_t)ptrauth_strip(
        __builtin_return_address(0), ptrauth_key_return_address);
    const BOOL ok = ((NezhaGetVolIDIMP)original_fsnode_getVolumeIdentifier)(
        self, selector, outVolumeIdentifier, error);
    if (!ok || !outVolumeIdentifier || !ls_present) return ok;
    const uintptr_t expected = (uintptr_t)(kLSBundleFindGetVolIDReturnOffset + (uintptr_t)ls_slide);
    if (lr != expected) return ok;
    nezha_fsnode_normalize_union_volid_slow(self, outVolumeIdentifier);
    return ok;
}

/* Pure-C bounds-checked CSStore2 inspector: detects stale persisted .csstore
 * databases built before the union-volid fix (where built-in /Applications or
 * /System/Library/CoreServices .app/ plugins have containingBundle == 0 at
 * Plugin unit offset 0xe0). Unlinks a stale .csstore once before lsd maps it;
 * leaves healthy databases (broken == 0) completely untouched for cross-boot
 * persistence. Returns 0 safely on any malformed or unrecognized input. */
static bool nezha_cs2_read_u32(const uint8_t *data, size_t len, size_t off, uint32_t *out)
{
    if (!data || !out || off > len || (len - off) < 4u) return false;
    uint32_t v = 0;
    memcpy(&v, data + off, sizeof(v));
    *out = v;
    return true;
}

static bool nezha_cs2_parse_table_index(const uint8_t *data, size_t len, size_t base,
                                        uint32_t *out_idx_off, uint32_t *out_nbuckets)
{
    uint32_t tid = 0, hsz = 0, cnt = 0, idx_off = 0, nbuckets = 0;
    if (!nezha_cs2_read_u32(data, len, base, &tid)) return false;
    if (!nezha_cs2_read_u32(data, len, base + 4u, &hsz)) return false;
    if (hsz < 8u || hsz > 0x400u || base > len || (len - base) < (size_t)hsz + 8u) return false;
    if (!nezha_cs2_read_u32(data, len, base + hsz, &cnt)) return false;
    if (!nezha_cs2_read_u32(data, len, base + hsz + 4u, &idx_off)) return false;
    if (!nezha_cs2_read_u32(data, len, idx_off, &nbuckets)) return false;
    if (nbuckets == 0u || nbuckets > 131072u) return false;
    if ((size_t)idx_off + 4u > len || (len - ((size_t)idx_off + 4u)) / 8u < (size_t)nbuckets) return false;
    (void)cnt;
    if (out_idx_off) *out_idx_off = idx_off;
    if (out_nbuckets) *out_nbuckets = nbuckets;
    return true;
}

static bool nezha_cs2_find_table(const uint8_t *data, size_t len,
                                 const char *name, uint32_t *out_table_base)
{
    if (!data || !name || !out_table_base) return false;
    const size_t name_len = strlen(name);
    if (name_len == 0u || name_len >= 32u) return false;
    uint32_t idx_off = 0, nbuckets = 0;
    if (!nezha_cs2_parse_table_index(data, len, 0x14u, &idx_off, &nbuckets)) return false;
    for (uint32_t b = 0u; b < nbuckets; ++b) {
        uint32_t bcnt = 0, boff = 0;
        if (!nezha_cs2_read_u32(data, len, (size_t)idx_off + 4u + (size_t)b * 8u, &bcnt)) return false;
        if (!nezha_cs2_read_u32(data, len, (size_t)idx_off + 8u + (size_t)b * 8u, &boff)) return false;
        if (boff == 0xffffffffu || bcnt == 0u) continue;
        if (bcnt > 65536u || (size_t)boff > len || (len - (size_t)boff) / 8u < (size_t)bcnt) return false;
        for (uint32_t k = 0u; k < bcnt; ++k) {
            uint32_t uid = 0, uoff = 0, u_idx = 0, u_len = 0;
            if (!nezha_cs2_read_u32(data, len, (size_t)boff + (size_t)k * 8u, &uid)) return false;
            if (!nezha_cs2_read_u32(data, len, (size_t)boff + (size_t)k * 8u + 4u, &uoff)) return false;
            (void)uid;
            if (uoff == 0xffffffffu) continue;
            if (!nezha_cs2_read_u32(data, len, uoff, &u_idx)) return false;
            if (!nezha_cs2_read_u32(data, len, (size_t)uoff + 4u, &u_len)) return false;
            (void)u_idx;
            if ((size_t)uoff + 8u > len || (len - ((size_t)uoff + 8u)) < (size_t)u_len) continue;
            const size_t check_n = u_len < 32u ? (size_t)u_len : 32u;
            if (check_n > name_len &&
                memcmp(data + (size_t)uoff + 8u, name, name_len) == 0 &&
                data[(size_t)uoff + 8u + name_len] == '\0') {
                *out_table_base = uoff;
                return true;
            }
        }
    }
    return false;
}

static bool nezha_cs2_lookup_unit_in_bucket(const uint8_t *data, size_t len,
                                            uint32_t idx_off, uint32_t bucket,
                                            uint32_t target_uid,
                                            const uint8_t **out_payload, uint32_t *out_plen)
{
    uint32_t bcnt = 0, boff = 0;
    if (!nezha_cs2_read_u32(data, len, (size_t)idx_off + 4u + (size_t)bucket * 8u, &bcnt)) return false;
    if (!nezha_cs2_read_u32(data, len, (size_t)idx_off + 8u + (size_t)bucket * 8u, &boff)) return false;
    if (boff == 0xffffffffu || bcnt == 0u || bcnt > 65536u) return false;
    if ((size_t)boff > len || (len - (size_t)boff) / 8u < (size_t)bcnt) return false;
    for (uint32_t k = 0u; k < bcnt; ++k) {
        uint32_t uid = 0, uoff = 0, u_idx = 0, u_len = 0;
        if (!nezha_cs2_read_u32(data, len, (size_t)boff + (size_t)k * 8u, &uid)) return false;
        if (uid != target_uid) continue;
        if (!nezha_cs2_read_u32(data, len, (size_t)boff + (size_t)k * 8u + 4u, &uoff)) return false;
        if (uoff == 0xffffffffu) return false;
        if (!nezha_cs2_read_u32(data, len, uoff, &u_idx)) return false;
        if (!nezha_cs2_read_u32(data, len, (size_t)uoff + 4u, &u_len)) return false;
        (void)u_idx;
        if ((size_t)uoff + 8u > len || (len - ((size_t)uoff + 8u)) < (size_t)u_len) return false;
        *out_payload = data + (size_t)uoff + 8u;
        *out_plen = u_len;
        return true;
    }
    return false;
}

static bool nezha_cs2_is_system_app_plugin_alias(const uint8_t *alias, uint32_t alen)
{
    if (!alias || alen < 20u) return false;
    size_t slen = alen;
    while (slen > 0u && alias[slen - 1u] == '\0') slen--;
    const bool is_apps = (slen > 14u && memcmp(alias, "/Applications/", 14u) == 0);
    const bool is_cs = (slen > 29u && memcmp(alias, "/System/Library/CoreServices/", 29u) == 0);
    if (!is_apps && !is_cs) return false;
    return memmem(alias, slen, ".app/", 5u) != NULL;
}

static unsigned nezha_csstore_count_broken_system_plugins(const uint8_t *data, size_t len)
{
    if (!data || len < 0x100u) return 0u;
    uint32_t magic = 0;
    if (!nezha_cs2_read_u32(data, len, 0u, &magic) || magic != 0x6c736462U) return 0u;
    uint32_t alias_base = 0, plugin_base = 0;
    if (!nezha_cs2_find_table(data, len, "Alias", &alias_base)) return 0u;
    if (!nezha_cs2_find_table(data, len, "Plugin", &plugin_base)) return 0u;

    uint32_t a_idx = 0, a_nb = 0, p_idx = 0, p_nb = 0;
    if (!nezha_cs2_parse_table_index(data, len, alias_base, &a_idx, &a_nb)) return 0u;
    if (!nezha_cs2_parse_table_index(data, len, plugin_base, &p_idx, &p_nb)) return 0u;

    unsigned broken = 0u;
    for (uint32_t b = 0u; b < p_nb; ++b) {
        uint32_t bcnt = 0, boff = 0;
        if (!nezha_cs2_read_u32(data, len, (size_t)p_idx + 4u + (size_t)b * 8u, &bcnt)) return 0u;
        if (!nezha_cs2_read_u32(data, len, (size_t)p_idx + 8u + (size_t)b * 8u, &boff)) return 0u;
        if (boff == 0xffffffffu || bcnt == 0u) continue;
        if (bcnt > 65536u || (size_t)boff > len || (len - (size_t)boff) / 8u < (size_t)bcnt) return 0u;
        for (uint32_t k = 0u; k < bcnt; ++k) {
            uint32_t puid = 0, uoff = 0, u_idx = 0, u_len = 0;
            if (!nezha_cs2_read_u32(data, len, (size_t)boff + (size_t)k * 8u, &puid)) return 0u;
            if (!nezha_cs2_read_u32(data, len, (size_t)boff + (size_t)k * 8u + 4u, &uoff)) return 0u;
            (void)puid;
            if (uoff == 0xffffffffu) continue;
            if (!nezha_cs2_read_u32(data, len, uoff, &u_idx)) return 0u;
            if (!nezha_cs2_read_u32(data, len, (size_t)uoff + 4u, &u_len)) return 0u;
            (void)u_idx;
            if (u_len < 0xe4u || (size_t)uoff + 8u > len || (len - ((size_t)uoff + 8u)) < (size_t)u_len) continue;
            uint32_t paid = 0, cb = 0;
            if (!nezha_cs2_read_u32(data, len, (size_t)uoff + 8u, &paid)) continue;
            if (!nezha_cs2_read_u32(data, len, (size_t)uoff + 8u + 0xe0u, &cb)) continue;
            if (cb != 0u || paid == 0u) continue;

            const uint8_t *apayload = NULL;
            uint32_t alen = 0u;
            const uint32_t b1 = (paid >> 2u) % a_nb;
            const uint32_t b2 = paid % a_nb;
            bool found_alias = nezha_cs2_lookup_unit_in_bucket(
                data, len, a_idx, b1, paid, &apayload, &alen);
            if (!found_alias && b2 != b1) {
                found_alias = nezha_cs2_lookup_unit_in_bucket(
                    data, len, a_idx, b2, paid, &apayload, &alen);
            }
            if (found_alias && nezha_cs2_is_system_app_plugin_alias(apayload, alen)) {
                broken++;
            }
        }
    }
    return broken;
}

static bool nezha_check_and_heal_csstore_in_dir(const char *caches_dir,
                                                int (*unlink_fn)(const char *),
                                                unsigned *out_broken,
                                                bool *out_unlinked)
{
    if (out_broken) *out_broken = 0u;
    if (out_unlinked) *out_unlinked = false;
    if (!caches_dir || caches_dir[0] != '/' || !unlink_fn) return false;
    DIR *dir = opendir(caches_dir);
    if (!dir) return false;
    bool inspected = false;
    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL) {
        if (!nezha_csstore_name_matches(ent->d_name)) continue;
        char full[PATH_MAX];
        const int w = snprintf(full, sizeof(full), "%s/%s", caches_dir, ent->d_name);
        if (w <= 0 || (size_t)w >= sizeof(full)) continue;
        const int fd = open(full, O_RDONLY);
        if (fd < 0) continue;
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
            st.st_size < (off_t)0x100 || st.st_size > (off_t)(256 * 1024 * 1024)) {
            close(fd);
            continue;
        }
        void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        if (map == MAP_FAILED) continue;
        const unsigned broken = nezha_csstore_count_broken_system_plugins(
            (const uint8_t *)map, (size_t)st.st_size);
        munmap(map, (size_t)st.st_size);
        inspected = true;
        if (out_broken) *out_broken = broken;
        if (broken > 0u) {
            errno = 0;
            const int rc = unlink_fn(full);
            const int uerr = (rc == 0) ? 0 : errno;
            if (out_unlinked) *out_unlinked = (rc == 0);
            os_log(OS_LOG_DEFAULT,
                   "nezha-camera-ls: stale-csstore-unlink broken=%u path=%{public}s err=%d",
                   broken, full, uerr);
            fprintf(stderr,
                    "nezha-camera-ls: stale-csstore-unlink broken=%u path=%s err=%d\n",
                    broken, full, uerr);
        } else {
            os_log(OS_LOG_DEFAULT,
                   "nezha-camera-ls: csstore-plugins-ok path=%{public}s",
                   full);
        }
        break;
    }
    closedir(dir);
    return inspected;
}

static void nezha_self_heal_stale_csstore(void)
{
    unsigned broken = 0u;
    bool unlinked = false;
    const char *home = getenv("HOME");
    if (home && home[0] == '/') {
        char caches[PATH_MAX];
        const int w = snprintf(caches, sizeof(caches), "%s/Library/Caches", home);
        if (w > 0 && (size_t)w < sizeof(caches) &&
            nezha_check_and_heal_csstore_in_dir(caches, unlink, &broken, &unlinked)) {
            return;
        }
    }
    static const char *const parents[] = {
        "/private/var/mobile/Containers/Data/InternalDaemon",
        "/private/var/containers/Data/InternalDaemon",
        "/private/var/containers/Data/System"
    };
    for (size_t i = 0; i < sizeof(parents) / sizeof(parents[0]); ++i) {
        DIR *pdir = opendir(parents[i]);
        if (!pdir) continue;
        struct dirent *ent = NULL;
        while ((ent = readdir(pdir)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            char caches[PATH_MAX];
            const int w = snprintf(caches, sizeof(caches), "%s/%s/Library/Caches",
                                   parents[i], ent->d_name);
            if (w <= 0 || (size_t)w >= sizeof(caches)) continue;
            if (nezha_check_and_heal_csstore_in_dir(caches, unlink, &broken, &unlinked)) {
                closedir(pdir);
                return;
            }
        }
        closedir(pdir);
    }
}

static void install_fsnode_union_volid_guard(void)
{
    if (!ls_present || fsnode_union_volid_guard_installed) return;
    Class fsnode = objc_getClass("FSNode");
    if (!fsnode) return;
    Method method = class_getInstanceMethod(fsnode, @selector(getVolumeIdentifier:error:));
    if (!method) return;
    IMP current = method_getImplementation(method);
    const char *encoding = method_getTypeEncoding(method);
    if (!current || !encoding || (encoding[0] != 'B' && encoding[0] != 'c')) return;
    unsigned int mcount = 0;
    Method *mlist = class_copyMethodList(fsnode, &mcount);
    bool owned = false;
    for (unsigned int i = 0; i < mcount; ++i) {
        if (mlist[i] == method) { owned = true; break; }
    }
    free(mlist);
    if (!owned) return;
    original_fsnode_getVolumeIdentifier = current;
    method_setImplementation(method, (IMP)nezha_fsnode_getVolumeIdentifier);
    fsnode_union_volid_guard_installed = true;
    os_log(OS_LOG_DEFAULT, "nezha-camera-ls: FSNode union volID guard installed (slide=%p)",
           (void *)(uintptr_t)ls_slide);
    fputs("nezha-camera-ls: FSNode union volID guard installed\n", stderr);
}


static bool ls_service_name(NSString *name)
{
    return [name hasPrefix:@"com.apple.lsd."];
}

static void report_listener(const char *stage,id listener)
{
    NSString *name=[listener respondsToSelector:@selector(serviceName)] ? [listener serviceName]:nil;
    if (!ls_service_name(name)) return;
    fprintf(stderr,"nezha-camera-ls: original listener %s name=%s uid=%u service_base=%s\n",
        stage,name.UTF8String,(unsigned)geteuid(),getenv("LSD_SERVICE_BASE") ?: "<unset>");
    /* Native Foundation stores its real libxpc listener connection here.
     * A created Objective-C listener is not proof of a successful check-in. */
    Class native=objc_getClass("NSXPCListener");
    Ivar connection_ivar=native ? class_getInstanceVariable(native,"_connection"):NULL;
    char *(*describe)(const void *)=(char *(*)(const void *))dlsym(RTLD_DEFAULT,"xpc_copy_description");
    if (object_getClass(listener)==native && connection_ivar && ivar_getOffset(connection_ivar)==8 && describe) {
        const void *connection=NULL;
        memcpy(&connection,(const uint8_t *)(__bridge const void *)listener+8,sizeof(connection));
        char *description=connection ? describe(connection):NULL;
        fprintf(stderr,"nezha-camera-ls: original listener connection %s %.512s\n",
            stage,description ?: "<absent>");
        free(description);
    }
}

static void listener_resume(id self,SEL selector)
{
    static unsigned reported;
    NSString *name=[self respondsToSelector:@selector(serviceName)] ? [self serviceName]:nil;
    const bool report=ls_service_name(name) && __atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<16;
    if (report) report_listener("resume entered",self);
    ((void (*)(id,SEL))original_listener_resume)(self,selector);
    if (report) report_listener("resume returned",self);
}

static BOOL listener_accept(id self,SEL selector,id listener,id connection)
{
    const BOOL accepted=((BOOL (*)(id,SEL,id,id))original_listener_accept)(self,selector,listener,connection);
    static unsigned reported;
    if (__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<24) {
        NSString *name=[listener respondsToSelector:@selector(serviceName)] ? [listener serviceName]:nil;
        fprintf(stderr,"nezha-camera-ls: original incoming connection service=%s pid=%d accepted=%u\n",
            name.UTF8String ?: "<absent>",[connection processIdentifier],(unsigned)accepted);
    }
    return accepted;
}

static id __attribute__((ns_returns_retained)) listener_init(id __attribute__((ns_consumed)) self,SEL selector,id listener)
{
    static unsigned reported;
    const bool report=__atomic_fetch_add(&reported,1u,__ATOMIC_RELAXED)<16;
    const char *name=report ? class_getName(object_getClass(self)):NULL;
    if (report) fprintf(stderr,"nezha-camera-ls: original listener enter class=%s listener=%u\n",
        name,(unsigned)(listener!=nil));
    if (report) report_listener("initialized",listener);
    id service=((LSListenerInit)original_listener_init)(self,selector,listener);
    if (report) fprintf(stderr,"nezha-camera-ls: original listener returned class=%s created=%u\n",
        name,(unsigned)(service!=nil));
    return service;
}

/* The native BOOL* reports database changes to LSServerMain. Registration
 * occurs after the original builder has set that output, so report the
 * additional accepted registration without clearing a native change. */
static void publish_registration_change(BOOL *changed,BOOL registered)
{
    if (changed && registered) *changed=YES;
}

static void seed_database(id self,SEL selector,BOOL *changed)
{
    /* v24@0:8^B16 in the selected original method list: this returns void.
     * Preserve the seed's exact output pointer and perform registration
     * while its caller still holds the original server bootstrap context. */
    static unsigned reported;
    if (!__atomic_exchange_n(&reported,1u,__ATOMIC_RELAXED))
        fputs("nezha-camera-ls: original database seed entered\n",stderr);
    ((void (*)(id,SEL,BOOL *))original_seed)(self,selector,changed);
    @autoreleasepool {
        const BOOL registered=register_camera(original_defaults ? original_defaults():nil,objc_getClass("LSInstallInfo"),
            objc_getClass("LSApplicationProxy"),
            [NSURL fileURLWithPath:@"/Applications/Camera.app" isDirectory:YES],&registration_attempted);
        publish_registration_change(changed,registered);
        fprintf(stderr,"nezha-camera-ls: original seed returned registration_changed=%u native_changed=%u\n",
            (unsigned)registered,(unsigned)(changed && *changed));
        report_server_state("bootstrap state");
    }
}

static void complete_database(id self,SEL selector,BOOL complete)
{
    /* Actual077 registered inside the initial bootstrap, but app clients
     * still saw no entry. Original seeding then synchronizes with MI and
     * may replace that database content asynchronously. This callback runs
     * in the original syncWrite context before native commit/save/notify.
     * Recheck the real entry here and register only if it is absent; keep
     * the native completion value and all its publication operations. */
    @autoreleasepool {
        fprintf(stderr,"nezha-camera-ls: original seed completion complete=%u\n",(unsigned)complete);
        if (complete) register_camera(original_defaults ? original_defaults():nil,
            objc_getClass("LSInstallInfo"),objc_getClass("LSApplicationProxy"),
            [NSURL fileURLWithPath:@"/Applications/Camera.app" isDirectory:YES],&completion_registration_attempted);
    }
    ((void (*)(id,SEL,BOOL))original_completion)(self,selector,complete);
    fputs("nezha-camera-ls: original seed completion returned\n",stderr);
}

static bool image_matches(const struct mach_header_64 *header)
{
    if (!header || header->magic!=MH_MAGIC_64 || header->ncmds>256 || header->sizeofcmds>65536) return false;
    const uint8_t *cursor=(const uint8_t *)(header+1),*end=cursor+header->sizeofcmds;
    for (unsigned i=0;i<header->ncmds;++i) {
        if ((size_t)(end-cursor)<sizeof(struct load_command)) return false;
        const struct load_command *command=(const void *)cursor;
        if (command->cmdsize<sizeof(*command) || command->cmdsize>(size_t)(end-cursor)) return false;
        if (command->cmd==LC_UUID)
            return command->cmdsize>=sizeof(struct uuid_command) &&
                !memcmp(((const struct uuid_command *)command)->uuid,ls_uuid,sizeof(ls_uuid));
        cursor+=command->cmdsize;
    }
    return false;
}

static void image_arrived(const struct mach_header *header,intptr_t slide)
{
    if (installed && listener_observer_installed && listener_accept_installed && listener_resume_installed && read_observers_installed && fsnode_guard_installed && fsnode_coretypes_guard_installed && fsnode_union_volid_guard_installed) return;
    if (image_matches((const struct mach_header_64 *)header)) { ls_present=true;ls_slide=slide; }
    if (!ls_present) return;
    install_read_observers();
    install_fsnode_bindfs_guard();
    install_fsnode_coretypes_guard();
    install_fsnode_union_volid_guard();
    /* Foundation's native listener has a serviceName and resumes its real
     * libxpc connection. Observe that boundary only inside original lsd.
     * No new listener, endpoint, privilege option or bootstrap domain. */
    if (!listener_resume_installed) {
        Class listener=objc_getClass("NSXPCListener");
        Method method=listener ? class_getInstanceMethod(listener,sel_registerName("resume")):NULL;
        IMP resume=method ? method_getImplementation(method):NULL;
        const char *encoding=method ? method_getTypeEncoding(method):NULL;
        if (resume && encoding && !strcmp(encoding,"v16@0:8") &&
            (uintptr_t)ptrauth_strip(resume,ptrauth_key_function_pointer)==(uintptr_t)(0x180d32f60ULL+ls_slide)) {
            original_listener_resume=resume;method_setImplementation(method,(IMP)listener_resume);
            listener_resume_installed=true;
        }
    }
    if (!listener_accept_installed) {
        Class service=objc_getClass("_LSDService");
        Method method=service ? class_getInstanceMethod(service,sel_registerName("listener:shouldAcceptNewConnection:")):NULL;
        IMP accept=method ? method_getImplementation(method):NULL;
        const char *encoding=method ? method_getTypeEncoding(method):NULL;
        if (accept && encoding && !strcmp(encoding,"B32@0:8@16@24") &&
            (uintptr_t)ptrauth_strip(accept,ptrauth_key_function_pointer)==(uintptr_t)(0x186e04368ULL+ls_slide)) {
            original_listener_accept=accept;method_setImplementation(method,(IMP)listener_accept);
            listener_accept_installed=true;
        }
    }
    if (!listener_observer_installed) {
        Class service=objc_getClass("_LSDService");
        Method method=service ? class_getInstanceMethod(service,sel_registerName("initWithXPCListener:")):NULL;
        IMP initializer=method ? method_getImplementation(method):NULL;
        const char *encoding=method ? method_getTypeEncoding(method):NULL;
        if (initializer && encoding && !strcmp(encoding,"@24@0:8@16") &&
            (uintptr_t)ptrauth_strip(initializer,ptrauth_key_function_pointer)==(uintptr_t)(0x186ef91ecULL+ls_slide)) {
            original_listener_init=initializer;
            method_setImplementation(method,(IMP)listener_init);
            listener_observer_installed=true;
            fputs("nezha-camera-ls: original service listener observer installed\n",stderr);
        }
    }
    if (installed) return;
    Class builder=objc_getClass("LSDatabaseBuilder"),workspace=objc_getClass("LSApplicationWorkspace");
    Class defaults=objc_getClass("_LSDefaults"),proxies=objc_getClass("LSApplicationProxy");
    Class install_info=objc_getClass("LSInstallInfo");
    Method method=builder ? class_getInstanceMethod(builder,sel_registerName("createAndSeedLocalDatabase:")):NULL;
    Method completion=builder ? class_getInstanceMethod(builder,sel_registerName("setSeedingComplete:")):NULL;
    Method registration=workspace ? class_getInstanceMethod(workspace,sel_registerName("registerApplication:")):NULL;
    IMP seed=method ? method_getImplementation(method):NULL;
    IMP publish=completion ? method_getImplementation(completion):NULL;
    IMP request=registration ? method_getImplementation(registration):NULL;
    Method info_method=install_info ? class_getInstanceMethod(install_info,
        sel_registerName("initWithLegacyDictionaries:personasWithAttributes:")):NULL;
    IMP info_constructor=info_method ? method_getImplementation(info_method):NULL;
    if (!seed || !publish || !request || !defaults || !proxies || !info_constructor ||
        ![workspace respondsToSelector:@selector(defaultWorkspace)] ||
        ![proxies respondsToSelector:@selector(applicationProxyForIdentifier:)] ||
        (uintptr_t)ptrauth_strip(seed,ptrauth_key_function_pointer)!=(uintptr_t)(0x186ec695cULL+ls_slide) ||
        (uintptr_t)ptrauth_strip(publish,ptrauth_key_function_pointer)!=(uintptr_t)(0x186ec72ecULL+ls_slide) ||
        (uintptr_t)ptrauth_strip(request,ptrauth_key_function_pointer)!=(uintptr_t)(0x186f85c70ULL+ls_slide) ||
        (uintptr_t)ptrauth_strip(info_constructor,ptrauth_key_function_pointer)!=(uintptr_t)(0x186f5ad48ULL+ls_slide) ||
        !method_getTypeEncoding(method) || !method_getTypeEncoding(registration) ||
        strcmp(method_getTypeEncoding(method),"v24@0:8^B16") ||
        !method_getTypeEncoding(completion) || strcmp(method_getTypeEncoding(completion),"v20@0:8B16") ||
        strcmp(method_getTypeEncoding(registration),"B24@0:8@16") ||
        !method_getTypeEncoding(info_method) ||
        strcmp(method_getTypeEncoding(info_method),"@32@0:8@16@24")) return;
    /* Actual075 +[_LSDefaults sharedInstance] invokes the original
     * forbidden-ls-internal-symbol-invoked-directly protection. Original
     * LSServerMain and ContextInit use this private C singleton getter,
     * which reads the same initialized object without the class accessor.
     * Only bind this measured original sequence after UUID/method checks. */
    const uintptr_t getter=(uintptr_t)(0x186dce8d4ULL+ls_slide);
    static const uint8_t getter_code[28] = {
        0x88,0x0a,0x30,0xf0,0x08,0xf1,0x42,0xf9,0x1f,0x05,0x00,0xb1,0x81,0x00,
        0x00,0x54,0x88,0x0a,0x30,0xf0,0x00,0x01,0x43,0xf9,0xc0,0x03,0x5f,0xd6
    };
    if (memcmp((const void *)getter,getter_code,sizeof(getter_code))) return;
    const uintptr_t register_url=(uintptr_t)(0x186f368b0ULL+ls_slide);
    static const uint8_t register_url_code[32]={
        0x7f,0x23,0x03,0xd5,0xf8,0x5f,0xbc,0xa9,0xf6,0x57,0x01,0xa9,0xf4,0x4f,0x02,0xa9,
        0xfd,0x7b,0x03,0xa9,0xfd,0xc3,0x00,0x91,0xf5,0x03,0x04,0xaa,0xf4,0x03,0x03,0xaa
    };
    if (memcmp((const void *)register_url,register_url_code,sizeof(register_url_code))) return;
    original_defaults=(id (*)(void))ptrauth_sign_unauthenticated(
        (void *)getter,ptrauth_key_function_pointer,0);
    original_register_url=(bool (*)(void *,NSURL *,uint32_t,id,NSError *__autoreleasing *))
        ptrauth_sign_unauthenticated((void *)register_url,ptrauth_key_function_pointer,0);
    original_seed=seed;
    original_completion=publish;
    method_setImplementation(method,(IMP)seed_database);
    method_setImplementation(completion,(IMP)complete_database);
    installed=true;
    fputs("nezha-camera-ls: original database bootstrap registration installed\n",stderr);
}

__attribute__((constructor)) static void initialize_camera_ls(void)
{
    const char *name=getprogname();
    /* Kernel environment/dyld policy additionally binds the original
     * com.apple.lsd signature,CDHash,launchd parent and explicit mode6. */
    if (!name || strcmp(name,"lsd") || geteuid()!=501) return;
    setvbuf(stderr,NULL,_IONBF,0);
    nezha_self_heal_stale_csstore();
    _dyld_register_func_for_add_image(image_arrived);
}
