/* SPDX-License-Identifier: MIT */
#include "NezhaCameraLSRegistration.m"
#include <assert.h>

static BOOL fixture_server, fixture_accept, fixture_visible, fixture_info;
static unsigned calls,resume_calls,accept_calls;
static id proxy;
static unsigned query_calls,store_calls,rebuilt_calls;
static id pending_query,pending_store;

@interface RegistrationFixtureProxy : NSObject
@property(nonatomic,copy) NSString *identifier;
@property(nonatomic,strong) NSURL *path;
@property(nonatomic) BOOL installed;
@property(nonatomic) BOOL placeholder;
@end
@implementation RegistrationFixtureProxy
+ (id)applicationProxyForIdentifier:(NSString *)identifier
{ assert([identifier isEqualToString:@"com.apple.camera"]);return proxy; }
- (NSString *)applicationIdentifier {return self.identifier;}
- (NSURL *)bundleURL {return self.path;}
- (BOOL)isInstalled {return self.installed;}
- (BOOL)isPlaceholder {return self.placeholder;}
@end

@interface RegistrationFixture : NSObject
@end
@implementation RegistrationFixture
+ (id)sharedInstance {assert(!"Actual075 classaccessor is forbidden;do not use it");return nil;}
+ (id)defaultWorkspace {return [self new];}
- (BOOL)isServer {return fixture_server;}
- (BOOL)hasServer {return YES;}
- (BOOL)isInSyncBubble {return NO;}
- (BOOL)isLightweightSystemServer {return NO;}
- (BOOL)registerApplication:(NSURL *)url
{(void)url;assert(!"The legacy wrapper loses installation info and NSError");return NO;}
- (id)initWithLegacyDictionaries:(NSArray *)dictionaries personasWithAttributes:(id)personas
{
    self=[super init];assert(dictionaries.count==1 && !personas);
    NSDictionary *record=dictionaries[0];
    assert([record[@"ApplicationType"] isEqualToString:@"System"] &&
        [record[@"CFBundleIdentifier"] isEqualToString:@"com.apple.camera"] &&
        [record[@"CompatibilityState"] isEqual:@0] && [record[@"IsDeletable"] isEqual:@0]);
    assert([record[@"Path"] hasSuffix:@"/Camera.app"]);
    return self;
}
- (BOOL)hasInfoForBundleIdentifier:(NSString *)identifier
{assert([identifier isEqualToString:@"com.apple.camera"]);return fixture_info;}
@end

static void resume_fixture(id self,SEL selector)
{assert(self && selector==@selector(resume));++resume_calls;}
static BOOL accept_fixture(id self,SEL selector,id listener,id connection)
{
    assert(self && selector==@selector(listener:shouldAcceptNewConnection:) && listener && connection);
    ++accept_calls;return fixture_accept;
}

@interface ListenerFixture : NSObject
@property(nonatomic,copy) NSString *name;
@end
@implementation ListenerFixture
- (NSString *)serviceName {return self.name;}
- (int)processIdentifier {return 123;}
- (id)XPCConnection {return self;}
@end

static void query_fixture(id self,SEL selector,id queries,BOOL legacy,id completion)
{
    assert(self && selector==sel_registerName("resolveQueries:legacySPI:completionHandler:") && [queries isEqual:@[@"native-query"]] && legacy);
    ++query_calls;pending_query=[completion copy];
}
static void store_fixture(id self,SEL selector,id completion)
{assert(self && selector==sel_registerName("getServerStoreNonBlockingWithCompletionHandler:"));++store_calls;pending_store=[completion copy];}
static void rebuilt_fixture(id self,SEL selector)
{assert(self && selector==sel_registerName("sendDatabaseRebuiltNotification"));++rebuilt_calls;}


static unsigned fixture_fsnode_deallocs;
static unsigned fixture_fsnode_orig_fsr_calls;

@interface FixtureFSNodeObj : NSObject
@property(nonatomic,copy) NSString *pathStr;
@end
@implementation FixtureFSNodeObj
- (void)dealloc { ++fixture_fsnode_deallocs; }
- (NSString *)canonicalPathWithError:(NSError *__autoreleasing *)error
{ (void)error; return self.pathStr; }
- (BOOL)getVolumeIdentifier:(uint64_t *)outVol error:(NSError *__autoreleasing *)error
{ (void)error; if (outVol) *outVol = 0x01000005ULL; return YES; }
@end

static id __attribute__((ns_returns_retained)) fixture_fsnode_orig_initWithFSR(
    id __attribute__((ns_consumed)) self, SEL sel, const char *fsr, uint32_t flags,
    NSError *__autoreleasing *error)
{
    (void)sel; (void)flags; (void)error;
    ++fixture_fsnode_orig_fsr_calls;
    FixtureFSNodeObj *obj = [self init];
    obj.pathStr = fsr ? [NSString stringWithUTF8String:fsr] : nil;
    return obj;
}

static void write_synthetic_csstore_at(const char *path, size_t total_size,
                                       uint32_t magic, size_t build_off, const char *build,
                                       size_t alias_off, const char *alias_str,
                                       size_t ut_off, const char *ut_str)
{
    uint8_t *buf = (uint8_t *)calloc(1, total_size);
    assert(buf != NULL);
    memcpy(buf, &magic, sizeof(magic));
    if (build) memcpy(buf + build_off, build, strlen(build) + 1);
    if (alias_str) memcpy(buf + alias_off, alias_str, strlen(alias_str));
    if (ut_str) memcpy(buf + ut_off, ut_str, strlen(ut_str));
    const int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    assert(fd >= 0);
    size_t done = 0;
    while (done < total_size) {
        const ssize_t w = write(fd, buf + done, total_size - done);
        assert(w > 0);
        done += (size_t)w;
    }
    close(fd);
    free(buf);
}

