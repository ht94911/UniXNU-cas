/*
 * nezha_net_heal.h -- One-shot boot-time GreenTea (CH/A -> ZP/A) MobileGestalt
 * refresh, Dynamic Island CacheExtra safeguard, and CommCenter kCUPolicySet
 * network policy unblocker for nezha iOS 27 (24A446).
 *
 * Root cause fixed:
 *   1. ADT region-info=CH/A enabled MobileGestalt green-tea=1, causing CommCenter
 *      (CellularUsagePolicyController) to auto-deny BOTH Cellular and Wi-Fi
 *      (CellularBehavior=1, WiFiBehavior=1) for every newly installed app.
 *   2. Stock 24A446 CommCenter lacks com.apple.springboard.CFUserNotification,
 *      so SpringBoard rejects its initial permission prompt (FBServiceClient
 *      Code=13), permanently deadlocking new apps offline.
 *
 * Strategy (zero idle wakeups; detached one-shot thread exits on completion):
 *   1. Read-only parse com.apple.networkextension.plist BEFORE touching
 *      MobileGestalt/CommCenter, snapshot all SigningIdentifiers in
 *      com.apple.commcenter.ne.cellularusage with WiFiBehavior==1 (kDeny),
 *      and merge/persist to /private/var/nezha_store/pending_net_unblock.json.
 *   2. If MobileGestalt.plist still caches RegionInfo=CH/A or RegionCode=CH,
 *      trigger MobileGestaltHelper rebuildCache: (fallback: unlink + rebuild)
 *      so it regenerates from the updated ADT (region-info=ZP/A, green-tea=0).
 *      Always ensure Dynamic Island keys (YlEtTtHlNesRBMal1CqRaA=@YES and
 *      ArtworkDeviceSubType=2868) are preserved in CacheExtra when on iPhone19,3.
 *      Reload CommCenter (when MG refreshed) and SpringBoard/chronod/mediaremoted
 *      (when MG refreshed or Island keys updated).
 *   3. For every pending bundle ID, send kCUPolicySet via com.apple.commcenter.xpc
 *      setting kCUPolicyKeyDataAllowed=0 (kAlwaysAllow) and
 *      kCUPolicyKeyWiFiAllowed=0 (kAlwaysAllow), verify via kCUPolicyGet, and
 *      remove pending_net_unblock.json once all succeed.
 *
 * Subsequent boots: RegionInfo is already ZP/A, Island keys are already set,
 * pending list is empty -> completes in <5 ms with zero daemon restarts and
 * zero XPC traffic.
 */
#ifndef NEZHA_NET_HEAL_H
#define NEZHA_NET_HEAL_H

#import <Foundation/Foundation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#define NZ_NET_NE_PLIST_PATH "/private/var/preferences/com.apple.networkextension.plist"
#define NZ_NET_MG_CACHE_PATH "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"
#define NZ_NET_PENDING_PATH "/private/var/nezha_store/pending_net_unblock.json"
#define NZ_NET_HEAL_LOG_PATH "/private/var/log/nezha_net_heal.log"

#define NZ_NET_MG_REGION_INFO_KEY @"yK+xavymRGZ3xWc1tb8XDg"
#define NZ_NET_MG_REGION_CODE_KEY @"h63QSdBCiT/z0WU6rdQv6Q"
#define NZ_NET_MG_ISLAND_BOOL_KEY @"YlEtTtHlNesRBMal1CqRaA"
#define NZ_NET_MG_ARTWORK_KEY @"oPeik/9e8lQWMszEjbPzng"
#define NZ_NET_MG_ARTWORK_SUBTYPE @"ArtworkDeviceSubType"
#define NZ_NET_TARGET_SUBTYPE 2868LL

/* NEPathRule behavior values in com.apple.networkextension.plist */
#define NZ_NE_BEHAVIOR_DENY 1LL
#define NZ_NE_BEHAVIOR_ALLOW 2LL

/* CommCenter CTNetworkDataUsagePolicy int64 values (verified in 24A446 CommCenter) */
#define NZ_CC_POLICY_ALWAYS_ALLOW 0LL
#define NZ_CC_POLICY_DENY 2LL

static inline void
nz_net_write_fd(const char *path, int flags, mode_t mode, const char *buf, size_t len)
{
	int fd = open(path, flags, mode);
	if (fd < 0) return;
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(fd, buf + off, len - off);
		if (w <= 0) break;
		off += (size_t)w;
	}
	close(fd);
}

static inline void
nz_net_log(bool to_console, const char *fmt, ...)
{
	char line[512];
	int n = snprintf(line, sizeof(line), "[nezha-net-heal] ");
	va_list ap;
	va_start(ap, fmt);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	if (n < 0) return;
	if ((size_t)n > sizeof(line) - 2) n = (int)sizeof(line) - 2;
	line[n++] = '\n';
	line[n] = '\0';
	(void)fwrite(line, 1, (size_t)n, stderr);
	fflush(stderr);
#ifndef NEZHA_NET_HEAL_HOST_TEST
	struct stat lst;
	int lflags = O_WRONLY | O_CREAT | O_APPEND;
	if (stat(NZ_NET_HEAL_LOG_PATH, &lst) == 0 && lst.st_size > 65536) {
		lflags = O_WRONLY | O_CREAT | O_TRUNC;
	}
	nz_net_write_fd(NZ_NET_HEAL_LOG_PATH, lflags, 0644, line, (size_t)n);
	if (to_console) {
		nz_net_write_fd("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK, 0, line, (size_t)n);
	}
#else
	(void)to_console;
#endif
}

/* ---- Pure host-testable helpers ----------------------------------------------------------------------------------- */

static inline bool
nz_net_bootargs_allow_island(const char *bootargs)
{
	if (bootargs == NULL || bootargs[0] == '\0') return true;
	const char *p = bootargs;
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t') p++;
		if (*p == '\0') break;
		const char *start = p;
		while (*p != '\0' && *p != ' ' && *p != '\t') p++;
		size_t len = (size_t)(p - start);
		if ((len == 14 && memcmp(start, "nezha-island=0", 14) == 0) ||
		    (len == 8 && memcmp(start, "island=0", 8) == 0)) {
			return false;
		}
	}
	return true;
}

static inline bool
nz_net_valid_bundle_id(const std::string &s)
{
	if (s.empty() || s.size() > 255) return false;
	for (unsigned char c : s) {
		if (c <= 0x20 || c >= 0x7f) return false;
	}
	return true;
}

static inline std::vector<std::string>
nz_net_merge_unique_sorted(const std::vector<std::string> &a, const std::vector<std::string> &b)
{
	std::vector<std::string> out;
	out.reserve(a.size() + b.size());
	for (const auto &s : a) {
		if (nz_net_valid_bundle_id(s)) out.push_back(s);
	}
	for (const auto &s : b) {
		if (nz_net_valid_bundle_id(s)) out.push_back(s);
	}
	std::sort(out.begin(), out.end());
	out.erase(std::unique(out.begin(), out.end()), out.end());
	return out;
}

static inline bool
nz_ne_extract_uid(id obj, uint64_t *out_uid)
{
	if (obj == nil || out_uid == NULL) return false;
	if ([obj isKindOfClass:[NSDictionary class]]) {
		id u = ((NSDictionary *)obj)[@"CF$UID"];
		if (u != nil && [u respondsToSelector:@selector(unsignedLongLongValue)]) {
			*out_uid = [u unsignedLongLongValue];
			return true;
		}
		return false;
	}
	if ([obj isKindOfClass:[NSString class]] ||
	    [obj isKindOfClass:[NSNumber class]] ||
	    [obj isKindOfClass:[NSData class]] ||
	    [obj isKindOfClass:[NSArray class]]) {
		return false;
	}
	typedef CFTypeID (*uid_tid_fn)(void);
	typedef uint32_t (*uid_val_fn)(CFTypeRef);
	static dispatch_once_t once;
	static uid_tid_fn fn_tid = NULL;
	static uid_val_fn fn_val = NULL;
	dispatch_once(&once, ^{
		fn_tid = (uid_tid_fn)dlsym(RTLD_DEFAULT, "_CFKeyedArchiverUIDGetTypeID");
		fn_val = (uid_val_fn)dlsym(RTLD_DEFAULT, "_CFKeyedArchiverUIDGetValue");
	});
	if (fn_tid != NULL && fn_val != NULL) {
		CFTypeRef cf = (__bridge CFTypeRef)obj;
		if (CFGetTypeID(cf) == fn_tid()) {
			*out_uid = (uint64_t)fn_val(cf);
			return true;
		}
		return false;
	}
	NSString *desc = [obj description];
	if (desc != nil && [desc rangeOfString:@"CFKeyedArchiverUID"].location != NSNotFound) {
		NSRange vr = [desc rangeOfString:@"value = "];
		if (vr.location != NSNotFound) {
			const char *p = [[desc substringFromIndex:vr.location + vr.length] UTF8String];
			if (p != NULL && p[0] >= '0' && p[0] <= '9') {
				char *endp = NULL;
				unsigned long long v = strtoull(p, &endp, 10);
				if (endp != p) {
					*out_uid = (uint64_t)v;
					return true;
				}
			}
		}
	}
	return false;
}

static inline id
nz_ne_resolve(NSArray *objects, id obj)
{
	uint64_t uid = 0;
	if (nz_ne_extract_uid(obj, &uid)) {
		if (uid < (uint64_t)objects.count) {
			return objects[(NSUInteger)uid];
		}
		return nil;
	}
	return obj;
}

/*
 * Parse NSKeyedArchiver com.apple.networkextension.plist without custom NE classes.
 * Collects every SigningIdentifier under com.apple.commcenter.ne.cellularusage
 * whose WiFiBehavior == 1 (kDeny). Returns true if the cellularusage config was found.
 */
static inline bool
nz_ne_collect_wifi_denied_bundles(const char *ne_plist_path,
                                  std::vector<std::string> &out_bundles,
                                  size_t *out_total_rules = NULL)
{
	out_bundles.clear();
	if (out_total_rules != NULL) *out_total_rules = 0;
	if (ne_plist_path == NULL || ne_plist_path[0] == '\0') return false;

	@autoreleasepool {
		NSData *raw = [NSData dataWithContentsOfFile:@(ne_plist_path)];
		if (raw == nil || raw.length == 0) return false;
		NSError *err = nil;
		id root = [NSPropertyListSerialization propertyListWithData:raw
		                                                    options:NSPropertyListImmutable
		                                                     format:NULL
		                                                      error:&err];
		if (![root isKindOfClass:[NSDictionary class]]) return false;
		id objs_val = ((NSDictionary *)root)[@"$objects"];
		if (![objs_val isKindOfClass:[NSArray class]]) return false;
		NSArray *objects = (NSArray *)objs_val;

		bool found_cu = false;
		for (id item in objects) {
			if (![item isKindOfClass:[NSDictionary class]]) continue;
			NSDictionary *d = (NSDictionary *)item;
			id name_obj = nz_ne_resolve(objects, d[@"Name"]);
			if (![name_obj isKindOfClass:[NSString class]]) continue;
			if (![(NSString *)name_obj isEqualToString:@"com.apple.commcenter.ne.cellularusage"]) continue;

			found_cu = true;
			id pc_obj = nz_ne_resolve(objects, d[@"PathController"]);
			if (![pc_obj isKindOfClass:[NSDictionary class]]) continue;
			id rules_obj = nz_ne_resolve(objects, ((NSDictionary *)pc_obj)[@"Rules"]);
			NSArray *rule_refs = nil;
			if ([rules_obj isKindOfClass:[NSDictionary class]]) {
				id ns_objs = ((NSDictionary *)rules_obj)[@"NS.objects"];
				if ([ns_objs isKindOfClass:[NSArray class]]) rule_refs = (NSArray *)ns_objs;
			} else if ([rules_obj isKindOfClass:[NSArray class]]) {
				rule_refs = (NSArray *)rules_obj;
			}
			if (rule_refs == nil) continue;

			if (out_total_rules != NULL) *out_total_rules += (size_t)rule_refs.count;
			for (id ref in rule_refs) {
				id r_obj = nz_ne_resolve(objects, ref);
				if (![r_obj isKindOfClass:[NSDictionary class]]) continue;
				NSDictionary *rd = (NSDictionary *)r_obj;
				id wb_obj = nz_ne_resolve(objects, rd[@"WiFiBehavior"]);
				if (![wb_obj isKindOfClass:[NSNumber class]]) continue;
				if ([(NSNumber *)wb_obj longLongValue] != NZ_NE_BEHAVIOR_DENY) continue;
				id bid_obj = nz_ne_resolve(objects, rd[@"SigningIdentifier"]);
				if (![bid_obj isKindOfClass:[NSString class]]) continue;
				const char *cs = [(NSString *)bid_obj UTF8String];
				if (cs != NULL) {
					std::string s(cs);
					if (nz_net_valid_bundle_id(s)) out_bundles.push_back(s);
				}
			}
		}

		if (found_cu) {
			out_bundles = nz_net_merge_unique_sorted(out_bundles, {});
		}
		return found_cu;
	}
}