static void write_synthetic_csstore(const char *path, size_t total_size,
                                    uint32_t magic, const char *build,
                                    size_t alias_off, const char *alias_str,
                                    size_t ut_off, const char *ut_str)
{
    write_synthetic_csstore_at(path, total_size, magic, 0x1af0, build, alias_off, alias_str, ut_off, ut_str);
}

static bool register_url_fixture(void *context,NSURL *url,uint32_t flags,id installation,NSError **error)
{
    assert(!context && flags==0x02000001u && [installation isKindOfClass:[RegistrationFixture class]] && error);
    assert([url.lastPathComponent isEqualToString:@"Camera.app"]);++calls;
    if (fixture_accept && fixture_visible) {
        RegistrationFixtureProxy *entry=[RegistrationFixtureProxy new];
        entry.identifier=@"com.apple.camera";entry.path=url;entry.installed=YES;proxy=entry;
    }
    if (!fixture_accept) *error=[NSError errorWithDomain:@"FixtureRegistration" code:-10811
        userInfo:@{NSLocalizedDescriptionKey:@"native registration error retained"}];
    return (bool)fixture_accept;
}

static void reset_fixture(void)
{ fixture_server=fixture_accept=fixture_visible=fixture_info=YES;calls=registration_attempted=completion_registration_attempted=0;proxy=nil;
  original_register_url=register_url_fixture; }
static void invoke(NSURL *url)
{ register_camera([RegistrationFixture new],[RegistrationFixture class],[RegistrationFixtureProxy class],url,&registration_attempted); }


static const char *fixture_statfs_fstype;
static int fixture_statfs_errno;
static unsigned fsnode_orig_isequal_calls;

static int fixture_statfs_fn(const char *path, struct statfs *sfs)
{
    (void)path;
    if (fixture_statfs_errno != 0) {
        errno = fixture_statfs_errno;
        return -1;
    }
    memset(sfs, 0, sizeof(*sfs));
    strlcpy(sfs->f_fstypename, fixture_statfs_fstype ?: "", sizeof(sfs->f_fstypename));
    return 0;
}

static BOOL fixture_fsnode_orig_isEqual(id self, SEL selector, id other)
{
    (void)selector;
    ++fsnode_orig_isequal_calls;
    return self == other;
}


static int fixture_union_statfs_errno = 0;
static int fixture_union_stat_errno = 0;
static int fixture_union_statfs_fn(const char *path, struct statfs *buf)
{
    if (fixture_union_statfs_errno != 0) { errno = fixture_union_statfs_errno; return -1; }
    memset(buf, 0, sizeof(*buf));
    if (strcmp(path, "/Applications/MobileCal.app") == 0 ||
        strcmp(path, "/Applications/Weather.app") == 0) {
        strlcpy(buf->f_mntonname, "/Applications", sizeof(buf->f_mntonname));
        return 0;
    }
    if (strcmp(path, "/Applications/Batteries.app") == 0 ||
        strcmp(path, "/System/Library/CoreServices/MobileCoreTypes.bundle") == 0) {
        strlcpy(buf->f_mntonname, "/", sizeof(buf->f_mntonname));
        return 0;
    }
    if (strcmp(path, "/System/Library/CoreServices/SpringBoard.app") == 0) {
        strlcpy(buf->f_mntonname, "/System/Library/CoreServices", sizeof(buf->f_mntonname));
        return 0;
    }
    if (strncmp(path, "/private/var/", 13) == 0) {
        strlcpy(buf->f_mntonname, "/private/var", sizeof(buf->f_mntonname));
        return 0;
    }
    errno = ENOENT;
    return -1;
}
static int fixture_union_stat_fn(const char *path, struct stat *buf)
{
    if (fixture_union_stat_errno != 0) { errno = fixture_union_stat_errno; return -1; }
    memset(buf, 0, sizeof(*buf));
    if (strcmp(path, "/") == 0) { buf->st_dev = (dev_t)0x01000005u; return 0; }
    if (strcmp(path, "/Applications") == 0) { buf->st_dev = (dev_t)0x2f000018u; return 0; }
    if (strcmp(path, "/System/Library/CoreServices") == 0) { buf->st_dev = (dev_t)0x2f000016u; return 0; }
    if (strcmp(path, "/private/var") == 0) { buf->st_dev = (dev_t)0x01000003u; return 0; }
    errno = ENOENT;
    return -1;
}
static unsigned fixture_getvolid_calls = 0;
static BOOL fixture_orig_getVolumeIdentifier(id self, SEL selector, uint64_t *outVol, NSError *__autoreleasing *err)
{
    (void)self; (void)selector;
    fixture_getvolid_calls++;
    if (err) *err = nil;
    if (outVol) *outVol = 0x2f000009ULL;
    return YES;
}


static unsigned fixture_unlink_calls = 0;
static char fixture_unlinked_path[PATH_MAX];
static int fixture_unlink_fn(const char *path)
{
    fixture_unlink_calls++;
    strlcpy(fixture_unlinked_path, path ? path : "", sizeof(fixture_unlinked_path));
    return unlink(path);
}

static void fixture_put_u32(uint8_t *buf, size_t off, uint32_t v)
{
    memcpy(buf + off, &v, sizeof(v));
}

static size_t fixture_build_synthetic_csstore(uint8_t *buf, size_t cap,
                                              const char *const *aliases,
                                              const uint32_t *plugin_cbs,
                                              size_t count)
{
    memset(buf, 0, cap);
    fixture_put_u32(buf, 0x00u, 0x6c736462U); /* 'bdsl' */
    /* Layout:
     * 0x0014: Catalog table (hsz=0x48, idx at 0x0080, 2 units: Alias @ 0x0200, Plugin @ 0x1000)
     * 0x0200: Alias table   (hsz=0x48, idx at 0x0280, units from 0x0400)
     * 0x1000: Plugin table  (hsz=0x48, idx at 0x1080, units from 0x1400)
     */
    const uint32_t cat_base = 0x14u, cat_idx = 0x80u, cat_b0 = 0xa0u;
    const uint32_t alias_base = 0x200u, alias_idx = 0x280u;
    const uint32_t plugin_base = 0x1000u, plugin_idx = 0x1080u;

    /* Catalog table */
    fixture_put_u32(buf, cat_base, 0x40000000u);
    fixture_put_u32(buf, cat_base + 4u, 0x48u);
    fixture_put_u32(buf, cat_base + 0x48u, 2u);
    fixture_put_u32(buf, cat_base + 0x4cu, cat_idx);
    fixture_put_u32(buf, cat_idx, 1u);
    fixture_put_u32(buf, cat_idx + 4u, 2u);
    fixture_put_u32(buf, cat_idx + 8u, cat_b0);
    fixture_put_u32(buf, cat_b0, 4u);
    fixture_put_u32(buf, cat_b0 + 4u, alias_base);
    fixture_put_u32(buf, cat_b0 + 8u, 8u);
    fixture_put_u32(buf, cat_b0 + 12u, plugin_base);

    /* Alias table header (whose unit header doubles as catalog unit!) */
    fixture_put_u32(buf, alias_base, 0x40000007u);
    fixture_put_u32(buf, alias_base + 4u, 0x48u);
    memcpy(buf + alias_base + 8u, "Alias", 6u);
    fixture_put_u32(buf, alias_base + 0x48u, (uint32_t)count);
    fixture_put_u32(buf, alias_base + 0x4cu, alias_idx);
    const uint32_t anb = (uint32_t)(count > 0u ? count : 1u);
    fixture_put_u32(buf, alias_idx, anb);
    uint32_t cur_ab = alias_idx + 4u + anb * 8u;
    uint32_t cur_au = 0x400u;
    for (size_t i = 0u; i < anb; ++i) {
        fixture_put_u32(buf, alias_idx + 4u + i * 8u, 0u);
        fixture_put_u32(buf, alias_idx + 8u + i * 8u, 0xffffffffu);
    }
    for (size_t i = 0u; i < count; ++i) {
        const uint32_t uid = (uint32_t)((i + 1u) * 4u);
        const uint32_t b = (uid >> 2u) % anb;
        fixture_put_u32(buf, alias_idx + 4u + b * 8u, 1u);
        fixture_put_u32(buf, alias_idx + 8u + b * 8u, cur_ab);
        fixture_put_u32(buf, cur_ab, uid);
        fixture_put_u32(buf, cur_ab + 4u, cur_au);
        cur_ab += 8u;
        const uint32_t slen = (uint32_t)strlen(aliases[i]) + 1u;
        fixture_put_u32(buf, cur_au, uid);
        fixture_put_u32(buf, cur_au + 4u, slen);
        memcpy(buf + cur_au + 8u, aliases[i], slen);
        cur_au = (cur_au + 8u + slen + 3u) & ~3u;
    }

    /* Plugin table header */
    fixture_put_u32(buf, plugin_base, 0x40000008u);
    fixture_put_u32(buf, plugin_base + 4u, 0x48u);
    memcpy(buf + plugin_base + 8u, "Plugin", 7u);
    fixture_put_u32(buf, plugin_base + 0x48u, (uint32_t)count);
    fixture_put_u32(buf, plugin_base + 0x4cu, plugin_idx);
    const uint32_t pnb = (uint32_t)(count > 0u ? count : 1u);
    fixture_put_u32(buf, plugin_idx, pnb);
    uint32_t cur_pb = plugin_idx + 4u + pnb * 8u;
    uint32_t cur_pu = 0x1400u;
    for (size_t i = 0u; i < pnb; ++i) {
        fixture_put_u32(buf, plugin_idx + 4u + i * 8u, 0u);
        fixture_put_u32(buf, plugin_idx + 8u + i * 8u, 0xffffffffu);
    }
    for (size_t i = 0u; i < count; ++i) {
        const uint32_t uid = (uint32_t)((i + 1u) * 4u);
        const uint32_t b = (uid >> 2u) % pnb;
        fixture_put_u32(buf, plugin_idx + 4u + b * 8u, 1u);
        fixture_put_u32(buf, plugin_idx + 8u + b * 8u, cur_pb);
        fixture_put_u32(buf, cur_pb, uid);
        fixture_put_u32(buf, cur_pb + 4u, cur_pu);
        cur_pb += 8u;
        fixture_put_u32(buf, cur_pu, uid);
        fixture_put_u32(buf, cur_pu + 4u, 0xf0u);
        fixture_put_u32(buf, cur_pu + 8u + 0x00u, uid); /* paid == alias uid */
        fixture_put_u32(buf, cur_pu + 8u + 0xe0u, plugin_cbs[i]);
        cur_pu += 0x100u;
    }
    return cur_pu;
}