static inline bool
nz_net_atomic_write_bytes(const char *path, const uint8_t *data, size_t len,
                          bool preserve_meta, const struct stat *orig_st, mode_t fallback_mode)
{
	if (path == NULL || path[0] == '\0' || data == NULL) return false;
	char tmp_path[512];
	int pn = snprintf(tmp_path, sizeof(tmp_path), "%s.nz_net.%d.%lu",
	                  path, (int)getpid(), (unsigned long)(uintptr_t)pthread_self());
	if (pn <= 0 || (size_t)pn >= sizeof(tmp_path)) return false;

	mode_t mode = (preserve_meta && orig_st != NULL) ? (orig_st->st_mode & 07777) : fallback_mode;
	int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, mode);
	if (fd < 0) return false;

	size_t left = len;
	const uint8_t *p = data;
	while (left > 0) {
		ssize_t w = write(fd, p, left);
		if (w <= 0) {
			close(fd);
			unlink(tmp_path);
			return false;
		}
		p += w;
		left -= (size_t)w;
	}
	(void)fsync(fd);
	if (close(fd) != 0) {
		unlink(tmp_path);
		return false;
	}
	if (preserve_meta && orig_st != NULL) {
		(void)chown(tmp_path, orig_st->st_uid, orig_st->st_gid);
		(void)chmod(tmp_path, orig_st->st_mode & 07777);
	} else {
		(void)chmod(tmp_path, fallback_mode);
	}
	if (rename(tmp_path, path) != 0) {
		unlink(tmp_path);
		return false;
	}
	return true;
}

static inline bool
nz_net_pending_load(const char *path, std::vector<std::string> &out_bundles)
{
	out_bundles.clear();
	if (path == NULL || path[0] == '\0') return false;
	@autoreleasepool {
		NSData *raw = [NSData dataWithContentsOfFile:@(path)];
		if (raw == nil || raw.length == 0) return false;
		NSError *err = nil;
		id obj = [NSJSONSerialization JSONObjectWithData:raw options:0 error:&err];
		if (![obj isKindOfClass:[NSArray class]]) return false;
		for (id el in (NSArray *)obj) {
			if (![el isKindOfClass:[NSString class]]) continue;
			const char *cs = [(NSString *)el UTF8String];
			if (cs != NULL) {
				std::string s(cs);
				if (nz_net_valid_bundle_id(s)) out_bundles.push_back(s);
			}
		}
		out_bundles = nz_net_merge_unique_sorted(out_bundles, {});
		return true;
	}
}

static inline bool
nz_net_pending_save(const char *path, const std::vector<std::string> &bundles)
{
	if (path == NULL || path[0] == '\0') return false;
	@autoreleasepool {
		std::vector<std::string> clean = nz_net_merge_unique_sorted(bundles, {});
		NSMutableArray<NSString *> *arr = [NSMutableArray arrayWithCapacity:clean.size()];
		for (const auto &s : clean) {
			[arr addObject:@(s.c_str())];
		}
		NSError *err = nil;
		NSData *json = [NSJSONSerialization dataWithJSONObject:arr options:0 error:&err];
		if (json == nil || json.length == 0) return false;
		const char *slash = strrchr(path, '/');
		if (slash != NULL && slash > path) {
			std::string dir(path, (size_t)(slash - path));
			(void)mkdir(dir.c_str(), 0755);
		}
		return nz_net_atomic_write_bytes(path, (const uint8_t *)json.bytes, json.length,
		                                 false, NULL, 0644);
	}
}

typedef enum {
	NZ_NET_MG_READY = 0,
	NZ_NET_MG_NOT_READY = 1,
	NZ_NET_MG_ERROR = 2,
} NZNetMgStatus;

/*
 * Inspect MobileGestalt.plist RegionInfo/RegionCode and optionally ensure
 * Dynamic Island CacheExtra keys (DeviceSupportsDynamicIsland=@YES and
 * ArtworkDeviceSubType=2868) are present. Atomic write only occurs when
 * apply_island_patch==true AND Island keys actually needed updating.
 */
static inline NZNetMgStatus
nz_net_mg_inspect_and_patch(const char *mg_path,
                            bool apply_island_patch,
                            bool enable_island,
                            long long target_subtype,
                            bool *out_is_greentea_region,
                            bool *out_island_updated,
                            char *out_region,
                            size_t out_region_sz)
{
	if (out_is_greentea_region != NULL) *out_is_greentea_region = false;
	if (out_island_updated != NULL) *out_island_updated = false;
	if (out_region != NULL && out_region_sz > 0) snprintf(out_region, out_region_sz, "?");
	if (mg_path == NULL || mg_path[0] == '\0') return NZ_NET_MG_ERROR;

	struct stat st;
	if (stat(mg_path, &st) != 0 || st.st_size <= 0) return NZ_NET_MG_NOT_READY;

	@autoreleasepool {
		NSData *raw = [NSData dataWithContentsOfFile:@(mg_path)];
		if (raw == nil || raw.length == 0) return NZ_NET_MG_NOT_READY;
		NSError *err = nil;
		id obj = [NSPropertyListSerialization propertyListWithData:raw
		                                                   options:NSPropertyListMutableContainersAndLeaves
		                                                    format:NULL
		                                                     error:&err];
		if (![obj isKindOfClass:[NSMutableDictionary class]]) return NZ_NET_MG_NOT_READY;
		NSMutableDictionary *cache = (NSMutableDictionary *)obj;
		if (cache[@"CacheData"] == nil) return NZ_NET_MG_NOT_READY;

		id extra_obj = cache[@"CacheExtra"];
		NSMutableDictionary *extra = nil;
		if ([extra_obj isKindOfClass:[NSMutableDictionary class]]) {
			extra = (NSMutableDictionary *)extra_obj;
		} else if ([extra_obj isKindOfClass:[NSDictionary class]]) {
			extra = [(NSDictionary *)extra_obj mutableCopy];
			cache[@"CacheExtra"] = extra;
		} else {
			extra = [NSMutableDictionary dictionary];
			cache[@"CacheExtra"] = extra;
		}

		id reg_info = extra[NZ_NET_MG_REGION_INFO_KEY];
		id reg_code = extra[NZ_NET_MG_REGION_CODE_KEY];
		bool is_gt = false;
		if ([reg_info isKindOfClass:[NSString class]]) {
			NSString *rs = (NSString *)reg_info;
			if (out_region != NULL && out_region_sz > 0) {
				snprintf(out_region, out_region_sz, "%s", [rs UTF8String] ?: "?");
			}
			if ([rs isEqualToString:@"CH/A"]) is_gt = true;
		}
		if ([reg_code isKindOfClass:[NSString class]] && [(NSString *)reg_code isEqualToString:@"CH"]) {
			is_gt = true;
		}
		if (out_is_greentea_region != NULL) *out_is_greentea_region = is_gt;

		if (!apply_island_patch) {
			return NZ_NET_MG_READY;
		}

		bool changed = false;
		id art_obj = extra[NZ_NET_MG_ARTWORK_KEY];
		NSMutableDictionary *art = nil;
		if ([art_obj isKindOfClass:[NSMutableDictionary class]]) {
			art = (NSMutableDictionary *)art_obj;
		} else if ([art_obj isKindOfClass:[NSDictionary class]]) {
			art = [(NSDictionary *)art_obj mutableCopy];
			extra[NZ_NET_MG_ARTWORK_KEY] = art;
		}
		if (art != nil && enable_island && target_subtype > 0) {
			id sub_val = art[NZ_NET_MG_ARTWORK_SUBTYPE];
			long long cur_sub = [sub_val respondsToSelector:@selector(longLongValue)] ? [sub_val longLongValue] : -1;
			if (cur_sub != target_subtype) {
				art[NZ_NET_MG_ARTWORK_SUBTYPE] = @(target_subtype);
				changed = true;
			}
		}

		id cur_bool = extra[NZ_NET_MG_ISLAND_BOOL_KEY];
		if (enable_island) {
			if (!(cur_bool != nil && [cur_bool isKindOfClass:[NSNumber class]] && [cur_bool boolValue] &&
			      CFGetTypeID((__bridge CFTypeRef)cur_bool) == CFBooleanGetTypeID())) {
				extra[NZ_NET_MG_ISLAND_BOOL_KEY] = @YES;
				changed = true;
			}
		} else {
			if (cur_bool != nil) {
				[extra removeObjectForKey:NZ_NET_MG_ISLAND_BOOL_KEY];
				changed = true;
			}
		}

		if (!changed) {
			return NZ_NET_MG_READY;
		}

		NSData *out_data = [NSPropertyListSerialization dataWithPropertyList:cache
		                                                              format:NSPropertyListBinaryFormat_v1_0
		                                                             options:0
		                                                               error:&err];
		if (out_data == nil || out_data.length == 0) return NZ_NET_MG_ERROR;
		if (!nz_net_atomic_write_bytes(mg_path, (const uint8_t *)out_data.bytes, out_data.length,
		                               true, &st, 0644)) {
			return NZ_NET_MG_ERROR;
		}
		if (out_island_updated != NULL) *out_island_updated = true;
		return NZ_NET_MG_READY;
	}
}

/* Dynamically resolved libxpc API (avoids iPhoneOS SDK private header / TBD link issues) */
typedef void *nz_xpc_object_t;
typedef void *nz_xpc_type_t;

struct nz_xpc_api_t {
	bool resolved;
	nz_xpc_object_t (*conn_create_mach)(const char *, dispatch_queue_t, uint64_t);
	void (*conn_set_event_handler)(nz_xpc_object_t, void (^)(nz_xpc_object_t));
	void (*conn_resume)(nz_xpc_object_t);
	void (*conn_cancel)(nz_xpc_object_t);
	nz_xpc_object_t (*conn_send_sync)(nz_xpc_object_t, nz_xpc_object_t);
	nz_xpc_object_t (*dict_create)(const char *const *, const nz_xpc_object_t *, size_t);
	void (*dict_set_string)(nz_xpc_object_t, const char *, const char *);
	void (*dict_set_int64)(nz_xpc_object_t, const char *, int64_t);
	nz_xpc_object_t (*dict_get_value)(nz_xpc_object_t, const char *);
	int64_t (*dict_get_int64)(nz_xpc_object_t, const char *);
	nz_xpc_type_t (*get_type)(nz_xpc_object_t);
	void (*release)(nz_xpc_object_t);
	nz_xpc_type_t type_dict;
	nz_xpc_type_t type_error;
};