int main(void)
{
    @autoreleasepool {
        assert(ls_service_name(@"com.apple.lsd.mapdb") && ls_service_name(@"com.apple.lsd.system.modifydb"));
        assert(!ls_service_name(@"com.apple.camera") && !ls_service_name(nil));
        ListenerFixture *listener=[ListenerFixture new];listener.name=@"com.apple.lsd.mapdb";
        original_listener_resume=(IMP)resume_fixture;
        listener_resume(listener,@selector(resume));assert(resume_calls==1);
        listener.name=@"unrelated.service";listener_resume(listener,@selector(resume));assert(resume_calls==2);
        original_listener_accept=(IMP)accept_fixture;fixture_accept=NO;
        assert(!listener_accept(listener,@selector(listener:shouldAcceptNewConnection:),listener,listener) && accept_calls==1);
        fixture_accept=YES;
        assert(listener_accept(listener,@selector(listener:shouldAcceptNewConnection:),listener,listener) && accept_calls==2);
        original_read_queries=(IMP)query_fixture;original_read_store=(IMP)store_fixture;original_rebuilt=(IMP)rebuilt_fixture;
        NSDictionary *results=@{@"native-query":@[@"existing-record"]};
        NSError *native_error=[NSError errorWithDomain:@"LSNativeFixture" code:-10814 userInfo:nil];
        __block unsigned query_replies=0,store_replies=0;
        @autoreleasepool {
            read_queries(listener,sel_registerName("resolveQueries:legacySPI:completionHandler:"),@[@"native-query"],YES,^(id values,NSError *error) {
                assert(values==results && error==native_error);++query_replies;
            });
        }
        assert(query_calls==1 && query_replies==0 && pending_query);
        ((void (^)(id,NSError *))pending_query)(results,native_error);
        assert(query_replies==1);pending_query=nil;
        read_queries(listener,sel_registerName("resolveQueries:legacySPI:completionHandler:"),@[@"native-query"],YES,nil);
        assert(query_calls==2 && !pending_query);
        id store=[NSObject new],catalogue=[NSObject new],endpoint=[NSObject new];
        @autoreleasepool {
            read_store(listener,sel_registerName("getServerStoreNonBlockingWithCompletionHandler:"),^(id s,id c,id e,BOOL manual,NSError *error) {
                assert(s==store && c==catalogue && e==endpoint && manual && error==native_error);++store_replies;
            });
        }
        assert(store_calls==1 && store_replies==0 && pending_store);
        ((void (^)(id,id,id,BOOL,NSError *))pending_store)(store,catalogue,endpoint,YES,native_error);
        assert(store_replies==1);pending_store=nil;
        read_store(listener,sel_registerName("getServerStoreNonBlockingWithCompletionHandler:"),nil);
        assert(store_calls==2 && !pending_store);
        database_rebuilt(listener,sel_registerName("sendDatabaseRebuiltNotification"));assert(rebuilt_calls==1);
        char directory[]="/tmp/nezha-camera-ls-XXXXXX";assert(mkdtemp(directory));
        NSURL *root=[NSURL fileURLWithPath:@(directory) isDirectory:YES];
        NSURL *url=[root URLByAppendingPathComponent:@"Camera.app" isDirectory:YES];
        NSFileManager *files=[NSFileManager defaultManager];
        assert([files createDirectoryAtURL:url withIntermediateDirectories:NO attributes:nil error:NULL]);
        NSURL *info=[url URLByAppendingPathComponent:@"Info.plist"];
        NSDictionary *identity=@{@"CFBundleIdentifier":@"com.apple.camera",@"CFBundleExecutable":@"Camera"};
        assert([identity writeToURL:info atomically:YES]);
        NSURL *executable=[url URLByAppendingPathComponent:@"Camera"];
        assert([[@"fixture" dataUsingEncoding:NSUTF8StringEncoding] writeToURL:executable atomically:YES]);
        reset_fixture();invoke(url);assert(calls==1 && camera_installed(proxy));
        invoke(url);assert(calls==1); /* Original seed can be called twice; registration remains once. */
        reset_fixture();BOOL changed=NO;
        BOOL registered=register_camera([RegistrationFixture new],[RegistrationFixture class],
            [RegistrationFixtureProxy class],url,&registration_attempted);
        publish_registration_change(&changed,registered);
        assert(registered && changed && calls==1);
        changed=YES;publish_registration_change(&changed,NO);assert(changed);
        changed=NO;publish_registration_change(&changed,NO);assert(!changed);
        publish_registration_change(NULL,YES);
        reset_fixture();fixture_accept=NO;changed=NO;
        registered=register_camera([RegistrationFixture new],[RegistrationFixture class],
            [RegistrationFixtureProxy class],url,&registration_attempted);
        publish_registration_change(&changed,registered);assert(!registered && !changed && calls==1);
        reset_fixture();RegistrationFixtureProxy *entry=[RegistrationFixtureProxy new];
        entry.identifier=@"com.apple.camera";entry.installed=YES;proxy=entry;
        invoke(url);assert(!calls); /* An installed entry requires no Info.plist read. */
        reset_fixture();fixture_server=NO;invoke(url);assert(!calls && !proxy);
        reset_fixture();fixture_accept=NO;invoke(url);assert(calls==1 && !camera_installed(proxy));
        reset_fixture();fixture_visible=NO;invoke(url);assert(calls==1 && !camera_installed(proxy));
        reset_fixture();fixture_info=NO;invoke(url);assert(!calls);
        reset_fixture();original_register_url=NULL;invoke(url);assert(!calls);
        reset_fixture();invoke(url);assert(calls==1 && camera_installed(proxy));
        /* Original MI seeding can replace the initial DB entry. At its
         * native completion only, recheck and restore this same Camera. */
        proxy=nil;
        register_camera([RegistrationFixture new],[RegistrationFixture class],[RegistrationFixtureProxy class],url,&completion_registration_attempted);
        assert(calls==2 && camera_installed(proxy));
        register_camera([RegistrationFixture new],[RegistrationFixture class],[RegistrationFixtureProxy class],url,&completion_registration_attempted);
        assert(calls==2);
        reset_fixture();entry=[RegistrationFixtureProxy new];entry.identifier=@"com.apple.camera";
        entry.installed=YES;entry.placeholder=YES;proxy=entry;
        invoke(url);assert(calls==1 && camera_installed(proxy));
        reset_fixture();assert([files removeItemAtURL:executable error:NULL]);
        invoke(url);assert(!calls);
        reset_fixture();assert([[@"fixture" dataUsingEncoding:NSUTF8StringEncoding] writeToURL:executable atomically:YES]);
        assert(([@{@"CFBundleIdentifier":@"com.apple.other",@"CFBundleExecutable":@"Camera"} writeToURL:info atomically:YES]));
        invoke(url);assert(!calls);
        reset_fixture();assert([files removeItemAtURL:info error:NULL]);invoke(url);assert(!calls);
        assert([files removeItemAtURL:root error:NULL]);
        /* Verify bindfs container preservation predicate (8 cases) + passthrough guard (2 cases). */
        int st_err = -1;
        char fstype[32];
        fixture_statfs_errno = 0;
        fixture_statfs_fstype = "bindfs";
        assert(nezha_is_preserved_bindfs_path("/System/Library/CoreServices", fixture_statfs_fn, &st_err, fstype, sizeof(fstype)));
        assert(st_err == 0 && strcmp(fstype, "bindfs") == 0);
        assert(nezha_is_preserved_bindfs_path("/Applications", fixture_statfs_fn, &st_err, fstype, sizeof(fstype)));
        assert(nezha_is_preserved_bindfs_path("/System/Library/Extensions", fixture_statfs_fn, &st_err, fstype, sizeof(fstype)));
        fixture_statfs_fstype = "apfs";
        assert(!nezha_is_preserved_bindfs_path("/", fixture_statfs_fn, &st_err, fstype, sizeof(fstype)));
        assert(st_err == 0 && strcmp(fstype, "apfs") == 0);
        assert(!nezha_is_preserved_bindfs_path("/private/var/containers/Bundle/Application/UUID", fixture_statfs_fn, &st_err, fstype, sizeof(fstype)));
        fixture_statfs_errno = ENOENT;
        assert(!nezha_is_preserved_bindfs_path("/System/Library/CoreServices", fixture_statfs_fn, &st_err, fstype, sizeof(fstype)));
        assert(st_err == ENOENT);
        fixture_statfs_errno = EPERM;
        assert(nezha_is_preserved_bindfs_path("/System/Library/CoreServices", fixture_statfs_fn, &st_err, fstype, sizeof(fstype)));
        assert(nezha_is_preserved_bindfs_path("/Applications", fixture_statfs_fn, &st_err, fstype, sizeof(fstype)));
        assert(!nezha_is_preserved_bindfs_path("/private/var/containers/Bundle/Application/UUID", fixture_statfs_fn, &st_err, fstype, sizeof(fstype)));
        assert(!nezha_is_preserved_bindfs_path("", fixture_statfs_fn, &st_err, fstype, sizeof(fstype)));
        assert(!nezha_is_preserved_bindfs_path(NULL, fixture_statfs_fn, &st_err, fstype, sizeof(fstype)));
        /* Non-matching return address must transparently forward to original_fsnode_isEqual. */
        ls_present = true;
        ls_slide = 0;
        original_fsnode_isEqual = (IMP)fixture_fsnode_orig_isEqual;
        fsnode_orig_isequal_calls = 0;
        id objA = [NSObject new], objB = [NSObject new];
        assert(nezha_fsnode_isEqual(objA, @selector(isEqual:), objA) == YES);
        assert(nezha_fsnode_isEqual(objA, @selector(isEqual:), objB) == NO);
        assert(fsnode_orig_isequal_calls == 2);
        ls_present = false;
        /* Verify CoreTypes persisted-DB preservation guard (12 cases: file validator, chunk boundary, dir scan, ARC lifecycle). */
        NSURL *ct_root = [files.temporaryDirectory URLByAppendingPathComponent:
            [@"nezha-ct-guard-" stringByAppendingString:NSUUID.UUID.UUIDString] isDirectory:YES];
        NSURL *ct_caches = [[ct_root URLByAppendingPathComponent:@"Library" isDirectory:YES]
            URLByAppendingPathComponent:@"Caches" isDirectory:YES];
        assert([files createDirectoryAtURL:ct_caches withIntermediateDirectories:YES attributes:nil error:NULL]);
        NSString *cs_valid = [ct_caches.path stringByAppendingPathComponent:@"com.apple.LaunchServices-33554481-v2.csstore"];
        NSString *cs_small = [ct_root.path stringByAppendingPathComponent:@"small.csstore"];
        NSString *cs_badmagic = [ct_root.path stringByAppendingPathComponent:@"badmagic.csstore"];
        NSString *cs_wrongbuild = [ct_root.path stringByAppendingPathComponent:@"wrongbuild.csstore"];
        NSString *cs_noalias = [ct_root.path stringByAppendingPathComponent:@"noalias.csstore"];
        NSString *cs_nout = [ct_root.path stringByAppendingPathComponent:@"nout.csstore"];
        NSString *cs_boundary = [ct_root.path stringByAppendingPathComponent:@"boundary.csstore"];
        uint64_t cs_sz = 0;
        /* Case 1: valid persisted .csstore (>= 1 MiB, magic, matching build, alias + graphic-icon UTType). */
        write_synthetic_csstore(cs_valid.UTF8String, 1100000, 0x6c736462U, "24A446",
                                0x7ced4, kMobileCoreTypesAlias, 0x105000, kMobileCoreTypesGraphicUTType);
        assert(nezha_csstore_file_has_coretypes(cs_valid.UTF8String, "24A446", &cs_sz) && cs_sz == 1100000);
        /* Case 2: wrong OS build must NOT skip (forces fresh CoreTypes registration after OS update). */
        assert(!nezha_csstore_file_has_coretypes(cs_valid.UTF8String, "24A447", &cs_sz));
        /* Case 3: file < 1 MiB rejected. */
        write_synthetic_csstore(cs_small.UTF8String, 512 * 1024, 0x6c736462U, "24A446",
                                0x2000, kMobileCoreTypesAlias, 0x4000, kMobileCoreTypesGraphicUTType);
        assert(!nezha_csstore_file_has_coretypes(cs_small.UTF8String, "24A446", &cs_sz));
        /* Case 4: bad magic rejected. */
        write_synthetic_csstore(cs_badmagic.UTF8String, 1100000, 0xdeadbeefU, "24A446",
                                0x7ced4, kMobileCoreTypesAlias, 0x105000, kMobileCoreTypesGraphicUTType);
        assert(!nezha_csstore_file_has_coretypes(cs_badmagic.UTF8String, "24A446", &cs_sz));
        /* Case 5: wrong build embedded in file rejected. */
        write_synthetic_csstore(cs_wrongbuild.UTF8String, 1100000, 0x6c736462U, "24A400",
                                0x7ced4, kMobileCoreTypesAlias, 0x105000, kMobileCoreTypesGraphicUTType);
        assert(!nezha_csstore_file_has_coretypes(cs_wrongbuild.UTF8String, "24A446", &cs_sz));
        /* Case 6: missing MobileCoreTypes alias rejected. */
        write_synthetic_csstore(cs_noalias.UTF8String, 1100000, 0x6c736462U, "24A446",
                                0x7ced4, NULL, 0x105000, kMobileCoreTypesGraphicUTType);
        assert(!nezha_csstore_file_has_coretypes(cs_noalias.UTF8String, "24A446", &cs_sz));
        /* Case 7: missing com.apple.graphic-icon.wifi UTType rejected. */
        write_synthetic_csstore(cs_nout.UTF8String, 1100000, 0x6c736462U, "24A446",
                                0x7ced4, kMobileCoreTypesAlias, 0x105000, NULL);
        assert(!nezha_csstore_file_has_coretypes(cs_nout.UTF8String, "24A446", &cs_sz));
        /* Case 8: patterns straddling the 65536-byte chunk boundary found cleanly without OOB. */
        write_synthetic_csstore(cs_boundary.UTF8String, 1100000, 0x6c736462U, "24A446",
                                65536 - 13, kMobileCoreTypesAlias, 131072 - 9, kMobileCoreTypesGraphicUTType);
        assert(nezha_csstore_file_has_coretypes(cs_boundary.UTF8String, "24A446", &cs_sz));
        /* Case 9: Boot 1 fresh DB (saw_root == false) MUST NOT skip even if csstore exists. */
        assert(!nezha_should_skip_coretypes_clean(false, 0u, "24A446", ct_root.path.UTF8String, &cs_sz));
        assert(!nezha_should_skip_coretypes_clean(false, 2u, "24A446", ct_root.path.UTF8String, &cs_sz));
        /* Case 10: Boot 2 persisted DB (saw_root == true, containers >= 1, valid csstore in HOME/Library/Caches) MUST skip. */
        assert(nezha_should_skip_coretypes_clean(true, 2u, "24A446", ct_root.path.UTF8String, &cs_sz) && cs_sz == 1100000);
        /* Case 11: Boot 2 persisted DB with wrong build MUST NOT skip. */
        assert(!nezha_should_skip_coretypes_clean(true, 2u, "24A999", ct_root.path.UTF8String, &cs_sz));
        /* Case 12: ARC ns_consumed/ns_returns_retained lifecycle test on nezha_fsnode_initWithFSR (zero leak / zero double-free under ASan). */
        original_fsnode_initWithFSR = (IMP)fixture_fsnode_orig_initWithFSR;
        fixture_fsnode_deallocs = 0;
        fixture_fsnode_orig_fsr_calls = 0;
        ls_present = true;
        ls_slide = 0;
        @autoreleasepool {
            id created = nezha_fsnode_initWithFSR([FixtureFSNodeObj alloc],
                sel_registerName("initWithFileSystemRepresentation:flags:error:"),
                kMobileCoreTypesPath, 0, nil);
            assert(created != nil);
            assert(fixture_fsnode_orig_fsr_calls == 1);
            assert(fixture_fsnode_deallocs == 0);
            created = nil;
        }
        assert(fixture_fsnode_deallocs == 1);
        ls_present = false;
        /* Case 13: real 004/005 DBHeader build offset 0x20fc (8444 > 8192) and 0x7f00 (32512) MUST pass! */
        NSString *cs_005_off = [ct_root.path stringByAppendingPathComponent:@"off20fc.csstore"];
        unsigned cs_reason = 99u;
        write_synthetic_csstore_at(cs_005_off.UTF8String, 1100000, 0x6c736462U, 0x20fc, "24A446",
                                   0x86f9d, kMobileCoreTypesAlias, 0x105000, kMobileCoreTypesGraphicUTType);
        assert(nezha_csstore_file_has_coretypes_detail(cs_005_off.UTF8String, "24A446", &cs_sz, &cs_reason));
        assert(cs_sz == 1100000 && cs_reason == kNezhaCSReasonOK);
        write_synthetic_csstore_at(cs_005_off.UTF8String, 1100000, 0x6c736462U, 0x7f00, "24A446",
                                   0x86f9d, kMobileCoreTypesAlias, 0x105000, kMobileCoreTypesGraphicUTType);
        assert(nezha_csstore_file_has_coretypes_detail(cs_005_off.UTF8String, "24A446", &cs_sz, &cs_reason));
        assert(cs_sz == 1100000 && cs_reason == kNezhaCSReasonOK);
        /* Case 14: wrong build at 0x20fc MUST fail with kNezhaCSReasonNoBuild while preserving cs_sz. */
        write_synthetic_csstore_at(cs_005_off.UTF8String, 1100000, 0x6c736462U, 0x20fc, "24A999",
                                   0x86f9d, kMobileCoreTypesAlias, 0x105000, kMobileCoreTypesGraphicUTType);
        assert(!nezha_csstore_file_has_coretypes_detail(cs_005_off.UTF8String, "24A446", &cs_sz, &cs_reason));
        assert(cs_sz == 1100000 && cs_reason == kNezhaCSReasonNoBuild);
        /* Case 15: open-FD F_GETPATH discovery works even when home_dir is NULL and build is at 0x20fc. */
        write_synthetic_csstore_at(cs_valid.UTF8String, 1100000, 0x6c736462U, 0x20fc, "24A446",
                                   0x86f9d, kMobileCoreTypesAlias, 0x105000, kMobileCoreTypesGraphicUTType);
        int open_cs_fd = open(cs_valid.UTF8String, O_RDONLY);
        assert(open_cs_fd >= 0);
        cs_sz = 0;
        cs_reason = 99u;
        assert(nezha_should_skip_coretypes_clean_detail(true, 5u, "24A446", NULL, &cs_sz, &cs_reason));
        assert(cs_sz == 1100000 && cs_reason == kNezhaCSReasonOK);
        close(open_cs_fd);

        /* Verify union-mount volID normalization for __LSBundleFindWithNode (10 cases). */
        uint64_t top_v = 0;
        char mnt_out[64];
        fixture_union_statfs_errno = 0;
        fixture_union_stat_errno = 0;
        /* U1: /Applications/MobileCal.app on lower staged_system_apps bindfs -> top /Applications bindfs */
        assert(nezha_resolve_union_top_volid("/Applications/MobileCal.app", 0x2f000009ULL,
            fixture_union_statfs_fn, fixture_union_stat_fn, &top_v, mnt_out, sizeof(mnt_out)));
        assert(top_v == 0x2f000018ULL && strcmp(mnt_out, "/Applications") == 0);
        /* U2: /Applications/Weather.app on lower staged_system_apps bindfs -> top /Applications bindfs */
        assert(nezha_resolve_union_top_volid("/Applications/Weather.app", 0x2f000009ULL,
            fixture_union_statfs_fn, fixture_union_stat_fn, &top_v, mnt_out, sizeof(mnt_out)));
        assert(top_v == 0x2f000018ULL && strcmp(mnt_out, "/Applications") == 0);
        /* U3: /Applications/Batteries.app on lower D16OS -> top D16SystemCryptex '/' */
        assert(nezha_resolve_union_top_volid("/Applications/Batteries.app", 0x01000008ULL,
            fixture_union_statfs_fn, fixture_union_stat_fn, &top_v, mnt_out, sizeof(mnt_out)));
        assert(top_v == 0x01000005ULL && strcmp(mnt_out, "/") == 0);
        /* U4: /System/Library/CoreServices/MobileCoreTypes.bundle on lower D16OS -> top '/' */
        assert(nezha_resolve_union_top_volid("/System/Library/CoreServices/MobileCoreTypes.bundle", 0x01000008ULL,
            fixture_union_statfs_fn, fixture_union_stat_fn, &top_v, mnt_out, sizeof(mnt_out)));
        assert(top_v == 0x01000005ULL && strcmp(mnt_out, "/") == 0);
        /* U5: SpringBoard.app already on top /System/Library/CoreServices bindfs -> unchanged (false) */
        assert(!nezha_resolve_union_top_volid("/System/Library/CoreServices/SpringBoard.app", 0x2f000016ULL,
            fixture_union_statfs_fn, fixture_union_stat_fn, &top_v, mnt_out, sizeof(mnt_out)));
        assert(top_v == 0x2f000016ULL);
        /* U6: Third-party app on /private/var -> non-system mountpoint ignored */
        assert(!nezha_resolve_union_top_volid("/private/var/containers/Bundle/Application/UUID/App.app", 0x01000003ULL,
            fixture_union_statfs_fn, fixture_union_stat_fn, &top_v, mnt_out, sizeof(mnt_out)));
        assert(top_v == 0x01000003ULL);
        /* U7: statfs failure leaves orig_vol untouched */
        fixture_union_statfs_errno = EPERM;
        assert(!nezha_resolve_union_top_volid("/Applications/MobileCal.app", 0x2f000009ULL,
            fixture_union_statfs_fn, fixture_union_stat_fn, &top_v, mnt_out, sizeof(mnt_out)));
        assert(top_v == 0x2f000009ULL);
        fixture_union_statfs_errno = 0;
        /* U8: stat failure leaves orig_vol untouched */
        fixture_union_stat_errno = ENOENT;
        assert(!nezha_resolve_union_top_volid("/Applications/MobileCal.app", 0x2f000009ULL,
            fixture_union_statfs_fn, fixture_union_stat_fn, &top_v, mnt_out, sizeof(mnt_out)));
        assert(top_v == 0x2f000009ULL);
        fixture_union_stat_errno = 0;
        /* U9: NULL / empty / relative paths rejected safely */
        assert(!nezha_resolve_union_top_volid(NULL, 0x1234ULL, fixture_union_statfs_fn, fixture_union_stat_fn, &top_v, NULL, 0));
        assert(!nezha_resolve_union_top_volid("relative/path", 0x1234ULL, fixture_union_statfs_fn, fixture_union_stat_fn, &top_v, NULL, 0));
        /* U10: Non-matching return address in nezha_fsnode_getVolumeIdentifier transparently forwards unchanged */
        original_fsnode_getVolumeIdentifier = (IMP)fixture_orig_getVolumeIdentifier;
        fixture_getvolid_calls = 0;
        ls_present = true;
        ls_slide = 0;
        uint64_t fwd_vol = 0;
        assert(nezha_fsnode_getVolumeIdentifier([NSObject new], @selector(getVolumeIdentifier:error:), &fwd_vol, NULL) == YES);
        assert(fixture_getvolid_calls == 1 && fwd_vol == 0x2f000009ULL);
        ls_present = false;

        /* Verify self-healing CSStore2 broken-system-plugin detector (8 cases). */
        uint8_t syn_cs[16384];
        const char *const syn_aliases_broken[5] = {
            "/Applications/MobileCal.app/PlugIns/CalendarWidgetExtension.appex/",
            "/Applications/Weather.app/PlugIns/WeatherWidget.appex/",
            "/Applications/Tips.app/PlugIns/TipsWidget.appex/",
            "/System/Library/CoreServices/Foo.app/PlugIns/Bar.appex/",
            "/private/var/containers/Bundle/Application/UUID/ThirdParty.app/PlugIns/W.appex/",
        };
        const uint32_t syn_cbs_broken[5] = { 0u, 0u, 0x84u, 0u, 0u };
        const size_t syn_len_broken = fixture_build_synthetic_csstore(
            syn_cs, sizeof(syn_cs), syn_aliases_broken, syn_cbs_broken, 5u);
        /* S1: Counts exactly 3 broken built-in .app/ plugins (ignores healthy 0x84 & /private/var) */
        assert(nezha_csstore_count_broken_system_plugins(syn_cs, syn_len_broken) == 3u);

        /* S2: Healthy database (all built-in system .app/ plugins have cb != 0) returns 0 */
        const uint32_t syn_cbs_ok[5] = { 0xc8u, 0xd0u, 0x84u, 0x438u, 0u };
        const size_t syn_len_ok = fixture_build_synthetic_csstore(
            syn_cs, sizeof(syn_cs), syn_aliases_broken, syn_cbs_ok, 5u);
        assert(nezha_csstore_count_broken_system_plugins(syn_cs, syn_len_ok) == 0u);

        /* S3: Non-.app/ system framework plugins with cb == 0 are NOT counted as broken */
        const char *const syn_aliases_fw[2] = {
            "/System/Library/Frameworks/Foo.framework/PlugIns/Bar.appex/",
            "/System/Library/ExtensionKit/Extensions/Baz.appex/",
        };
        const uint32_t syn_cbs_fw[2] = { 0u, 0u };
        const size_t syn_len_fw = fixture_build_synthetic_csstore(
            syn_cs, sizeof(syn_cs), syn_aliases_fw, syn_cbs_fw, 2u);
        assert(nezha_csstore_count_broken_system_plugins(syn_cs, syn_len_fw) == 0u);

        /* S4: Corrupt magic / truncated buffer / NULL return 0 safely under ASan/UBSan */
        assert(nezha_csstore_count_broken_system_plugins(NULL, 1024u) == 0u);
        assert(nezha_csstore_count_broken_system_plugins(syn_cs, 16u) == 0u);
        syn_cs[0] = 0x00u;
        assert(nezha_csstore_count_broken_system_plugins(syn_cs, syn_len_broken) == 0u);

        /* S5 & S6: Corrupt OOB idx_off / huge bcnt safely return 0 without OOB read */
        fixture_build_synthetic_csstore(syn_cs, sizeof(syn_cs), syn_aliases_broken, syn_cbs_broken, 5u);
        fixture_put_u32(syn_cs, 0x14u + 0x4cu, 0x7ffff000u);
        assert(nezha_csstore_count_broken_system_plugins(syn_cs, syn_len_broken) == 0u);
        fixture_build_synthetic_csstore(syn_cs, sizeof(syn_cs), syn_aliases_broken, syn_cbs_broken, 5u);
        fixture_put_u32(syn_cs, 0x1080u + 4u, 0x00ffffffu);
        assert(nezha_csstore_count_broken_system_plugins(syn_cs, syn_len_broken) == 0u);

        /* S7: Self-heal directory check unlinks broken .csstore */
        NSURL *heal_dir = [ct_root URLByAppendingPathComponent:@"heal_caches" isDirectory:YES];
        assert([files createDirectoryAtURL:heal_dir withIntermediateDirectories:YES attributes:nil error:NULL]);
        NSURL *heal_cs = [heal_dir URLByAppendingPathComponent:@"com.apple.LaunchServices-33554481-v2.csstore"];
        fixture_build_synthetic_csstore(syn_cs, sizeof(syn_cs), syn_aliases_broken, syn_cbs_broken, 5u);
        assert([[NSData dataWithBytes:syn_cs length:syn_len_broken] writeToURL:heal_cs atomically:YES]);
        fixture_unlink_calls = 0u;
        fixture_unlinked_path[0] = '\0';
        unsigned h_broken = 0u;
        bool h_unlinked = false;
        assert(nezha_check_and_heal_csstore_in_dir(heal_dir.fileSystemRepresentation,
                                                   fixture_unlink_fn, &h_broken, &h_unlinked));
        assert(h_broken == 3u && h_unlinked && fixture_unlink_calls == 1u);
        assert(![files fileExistsAtPath:heal_cs.path]);

        /* S8: Self-heal directory check preserves healthy .csstore untouched */
        fixture_build_synthetic_csstore(syn_cs, sizeof(syn_cs), syn_aliases_broken, syn_cbs_ok, 5u);
        assert([[NSData dataWithBytes:syn_cs length:syn_len_ok] writeToURL:heal_cs atomically:YES]);
        fixture_unlink_calls = 0u;
        h_broken = 99u;
        h_unlinked = true;
        assert(nezha_check_and_heal_csstore_in_dir(heal_dir.fileSystemRepresentation,
                                                   fixture_unlink_fn, &h_broken, &h_unlinked));
        assert(h_broken == 0u && !h_unlinked && fixture_unlink_calls == 0u);
        assert([files fileExistsAtPath:heal_cs.path]);

        assert([files removeItemAtURL:ct_root error:NULL]);
        puts("Camera LS registration: 28 native consumer cases + 10 bindfs container guard cases + 15 coretypes guard cases + 10 union volid cases + 8 self-heal csstore cases passed");
    }
    return 0;
}