static inline bool
nz_xpc_load_api(nz_xpc_api_t &api)
{
	memset(&api, 0, sizeof(api));
	api.conn_create_mach = (decltype(api.conn_create_mach))dlsym(RTLD_DEFAULT, "xpc_connection_create_mach_service");
	api.conn_set_event_handler = (decltype(api.conn_set_event_handler))dlsym(RTLD_DEFAULT, "xpc_connection_set_event_handler");
	api.conn_resume = (decltype(api.conn_resume))dlsym(RTLD_DEFAULT, "xpc_connection_resume");
	api.conn_cancel = (decltype(api.conn_cancel))dlsym(RTLD_DEFAULT, "xpc_connection_cancel");
	api.conn_send_sync = (decltype(api.conn_send_sync))dlsym(RTLD_DEFAULT, "xpc_connection_send_message_with_reply_sync");
	api.dict_create = (decltype(api.dict_create))dlsym(RTLD_DEFAULT, "xpc_dictionary_create");
	api.dict_set_string = (decltype(api.dict_set_string))dlsym(RTLD_DEFAULT, "xpc_dictionary_set_string");
	api.dict_set_int64 = (decltype(api.dict_set_int64))dlsym(RTLD_DEFAULT, "xpc_dictionary_set_int64");
	api.dict_get_value = (decltype(api.dict_get_value))dlsym(RTLD_DEFAULT, "xpc_dictionary_get_value");
	api.dict_get_int64 = (decltype(api.dict_get_int64))dlsym(RTLD_DEFAULT, "xpc_dictionary_get_int64");
	api.get_type = (decltype(api.get_type))dlsym(RTLD_DEFAULT, "xpc_get_type");
	api.release = (decltype(api.release))dlsym(RTLD_DEFAULT, "xpc_release");
	api.type_dict = dlsym(RTLD_DEFAULT, "_xpc_type_dictionary");
	api.type_error = dlsym(RTLD_DEFAULT, "_xpc_type_error");
	api.resolved = (api.conn_create_mach && api.conn_set_event_handler && api.conn_resume &&
	                api.conn_cancel && api.conn_send_sync && api.dict_create &&
	                api.dict_set_string && api.dict_set_int64 && api.dict_get_value &&
	                api.dict_get_int64 && api.get_type && api.release && api.type_dict);
	return api.resolved;
}


/* ---- On-device runtime (MobileGestaltHelper XPC + CommCenter XPC + daemon reload) --------------------------------- */
#ifndef NEZHA_NET_HEAL_HOST_TEST

@protocol NezhaMobileGestaltHelperXPC <NSObject>
- (void)rebuildCache:(void (^)(BOOL))reply;
@end

static inline bool
nz_net_want_island_this_boot(void)
{
	char mach[64] = "";
	size_t msz = sizeof(mach) - 1;
	if (sysctlbyname("hw.machine", mach, &msz, NULL, 0) != 0) return false;
	mach[msz < sizeof(mach) ? msz : sizeof(mach) - 1] = '\0';
	if (strcmp(mach, "iPhone19,3") != 0) return false;

	char args[1024] = "";
	size_t asz = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &asz, NULL, 0) != 0) return true;
	args[asz < sizeof(args) ? asz : sizeof(args) - 1] = '\0';
	return nz_net_bootargs_allow_island(args);
}

static inline int
nz_net_signal_daemons(const char *const *names, size_t name_count)
{
	typedef int (*proc_list_fn)(void *, int);
	typedef int (*proc_name_fn)(int, void *, uint32_t);
	proc_list_fn fn_list = (proc_list_fn)dlsym(RTLD_DEFAULT, "proc_listallpids");
	proc_name_fn fn_name = (proc_name_fn)dlsym(RTLD_DEFAULT, "proc_name");
	if (fn_list == NULL || fn_name == NULL) return 0;

	int cap = fn_list(NULL, 0);
	if (cap <= 0) cap = 1024;
	cap += 128;
	pid_t *pids = (pid_t *)calloc((size_t)cap, sizeof(pid_t));
	if (pids == NULL) return 0;

	int count = fn_list(pids, (int)((size_t)cap * sizeof(pid_t)));
	if (count > cap) count = cap;
	int signaled = 0;
	for (int i = 0; i < count; i++) {
		pid_t pid = pids[i];
		if (pid <= 1) continue;
		char comm[64] = "";
		if (fn_name((int)pid, comm, sizeof(comm)) <= 0) continue;
		for (size_t j = 0; j < name_count; j++) {
			if (strcmp(comm, names[j]) == 0) {
				nz_net_log(false, "sending SIGTERM to %s[%d]", comm, (int)pid);
				if (kill(pid, SIGTERM) == 0) signaled++;
				break;
			}
		}
	}
	free(pids);
	return signaled;
}

static inline bool
nz_net_mg_trigger_rebuild_xpc(int timeout_sec)
{
	@autoreleasepool {
		Class connCls = NSClassFromString(@"NSXPCConnection");
		Class ifaceCls = NSClassFromString(@"NSXPCInterface");
		if (connCls == Nil || ifaceCls == Nil) {
			nz_net_log(false, "NSXPCConnection unavailable");
			return false;
		}
		typedef id (*init_mach_fn)(id, SEL, NSString *, NSUInteger);
		typedef id (*iface_proto_fn)(id, SEL, Protocol *);
		typedef void (*set_iface_fn)(id, SEL, id);
		typedef void (*void_fn)(id, SEL);
		typedef id (*proxy_err_fn)(id, SEL, void (^)(NSError *));

		id conn = ((init_mach_fn)objc_msgSend)(
		    [connCls alloc], sel_registerName("initWithMachServiceName:options:"),
		    @"com.apple.mobilegestalt.xpc", (NSUInteger)4096 /* NSXPCConnectionPrivileged */);
		if (conn == nil) return false;

		id iface = ((iface_proto_fn)objc_msgSend)(
		    ifaceCls, sel_registerName("interfaceWithProtocol:"),
		    @protocol(NezhaMobileGestaltHelperXPC));
		((set_iface_fn)objc_msgSend)(conn, sel_registerName("setRemoteObjectInterface:"), iface);
		((void_fn)objc_msgSend)(conn, sel_registerName("resume"));

		dispatch_semaphore_t sem = dispatch_semaphore_create(0);
		__block BOOL rebuild_ok = NO;
		__block BOOL done = NO;
		id proxy = ((proxy_err_fn)objc_msgSend)(
		    conn, sel_registerName("remoteObjectProxyWithErrorHandler:"), ^(NSError *err) {
			    nz_net_log(false, "MobileGestaltHelper XPC error: %s",
			               err ? [[err localizedDescription] UTF8String] : "unknown");
			    if (!done) {
				    done = YES;
				    dispatch_semaphore_signal(sem);
			    }
		    });
		[(id<NezhaMobileGestaltHelperXPC>)proxy rebuildCache:^(BOOL ok) {
			rebuild_ok = ok;
			if (!done) {
				done = YES;
				dispatch_semaphore_signal(sem);
			}
		}];

		long waited = dispatch_semaphore_wait(
		    sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeout_sec * NSEC_PER_SEC));
		((void_fn)objc_msgSend)(conn, sel_registerName("invalidate"));
		nz_net_log(false, "MobileGestaltHelper rebuildCache: waited=%ld ok=%d", waited, rebuild_ok ? 1 : 0);
		return (waited == 0 && rebuild_ok);
	}
}

static inline void
nz_net_mg_query_live(int *out_green_tea, int *out_island, char *out_region, size_t out_region_sz)
{
	if (out_green_tea) *out_green_tea = -1;
	if (out_island) *out_island = -1;
	if (out_region && out_region_sz > 0) snprintf(out_region, out_region_sz, "?");
	void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
	if (mg == NULL) return;
	typedef Boolean (*mg_bool_fn)(CFStringRef);
	typedef CFTypeRef (*mg_copy_fn)(CFStringRef, CFDictionaryRef);
	mg_bool_fn fn_bool = (mg_bool_fn)dlsym(mg, "MGGetBoolAnswer");
	mg_copy_fn fn_copy = (mg_copy_fn)dlsym(mg, "MGCopyAnswer");
	if (fn_bool != NULL) {
		if (out_green_tea) *out_green_tea = fn_bool(CFSTR("green-tea")) ? 1 : 0;
		if (out_island) *out_island = fn_bool(CFSTR("DeviceSupportsDynamicIsland")) ? 1 : 0;
	}
	if (fn_copy != NULL && out_region != NULL && out_region_sz > 0) {
		CFTypeRef rv = fn_copy(CFSTR("RegionInfo"), NULL);
		if (rv != NULL) {
			if (CFGetTypeID(rv) == CFStringGetTypeID()) {
				CFStringGetCString((CFStringRef)rv, out_region, (CFIndex)out_region_sz, kCFStringEncodingUTF8);
			}
			CFRelease(rv);
		}
	}
}

static inline nz_xpc_object_t
nz_cc_xpc_connect(const nz_xpc_api_t &api, dispatch_queue_t q)
{
	/* XPC_CONNECTION_MACH_SERVICE_PRIVILEGED = (1 << 1) = 2 */
	nz_xpc_object_t conn = api.conn_create_mach("com.apple.commcenter.xpc", q, 2ULL);
	if (conn == NULL) return NULL;
	api.conn_set_event_handler(conn, ^(nz_xpc_object_t ev) { (void)ev; });
	api.conn_resume(conn);
	return conn;
}

static inline bool
nz_cc_xpc_get_policy(const nz_xpc_api_t &api, nz_xpc_object_t conn, const char *bundle,
                     int64_t *out_data, int64_t *out_wifi, int64_t *out_posix_err)
{
	if (out_data) *out_data = -1;
	if (out_wifi) *out_wifi = -1;
	if (out_posix_err) *out_posix_err = -1;
	nz_xpc_object_t req = api.dict_create(NULL, NULL, 0);
	if (req == NULL) return false;
	api.dict_set_string(req, "kRequest", "kCUPolicyGet");
	api.dict_set_string(req, "kCUPolicyBundleName", bundle);
	nz_xpc_object_t reply = api.conn_send_sync(conn, req);
	api.release(req);
	if (reply == NULL) return false;
	bool ok = false;
	if (api.get_type(reply) == api.type_dict) {
		int64_t perr = 0;
		if (api.dict_get_value(reply, "kPosixError") != NULL) {
			perr = api.dict_get_int64(reply, "kPosixError");
		}
		if (out_posix_err) *out_posix_err = perr;
		if (perr == 0) {
			if (out_data && api.dict_get_value(reply, "kCUPolicyKeyDataAllowed") != NULL) {
				*out_data = api.dict_get_int64(reply, "kCUPolicyKeyDataAllowed");
			}
			if (out_wifi && api.dict_get_value(reply, "kCUPolicyKeyWiFiAllowed") != NULL) {
				*out_wifi = api.dict_get_int64(reply, "kCUPolicyKeyWiFiAllowed");
			}
			ok = true;
		}
	}
	api.release(reply);
	return ok;
}

static inline bool
nz_cc_xpc_set_policy(const nz_xpc_api_t &api, nz_xpc_object_t conn, const char *bundle,
                     int64_t data_val, int64_t wifi_val, int64_t *out_posix_err)
{
	if (out_posix_err) *out_posix_err = -1;
	nz_xpc_object_t req = api.dict_create(NULL, NULL, 0);
	if (req == NULL) return false;
	api.dict_set_string(req, "kRequest", "kCUPolicySet");
	api.dict_set_string(req, "kCUPolicyBundleName", bundle);
	api.dict_set_int64(req, "kCUPolicyKeyDataAllowed", data_val);
	api.dict_set_int64(req, "kCUPolicyKeyWiFiAllowed", wifi_val);
	nz_xpc_object_t reply = api.conn_send_sync(conn, req);
	api.release(req);
	if (reply == NULL) return false;
	bool ok = false;
	if (api.get_type(reply) == api.type_dict) {
		int64_t perr = 0;
		if (api.dict_get_value(reply, "kPosixError") != NULL) {
			perr = api.dict_get_int64(reply, "kPosixError");
		}
		if (out_posix_err) *out_posix_err = perr;
		ok = (perr == 0);
	}
	api.release(reply);
	return ok;
}

static void *
nezha_net_policy_heal_thread(void *arg)
{
	(void)arg;
	@autoreleasepool {
		/* Phase 1: Snapshot WiFiBehavior==1 (GreenTea-denied) bundles BEFORE refreshing MobileGestalt */
		std::vector<std::string> ne_denied;
		size_t total_rules = 0;
		bool ne_found = false;
		for (int i = 0; i < 5; i++) {
			ne_found = nz_ne_collect_wifi_denied_bundles(NZ_NET_NE_PLIST_PATH, ne_denied, &total_rules);
			if (ne_found) break;
			sleep(1);
		}
		std::vector<std::string> saved_pending;
		(void)nz_net_pending_load(NZ_NET_PENDING_PATH, saved_pending);
		std::vector<std::string> pending = nz_net_merge_unique_sorted(ne_denied, saved_pending);
		if (!pending.empty()) {
			(void)nz_net_pending_save(NZ_NET_PENDING_PATH, pending);
		}
		nz_net_log(false, "phase1: ne_found=%d total_rules=%zu wifi_denied=%zu saved=%zu merged=%zu",
		           ne_found ? 1 : 0, total_rules, ne_denied.size(), saved_pending.size(), pending.size());

		/* Phase 2: Check MobileGestalt.plist RegionInfo (CH/A -> ZP/A rebuild) + preserve Dynamic Island */
		bool want_island = nz_net_want_island_this_boot();
		bool is_gt = false;
		bool island_updated = false;
		bool mg_refreshed = false;
		char reg_buf[32] = "?";

		NZNetMgStatus mg_st = NZ_NET_MG_NOT_READY;
		for (int sec = 0; sec < 30; sec++) {
			mg_st = nz_net_mg_inspect_and_patch(
			    NZ_NET_MG_CACHE_PATH, false, want_island, NZ_NET_TARGET_SUBTYPE,
			    &is_gt, &island_updated, reg_buf, sizeof(reg_buf));
			if (mg_st == NZ_NET_MG_READY) break;
			sleep(1);
		}
		nz_net_log(false, "phase2: mg_st=%d region=%s is_gt=%d want_island=%d",
		           (int)mg_st, reg_buf, is_gt ? 1 : 0, want_island ? 1 : 0);

		if (mg_st == NZ_NET_MG_READY && is_gt) {
			nz_net_log(false, "phase2: stale GreenTea region=%s detected; triggering MobileGestalt rebuild", reg_buf);
			(void)nz_net_mg_trigger_rebuild_xpc(15);
			sleep(1);
			(void)nz_net_mg_inspect_and_patch(
			    NZ_NET_MG_CACHE_PATH, false, want_island, NZ_NET_TARGET_SUBTYPE,
			    &is_gt, NULL, reg_buf, sizeof(reg_buf));

			if (is_gt) {
				nz_net_log(false, "phase2: region still %s after first rebuild; restarting MobileGestaltHelper + unlinking cache", reg_buf);
				const char *mgh[] = { "MobileGestaltHelper" };
				(void)nz_net_signal_daemons(mgh, 1);
				(void)unlink(NZ_NET_MG_CACHE_PATH);
				(void)unlink(NZ_NET_MG_CACHE_PATH ".rebuild");
				sleep(1);
				(void)nz_net_mg_trigger_rebuild_xpc(15);
				for (int sec = 0; sec < 20; sec++) {
					mg_st = nz_net_mg_inspect_and_patch(
					    NZ_NET_MG_CACHE_PATH, false, want_island, NZ_NET_TARGET_SUBTYPE,
					    &is_gt, NULL, reg_buf, sizeof(reg_buf));
					if (mg_st == NZ_NET_MG_READY) break;
					if (sec == 5) {
						int dummy_gt = -1, dummy_di = -1;
						char dummy_reg[32] = "?";
						nz_net_mg_query_live(&dummy_gt, &dummy_di, dummy_reg, sizeof(dummy_reg));
					}
					sleep(1);
				}
			}
			mg_refreshed = !is_gt;
			nz_net_log(false, "phase2: post-rebuild mg_st=%d region=%s is_gt=%d mg_refreshed=%d",
			           (int)mg_st, reg_buf, is_gt ? 1 : 0, mg_refreshed ? 1 : 0);
		}

		/* Ensure Dynamic Island CacheExtra keys are intact */
		if (mg_st == NZ_NET_MG_READY) {
			(void)nz_net_mg_inspect_and_patch(
			    NZ_NET_MG_CACHE_PATH, true, want_island, NZ_NET_TARGET_SUBTYPE,
			    &is_gt, &island_updated, reg_buf, sizeof(reg_buf));
		}

		if (mg_refreshed) {
			sleep(1);
			const char *daemons[] = { "CommCenter", "SpringBoard", "chronod", "mediaremoted" };
			(void)nz_net_signal_daemons(daemons, 4);
			sleep(3);
		} else if (island_updated) {
			sleep(1);
			const char *daemons[] = { "SpringBoard", "chronod", "mediaremoted" };
			(void)nz_net_signal_daemons(daemons, 3);
		}

		/* Phase 3: Unblock every pending bundle via CommCenter XPC kCUPolicySet */
		size_t unblocked = 0;
		size_t verified = 0;
		std::vector<std::string> failed;

		if (!pending.empty()) {
			nz_xpc_api_t xpc;
			if (!nz_xpc_load_api(xpc)) {
				nz_net_log(true, "ERROR: libxpc dlsym failed; keeping %zu pending bundles", pending.size());
				failed = pending;
			} else {
				dispatch_queue_t q = dispatch_queue_create("org.unixnu.nezha.netheal.xpc", DISPATCH_QUEUE_SERIAL);
				nz_xpc_object_t conn = nz_cc_xpc_connect(xpc, q);

				/* Wait up to 60s for CommCenter CellularUsagePolicyController to be ready */
				bool cc_ready = false;
				for (int sec = 0; sec < 60; sec++) {
					if (conn == NULL) conn = nz_cc_xpc_connect(xpc, q);
					if (conn != NULL) {
						int64_t dv = -1, wv = -1, perr = -1;
						if (nz_cc_xpc_get_policy(xpc, conn, pending[0].c_str(), &dv, &wv, &perr)) {
							cc_ready = true;
							nz_net_log(false, "phase3: CommCenter ready at t+%ds (probe %s data=%lld wifi=%lld)",
							           sec, pending[0].c_str(), (long long)dv, (long long)wv);
							break;
						}
						if (perr < 0) {
							/* Connection interrupted/invalid; recreate */
							xpc.conn_cancel(conn);
							xpc.release(conn);
							conn = NULL;
						}
					}
					sleep(1);
				}

				if (!cc_ready || conn == NULL) {
					nz_net_log(false, "phase3: CommCenter not ready after 60s");
					failed = pending;
				} else {
					for (const auto &bid : pending) {
						bool set_ok = false;
						int64_t last_err = -1;
						for (int attempt = 0; attempt < 5; attempt++) {
							if (conn == NULL) conn = nz_cc_xpc_connect(xpc, q);
							if (conn != NULL && nz_cc_xpc_set_policy(
							        xpc, conn, bid.c_str(),
							        NZ_CC_POLICY_ALWAYS_ALLOW, NZ_CC_POLICY_ALWAYS_ALLOW, &last_err)) {
								set_ok = true;
								break;
							}
							if (last_err < 0 && conn != NULL) {
								xpc.conn_cancel(conn);
								xpc.release(conn);
								conn = NULL;
							}
							sleep(1);
						}
						if (set_ok) {
							unblocked++;
							int64_t dv = -1, wv = -1, gerr = -1;
							bool get_ok = (conn != NULL) &&
							    nz_cc_xpc_get_policy(xpc, conn, bid.c_str(), &dv, &wv, &gerr);
							if (get_ok && dv == NZ_CC_POLICY_ALWAYS_ALLOW && wv == NZ_CC_POLICY_ALWAYS_ALLOW) {
								verified++;
							}
							nz_net_log(false, "phase3: unblocked %s (verify=%d data=%lld wifi=%lld)",
							           bid.c_str(), get_ok ? 1 : 0, (long long)dv, (long long)wv);
						} else {
							failed.push_back(bid);
							nz_net_log(false, "phase3: FAILED %s (posix_err=%lld)",
							           bid.c_str(), (long long)last_err);
						}
					}
				}
				if (conn != NULL) {
					xpc.conn_cancel(conn);
					xpc.release(conn);
				}
			}

			if (failed.empty()) {
				(void)unlink(NZ_NET_PENDING_PATH);
			} else {
				(void)nz_net_pending_save(NZ_NET_PENDING_PATH, failed);
			}
		} else {
			(void)unlink(NZ_NET_PENDING_PATH);
		}

		/* Phase 4: Re-verify networkextension.plist & live MobileGestalt answers */
		if (unblocked > 0) sleep(1);
		std::vector<std::string> remaining;
		(void)nz_ne_collect_wifi_denied_bundles(NZ_NET_NE_PLIST_PATH, remaining);
		int live_gt = -1, live_di = -1;
		char live_reg[32] = "?";
		nz_net_mg_query_live(&live_gt, &live_di, live_reg, sizeof(live_reg));

		nz_net_log(true,
		           "done: region=%s live_reg=%s green_tea=%d island=%d mg_refreshed=%d "
		           "island_updated=%d unblocked=%zu/%zu verified=%zu/%zu remaining_wifi_deny=%zu",
		           reg_buf, live_reg, live_gt, live_di, mg_refreshed ? 1 : 0,
		           island_updated ? 1 : 0, unblocked, pending.size(), verified, pending.size(),
		           remaining.size());

		/* One-shot post-boot Island safeguard ONLY when MobileGestalt was refreshed on this boot */
		if (mg_refreshed && want_island) {
			sleep(10);
			bool re_updated = false;
			(void)nz_net_mg_inspect_and_patch(
			    NZ_NET_MG_CACHE_PATH, true, true, NZ_NET_TARGET_SUBTYPE,
			    NULL, &re_updated, NULL, 0);
			if (re_updated) {
				nz_net_log(false, "phase4: re-applied Island CacheExtra after post-boot rebuild");
				const char *daemons[] = { "SpringBoard", "chronod", "mediaremoted" };
				(void)nz_net_signal_daemons(daemons, 3);
			}
		}
	}
	return NULL;
}

#endif /* !NEZHA_NET_HEAL_HOST_TEST */
#endif /* NEZHA_NET_HEAL_H */
