/*
 * inject_store26.m -- NX789J iOS 26.6.2 (23G90) Media Services / Weather / Store compatibility dylib.
 *
 * Strictly scoped by process name & loaded ObjC classes:
 *   1. AMS signing bridge -> local loopback sapd (http://127.0.0.1:8099/sign) for Weather & Store;
 *      also fast-returns NSPPrivateAccessTokenFetcher error when PAT proxy is unavailable (removes 30s stall).
 *   2. Store catalog & accountsd compatibility (AppStore / appstored / amsaccountsd / jetpackassetd /
 *      accountsd / itunesstored):
 *      - accountsd: one-shot ACDDatabaseInitializer _addiTunesStoreAccountType on daemon queue.
 *      - Storefront default fallback (143465-19,29 CN zh-Hans or /private/var/nezha_store/storefront.txt).
 *      - Deadlock guards for local account / storefront update / cookie sync / device type query.
 *      - CFNetwork AppSSO opt-out + HTTP/3 opt-out for amp-api/mzstatic TCP reliability.
 *      - Storefront apiToken capture + condvar-backed fetchMediaToken (AppStore only, zero timer spam).
 *      - Placeholder.mill iconArtwork -> sibling real artwork URL mapper on AMSURLResult data.
 *      - ISAMSBagShim absinthe-requests fallback rules for 2FA compatibility.
 *   3. akd compatibility: optional MSHookFunction protection-class mapping (akpu/SecAccessControl -> cku)
 *      strictly limited to akd so local keychain writes succeed without hardware passcode wrapping.
 *   4. passd compatibility (strictly scoped to passd only):
 *      - Prevents FinanceKit/CoreDataProvider.swift:34 SIGTRAP(5) crash when com.apple.financed
 *        is disabled under v56 CloudKit storm remediation (FKPaymentTransactionProcessor,
 *        PDMerchantTokenMetadataCache, PDFinanceSyncManager).
 *      - Disables PDCloudStoreContainer initialization via Apple's built-in
 *        _queue_canInitializeContainer gate (zero CKError 4097 storm against sunk cloudd).
 */
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sched.h>
#include <os/log.h>
#if __has_include(<mach-o/dyld-interposing.h>)
#include <mach-o/dyld-interposing.h>
#else
#if __has_feature(ptrauth_intrinsics) && __has_include(<ptrauth.h>)
#include <ptrauth.h>
#define __NEZHA_INTERPOSE_PTRAUTH(_rep, _orig, _field) \
    __ptrauth(ptrauth_key_process_independent_code, 1, \
        __builtin_ptrauth_string_discriminator("DYLD_INTERPOSE" __FILE_NAME__ #_rep #_orig "::" #_field))
#else
#define __NEZHA_INTERPOSE_PTRAUTH(_rep, _orig, _field)
#endif
#define DYLD_INTERPOSE(_replacement, _replacee) \
    __attribute__((used)) static struct { \
        const void *__NEZHA_INTERPOSE_PTRAUTH(_replacement, _replacee, replacement) replacement; \
        const void *__NEZHA_INTERPOSE_PTRAUTH(_replacement, _replacee, replacee) replacee; \
    } _interpose_##_replacee __attribute__((section("__DATA,__interpose,interposing"))) = { \
        (const void *)(unsigned long)&_replacement, \
        (const void *)(unsigned long)&_replacee \
    };
#endif

#include "redwood_anisette_util.h"

#define SAPD_SIGN_URL "http://127.0.0.1:6969/sign"
#define NEZHA_STORE_DIR "/private/var/nezha_store"
#define DEFAULT_STOREFRONT "143465-19,29"

static const char *const kAbsintheRequestsJSON =
    "[{\"criteria\":{\"path\":\"/buyProduct\",\"buyParams\":{\"addFunds\":\"true\"},\"host\":\"buy.itunes.apple.com\"},\"body\":true},"
    "{\"headers\":[\"X-Apple-I-Client-Time\"],\"criteria\":{\"regex\":\"^https://.*-?buy[.]itunes[.]apple[.]com.*/offers/device($|[?].*)\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://.*-?buy[.]itunes[.]apple[.]com/commerce/adoption/eligibility.*\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://.*-?buy[.]itunes[.]apple[.]com/WebObjects/MZFinance[.]woa/wa((/com[.]apple[.]jingle[.]app[.]finance[.]DirectAction)?)/adopt.*\"},\"body\":false,\"params\":[\"udid\",\"serial-no\"]},"
    "{\"criteria\":{\"regex\":\"^(http|https)://play[.]itunes[.]apple[.]com/WebObjects/MZPlay[.]woa/wa/eligibility/deviceAccountCheck.*\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://musicstatus[.]itunes[.]apple[.]com/v1/eligibility/deviceAccountCheck.*\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://mzstorekit(-sb)?[.]itunes[.]apple[.]com/inApps/v1/refund.*\"},\"body\":false,\"params\":[\"guid\"]},"
    "{\"criteria\":{\"path\":\"/v1/owl/signToken\",\"host\":\"news-client.apple.com\",\"params\":[\"udid\",\"serial-no\"]},\"body\":true},"
    "{\"criteria\":{\"path\":\"/account/reengagement/token/evaluate\"},\"body\":true},"
    "{\"criteria\":{\"path\":\"/adAttribution/reengagement/token/evaluate\"},\"body\":true},"
    "{\"criteria\":{\"regex\":\"^(http|https)://amp-api[.]apps-marketplace[.]apple[.]com/report/2/xp_app_install\"},\"body\":true}]";

static char g_proc[64] = "unknown";
static NSString *g_storefront = nil;
static bool g_is_appstore = false;
static bool g_is_appstored = false;
static bool g_is_store_proc = false;
static bool g_is_accountsd = false;
static bool g_is_appleaccountd = false;
static bool g_is_preferences = false;
static bool g_is_mobilesms = false;
static bool g_is_incallservice = false;
static bool g_is_icloud_daemon = false;
static bool g_is_passd = false;
static bool g_is_itunescloudd = false;
static bool g_is_fp_guard_only = false;
static bool g_is_weather_mescal = false;
static bool g_is_akd = false;
static bool g_is_mad = false;
static bool g_is_installd = false;
static bool g_needs_kc_compat = false;
static bool g_needs_fp_ipc_guard = false;
static bool g_fp_force_probe = false;
static volatile uint32_t g_kc_downgrade_cnt = 0u;
static volatile uint32_t g_kc_retry_cnt = 0u;
static void rw_ensure_proc_flags(void);
static volatile int g_itunescloudd_all_done = 0;
static volatile int g_fp_guard_only_all_done = 0;
static volatile int g_weather_mescal_all_done = 0;
static volatile int g_mobilesms_all_done = 0;
static volatile int g_incallservice_all_done = 0;

/* BEGIN RW_V54_AUTH_LOGIC */
typedef enum {
	RW_APS_ACTION_PASSTHROUGH = 0,
	RW_APS_ACTION_FAST_NIL = 1,
} rw_aps_action_t;

typedef enum {
	RW_AA_PROV_PASSTHROUGH = 0,
	RW_AA_PROV_NIL_NO_DSID = 1,
	RW_AA_PROV_RELAY_DICT = 2,
} rw_aa_prov_action_t;

typedef enum {
	RW_AMS_ANI_PASSTHROUGH = 0,
	RW_AMS_ANI_TYPE1_MD = 1,
	RW_AMS_ANI_TYPE2_AMD = 2,
} rw_ams_ani_mode_t;

typedef enum {
	RW_AMS_MD_PASSTHROUGH = 0,
	RW_AMS_MD_RETURN_HEADERS = 1,
	RW_AMS_MD_RETURN_EMPTY = 2,
} rw_ams_md_http_action_t;

static inline rw_aps_action_t
rw_akd_aps_token_decide(bool in_probe, bool has_ivars, bool has_queue, bool has_conn, bool has_token)
{
	if (in_probe || !has_ivars || !has_queue) {
		return RW_APS_ACTION_PASSTHROUGH;
	}
	if (has_conn && has_token) {
		return RW_APS_ACTION_PASSTHROUGH;
	}
	return RW_APS_ACTION_FAST_NIL;
}

static inline rw_aa_prov_action_t
rw_aa_dev_prov_decide(bool anisette_enabled, bool has_dsid_ivar, bool dsid_nonnil,
    size_t mid_len, size_t otp_len)
{
	if (!anisette_enabled) {
		return RW_AA_PROV_PASSTHROUGH;
	}
	if (has_dsid_ivar && !dsid_nonnil) {
		return RW_AA_PROV_NIL_NO_DSID;
	}
	if (mid_len > 0 && otp_len > 0) {
		return RW_AA_PROV_RELAY_DICT;
	}
	return RW_AA_PROV_PASSTHROUGH;
}

static inline bool
rw_aa_should_skip_absinthe(bool anisette_enabled, bool has_completion)
{
	return anisette_enabled && has_completion;
}

static inline bool
rw_proc_is_icloud_daemon(const char *proc)
{
	if (proc == NULL) {
		return false;
	}
	return strcmp(proc, "cloudd") == 0 ||
	    strcmp(proc, "ind") == 0 ||
	    strcmp(proc, "cdpd") == 0 ||
	    strcmp(proc, "bird") == 0 ||
	    strcmp(proc, "dataaccessd") == 0 ||
	    strcmp(proc, "familycircled") == 0 ||
	    strcmp(proc, "cloudphotod") == 0 ||
	    strcmp(proc, "com.apple.sbd") == 0 ||
	    strcmp(proc, "featureaccessd") == 0 ||
	    strcmp(proc, "findmylocated") == 0 ||
	    strcmp(proc, "fmflocatord") == 0 ||
	    strcmp(proc, "maild") == 0 ||
	    strcmp(proc, "sharingd") == 0;
}

static inline bool
rw_proc_wants_aa_hooks(const char *proc)
{
	if (proc == NULL) {
		return false;
	}
	return strcmp(proc, "Preferences") == 0 ||
	    strcmp(proc, "appleaccountd") == 0 ||
	    strcmp(proc, "accountsd") == 0 ||
	    rw_proc_is_icloud_daemon(proc);
}

static inline bool
rw_proc_wants_icloud_net_pair_hooks(const char *proc)
{
	return rw_proc_wants_aa_hooks(proc);
}

static inline bool
rw_proc_is_preferences_only(const char *proc)
{
	return proc != NULL && strcmp(proc, "Preferences") == 0;
}

static inline bool
rw_proc_is_passd_only(const char *proc)
{
	return proc != NULL && strcmp(proc, "passd") == 0;
}

static inline __attribute__((unused)) bool
rw_proc_is_itunescloudd_only(const char *proc)
{
	return proc != NULL && strcmp(proc, "itunescloudd") == 0;
}

static inline rw_ams_ani_mode_t
rw_ams_anisette_decide(bool anisette_enabled, long type)
{
	if (!anisette_enabled) {
		return RW_AMS_ANI_PASSTHROUGH;
	}
	if (type == 2L) {
		return RW_AMS_ANI_TYPE2_AMD;
	}
	if (type == 1L) {
		return RW_AMS_ANI_TYPE1_MD;
	}
	return RW_AMS_ANI_PASSTHROUGH;
}

static inline bool
rw_fp_should_accept_verify(bool is_stub)
{
	return is_stub;
}

static inline rw_ams_md_http_action_t
rw_ams_md_http_decide(long http_status, bool has_mid, bool has_otp)
{
	if (http_status == 200L && has_mid && has_otp) {
		return RW_AMS_MD_RETURN_HEADERS;
	}
	if (http_status == 404L) {
		return RW_AMS_MD_RETURN_EMPTY;
	}
	return RW_AMS_MD_PASSTHROUGH;
}

static inline bool
rw_ams_rp_rate_allow(int64_t last_ts, int64_t now_ts, int64_t window_sec)
{
	if (window_sec <= 0) {
		return true;
	}
	if (last_ts == 0) {
		return true;
	}
	if (now_ts < last_ts) {
		return true;
	}
	return (now_ts - last_ts) >= window_sec;
}

static inline bool
rw_ams_prov_task_should_relay(bool loopback_enabled, long type, uint64_t dsid, size_t data_len)
{
	if (!loopback_enabled || data_len == 0u) {
		return false;
	}
	if (type == 2L) {
		return true;
	}
	if (type == 1L && dsid > 0ULL && dsid != UINT64_MAX && dsid != (UINT64_MAX - 1ULL)) {
		return true;
	}
	return false;
}

typedef enum {
	RW_LOCAL_ACCT_PASSTHROUGH = 0,
	RW_LOCAL_ACCT_PROMISE_LOCAL = 1,
} rw_local_acct_action_t;

static inline rw_local_acct_action_t
rw_store_acct_for_media_decide(bool has_local_acct, bool has_promise_cls)
{
	return (has_local_acct && has_promise_cls)
	    ? RW_LOCAL_ACCT_PROMISE_LOCAL
	    : RW_LOCAL_ACCT_PASSTHROUGH;
}

static inline bool
rw_kbsync_sanitize_hw_guid(const char *raw, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (raw == NULL || out == NULL || cap < 41u) {
		return false;
	}
	size_t n = 0u;
	for (size_t i = 0u; raw[i] != '\0'; i++) {
		if (i >= 64u) {
			out[0] = '\0';
			return false;
		}
		unsigned char c = (unsigned char)raw[i];
		if (c == '-' || c == ':') {
			continue;
		}
		if (c >= '0' && c <= '9') {
			if (n >= 40u) {
				out[0] = '\0';
				return false;
			}
			out[n++] = (char)c;
		} else if (c >= 'a' && c <= 'f') {
			if (n >= 40u) {
				out[0] = '\0';
				return false;
			}
			out[n++] = (char)c;
		} else if (c >= 'A' && c <= 'F') {
			if (n >= 40u) {
				out[0] = '\0';
				return false;
			}
			out[n++] = (char)(c + ('a' - 'A'));
		} else {
			out[0] = '\0';
			return false;
		}
	}
	if (n != 12u && n != 40u) {
		out[0] = '\0';
		return false;
	}
	out[n] = '\0';
	return true;
}

/*
 * passd CoreData financed XPC store redirect decision:
 * Strictly matches g_is_passd && store_type == "NSXPCStore" &&
 * xpc_service_name has prefix "com.apple.financed." (e.g. "com.apple.financed.service.coredatastore").
 * Never touches passd's own SQLite stores or any non-passd process.
 */
static inline bool
rw_passd_should_redirect_xpc_store(bool is_passd, const char *store_type, const char *xpc_service_name)
{
	static const char k_xpc_type[] = "NSXPCStore";
	static const char k_fin_prefix[] = "com.apple.financed.";
	if (!is_passd || store_type == NULL || xpc_service_name == NULL) {
		return false;
	}
	if (strcmp(store_type, k_xpc_type) != 0) {
		return false;
	}
	return strncmp(xpc_service_name, k_fin_prefix, sizeof(k_fin_prefix) - 1u) == 0;
}

/*
 * v58-wave4: Reverse Push (APSR) disable + synchronous NSBundle post-load rehook helpers.
 * - 23G90 -[AMSURLProtocolHandler shouldEnableReversePushForTask:] (0x1933ac410) checks
 *   +[AMSDefaults reversePushEnabled] == 2 (AMSDefaultsReversePushDisabled) and immediately
 *   returns [AMSPromise promiseWithResult:[AMSBoolean booleanWithBool:NO]], avoiding the
 *   35.34s Connection APSR timeout against unprovisioned apsd on buyProduct.
 * - On iOS 26.6.2 dyld4, _dyld_register_func_for_add_image fires for lazily dlopen'd
 *   AppleMediaServices BEFORE libobjc map_images registers its ObjC classes. Bumping an
 *   atomic image epoch in rw_image_added and re-running rw_install_all_objc_hooks()
 *   synchronously after NSBundle -load / -loadAndReturnError: / -principalClass guarantees
 *   accountsd hooks install before a single line of AMSAccountAuthenticationPlugin executes.
 */
#define RW_AMS_REVERSE_PUSH_DISABLED 2L

static inline bool
rw_ams_should_disable_reverse_push(bool is_store_proc)
{
	return is_store_proc;
}

static inline long
rw_ams_reverse_push_override(bool is_store_proc)
{
	return is_store_proc ? RW_AMS_REVERSE_PUSH_DISABLED : 0L;
}

static inline bool
rw_bundle_load_needs_rehook(bool load_ok, uint32_t epoch_before, uint32_t epoch_after)
{
	return load_ok && (epoch_before != epoch_after);
}

static inline bool
rw_image_base_wants_rehook(bool is_passd, bool is_preferences, const char *base)
{
	if (base == NULL || base[0] == '\0') {
		return false;
	}
	if (is_passd) {
		return strcmp(base, "CoreData") == 0 ||
		    strcmp(base, "FinanceKit") == 0 ||
		    strcmp(base, "FinanceDaemon") == 0;
	}
	if (is_preferences) {
		return strcmp(base, "AppleAccount") == 0 ||
		    strcmp(base, "AuthKit") == 0 ||
		    strcmp(base, "AuthKitUI") == 0 ||
		    strcmp(base, "ACSEFoundation") == 0 ||
		    strcmp(base, "RemoteUI") == 0 ||
		    strcmp(base, "MobileBackup") == 0 ||
		    strcmp(base, "AboutSettings") == 0;
	}
	return strcmp(base, "NetworkServiceProxy") == 0 ||
	    strcmp(base, "AppleMediaServices") == 0 ||
	    strcmp(base, "AMSAccountAuthenticationPlugin") == 0 ||
	    strcmp(base, "AMSAccountNotificationPlugin") == 0 ||
	    strcmp(base, "AppStoreDaemon") == 0 ||
	    strcmp(base, "AccountsDaemon") == 0 ||
	    strcmp(base, "AuthKit") == 0 ||
	    strcmp(base, "AppleAccount") == 0 ||
	    strcmp(base, "AppleIDAuthSupport") == 0 ||
	    strcmp(base, "IDS") == 0 ||
	    strcmp(base, "MobileBackup") == 0 ||
	    strcmp(base, "StoreServices") == 0 ||
	    strcmp(base, "iTunesStore") == 0;
}

/*
 * v58-wave6a: appstored DownloadDispatch plaintext IPA fallback helpers (Path B).
 * 23G90 iOS buyProduct returns FairPlay-wrapped dpInfo v1 ("hi32", 112B/512B encrypted
 * blocks) which cannot be decrypted without hardware FairPlay silicon. Querying
 * downloaddispatch.itunes.apple.com (Configurator/2.18 UA + paired kbsync/guid6/serial)
 * yields the exact same IPA without dpInfo so appstored skips DecryptDataConsumer and
 * StreamingUnzipService extracts cleanly via non-streamable ZIP passthrough.
 */
static inline int
rw_dd_ascii_tolower(int c)
{
	return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static inline bool
rw_dd_has_suffix_ci(const char *s, size_t slen, const char *suffix)
{
	size_t suflen;
	if (s == NULL || suffix == NULL) {
		return false;
	}
	suflen = strlen(suffix);
	if (slen < suflen) {
		return false;
	}
	for (size_t i = 0u; i < suflen; i++) {
		if (rw_dd_ascii_tolower((unsigned char)s[slen - suflen + i]) !=
		    rw_dd_ascii_tolower((unsigned char)suffix[i])) {
			return false;
		}
	}
	return true;
}

static inline bool
rw_dd_str_eq_ci(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	while (*a != '\0' && *b != '\0') {
		if (rw_dd_ascii_tolower((unsigned char)*a) !=
		    rw_dd_ascii_tolower((unsigned char)*b)) {
			return false;
		}
		a++;
		b++;
	}
	return *a == '\0' && *b == '\0';
}

static inline int
rw_dd_hex_nibble(unsigned char c)
{
	if (c >= '0' && c <= '9') return (int)(c - '0');
	if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
	if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
	return -1;
}

static inline bool
rw_dd_parse_guid6_hex(const char *raw, uint8_t hw6_out[6], char upper12_out[13])
{
	static const char k_hex[] = "0123456789ABCDEF";
	uint8_t nibbles[12];
	size_t n = 0u;

	if (upper12_out != NULL) {
		upper12_out[0] = '\0';
	}
	if (raw == NULL) {
		return false;
	}
	for (size_t i = 0u; raw[i] != '\0'; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (i >= 32u) {
			return false;
		}
		if (c == ':' || c == '-') {
			continue;
		}
		int v = rw_dd_hex_nibble(c);
		if (v < 0 || n >= 12u) {
			return false;
		}
		nibbles[n++] = (uint8_t)v;
	}
	if (n != 12u) {
		return false;
	}
	for (size_t i = 0u; i < 6u; i++) {
		uint8_t b = (uint8_t)((nibbles[i * 2u] << 4) | nibbles[i * 2u + 1u]);
		if (hw6_out != NULL) {
			hw6_out[i] = b;
		}
		if (upper12_out != NULL) {
			upper12_out[i * 2u] = k_hex[b >> 4];
			upper12_out[i * 2u + 1u] = k_hex[b & 0x0fu];
		}
	}
	if (upper12_out != NULL) {
		upper12_out[12] = '\0';
	}
	return true;
}

static inline void
rw_dd_build_serial_bytes(const uint8_t hw6[6], uint8_t out9[9])
{
	static const uint8_t k_prefix[5] = { 0x54u, 0xc8u, 0xb0u, 0xa9u, 0x88u };
	if (hw6 == NULL || out9 == NULL) {
		return;
	}
	memcpy(out9, k_prefix, 5u);
	memcpy(out9 + 5u, hw6 + 2u, 4u);
}

static inline bool
rw_kbsync_select_hw_mode(const char *raw_guid, bool force_store_guid, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (force_store_guid) {
		return false;
	}
	return rw_kbsync_sanitize_hw_guid(raw_guid, out, cap);
}

static inline bool
rw_dd_should_rewrite_package_ex(bool is_appstored, bool loopback_enabled,
    size_t dp_info_len, bool is_delta, uint64_t item_id)
{
	return is_appstored && loopback_enabled && (dp_info_len > 0u || is_delta) && item_id > 0ULL;
}

static inline bool
rw_dd_should_rewrite_package(bool is_appstored, bool loopback_enabled,
    size_t dp_info_len, uint64_t item_id)
{
	return rw_dd_should_rewrite_package_ex(is_appstored, loopback_enabled, dp_info_len, false, item_id);
}

static inline bool
rw_appstored_should_clear_missing_sinf(bool is_appstored, bool orig_missing,
    bool is_placeholder, uint64_t store_item_id)
{
	return is_appstored && orig_missing && !is_placeholder && store_item_id > 0ULL;
}

static inline bool
rw_dd_header_value_safe(const char *val, size_t max_len)
{
	size_t len = 0u;
	if (val == NULL || val[0] == '\0' || max_len == 0u) {
		return false;
	}
	for (; val[len] != '\0'; len++) {
		unsigned char c = (unsigned char)val[len];
		if (len >= max_len || c < 0x20u || c == 0x7fu) {
			return false;
		}
	}
	return len > 0u;
}

static inline bool
rw_dd_cookie_host_allowed(const char *host)
{
	size_t len;
	if (!rw_dd_header_value_safe(host, 255u)) {
		return false;
	}
	len = strlen(host);
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)host[i];
		if (c == ' ' || c == '@' || c == ':' || c == '/' || c == '?' || c == '#') {
			return false;
		}
	}
	if (rw_dd_str_eq_ci(host, "itunes.apple.com") ||
	    rw_dd_str_eq_ci(host, "apps.apple.com")) {
		return true;
	}
	return (len > 17u && rw_dd_has_suffix_ci(host, len, ".itunes.apple.com")) ||
	    (len > 15u && rw_dd_has_suffix_ci(host, len, ".apps.apple.com"));
}

static inline bool
rw_dd_is_buy_host(const char *host)
{
	size_t len;
	if (!rw_dd_cookie_host_allowed(host)) {
		return false;
	}
	len = strlen(host);
	if (rw_dd_str_eq_ci(host, "buy.itunes.apple.com")) {
		return true;
	}
	/* Allow pod-prefixed pXX-buy.itunes.apple.com (alnum prefix only) */
	if (len <= 21u || len > 64u || !rw_dd_has_suffix_ci(host, len, "-buy.itunes.apple.com")) {
		return false;
	}
	size_t pfx_len = len - 21u;
	for (size_t i = 0u; i < pfx_len; i++) {
		unsigned char c = (unsigned char)host[i];
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9');
		if (!ok) {
			return false;
		}
	}
	return true;
}

static inline bool
rw_dd_validate_asset(const char *url, size_t dp_info_len, uint64_t file_size)
{
	size_t len;
	const char *host_start;
	const char *host_end;
	size_t host_len;

	(void)file_size;
	if (dp_info_len != 0u || url == NULL) {
		return false;
	}
	if (strncmp(url, "https://", 8u) != 0) {
		return false;
	}
	len = strlen(url);
	if (len <= 10u || len > 16384u) {
		return false;
	}
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)url[i];
		if (c < 0x20u || c == 0x7fu || c == '\\' || c == '#') {
			return false;
		}
	}
	host_start = url + 8u;
	host_end = host_start;
	while (*host_end != '\0' && *host_end != '/' && *host_end != '?') {
		unsigned char c = (unsigned char)*host_end;
		if (c == '@' || c == ':' || c == ' ' || c == '%') {
			return false;
		}
		host_end++;
	}
	host_len = (size_t)(host_end - host_start);
	if (host_len == 0u || host_len > 255u) {
		return false;
	}
	return (host_len > 10u && rw_dd_has_suffix_ci(host_start, host_len, ".apple.com")) ||
	    (host_len > 14u && rw_dd_has_suffix_ci(host_start, host_len, ".cdn-apple.com")) ||
	    (host_len > 12u && rw_dd_has_suffix_ci(host_start, host_len, ".mzstatic.com"));
}

/*
 * v58-wave13: Realistic disk_usage estimator (1.5x compressed IPA or Apple uncompressedSize,
 * preserving monotonicity against existing_disk_usage & overflow safety). Avoids 3x phantom
 * inflation (823.6 MB for a 274.5 MB IPA) triggering false "insufficient storage" on 5.5 GiB /var.
 */
static inline uint64_t
rw_dd_compute_disk_usage_ex(uint64_t existing_disk_usage, uint64_t file_size, uint64_t uncompressed_size)
{
	uint64_t half = file_size / 2ULL;
	uint64_t est = (file_size <= (UINT64_MAX - half)) ? (file_size + half) : UINT64_MAX;
	uint64_t need = (uncompressed_size > est) ? uncompressed_size : est;
	return existing_disk_usage > need ? existing_disk_usage : need;
}

static inline uint64_t
rw_dd_compute_disk_usage(uint64_t existing_disk_usage, uint64_t file_size)
{
	return rw_dd_compute_disk_usage_ex(existing_disk_usage, file_size, 0ULL);
}

#define RW_STORE_LOG_MAX_BYTES 65536u
#define RW_STORE_LOG_TAIL_KEEP_BYTES 32768u

typedef enum {
	RW_STORE_LOG_SKIP = 0,
	RW_STORE_LOG_APPEND = 1,
	RW_STORE_LOG_ROTATE_KEEP_TAIL = 2,
} rw_store_log_action_t;

static inline bool
rw_store_log_should_tee(bool is_appstored, size_t cur_size, size_t line_len, size_t max_bytes)
{
	return is_appstored && line_len > 0u && max_bytes > 0u &&
	    cur_size <= max_bytes && line_len <= (max_bytes - cur_size);
}

static inline __attribute__((unused)) rw_store_log_action_t
rw_store_log_plan_write(bool is_appstored, size_t cur_size, size_t line_len, size_t max_bytes)
{
	if (!is_appstored || line_len == 0u || max_bytes == 0u || line_len > max_bytes) {
		return RW_STORE_LOG_SKIP;
	}
	if (cur_size <= max_bytes && line_len <= (max_bytes - cur_size)) {
		return RW_STORE_LOG_APPEND;
	}
	return RW_STORE_LOG_ROTATE_KEEP_TAIL;
}

static inline __attribute__((unused)) size_t
rw_store_log_tail_offset(const uint8_t *buf, size_t len, size_t keep_max)
{
	if (buf == NULL || len == 0u || keep_max == 0u) {
		return len;
	}
	if (len <= keep_max) {
		return 0u;
	}
	size_t start = len - keep_max;
	for (size_t i = start; i < len; i++) {
		if (buf[i] == '\n') {
			return i + 1u;
		}
	}
	return start;
}

static inline bool
rw_store_log_should_reset_on_init(bool is_appstored, int64_t file_mtime, int64_t boot_sec,
    size_t file_size, size_t max_bytes)
{
	if (!is_appstored) {
		return false;
	}
	if (max_bytes == 0u || file_size >= max_bytes) {
		return true;
	}
	if (boot_sec <= 0 || file_mtime <= 0) {
		return true;
	}
	return file_mtime < boot_sec;
}

/*
 * v58-wave9: Pod host derivation, cookie domain matching, strict redirect allowlist,
 * and zero-PII diagnostic key/message sanitizers for appstored Path B plaintext IPA fallback.
 */
static inline bool
rw_dd_build_pod_buy_host(const char *pod_raw, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (pod_raw == NULL || out == NULL || cap < 26u) {
		return false;
	}
	while (*pod_raw == ' ' || *pod_raw == '\t') {
		pod_raw++;
	}
	if (*pod_raw == 'p' || *pod_raw == 'P') {
		pod_raw++;
	}
	char digits[6];
	size_t nd = 0u;
	while (*pod_raw >= '0' && *pod_raw <= '9') {
		if (nd >= 4u) {
			return false;
		}
		digits[nd++] = *pod_raw++;
	}
	while (*pod_raw == ' ' || *pod_raw == '\t') {
		pod_raw++;
	}
	if (nd == 0u || digits[0] == '0' || *pod_raw != '\0') {
		return false;
	}
	digits[nd] = '\0';
	static const char k_sfx[] = "-buy.itunes.apple.com";
	size_t need = 1u + nd + sizeof(k_sfx);
	if (need > cap) {
		return false;
	}
	out[0] = 'p';
	memcpy(out + 1u, digits, nd);
	memcpy(out + 1u + nd, k_sfx, sizeof(k_sfx));
	return rw_dd_is_buy_host(out);
}

static inline void
rw_dd_extract_pod_tag(const char *buy_host, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) {
		return;
	}
	out[0] = '\0';
	if (buy_host == NULL || !rw_dd_is_buy_host(buy_host)) {
		if (cap >= 5u) {
			memcpy(out, "none", 5u);
		}
		return;
	}
	if (rw_dd_str_eq_ci(buy_host, "buy.itunes.apple.com")) {
		if (cap >= 4u) {
			memcpy(out, "buy", 4u);
		}
		return;
	}
	size_t len = strlen(buy_host);
	size_t pfx_len = (len > 21u) ? (len - 21u) : 0u;
	if (pfx_len == 0u || pfx_len >= cap || pfx_len > 12u) {
		if (cap >= 5u) {
			memcpy(out, "none", 5u);
		}
		return;
	}
	for (size_t i = 0u; i < pfx_len; i++) {
		out[i] = (char)rw_dd_ascii_tolower((unsigned char)buy_host[i]);
	}
	out[pfx_len] = '\0';
}

static inline bool
rw_dd_cookie_domain_matches_host(const char *cookie_domain, const char *target_host)
{
	if (cookie_domain == NULL || target_host == NULL) {
		return false;
	}
	if (*cookie_domain == '.') {
		cookie_domain++;
	}
	if (!rw_dd_header_value_safe(cookie_domain, 255u) ||
	    !rw_dd_cookie_host_allowed(target_host)) {
		return false;
	}
	size_t dlen = strlen(cookie_domain);
	size_t hlen = strlen(target_host);
	/* Restrict cookie domains to apple.com / *.apple.com */
	bool is_apple = rw_dd_str_eq_ci(cookie_domain, "apple.com") ||
	    (dlen > 10u && rw_dd_has_suffix_ci(cookie_domain, dlen, ".apple.com"));
	if (!is_apple || hlen < dlen) {
		return false;
	}
	if (hlen == dlen) {
		return rw_dd_str_eq_ci(target_host, cookie_domain);
	}
	return target_host[hlen - dlen - 1u] == '.' &&
	    rw_dd_has_suffix_ci(target_host, hlen, cookie_domain);
}

static inline bool
rw_dd_redirect_url_allowed(const char *url, char *host_out, size_t host_cap)
{
	if (host_out != NULL && host_cap > 0u) {
		host_out[0] = '\0';
	}
	if (url == NULL || strncmp(url, "https://", 8u) != 0) {
		return false;
	}
	size_t len = strlen(url);
	if (len <= 12u || len > 2048u) {
		return false;
	}
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)url[i];
		if (c <= 0x20u || c == 0x7fu || c == '\\' || c == '#') {
			return false;
		}
	}
	const char *h0 = url + 8u;
	const char *h1 = h0;
	while (*h1 != '\0' && *h1 != '/' && *h1 != '?') {
		unsigned char c = (unsigned char)*h1;
		if (c == '@' || c == ':' || c == '%') {
			return false;
		}
		h1++;
	}
	size_t hlen = (size_t)(h1 - h0);
	if (hlen == 0u || hlen >= 256u || *h1 != '/') {
		return false;
	}
	char host[256];
	for (size_t i = 0u; i < hlen; i++) {
		host[i] = (char)rw_dd_ascii_tolower((unsigned char)h0[i]);
	}
	host[hlen] = '\0';

	const char *p0 = h1;
	const char *p1 = p0;
	while (*p1 != '\0' && *p1 != '?') {
		if (*p1 == '%') {
			return false;
		}
		p1++;
	}
	size_t plen = (size_t)(p1 - p0);
	if (plen == 0u || plen >= 256u) {
		return false;
	}
	char path[256];
	memcpy(path, p0, plen);
	path[plen] = '\0';

	bool ok = false;
	if (strcmp(host, "downloaddispatch.itunes.apple.com") == 0) {
		ok = strcmp(path, "/WebObjects/DownloadDispatch.woa/wa/ent/download") == 0 ||
		    strcmp(path, "/ent/download") == 0 ||
		    strcmp(path, "/r/redownload") == 0 ||
		    strcmp(path, "/up/updateProduct") == 0;
	} else if (rw_dd_is_buy_host(host)) {
		ok = strcmp(path, "/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct") == 0 ||
		    strcmp(path, "/WebObjects/MZFinance.woa/wa/redownloadProduct") == 0 ||
		    strcmp(path, "/WebObjects/MZFinance.woa/wa/buyProduct") == 0 ||
		    strcmp(path, "/WebObjects/MZBuy.woa/wa/buyProduct") == 0;
	}
	if (ok && host_out != NULL && host_cap > hlen) {
		memcpy(host_out, host, hlen + 1u);
	}
	return ok;
}

static inline bool
rw_dd_is_mzat_cookie_name(const char *name)
{
	if (name == NULL) {
		return false;
	}
	size_t len = strlen(name);
	size_t dpos = 0u;
	if (len >= 8u &&
	    rw_dd_ascii_tolower((unsigned char)name[0]) == 'm' &&
	    rw_dd_ascii_tolower((unsigned char)name[1]) == 'z' &&
	    name[2] == '_' &&
	    rw_dd_ascii_tolower((unsigned char)name[3]) == 'a' &&
	    rw_dd_ascii_tolower((unsigned char)name[4]) == 't') {
		if (name[5] == '0' && name[6] == '-') {
			dpos = 7u;
		} else if (len >= 11u && name[5] == '_' &&
		    rw_dd_ascii_tolower((unsigned char)name[6]) == 's' &&
		    rw_dd_ascii_tolower((unsigned char)name[7]) == 's' &&
		    rw_dd_ascii_tolower((unsigned char)name[8]) == 'l' &&
		    name[9] == '-') {
			dpos = 10u;
		}
	}
	if (dpos == 0u || dpos >= len) {
		return false;
	}
	for (size_t i = dpos; i < len; i++) {
		if (name[i] < '0' || name[i] > '9') {
			return false;
		}
	}
	return true;
}

static inline bool
rw_dd_is_safe_diag_key(const char *key)
{
	static const char *const k_safe[] = {
		"failureType", "customerMessage", "status", "jingleDocType",
		"songList", "downloads", "dialog", "action", "metrics",
		"errorNumber", "cancel-purchase-batch", "pings",
		"is-purchased-redownload", "dsPersonId", "keybag",
		"m-allowed", "subscriptions", "page-data",
	};
	if (key == NULL || key[0] == '\0') {
		return false;
	}
	for (size_t i = 0u; i < sizeof(k_safe) / sizeof(k_safe[0]); i++) {
		if (strcmp(key, k_safe[i]) == 0) {
			return true;
		}
	}
	return false;
}

static inline void
rw_dd_sanitize_customer_msg(const char *raw, char *out, size_t cap)
{
	if (out == NULL || cap == 0u) {
		return;
	}
	out[0] = '\0';
	if (raw == NULL || raw[0] == '\0') {
		if (cap >= 5u) {
			memcpy(out, "none", 5u);
		}
		return;
	}
	size_t max_out = cap - 1u;
	if (max_out > 64u) {
		max_out = 64u;
	}
	size_t opos = 0u;
	bool saw_non_ascii = false;
	const char *p = raw;
	while (*p != '\0' && opos < max_out) {
		while (*p != '\0' && ((unsigned char)*p <= 0x20u || (unsigned char)*p >= 0x7fu)) {
			if ((unsigned char)*p >= 0x80u) {
				saw_non_ascii = true;
			}
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *t0 = p;
		size_t digits = 0u;
		size_t letters = 0u;
		size_t tok_chars = 0u;
		bool redact = false;
		while (*p != '\0' && (unsigned char)*p > 0x20u && (unsigned char)*p < 0x7fu) {
			unsigned char c = (unsigned char)*p;
			if (c == '@' || c == '=' || c == ';' || c == '"' || c == '\'' || c == '\\') {
				redact = true;
			}
			if (c >= '0' && c <= '9') {
				digits++;
			} else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
				letters++;
			}
			tok_chars++;
			p++;
		}
		size_t tlen = (size_t)(p - t0);
		if (tlen >= 3u) {
			for (size_t j = 0u; j + 2u < tlen; j++) {
				if (t0[j] == ':' && t0[j + 1u] == '/' && t0[j + 2u] == '/') {
					redact = true;
					break;
				}
			}
		}
		if (digits >= 8u || (tok_chars >= 20u && ((digits > 0u && letters > 0u) || tok_chars >= 24u))) {
			redact = true;
		}
		if (opos > 0u) {
			if (opos + 1u >= max_out) {
				break;
			}
			out[opos++] = ' ';
		}
		if (redact) {
			if (opos + 3u > max_out) {
				break;
			}
			out[opos++] = '<';
			out[opos++] = 'R';
			out[opos++] = '>';
		} else {
			for (size_t j = 0u; j < tlen && opos < max_out; j++) {
				unsigned char c = (unsigned char)t0[j];
				out[opos++] = (c >= 0x20u && c < 0x7fu) ? (char)c : '?';
			}
		}
	}
	if (opos == 0u) {
		if (saw_non_ascii && cap >= 10u) {
			memcpy(out, "non_ascii", 10u);
		} else if (cap >= 5u) {
			memcpy(out, "none", 5u);
		}
		return;
	}
	out[opos] = '\0';
}

/*
 * v58-wave11: Session-bound GUID (12-hex MAC or 40-hex iOS deviceGUID) parser,
 * winning buyProduct auth-header & structural body-key allowlists (zero PII).
 */
static inline bool
rw_dd_parse_hw_tail4_hex(const char *raw, uint8_t tail4_out[4], char clean_out[41], size_t *hex_len_out)
{
	static const char k_hex[] = "0123456789ABCDEF";
	uint8_t nibbles[40];
	size_t n = 0u;

	if (clean_out != NULL) {
		clean_out[0] = '\0';
	}
	if (hex_len_out != NULL) {
		*hex_len_out = 0u;
	}
	if (raw == NULL) {
		return false;
	}
	for (size_t i = 0u; raw[i] != '\0'; i++) {
		unsigned char c = (unsigned char)raw[i];
		if (i >= 64u) {
			return false;
		}
		if (c == ':' || c == '-') {
			continue;
		}
		int v = rw_dd_hex_nibble(c);
		if (v < 0 || n >= 40u) {
			return false;
		}
		nibbles[n++] = (uint8_t)v;
	}
	if (n != 12u && n != 24u && n != 32u && n != 40u) {
		return false;
	}
	size_t nbytes = n / 2u;
	for (size_t i = 0u; i < nbytes; i++) {
		uint8_t b = (uint8_t)((nibbles[i * 2u] << 4) | nibbles[i * 2u + 1u]);
		if (clean_out != NULL) {
			clean_out[i * 2u] = k_hex[b >> 4];
			clean_out[i * 2u + 1u] = k_hex[b & 0x0fu];
		}
		if (tail4_out != NULL && i >= (nbytes - 4u)) {
			tail4_out[i - (nbytes - 4u)] = b;
		}
	}
	if (clean_out != NULL) {
		clean_out[n] = '\0';
	}
	if (hex_len_out != NULL) {
		*hex_len_out = n;
	}
	return true;
}

static inline void
rw_dd_build_serial_bytes_tail4(const uint8_t tail4[4], uint8_t out9[9])
{
	static const uint8_t k_prefix[5] = { 0x54u, 0xc8u, 0xb0u, 0xa9u, 0x88u };
	if (tail4 == NULL || out9 == NULL) {
		return;
	}
	memcpy(out9, k_prefix, 5u);
	memcpy(out9 + 5u, tail4, 4u);
}

static inline bool
rw_dd_is_buy_product_path(const char *path)
{
	if (path == NULL) {
		return false;
	}
	return strcmp(path, "/WebObjects/MZBuy.woa/wa/buyProduct") == 0 ||
	    strcmp(path, "/WebObjects/MZFinance.woa/wa/buyProduct") == 0;
}

static inline bool
rw_dd_is_update_product_request(const char *host, const char *path)
{
	if (host == NULL || path == NULL) {
		return false;
	}
	return rw_dd_str_eq_ci(host, "downloaddispatch.itunes.apple.com") &&
	    strcmp(path, "/up/updateProduct") == 0;
}

static inline bool
rw_dd_is_purchase_capture_target(const char *host, const char *path)
{
	if (host == NULL || path == NULL) {
		return false;
	}
	return (rw_dd_is_buy_host(host) && rw_dd_is_buy_product_path(path)) ||
	    rw_dd_is_update_product_request(host, path);
}

static inline bool
rw_dd_is_cloneable_auth_header(const char *name)
{
	static const char *const k_allowed[] = {
		"X-Token",
		"X-Dsid",
		"iCloud-DSID",
		"X-Apple-ADSID",
		"X-Apple-GS-Token",
		"X-Apple-GS-Token-Identifier",
		"X-Apple-Store-Front",
		"X-Apple-Tz",
		"X-Apple-Client-Versions",
		"X-Apple-Client-Application",
		"X-Apple-I-MD",
		"X-Apple-I-MD-M",
		"X-Apple-I-MD-RINFO",
		"X-Apple-I-MD-LU",
		"X-Apple-I-SRL-NO",
		"X-MMe-Client-Info",
		"X-Mme-Device-Id",
		"Accept-Language",
		"X-Apple-Requesting-Process",
		"X-Apple-Issuing-Process",
	};
	if (name == NULL || name[0] == '\0') {
		return false;
	}
	for (size_t i = 0u; i < sizeof(k_allowed) / sizeof(k_allowed[0]); i++) {
		if (rw_dd_str_eq_ci(name, k_allowed[i])) {
			return true;
		}
	}
	return false;
}

static inline bool
rw_dd_is_safe_req_body_key(const char *key)
{
	static const char *const k_safe[] = {
		"salableAdamId", "pricingParameters", "productType", "needDiv",
		"guid", "kbsync", "sbsync", "serialNumber",
		"buyWithoutAuthorization", "hasDoneAgeCheck", "hasAskedToFulfillPreorder",
		"appExtVrsId", "externalVersionId", "creditDisplay", "price",
		"origPage", "origPageLocation", "mtEventTime", "isRedownload",
		"ageCheck", "deviceId", "machineName", "vid",
		"hasAppThinning", "clientCorrelationKey", "pg", "quantity",
		"bid", "bvrs", "appName", "offerName",
		"hasConfirmedDownload", "requestType", "isFree", "isUpdate", "isInApp",
	};
	if (key == NULL || key[0] == '\0') {
		return false;
	}
	for (size_t i = 0u; i < sizeof(k_safe) / sizeof(k_safe[0]); i++) {
		if (strcmp(key, k_safe[i]) == 0) {
			return true;
		}
	}
	return false;
}

/*
 * v58-wave12: 23G90 appstored thinning-header strip (X-Apple-TA-Device / X-Apple-TA-OS-Version),
 * full buyProduct header cloning filter, zero-PII key-name sanitizer, Mescal sign strategy,
 * and self-contained RFC 3174 SHA-1 (zero deprecated CommonCrypto warnings, zero PrivateFrameworks).
 */
typedef enum {
	RW_DD_SIGN_NONE = 0,
	RW_DD_SIGN_AMS_BAG = 1,
	RW_DD_SIGN_SHA1_20 = 2,
} rw_dd_sign_mode_t;

static inline bool
rw_dd_has_prefix_ci(const char *s, const char *pfx)
{
	if (s == NULL || pfx == NULL) {
		return false;
	}
	while (*pfx != '\0') {
		if (*s == '\0' ||
		    rw_dd_ascii_tolower((unsigned char)*s) != rw_dd_ascii_tolower((unsigned char)*pfx)) {
			return false;
		}
		s++;
		pfx++;
	}
	return true;
}

static inline bool
rw_dd_is_thinning_header(const char *name)
{
	if (name == NULL || name[0] == '\0') {
		return false;
	}
	return rw_dd_str_eq_ci(name, "X-Apple-TA-Device") ||
	    rw_dd_str_eq_ci(name, "X-Apple-TA-OS-Version") ||
	    rw_dd_has_prefix_ci(name, "X-Apple-TA-") ||
	    rw_dd_has_prefix_ci(name, "X-Apple-Thinning") ||
	    rw_dd_has_prefix_ci(name, "X-Apple-Asset-Thinning");
}

static inline bool
rw_dd_sanitize_key_name(const char *name, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (name == NULL || name[0] == '\0' || out == NULL || cap < 2u) {
		return false;
	}
	size_t len = 0u;
	while (name[len] != '\0') {
		unsigned char c = (unsigned char)name[len];
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
		if (!ok || len >= 48u || len + 1u >= cap) {
			out[0] = '\0';
			return false;
		}
		out[len] = (char)c;
		len++;
	}
	out[len] = '\0';
	return len > 0u;
}

static inline bool
rw_dd_is_cloneable_buy_header(const char *name)
{
	static const char *const k_deny[] = {
		"Host", "Content-Length", "Content-Type", "Connection",
		"Keep-Alive", "Transfer-Encoding", "Proxy-Connection",
		"TE", "Trailer", "Upgrade", "Accept-Encoding",
		"Cookie", "User-Agent", "X-Apple-ActionSignature",
		"X-Apple-AMD", "X-Apple-AMD-M", "X-Apple-AMD-RINFO",
		"X-Apple-MD", "X-Apple-MD-M",
		"X-Apple-I-MD", "X-Apple-I-MD-M", "X-Apple-I-MD-RINFO", "X-Apple-I-MD-LU",
	};
	char clean[64];
	if (!rw_dd_sanitize_key_name(name, clean, sizeof(clean))) {
		return false;
	}
	if (rw_dd_is_thinning_header(clean)) {
		return false;
	}
	for (size_t i = 0u; i < sizeof(k_deny) / sizeof(k_deny[0]); i++) {
		if (rw_dd_str_eq_ci(clean, k_deny[i])) {
			return false;
		}
	}
	return true;
}

static inline rw_dd_sign_mode_t
rw_dd_select_sign_mode(bool has_bag, int attempt)
{
	if (attempt <= 0) {
		return has_bag ? RW_DD_SIGN_AMS_BAG : RW_DD_SIGN_SHA1_20;
	}
	if (attempt == 1) {
		return has_bag ? RW_DD_SIGN_SHA1_20 : RW_DD_SIGN_NONE;
	}
	return RW_DD_SIGN_NONE;
}

static inline uint32_t
rw_dd_rotl32(uint32_t x, unsigned n)
{
	return (x << n) | (x >> (32u - n));
}

static inline void
rw_dd_sha1_block(uint32_t state[5], const uint8_t blk[64])
{
	uint32_t w[80];
	for (unsigned i = 0u; i < 16u; i++) {
		w[i] = ((uint32_t)blk[i * 4u] << 24) |
		    ((uint32_t)blk[i * 4u + 1u] << 16) |
		    ((uint32_t)blk[i * 4u + 2u] << 8) |
		    (uint32_t)blk[i * 4u + 3u];
	}
	for (unsigned i = 16u; i < 80u; i++) {
		w[i] = rw_dd_rotl32(w[i - 3u] ^ w[i - 8u] ^ w[i - 14u] ^ w[i - 16u], 1u);
	}
	uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
	for (unsigned i = 0u; i < 80u; i++) {
		uint32_t f, k;
		if (i < 20u) {
			f = (b & c) | ((~b) & d);
			k = 0x5A827999u;
		} else if (i < 40u) {
			f = b ^ c ^ d;
			k = 0x6ED9EBA1u;
		} else if (i < 60u) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8F1BBCDCu;
		} else {
			f = b ^ c ^ d;
			k = 0xCA62C1D6u;
		}
		uint32_t tmp = rw_dd_rotl32(a, 5u) + f + e + k + w[i];
		e = d;
		d = c;
		c = rw_dd_rotl32(b, 30u);
		b = a;
		a = tmp;
	}
	state[0] += a;
	state[1] += b;
	state[2] += c;
	state[3] += d;
	state[4] += e;
}

static inline void
rw_dd_sha1(const uint8_t *data, size_t len, uint8_t out20[20])
{
	uint32_t state[5] = {
		0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u
	};
	if (out20 == NULL) {
		return;
	}
	if (data == NULL) {
		len = 0u;
	}
	size_t off = 0u;
	while (len - off >= 64u) {
		rw_dd_sha1_block(state, data + off);
		off += 64u;
	}
	uint8_t tail[128];
	memset(tail, 0, sizeof(tail));
	size_t rem = len - off;
	if (rem > 0u) {
		memcpy(tail, data + off, rem);
	}
	tail[rem] = 0x80u;
	size_t padded = (rem < 56u) ? 64u : 128u;
	uint64_t bitlen = (uint64_t)len * 8ULL;
	for (unsigned i = 0u; i < 8u; i++) {
		tail[padded - 1u - i] = (uint8_t)((bitlen >> (i * 8u)) & 0xffu);
	}
	rw_dd_sha1_block(state, tail);
	if (padded == 128u) {
		rw_dd_sha1_block(state, tail + 64u);
	}
	for (unsigned i = 0u; i < 5u; i++) {
		out20[i * 4u] = (uint8_t)((state[i] >> 24) & 0xffu);
		out20[i * 4u + 1u] = (uint8_t)((state[i] >> 16) & 0xffu);
		out20[i * 4u + 2u] = (uint8_t)((state[i] >> 8) & 0xffu);
		out20[i * 4u + 3u] = (uint8_t)(state[i] & 0xffu);
	}
}

/*
 * v58-wave16: Monotonic exponential backoff / circuit breaker (shared for loopback
 * sapd/anisetted recovery and native fairplayd negative-cache storm suppression) +
 * main-thread synchronous timeout cap.
 */
typedef struct {
	uint32_t fail_streak;
	int64_t  until_ms;
} rw_backoff_state_t;

static inline __attribute__((unused)) bool
rw_backoff_is_open(const rw_backoff_state_t *b, int64_t now_ms)
{
	if (b == NULL || b->fail_streak == 0u || b->until_ms <= 0LL) {
		return false;
	}
	return now_ms < b->until_ms;
}

static inline __attribute__((unused)) int64_t
rw_backoff_record_failure(rw_backoff_state_t *b, int64_t now_ms, int64_t base_ms, int64_t max_ms)
{
	if (b == NULL || base_ms <= 0LL || max_ms < base_ms) {
		return 0LL;
	}
	if (b->fail_streak < 16u) {
		b->fail_streak++;
	}
	int64_t delay = base_ms;
	for (uint32_t i = 1u; i < b->fail_streak; i++) {
		if (delay >= max_ms / 2LL) {
			delay = max_ms;
			break;
		}
		delay *= 2LL;
	}
	if (delay > max_ms) {
		delay = max_ms;
	}
	b->until_ms = (now_ms <= INT64_MAX - delay) ? (now_ms + delay) : INT64_MAX;
	return delay;
}

static inline __attribute__((unused)) void
rw_backoff_record_success(rw_backoff_state_t *b)
{
	if (b == NULL) {
		return;
	}
	b->fail_streak = 0u;
	b->until_ms = 0LL;
}

static inline __attribute__((unused)) int64_t
rw_sync_effective_timeout_sec(int64_t requested_sec, bool is_main_thread)
{
	if (requested_sec <= 0LL) {
		return 0LL;
	}
	if (requested_sec > 60LL) {
		requested_sec = 60LL;
	}
	if (is_main_thread && requested_sec > 3LL) {
		return 3LL;
	}
	return requested_sec;
}

/*
 * v58-wave17: Startup console log coalescer, dyld add_image replay/filetype gate,
 * and routine-vs-error console verbosity decision helpers (zero heap, pure C).
 */
#define RW_STORE_MH_BUNDLE          8u
#define RW_STORE_IMG_ACT_NONE       0u
#define RW_STORE_IMG_ACT_PROBE_VFX  1u
#define RW_STORE_IMG_ACT_REHOOK     2u

typedef enum {
	RW_GRP_PAT = 0,
	RW_GRP_MESCAL,
	RW_GRP_SSV,
	RW_GRP_FP,
	RW_GRP_ACD,
	RW_GRP_ACD_AMS,
	RW_GRP_RP,
	RW_GRP_AMS,
	RW_GRP_ASD,
	RW_GRP_KC,
	RW_GRP_AK_APS,
	RW_GRP_AA,
	RW_GRP_AK_NAT,
	RW_GRP_AK_SVC,
	RW_GRP_AK_APC,
	RW_GRP_AK_REQ,
	RW_GRP_AMS_ANI,
	RW_GRP_AMS_KB,
	RW_GRP_IPA,
	RW_GRP_PASSD,
	RW_GRP_MAD,
	RW_GRP_VFX,
	RW_GRP_COUNT
} rw_store_hook_group_t;

typedef struct {
	uint16_t counts[RW_GRP_COUNT];
	uint32_t total_hooks;
} rw_store_boot_summary_t;

static inline __attribute__((unused)) bool
rw_store_verbose_enabled(const char *env_val)
{
	if (env_val == NULL || env_val[0] == '\0') {
		return false;
	}
	return strcmp(env_val, "1") == 0 ||
	       strcmp(env_val, "true") == 0 || strcmp(env_val, "TRUE") == 0 ||
	       strcmp(env_val, "yes") == 0 || strcmp(env_val, "YES") == 0 ||
	       strcmp(env_val, "on") == 0 || strcmp(env_val, "ON") == 0;
}

static inline __attribute__((unused)) bool
rw_store_should_emit_routine_console(bool verbose, bool is_error)
{
	return is_error || verbose;
}

static inline __attribute__((unused)) uint32_t
rw_store_add_image_decide(bool in_register, bool is_passd, bool is_preferences,
    bool metal_vfx_hooked, uint32_t filetype, bool has_dylib_id, const char *base_name)
{
	if (in_register) {
		return RW_STORE_IMG_ACT_NONE;
	}
	uint32_t act = RW_STORE_IMG_ACT_NONE;
	if (!is_passd && !is_preferences && !metal_vfx_hooked && filetype == RW_STORE_MH_BUNDLE) {
		act |= RW_STORE_IMG_ACT_PROBE_VFX;
	}
	if (has_dylib_id && base_name != NULL &&
	    rw_image_base_wants_rehook(is_passd, is_preferences, base_name)) {
		act |= RW_STORE_IMG_ACT_REHOOK;
	}
	return act;
}

static inline __attribute__((unused)) void
rw_store_boot_summary_init(rw_store_boot_summary_t *s)
{
	if (s != NULL) {
		memset(s, 0, sizeof(*s));
	}
}

static inline __attribute__((unused)) void
rw_store_boot_summary_record(rw_store_boot_summary_t *s, rw_store_hook_group_t grp, int cnt)
{
	if (s == NULL || cnt <= 0 || (unsigned)grp >= (unsigned)RW_GRP_COUNT) {
		return;
	}
	uint32_t add = (uint32_t)cnt;
	uint32_t cur = (uint32_t)s->counts[grp];
	if (cur + add > 65535u) {
		add = 65535u - cur;
	}
	s->counts[grp] = (uint16_t)(cur + add);
	if (s->total_hooks <= UINT32_MAX - add) {
		s->total_hooks += add;
	} else {
		s->total_hooks = UINT32_MAX;
	}
}

static inline __attribute__((unused)) size_t
rw_store_boot_summary_format(const rw_store_boot_summary_t *s, char *out, size_t cap)
{
	static const char *const k_names[RW_GRP_COUNT] = {
		"pat", "mescal", "ssv", "fp", "acd", "acd_ams", "rp", "ams", "asd", "kc",
		"ak_aps", "aa", "ak_nat", "ak_svc", "ak_apc", "ak_req", "ams_ani", "ams_kb",
		"ipa", "passd", "mad", "vfx"
	};
	if (out == NULL || cap == 0u) {
		return 0u;
	}
	out[0] = '\0';
	if (s == NULL || s->total_hooks == 0u) {
		if (cap >= 5u) {
			memcpy(out, "none", 5u);
			return 4u;
		}
		return 0u;
	}
	size_t pos = 0u;
	for (unsigned i = 0u; i < (unsigned)RW_GRP_COUNT; i++) {
		uint16_t c = s->counts[i];
		if (c == 0u) {
			continue;
		}
		const char *nm = k_names[i];
		size_t nlen = strlen(nm);
		char num[8];
		size_t dlen = 0u;
		uint16_t v = c;
		do {
			num[dlen++] = (char)('0' + (v % 10u));
			v = (uint16_t)(v / 10u);
		} while (v != 0u && dlen < sizeof(num));
		size_t need = (pos > 0u ? 1u : 0u) + nlen + 1u + dlen;
		if (pos + need >= cap) {
			break;
		}
		if (pos > 0u) {
			out[pos++] = ',';
		}
		memcpy(out + pos, nm, nlen);
		pos += nlen;
		out[pos++] = ':';
		while (dlen > 0u) {
			out[pos++] = num[--dlen];
		}
	}
	out[pos] = '\0';
	return pos;
}

/*
 * v58-wave20: Mach-O header bounds, quiet background boot banners, on-demand
 * storefront/VFX scoping, and skip-late-registration when daemon hooks are complete.
 */
#define RW_STORE_MH_MAGIC_64         0xfeedfacfu
#define RW_STORE_MAX_NCMDS           4096u
#define RW_STORE_MAX_SIZEOFCMDS      (4u * 1024u * 1024u)
#define RW_STORE_MIN_DYLIB_NAME_OFF  24u

static inline __attribute__((unused)) bool
rw_store_macho_header_valid(uint32_t magic, uint32_t ncmds, uint32_t sizeofcmds)
{
	if (magic != RW_STORE_MH_MAGIC_64) {
		return false;
	}
	if (ncmds == 0u || ncmds > RW_STORE_MAX_NCMDS) {
		return false;
	}
	if (sizeofcmds < 8u || sizeofcmds > RW_STORE_MAX_SIZEOFCMDS) {
		return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_store_dylib_name_offset_valid(uint32_t name_off, uint32_t cmdsize)
{
	return name_off >= RW_STORE_MIN_DYLIB_NAME_OFF && name_off < cmdsize;
}

static inline __attribute__((unused)) bool
rw_store_should_log_boot_banner(bool is_appstored, bool is_appstore, bool verbose)
{
	return is_appstored || is_appstore || verbose;
}

static inline __attribute__((unused)) bool
rw_store_should_log_fp_backoff(bool is_appstored, bool verbose)
{
	return is_appstored || verbose;
}

static inline __attribute__((unused)) bool
rw_store_proc_needs_storefront(bool is_store_proc)
{
	return is_store_proc;
}

static inline __attribute__((unused)) bool
rw_store_proc_wants_vfx(const char *proc)
{
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	return strcmp(proc, "Weather") == 0 ||
	       strcmp(proc, "WeatherWidget") == 0 ||
	       strcmp(proc, "weatherd") == 0 ||
	       strcmp(proc, "AppStore") == 0 ||
	       strcmp(proc, "WeatherPoster") == 0 ||
	       strcmp(proc, "SpringBoard") == 0;
}

static inline __attribute__((unused)) bool
rw_store_should_register_late_hooks(
    bool is_passd,
    bool is_preferences,
    bool is_akd,
    bool passd_all_done,
    bool pref_all_done,
    bool akd_all_done)
{
	if (is_passd && passd_all_done) {
		return false;
	}
	if (is_preferences && pref_all_done) {
		return false;
	}
	if (is_akd && akd_all_done) {
		return false;
	}
	return true;
}

static inline __attribute__((unused)) uint32_t
rw_store_add_image_decide_v20(
    bool in_register,
    bool is_passd,
    bool is_preferences,
    bool wants_vfx,
    bool metal_vfx_hooked,
    bool hooks_complete,
    uint32_t filetype,
    bool has_dylib_id,
    const char *base_name)
{
	if (in_register) {
		return RW_STORE_IMG_ACT_NONE;
	}
	uint32_t act = RW_STORE_IMG_ACT_NONE;
	if (wants_vfx && !is_passd && !is_preferences && !metal_vfx_hooked &&
	    filetype == RW_STORE_MH_BUNDLE) {
		act |= RW_STORE_IMG_ACT_PROBE_VFX;
	}
	if (!hooks_complete && has_dylib_id && base_name != NULL &&
	    rw_image_base_wants_rehook(is_passd, is_preferences, base_name)) {
		act |= RW_STORE_IMG_ACT_REHOOK;
	}
	return act;
}

/*
 * v58-wave21: Zero-IPC fairplayd daemon presence gate, narrow FairPlay XPC lookup
 * suppression (com.apple.fairplayd.{xpc,versioned,} only; never touches active
 * com.apple.fairplaydeviceidentityd), passd/itunescloudd FairPlay negative-cache
 * scoping, and AMSKeybag dsid==0 short-circuit when fairplayd is absent.
 */
static inline __attribute__((unused)) bool
rw_store_force_fp_probe_enabled(const char *env_val)
{
	return rw_store_verbose_enabled(env_val);
}

static inline __attribute__((unused)) bool
rw_fp_should_probe_native(bool daemon_files_present, bool force_probe, bool cb_open)
{
	if (!daemon_files_present && !force_probe) {
		return false;
	}
	return !cb_open;
}

static inline __attribute__((unused)) bool
rw_store_is_blocked_fairplay_xpc(bool fp_unavailable, const char *service_name)
{
	if (!fp_unavailable || service_name == NULL || service_name[0] == '\0') {
		return false;
	}
	return strcmp(service_name, "com.apple.fairplayd.xpc") == 0 ||
	       strcmp(service_name, "com.apple.fairplayd.versioned") == 0 ||
	       strcmp(service_name, "com.apple.fairplayd") == 0 ||
	       strcmp(service_name, "com.apple.fairplayd.H2") == 0;
}

static inline __attribute__((unused)) bool
rw_store_proc_wants_fp_guard(bool is_store_proc, bool is_passd, bool is_itunescloudd)
{
	return is_store_proc || is_passd || is_itunescloudd;
}

static inline __attribute__((unused)) bool
rw_store_kb_should_call_orig(bool fp_can_probe)
{
	return fp_can_probe;
}

static inline __attribute__((unused)) bool
rw_store_image_wants_rehook_w21(
    bool is_passd,
    bool is_preferences,
    bool is_itunescloudd,
    const char *base)
{
	if (base == NULL || base[0] == '\0') {
		return false;
	}
	if (is_itunescloudd) {
		return strcmp(base, "AppleMediaServices") == 0 ||
		       strcmp(base, "StoreServices") == 0 ||
		       strcmp(base, "iTunesStore") == 0;
	}
	if (is_passd) {
		if (strcmp(base, "AppleMediaServices") == 0 ||
		    strcmp(base, "StoreServices") == 0 ||
		    strcmp(base, "PassKitCore") == 0) {
			return true;
		}
	}
	return rw_image_base_wants_rehook(is_passd, is_preferences, base);
}

static inline __attribute__((unused)) bool
rw_store_should_register_late_hooks_w21(
    bool is_passd,
    bool is_preferences,
    bool is_akd,
    bool is_itunescloudd,
    bool passd_all_done,
    bool pref_all_done,
    bool akd_all_done,
    bool itunescloudd_all_done)
{
	if (is_itunescloudd && itunescloudd_all_done) {
		return false;
	}
	return rw_store_should_register_late_hooks(
	    is_passd, is_preferences, is_akd,
	    passd_all_done, pref_all_done, akd_all_done);
}

/*
 * v58-wave22: LaunchDaemon-plist-only presence gate (stock APFS still retains
 * /usr/sbin/fairplayd* binaries even when LaunchDaemon plists are absent) +
 * C-level libxpc FairPlay IPC interception (bootstrap_look_up / bootstrap_look_up2 /
 * xpc_connection_create_mach_service) + expanded fp_guard_only process roster.
 */
#define RW_FP_BOOTSTRAP_UNKNOWN_SERVICE 1102

static inline __attribute__((unused)) bool
rw_proc_is_fp_guard_only(const char *proc)
{
	static const char *const k_procs[] = {
		"itunescloudd",
		"amsondevicestoraged",
		"adprivacyd",
		"promotedcontentd",
		"absd",
		"identityservicesd",
	};
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	for (size_t i = 0u; i < sizeof(k_procs) / sizeof(k_procs[0]); i++) {
		if (strcmp(proc, k_procs[i]) == 0) {
			return true;
		}
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_proc_is_weather_mescal(const char *proc)
{
	static const char *const k_weather_procs[] = {
		"com.apple.weatherkit.authservice",
		"weatherd",
		"Weather",
		"WeatherWidget",
	};
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	for (size_t i = 0u; i < sizeof(k_weather_procs) / sizeof(k_weather_procs[0]); i++) {
		if (strcmp(proc, k_weather_procs[i]) == 0) {
			return true;
		}
	}
	return false;
}

static inline __attribute__((unused)) bool
rw_weather_mescal_image_wants_rehook(bool is_weather_mescal, const char *base)
{
	if (!is_weather_mescal || base == NULL || base[0] == '\0') {
		return false;
	}
	return strcmp(base, "AppleMediaServices") == 0 ||
	       strcmp(base, "WeatherKit") == 0 ||
	       strcmp(base, "WeatherCore") == 0 ||
	       strcmp(base, "WeatherFoundation") == 0 ||
	       strcmp(base, "StoreServices") == 0;
}

static inline __attribute__((unused)) bool
rw_store_proc_wants_fp_guard_w22(bool is_store_proc, bool is_passd, bool is_fp_guard_only)
{
	return rw_store_proc_wants_fp_guard(is_store_proc, is_passd, is_fp_guard_only);
}

static inline __attribute__((unused)) bool
rw_store_should_install_fp_ipc_hooks(
    bool is_store_proc,
    bool is_passd,
    bool is_fp_guard_only,
    bool fp_plist_present,
    bool force_probe)
{
	if (!rw_store_proc_wants_fp_guard_w22(is_store_proc, is_passd, is_fp_guard_only)) {
		return false;
	}
	return !fp_plist_present && !force_probe;
}

static inline __attribute__((unused)) bool
rw_store_should_short_circuit_bootstrap(bool fp_unavailable, const char *service_name)
{
	if (!fp_unavailable || service_name == NULL || service_name[0] != 'c') {
		return false;
	}
	return rw_store_is_blocked_fairplay_xpc(true, service_name);
}

static inline __attribute__((unused)) bool
rw_store_image_wants_rehook_w22(
    bool is_passd,
    bool is_preferences,
    bool is_fp_guard_only,
    const char *base)
{
	return rw_store_image_wants_rehook_w21(is_passd, is_preferences, is_fp_guard_only, base);
}

static inline __attribute__((unused)) bool
rw_store_should_register_late_hooks_w22(
    bool is_passd,
    bool is_preferences,
    bool is_akd,
    bool is_fp_guard_only,
    bool passd_all_done,
    bool pref_all_done,
    bool akd_all_done,
    bool fp_guard_only_all_done)
{
	return rw_store_should_register_late_hooks_w21(
	    is_passd, is_preferences, is_akd, is_fp_guard_only,
	    passd_all_done, pref_all_done, akd_all_done, fp_guard_only_all_done);
}

/*
 * FairPlay Route 3 SINF propagation helpers (pure C, zero heap):
 * AppInstallDownloadTask mutates pkg->_propertyValues in memory only without persisting
 * the rewritten Variant B SINF back to storeSystem.db, so AppInstallInstallTask reloads
 * Variant A's stale SINF from SQLite. We propagate the rewritten SINF via a bounded
 * in-memory cache plus a 0600 atomic disk fallback under /private/var/tmp (or appstored's
 * Caches dir) to survive daemon restarts between download and install.
 */
#define RW_DD_SINF_MIN_BYTES         64u
#define RW_DD_SINF_MAX_BYTES         65536u
#define RW_DD_SINF_CACHE_MAX_ENTRIES 32u
#define RW_DD_SINF_FILE_MAX_AGE_SEC  3600LL
#define RW_DD_SINF_DIR_PRIMARY       "/private/var/tmp"
#define RW_DD_SINF_DIR_FALLBACK      "/private/var/mobile/Library/Caches/com.apple.appstored"

static inline __attribute__((unused)) bool
rw_dd_sinf_size_valid(size_t len)
{
	return len >= RW_DD_SINF_MIN_BYTES && len <= RW_DD_SINF_MAX_BYTES;
}

static inline __attribute__((unused)) bool
rw_dd_sinf_format_path(const char *dir, uint64_t item_id, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (dir == NULL || dir[0] != '/' || item_id == 0ULL || out == NULL || cap < 32u) {
		return false;
	}
	size_t dlen = strlen(dir);
	while (dlen > 1u && dir[dlen - 1u] == '/') {
		dlen--;
	}
	int n = snprintf(out, cap, "%.*s/rw_sinf_%llu.bin",
	    (int)dlen, dir, (unsigned long long)item_id);
	if (n <= 0 || (size_t)n >= cap) {
		out[0] = '\0';
		return false;
	}
	return true;
}

static inline __attribute__((unused)) bool
rw_dd_sinf_file_fresh(int64_t file_mtime, int64_t now_sec, int64_t max_age_sec)
{
	if (max_age_sec <= 0 || now_sec <= 0 || file_mtime <= 0) {
		return true;
	}
	int64_t delta = (now_sec >= file_mtime) ? (now_sec - file_mtime) : (file_mtime - now_sec);
	return delta <= max_age_sec;
}
static inline __attribute__((unused)) bool
rw_anisette_should_retry_connect(bool is_loopback, long status, int attempt)
{
	return is_loopback && status == 0L && attempt >= 0 && attempt < 2;
}

#define RW_AK_PUSH_CMD_LOGIN_CODE 100ULL /* 0x64: AKPushMessageCommandShowLoginCode -> ADIGenerateOTPCode */

static inline __attribute__((unused)) bool
rw_ak_push_should_suppress_cmd(bool anisette_enabled, uint64_t cmd)
{
	return anisette_enabled && cmd == RW_AK_PUSH_CMD_LOGIN_CODE;
}

static inline __attribute__((unused)) bool
rw_fp_should_auto_enroll(
    bool is_appstored,
    bool loopback,
    bool armed_marker_exists,
    uint64_t dsid,
    bool has_xtoken,
    uint64_t latched_done_dsid,
    uint64_t last_attempt_dsid,
    int64_t now_ms,
    int64_t last_attempt_ms)
{
	if (!is_appstored || !loopback || armed_marker_exists || dsid == 0ULL || !has_xtoken) {
		return false;
	}
	if (latched_done_dsid == dsid) {
		return false;
	}
	if (last_attempt_dsid == dsid && last_attempt_ms > 0LL &&
	    now_ms >= last_attempt_ms && (now_ms - last_attempt_ms) < 120000LL) {
		return false;
	}
	return true;
}
/* END RW_V54_AUTH_LOGIC */

#define RW_STORE_CONSOLE_LOG_PRIMARY "/private/var/tmp/store_console.log"
#define RW_STORE_CONSOLE_LOG_FALLBACK "/private/var/mobile/Library/Caches/com.apple.appstored/redwood_store.log"

static int64_t
rw_store_log_get_boot_sec(void)
{
	int mib[2] = { CTL_KERN, KERN_BOOTTIME };
	struct timeval bt;
	size_t sz = sizeof(bt);
	memset(&bt, 0, sizeof(bt));
	if (sysctl(mib, 2, &bt, &sz, NULL, 0) == 0 && bt.tv_sec > 0) {
		return (int64_t)bt.tv_sec;
	}
	return 0;
}

static int
rw_open_retry(const char *path, int flags, mode_t mode)
{
	int fd;
	do {
		fd = open(path, flags, mode);
	} while (fd < 0 && errno == EINTR);
	return fd;
}

static void
rw_store_log_reset_on_boot(void)
{
	if (!g_is_appstored) {
		return;
	}
	static const char *const k_paths[2] = {
		RW_STORE_CONSOLE_LOG_PRIMARY,
		RW_STORE_CONSOLE_LOG_FALLBACK,
	};
	int64_t boot_sec = rw_store_log_get_boot_sec();
	for (size_t i = 0u; i < 2u; i++) {
		/* Open without O_TRUNC first, validate regular file via fstat(fd), then ftruncate(fd, 0). */
		int fd = rw_open_retry(k_paths[i],
		    O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0644);
		if (fd >= 0) {
			struct stat fst;
			bool ok = (fstat(fd, &fst) == 0 && S_ISREG(fst.st_mode));
			if (ok) {
				size_t cur_sz = (fst.st_size > 0) ? (size_t)fst.st_size : 0u;
				bool need_trunc = rw_store_log_should_reset_on_init(true,
				    (int64_t)fst.st_mtime, boot_sec, cur_sz, RW_STORE_LOG_MAX_BYTES);
				if (need_trunc) {
					(void)ftruncate(fd, 0);
				}
			}
			close(fd);
			if (ok) {
				return;
			}
		}
	}
}

static pthread_mutex_t g_store_log_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_boot_summary_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_store_boot_summary_t g_boot_summary;
static bool g_store_verbose = false;

static void
rw_record_boot_hooks(rw_store_hook_group_t grp, int cnt)
{
	if (cnt <= 0) {
		return;
	}
	pthread_mutex_lock(&g_boot_summary_mu);
	rw_store_boot_summary_record(&g_boot_summary, grp, cnt);
	pthread_mutex_unlock(&g_boot_summary_mu);
}

static size_t
rw_format_boot_hooks(char *out, size_t cap)
{
	pthread_mutex_lock(&g_boot_summary_mu);
	size_t n = rw_store_boot_summary_format(&g_boot_summary, out, cap);
	pthread_mutex_unlock(&g_boot_summary_mu);
	return n;
}

static int64_t
rw_monotonic_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
		return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
	}
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (int64_t)tv.tv_sec * 1000LL + (int64_t)(tv.tv_usec / 1000L);
}

static void
rw_write_all_fd(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0u;
	while (off < len) {
		ssize_t nw = write(fd, p + off, len - off);
		if (nw < 0 && errno == EINTR) {
			continue;
		}
		if (nw <= 0) {
			break;
		}
		off += (size_t)nw;
	}
}

static void
rw_log_tee_appstored(const char *line, size_t len)
{
	if (!g_is_appstored || line == NULL || len == 0u) {
		return;
	}
	if (len > RW_STORE_LOG_MAX_BYTES) {
		len = RW_STORE_LOG_MAX_BYTES;
	}
	static const char *const k_paths[2] = {
		RW_STORE_CONSOLE_LOG_PRIMARY,
		RW_STORE_CONSOLE_LOG_FALLBACK,
	};
	pthread_mutex_lock(&g_store_log_mu);
	for (size_t i = 0u; i < 2u; i++) {
		int fd = rw_open_retry(k_paths[i], O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0644);
		if (fd < 0) {
			continue;
		}
		struct stat st;
		if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
			close(fd);
			continue;
		}
		size_t cur_sz = (size_t)st.st_size;
		rw_store_log_action_t act = rw_store_log_plan_write(true, cur_sz, len, RW_STORE_LOG_MAX_BYTES);
		if (act == RW_STORE_LOG_APPEND) {
			if (lseek(fd, 0, SEEK_END) >= 0) {
				rw_write_all_fd(fd, line, len);
			}
		} else if (act == RW_STORE_LOG_ROTATE_KEEP_TAIL) {
			size_t keep_cap = (len < RW_STORE_LOG_TAIL_KEEP_BYTES)
			    ? (RW_STORE_LOG_TAIL_KEEP_BYTES - len) : 0u;
			size_t read_sz = (cur_sz <= RW_STORE_LOG_MAX_BYTES) ? cur_sz : RW_STORE_LOG_MAX_BYTES;
			off_t read_off = (off_t)(cur_sz - read_sz);
			size_t kept_len = 0u;
			if (keep_cap > 0u && read_sz > 0u) {
				uint8_t *tmp = (uint8_t *)malloc(read_sz);
				if (tmp != NULL) {
					size_t got = 0u;
					while (got < read_sz) {
						ssize_t nr = pread(fd, tmp + got, read_sz - got, read_off + (off_t)got);
						if (nr < 0 && errno == EINTR) continue;
						if (nr <= 0) break;
						got += (size_t)nr;
					}
					if (got > 0u) {
						size_t tail_off = rw_store_log_tail_offset(tmp, got, keep_cap);
						size_t tail_len = got - tail_off;
						size_t written = 0u;
						while (written < tail_len) {
							ssize_t nw = pwrite(fd, tmp + tail_off + written,
							    tail_len - written, (off_t)written);
							if (nw < 0 && errno == EINTR) continue;
							if (nw <= 0) break;
							written += (size_t)nw;
						}
						if (written == tail_len) {
							kept_len = tail_len;
						}
					}
					free(tmp);
				}
			}
			if (ftruncate(fd, (off_t)kept_len) != 0) {
				(void)ftruncate(fd, 0);
				kept_len = 0u;
			}
			if (lseek(fd, (off_t)kept_len, SEEK_SET) >= 0) {
				rw_write_all_fd(fd, line, len);
			}
		}
		close(fd);
		pthread_mutex_unlock(&g_store_log_mu);
		return;
	}
	pthread_mutex_unlock(&g_store_log_mu);
}

static void
rw_log(const char *fmt, ...)
{
	char line[1024];
	va_list ap;
	int n;
	int fd;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	if (line[n - 1] != '\n') {
		if (n >= (int)sizeof(line) - 1) {
			line[n - 1] = '\n';
		} else {
			line[n++] = '\n';
			line[n] = '\0';
		}
	}
	{
		char osbuf[1024];
		size_t olen = (size_t)n;
		if (olen >= sizeof(osbuf)) {
			olen = sizeof(osbuf) - 1u;
		}
		memcpy(osbuf, line, olen);
		while (olen > 0u && (osbuf[olen - 1u] == '\n' || osbuf[olen - 1u] == '\r')) {
			olen--;
		}
		osbuf[olen] = '\0';
		os_log_with_type(OS_LOG_DEFAULT, OS_LOG_TYPE_DEFAULT, "[nezha_store27] %{public}s", osbuf);
	}
	fd = rw_open_retry("/dev/console", O_WRONLY | O_APPEND | O_NOCTTY | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd >= 0) {
		ssize_t wr;
		do {
			wr = write(fd, line, (size_t)n);
		} while (wr < 0 && errno == EINTR);
		(void)wr;
		close(fd);
	}
	if (g_is_appstored) {
		rw_log_tee_appstored(line, (size_t)n);
	}
}

static bool
rw_hook_method(const char *cls_name, const char *sel_name, bool is_class_method, IMP replacement, IMP *orig_out)
{
	if (cls_name == NULL || sel_name == NULL || replacement == NULL) {
		return false;
	}
	Class cls = objc_getClass(cls_name);
	SEL sel = sel_registerName(sel_name);
	Method m;

	if (cls == Nil) {
		return false;
	}
	if (is_class_method) {
		m = class_getClassMethod(cls, sel);
		if (m == NULL) {
			return false;
		}
		IMP cur = method_getImplementation(m);
		if (cur == replacement) {
			return true;
		}
		Class meta = object_getClass((id)cls);
		if (meta == Nil) {
			return false;
		}
		Class super_meta = class_getSuperclass(meta);
		if (super_meta != Nil && class_getInstanceMethod(super_meta, sel) == m) {
			/* Do not mutate superclass method directly; add on subclass metaclass */
			if (orig_out != NULL) {
				__atomic_store_n(orig_out, cur, __ATOMIC_RELEASE);
			}
			return class_addMethod(meta, sel, replacement, method_getTypeEncoding(m));
		}
		if (orig_out != NULL) {
			__atomic_store_n(orig_out, cur, __ATOMIC_RELEASE);
		}
		method_setImplementation(m, replacement);
		return true;
	}
	m = class_getInstanceMethod(cls, sel);
	if (m == NULL) {
		return false;
	}
	IMP cur = method_getImplementation(m);
	if (cur == replacement) {
		return true;
	}
	Class super_cls = class_getSuperclass(cls);
	if (super_cls != Nil && class_getInstanceMethod(super_cls, sel) == m) {
		if (orig_out != NULL) {
			__atomic_store_n(orig_out, cur, __ATOMIC_RELEASE);
		}
		return class_addMethod(cls, sel, replacement, method_getTypeEncoding(m));
	}
	if (orig_out != NULL) {
		__atomic_store_n(orig_out, cur, __ATOMIC_RELEASE);
	}
	method_setImplementation(m, replacement);
	return true;
}

/* ============================================================================
 * PART 1: Local loopback sapd signing client + PAT fast-error
 * ============================================================================ */

static pthread_mutex_t g_sync_http_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_sapd_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_backoff_state_t g_sapd_cb = { 0u, 0LL };
static pthread_mutex_t g_ani_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_backoff_state_t g_ani_cb = { 0u, 0LL };
static pthread_mutex_t g_fp_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_backoff_state_t g_fp_native_cb = { 0u, 0LL };
static _Thread_local int t_in_sapd_sign = 0;

static bool
rw_cb_is_open(pthread_mutex_t *mu, const rw_backoff_state_t *cb)
{
	int64_t now_ms = rw_monotonic_ms();
	pthread_mutex_lock(mu);
	bool open = rw_backoff_is_open(cb, now_ms);
	pthread_mutex_unlock(mu);
	return open;
}

static void
rw_cb_fail(pthread_mutex_t *mu, rw_backoff_state_t *cb, int64_t base_ms, int64_t max_ms)
{
	int64_t now_ms = rw_monotonic_ms();
	pthread_mutex_lock(mu);
	(void)rw_backoff_record_failure(cb, now_ms, base_ms, max_ms);
	pthread_mutex_unlock(mu);
}

static void
rw_cb_ok(pthread_mutex_t *mu, rw_backoff_state_t *cb)
{
	pthread_mutex_lock(mu);
	rw_backoff_record_success(cb);
	pthread_mutex_unlock(mu);
}

static uint32_t g_fp_backoff_log_cnt = 0u;
static volatile int g_fp_disk_cache = 0; /* 0=unprobed, 1=present, -1=absent */

typedef void (*rw_mshook_fn_t)(void *sym, void *rep, void **orig);
static pthread_mutex_t g_mshook_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_mshook_fn_t g_mshook_fn = NULL;
static int g_mshook_tried = 0;

static rw_mshook_fn_t
rw_resolve_mshook(void)
{
	if (__atomic_load_n(&g_mshook_tried, __ATOMIC_ACQUIRE) != 0) {
		return __atomic_load_n(&g_mshook_fn, __ATOMIC_ACQUIRE);
	}
	pthread_mutex_lock(&g_mshook_mu);
	if (__atomic_load_n(&g_mshook_tried, __ATOMIC_RELAXED) == 0) {
		void *h = dlopen("/var/jb/usr/lib/libsubstrate.dylib", RTLD_NOW | RTLD_LOCAL);
		if (h == NULL) {
			h = dlopen("/var/jb/Library/Frameworks/CydiaSubstrate.framework/CydiaSubstrate",
			    RTLD_NOW | RTLD_LOCAL);
		}
		rw_mshook_fn_t fn = (h != NULL) ? (rw_mshook_fn_t)dlsym(h, "MSHookFunction") : NULL;
		__atomic_store_n(&g_mshook_fn, fn, __ATOMIC_RELEASE);
		__atomic_store_n(&g_mshook_tried, 1, __ATOMIC_RELEASE);
	}
	rw_mshook_fn_t res = __atomic_load_n(&g_mshook_fn, __ATOMIC_ACQUIRE);
	pthread_mutex_unlock(&g_mshook_mu);
	return res;
}

static bool
rw_fp_daemon_files_present(void)
{
	/*
	 * On nezha iOS 27 (SM8850, no SEP), stock read-only APFS still contains
	 * /System/Library/LaunchDaemons/com.apple.fairplayd.H2.plist, causing launchd
	 * to keep com.apple.fairplayd{,.versioned,.xpc} registered while fairplayd.H2
	 * immediately calls exit(0) in 25ms and throttle-loops every 10s. Every
	 * synchronous caller (AppStore, appstored, jetpackassetd) hangs indefinitely
	 * waiting on Mach RPC. Treat native fairplayd as unavailable unless
	 * RW_FAIRPLAYD_FORCE_PROBE=1 is explicitly set.
	 */
	__atomic_store_n(&g_fp_disk_cache, -1, __ATOMIC_RELEASE);
	return false;
}

static bool
rw_fp_can_probe_native(void)
{
	bool disk_present = rw_fp_daemon_files_present();
	if (!disk_present && !g_fp_force_probe) {
		return false;
	}
	return rw_fp_should_probe_native(disk_present, g_fp_force_probe,
	    rw_cb_is_open(&g_fp_cb_mu, &g_fp_native_cb));
}

static void
rw_fp_cb_record_fail(void)
{
	int64_t now_ms = rw_monotonic_ms();
	bool log_now = false;
	pthread_mutex_lock(&g_fp_cb_mu);
	if (!rw_backoff_is_open(&g_fp_native_cb, now_ms)) {
		(void)rw_backoff_record_failure(&g_fp_native_cb, now_ms, 15000LL, 120000LL);
		if (__atomic_fetch_add(&g_fp_backoff_log_cnt, 1u, __ATOMIC_RELAXED) == 0u) {
			log_now = true;
		}
	}
	pthread_mutex_unlock(&g_fp_cb_mu);
	if (log_now && rw_store_should_log_fp_backoff(g_is_appstored, g_store_verbose)) {
		rw_log("redwood_store[%s]: fairplayd unavailable -> negative backoff armed (15s..120s)\n", g_proc);
	}
}

static NSURLSession *
rw_sapd_session(void)
{
	static NSURLSession *session = nil;
	static dispatch_once_t onceToken;

	dispatch_once(&onceToken, ^{
		NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		cfg.timeoutIntervalForRequest = 16.0;
		cfg.timeoutIntervalForResource = 20.0;
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.HTTPShouldUsePipelining = NO;
		cfg.HTTPShouldSetCookies = NO;
		cfg.HTTPCookieStorage = nil;
		cfg.URLCache = nil;
		cfg.HTTPMaximumConnectionsPerHost = 8;
		session = [NSURLSession sessionWithConfiguration:cfg];
	});
	return session;
}

static NSData *
rw_sync_http_request(NSURLSession *sess, NSURLRequest *req, int64_t timeout_sec,
    size_t max_body, long *status_out, NSString *__autoreleasing *redir_out)
{
	if (status_out != NULL) {
		*status_out = 0;
	}
	if (redir_out != NULL) {
		*redir_out = nil;
	}
	if (sess == nil || req == nil || timeout_sec <= 0 || max_body == 0u) {
		return nil;
	}
	int64_t eff_timeout = rw_sync_effective_timeout_sec(timeout_sec, pthread_main_np() != 0);
	if (eff_timeout <= 0) {
		return nil;
	}
	bool wantRedir = (redir_out != NULL);
	typedef struct {
		pthread_mutex_t mu;
		pthread_cond_t cv;
		int done;
		int refcnt;
	} rw_sync_http_wait_t;
	rw_sync_http_wait_t *w = (rw_sync_http_wait_t *)calloc(1u, sizeof(*w));
	if (w == NULL) {
		return nil;
	}
	pthread_mutex_init(&w->mu, NULL);
	pthread_cond_init(&w->cv, NULL);
	w->done = 0;
	w->refcnt = 2;
	__block NSData *respData = nil;
	__block long respStatus = 0;
	__block NSString *respRedir = nil;
	__block bool timedOut = false;
	NSURLSessionDataTask *task = [sess dataTaskWithRequest:req
	    completionHandler:^(NSData *body, NSURLResponse *resp, NSError *err) {
		(void)err;
		long st = 0;
		NSString *loc = nil;
		if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
			NSHTTPURLResponse *hr = (NSHTTPURLResponse *)resp;
			st = hr.statusCode;
			if (wantRedir &&
			    (st == 301 || st == 302 || st == 303 || st == 307 || st == 308)) {
				NSDictionary *hf = hr.allHeaderFields;
				for (id hk in hf) {
					if ([hk isKindOfClass:[NSString class]] &&
					    [(NSString *)hk caseInsensitiveCompare:@"Location"] == NSOrderedSame &&
					    [hf[hk] isKindOfClass:[NSString class]]) {
						loc = [(NSString *)hf[hk] copy];
						break;
					}
				}
			}
		}
		NSData *kept = (body.length > 0 && body.length <= max_body) ? [body copy] : nil;
		pthread_mutex_lock(&g_sync_http_mu);
		if (!timedOut) {
			respStatus = st;
			respData = kept;
			respRedir = loc;
		}
		pthread_mutex_unlock(&g_sync_http_mu);
		pthread_mutex_lock(&w->mu);
		w->done = 1;
		pthread_cond_signal(&w->cv);
		pthread_mutex_unlock(&w->mu);
		if (__atomic_sub_fetch(&w->refcnt, 1, __ATOMIC_ACQ_REL) == 0) {
			pthread_cond_destroy(&w->cv);
			pthread_mutex_destroy(&w->mu);
			free(w);
		}
	}];
	if (task == nil) {
		pthread_cond_destroy(&w->cv);
		pthread_mutex_destroy(&w->mu);
		free(w);
		return nil;
	}
	[task resume];
	struct timeval tv;
	gettimeofday(&tv, NULL);
	struct timespec ts;
	ts.tv_sec = tv.tv_sec + (time_t)eff_timeout;
	ts.tv_nsec = (long)tv.tv_usec * 1000L;
	pthread_mutex_lock(&w->mu);
	int wrc = 0;
	while (!w->done && wrc == 0) {
		wrc = pthread_cond_timedwait(&w->cv, &w->mu, &ts);
	}
	long waited = w->done ? 0L : 1L;
	pthread_mutex_unlock(&w->mu);
	if (__atomic_sub_fetch(&w->refcnt, 1, __ATOMIC_ACQ_REL) == 0) {
		pthread_cond_destroy(&w->cv);
		pthread_mutex_destroy(&w->mu);
		free(w);
	}
	NSData *outData = nil;
	long outStatus = 0;
	NSString *outRedir = nil;
	pthread_mutex_lock(&g_sync_http_mu);
	if (waited != 0) {
		timedOut = true;
		respData = nil;
		respRedir = nil;
	} else {
		outData = respData;
		outStatus = respStatus;
		outRedir = respRedir;
	}
	pthread_mutex_unlock(&g_sync_http_mu);
	if (waited != 0) {
		[task cancel];
		return nil;
	}
	if (status_out != NULL) {
		*status_out = outStatus;
	}
	if (redir_out != NULL) {
		*redir_out = outRedir;
	}
	return outData;
}

static NSData *
rw_sapd_sign(NSData *data)
{
	if (t_in_sapd_sign > 0 || data == nil || ![data isKindOfClass:[NSData class]] ||
	    data.length == 0 || data.length > 4 * 1024 * 1024) {
		return nil;
	}
	if (rw_cb_is_open(&g_sapd_cb_mu, &g_sapd_cb)) {
		return nil;
	}
	NSURL *url = [NSURL URLWithString:@SAPD_SIGN_URL];
	if (url == nil) {
		return nil;
	}
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
	req.HTTPMethod = @"POST";
	req.HTTPBody = data;
	[req setValue:@"application/octet-stream" forHTTPHeaderField:@"Content-Type"];

	t_in_sapd_sign++;
	long status = 0;
	NSData *body = rw_sync_http_request(rw_sapd_session(), req, 15, 65536u, &status, NULL);
	t_in_sapd_sign--;
	if (status > 0) {
		rw_cb_ok(&g_sapd_cb_mu, &g_sapd_cb);
	} else {
		rw_cb_fail(&g_sapd_cb_mu, &g_sapd_cb, 2000LL, 16000LL);
	}
	return (status == 200 && body.length > 0) ? body : nil;
}

static id (*orig_mescal_session_signErr)(id, SEL, id, id, NSError *__autoreleasing *);
static id
hook_mescal_session_signErr(id self, SEL _cmd, id data, id bag, NSError *__autoreleasing *error)
{
	NSData *sig = rw_sapd_sign(data);
	if (sig.length > 0) {
		rw_log("redwood_store[%s]: mescal signData:bag:error: %lu -> %lu B\n",
		    g_proc, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
		if (error != NULL) {
			*error = nil;
		}
		return sig;
	}
	return orig_mescal_session_signErr != NULL ? orig_mescal_session_signErr(self, _cmd, data, bag, error) : nil;
}

static id (*orig_mescal_session_signBag)(id, SEL, id, id);
static id
hook_mescal_session_signBag(id self, SEL _cmd, id data, id bag)
{
	NSData *sig = rw_sapd_sign(data);
	Class promiseCls = objc_getClass("AMSPromise");
	if (sig.length > 0 && promiseCls != Nil) {
		id p = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel_registerName("promiseWithResult:"), sig);
		if (p != nil) {
			rw_log("redwood_store[%s]: mescal session signData:bag: %lu -> %lu B\n",
			    g_proc, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
			return p;
		}
	}
	return orig_mescal_session_signBag != NULL ? orig_mescal_session_signBag(self, _cmd, data, bag) : nil;
}

static id (*orig_mescal_sigPromise)(id, SEL, id, NSInteger, id);
static id
hook_mescal_sigPromise(id self, SEL _cmd, id data, NSInteger type, id bag)
{
	NSData *sig = rw_sapd_sign(data);
	Class promiseCls = objc_getClass("AMSPromise");
	if (sig.length > 0 && promiseCls != Nil) {
		id p = ((id (*)(id, SEL, id))objc_msgSend)((id)promiseCls, sel_registerName("promiseWithResult:"), sig);
		if (p != nil) {
			rw_log("redwood_store[%s]: mescal signaturePromiseFromData %lu -> %lu B\n",
			    g_proc, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
			return p;
		}
	}
	return orig_mescal_sigPromise != NULL ? orig_mescal_sigPromise(self, _cmd, data, type, bag) : nil;
}

static id (*orig_mescal_sigData)(id, SEL, id, NSInteger, id, NSError *__autoreleasing *);
static id
hook_mescal_sigData(id self, SEL _cmd, id data, NSInteger type, id bag, NSError *__autoreleasing *error)
{
	NSData *sig = rw_sapd_sign(data);
	if (sig.length > 0) {
		static uint32_t weather_sign_cnt = 0u;
		if (g_is_weather_mescal) {
			uint32_t n = __atomic_fetch_add(&weather_sign_cnt, 1u, __ATOMIC_RELAXED);
			if (n < 8u) {
				os_log(OS_LOG_DEFAULT,
				    "nezha_store27[%{public}s]: mescal sync signatureFromData #%{public}u (%{public}lu -> %{public}lu B)",
				    g_proc, n + 1u, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
			}
		}
		rw_log("redwood_store[%s]: mescal signatureFromData %lu -> %lu B\n",
		    g_proc, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
		if (error != NULL) {
			*error = nil;
		}
		return sig;
	}
	return orig_mescal_sigData != NULL ? orig_mescal_sigData(self, _cmd, data, type, bag, error) : nil;
}

static id (*orig_fp_signData)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_fp_signData(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	NSData *sig = rw_sapd_sign(data);
	if (sig.length > 0) {
		rw_log("redwood_store[%s]: mescal fp signData %lu -> %lu B\n",
		    g_proc, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
		if (error != NULL) {
			*error = nil;
		}
		return sig;
	}
	return orig_fp_signData != NULL ? orig_fp_signData(self, _cmd, data, error) : nil;
}

/* ARC-safe init ABI: self is ns_consumed (+1), return value is ns_returns_retained (+1). */
typedef id (*rw_fp_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSInteger, id,
    NSError *__autoreleasing *) __attribute__((ns_returns_retained));
typedef id (*rw_objc_alloc_fn_t)(id, SEL) __attribute__((ns_returns_retained));
typedef id (*rw_objc_init_fn_t)(__attribute__((ns_consumed)) id, SEL) __attribute__((ns_returns_retained));
typedef id (*rw_objc_init1_fn_t)(__attribute__((ns_consumed)) id, SEL, id) __attribute__((ns_returns_retained));
static rw_fp_init_fn_t orig_fp_initType = NULL;
static const void *kRwFpStubKey = &kRwFpStubKey;

__attribute__((ns_returns_retained))
static id
hook_fp_initType(__attribute__((ns_consumed)) id self, SEL _cmd, NSInteger type, id logKey,
    NSError *__autoreleasing *error)
{
	if (rw_fp_can_probe_native() && orig_fp_initType != NULL) {
		NSError *e = nil;
		id res = orig_fp_initType(self, _cmd, type, logKey, &e);
		if (res != nil) {
			rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
			if (error != NULL) {
				*error = e;
			}
			return res;
		}
		rw_fp_cb_record_fail();
	}
	if (error != NULL) {
		*error = nil;
	}
	Class cls = objc_getClass("AMSMescalFairPlay");
	if (cls == Nil) {
		return nil;
	}
	id stub = ((rw_objc_alloc_fn_t)objc_msgSend)((id)cls, sel_registerName("alloc"));
	if (stub != nil) {
		objc_setAssociatedObject(stub, kRwFpStubKey, @YES, OBJC_ASSOCIATION_RETAIN);
	}
	return stub;
}

static id (*orig_fp_exchangeData)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_fp_exchangeData(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	if (objc_getAssociatedObject(self, kRwFpStubKey) != nil) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:204
			                         userInfo:@{ NSLocalizedDescriptionKey: @"sapd loopback unavailable" }];
		}
		return nil;
	}
	return orig_fp_exchangeData != NULL ? orig_fp_exchangeData(self, _cmd, data, error) : nil;
}

static BOOL (*orig_fp_isComplete)(id, SEL);
static BOOL
hook_fp_isComplete(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

static BOOL (*orig_fp_verifySig)(id, SEL, id, id, NSError *__autoreleasing *);
static BOOL
hook_fp_verifySig(id self, SEL _cmd, id sig, id data, NSError *__autoreleasing *error)
{
	bool is_stub = (objc_getAssociatedObject(self, kRwFpStubKey) != nil);
	if (rw_fp_should_accept_verify(is_stub)) {
		if (error != NULL) {
			*error = nil;
		}
		return YES;
	}
	return orig_fp_verifySig != NULL ? orig_fp_verifySig(self, _cmd, sig, data, error) : NO;
}

static BOOL (*orig_fp_verifyPrime)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_fp_verifyPrime(id self, SEL _cmd, id sig, NSError *__autoreleasing *error)
{
	bool is_stub = (objc_getAssociatedObject(self, kRwFpStubKey) != nil);
	if (rw_fp_should_accept_verify(is_stub)) {
		if (error != NULL) {
			*error = nil;
		}
		return YES;
	}
	return orig_fp_verifyPrime != NULL ? orig_fp_verifyPrime(self, _cmd, sig, error) : NO;
}

/* Legacy StoreServices SSVFairPlaySAPSession bridge -> local loopback sapd */
static _Thread_local int t_in_ssv_sap = 0;

static id (*orig_ssv_sig_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_ssv_sig_err(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	if (t_in_ssv_sap == 0 && data != nil) {
		t_in_ssv_sap++;
		NSData *sig = rw_sapd_sign(data);
		t_in_ssv_sap--;
		if (sig.length > 0) {
			rw_log("redwood_store[%s]: SSVFairPlaySAPSession signatureWithData %lu -> %lu B\n",
			    g_proc, (unsigned long)[(NSData *)data length], (unsigned long)sig.length);
			if (error != NULL) {
				*error = nil;
			}
			return sig;
		}
	}
	return orig_ssv_sig_err != NULL ? orig_ssv_sig_err(self, _cmd, data, error) : nil;
}

static id (*orig_ssv_isign_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_ssv_isign_err(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	if (t_in_ssv_sap == 0 && data != nil) {
		t_in_ssv_sap++;
		NSData *sig = rw_sapd_sign(data);
		t_in_ssv_sap--;
		if (sig.length > 0) {
			if (error != NULL) {
				*error = nil;
			}
			return sig;
		}
	}
	return orig_ssv_isign_err != NULL ? orig_ssv_isign_err(self, _cmd, data, error) : nil;
}

static void (*orig_ssv_sign_comp)(id, SEL, id, void (^)(NSData *, NSError *));
static void
hook_ssv_sign_comp(id self, SEL _cmd, id data, void (^completion)(NSData *, NSError *))
{
	if (completion != nil && data != nil) {
		void (^cb)(NSData *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSData *sig = rw_sapd_sign(data);
			if (sig.length > 0) {
				cb(sig, nil);
				return;
			}
			if (orig_ssv_sign_comp != NULL) {
				orig_ssv_sign_comp(self, _cmd, data, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_ssv_sign_comp != NULL) {
		orig_ssv_sign_comp(self, _cmd, data, completion);
	}
}

static BOOL (*orig_ssv_primed)(id, SEL);
static BOOL
hook_ssv_primed(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

/*
 * v58-wave16: Self-healing native fairplayd lookup-storm suppression.
 * 23G90 disassembly verified:
 *   - -[AMSFairPlayContext fairplayContextIDWithError:] (0x19396633c) returns 0u + AMSErrorDomain/505
 *     when _XtCqEf5X fails (com.apple.fairplayd.versioned + com.apple.fairplayd lookup ESRCH).
 *   - -[SSDevice _fairPlayDeviceTypeString] (0x1d7b57e2c) returns nil when _CjHbHx fails.
 *   - -[SSVFairPlaySubscriptionController _enumerateSubscriptionInfoUsingBlock:] (0x1d7d5f86c)
 *     returns void without invoking block when FairPlay reports 0 subscriptions.
 * First call always probes orig (zero regression if fairplayd ever starts); failures arm exponential
 * cooldown (15s -> 120s) eliminating 30+ launchd failed-lookup storms during boot.
 */
static unsigned int (*orig_ams_fp_ctx_id)(id, SEL, NSError *__autoreleasing *);
static unsigned int
hook_ams_fp_ctx_id(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay context unavailable" }];
		}
		return 0u;
	}
	if (orig_ams_fp_ctx_id == NULL) {
		return 0u;
	}
	unsigned int ctx = orig_ams_fp_ctx_id(self, _cmd, error);
	if (ctx != 0u) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
	} else {
		rw_fp_cb_record_fail();
	}
	return ctx;
}

static unsigned int (*orig_kb_fp_ctx)(id, SEL, NSError *__autoreleasing *);
static unsigned int
hook_kb_fp_ctx(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay context unavailable" }];
		}
		return 0u;
	}
	if (orig_kb_fp_ctx == NULL) {
		return 0u;
	}
	unsigned int ctx = orig_kb_fp_ctx(self, _cmd, error);
	if (ctx != 0u) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
	} else {
		rw_fp_cb_record_fail();
	}
	return ctx;
}

static unsigned int (*orig_kb_fp_ctx_swift)(id, SEL, NSError *__autoreleasing *);
static unsigned int
hook_kb_fp_ctx_swift(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay context unavailable" }];
		}
		return 0u;
	}
	if (orig_kb_fp_ctx_swift == NULL) {
		return 0u;
	}
	unsigned int ctx = orig_kb_fp_ctx_swift(self, _cmd, error);
	if (ctx != 0u) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
	} else {
		rw_fp_cb_record_fail();
	}
	return ctx;
}

static BOOL (*orig_kb_import_div)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_kb_import_div(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay diversity bag unavailable" }];
		}
		return NO;
	}
	if (orig_kb_import_div == NULL) {
		return NO;
	}
	BOOL ok = orig_kb_import_div(self, _cmd, data, error);
	if (ok) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
	} else {
		rw_fp_cb_record_fail();
	}
	return ok;
}

static id (*orig_ss_fp_devtype)(id, SEL);
static id
hook_ss_fp_devtype(id self, SEL _cmd)
{
	if (!rw_fp_can_probe_native()) {
		return nil;
	}
	if (orig_ss_fp_devtype == NULL) {
		return nil;
	}
	id res = orig_ss_fp_devtype(self, _cmd);
	if (res != nil) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
	} else {
		rw_fp_cb_record_fail();
	}
	return res;
}

static void (*orig_ssv_sub_enum)(id, SEL, id);
static void
hook_ssv_sub_enum(id self, SEL _cmd, id block)
{
	if (!rw_fp_can_probe_native()) {
		return;
	}
	if (orig_ssv_sub_enum != NULL) {
		orig_ssv_sub_enum(self, _cmd, block);
	}
}

static id (*orig_ssv_sub_status)(id, SEL, unsigned long long);
static id
hook_ssv_sub_status(id self, SEL _cmd, unsigned long long accountUID)
{
	if (!rw_fp_can_probe_native()) {
		return nil;
	}
	if (orig_ssv_sub_status == NULL) {
		return nil;
	}
	id res = orig_ssv_sub_status(self, _cmd, accountUID);
	if (res == nil) {
		rw_fp_cb_record_fail();
	}
	return res;
}

static BOOL (*orig_ssv_sub_stop)(id, SEL, NSError *__autoreleasing *);
static BOOL
hook_ssv_sub_stop(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay unavailable" }];
		}
		return NO;
	}
	if (orig_ssv_sub_stop == NULL) {
		return NO;
	}
	BOOL ok = orig_ssv_sub_stop(self, _cmd, error);
	if (!ok) {
		rw_fp_cb_record_fail();
	}
	return ok;
}

static BOOL (*orig_ssv_sub_import1)(id, SEL, id, NSError *__autoreleasing *);
static BOOL
hook_ssv_sub_import1(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay unavailable" }];
		}
		return NO;
	}
	if (orig_ssv_sub_import1 == NULL) {
		return NO;
	}
	BOOL ok = orig_ssv_sub_import1(self, _cmd, data, error);
	if (!ok) {
		rw_fp_cb_record_fail();
	}
	return ok;
}

static BOOL (*orig_ssv_sub_import2)(id, SEL, id, id, NSError *__autoreleasing *);
static BOOL
hook_ssv_sub_import2(id self, SEL _cmd, id data, id leaseInfo, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay unavailable" }];
		}
		return NO;
	}
	if (orig_ssv_sub_import2 == NULL) {
		return NO;
	}
	BOOL ok = orig_ssv_sub_import2(self, _cmd, data, leaseInfo, error);
	if (!ok) {
		rw_fp_cb_record_fail();
	}
	return ok;
}

static BOOL (*orig_ssv_sub_genbag)(id, SEL, unsigned long long, unsigned int, id,
    NSData *__autoreleasing *, NSError *__autoreleasing *);
static BOOL
hook_ssv_sub_genbag(id self, SEL _cmd, unsigned long long accountUID, unsigned int txType,
    id machineIDData, NSData *__autoreleasing *outBagData, NSError *__autoreleasing *error)
{
	if (!rw_fp_can_probe_native()) {
		if (outBagData != NULL) {
			*outBagData = nil;
		}
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"SSVFairPlayErrorDomain"
			                             code:-1
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay unavailable" }];
		}
		return NO;
	}
	if (orig_ssv_sub_genbag == NULL) {
		return NO;
	}
	BOOL ok = orig_ssv_sub_genbag(self, _cmd, accountUID, txType, machineIDData, outBagData, error);
	if (!ok) {
		rw_fp_cb_record_fail();
	}
	return ok;
}

typedef id (*rw_ssv_sap_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSInteger)
    __attribute__((ns_returns_retained));
static rw_ssv_sap_init_fn_t orig_ssv_sap_ctx_init = NULL;

__attribute__((ns_returns_retained))
static id
hook_ssv_sap_ctx_init(__attribute__((ns_consumed)) id self, SEL _cmd, NSInteger version)
{
	if (!rw_fp_can_probe_native()) {
		return nil;
	}
	if (orig_ssv_sap_ctx_init == NULL) {
		return nil;
	}
	id res = orig_ssv_sap_ctx_init(self, _cmd, version);
	if (res == nil) {
		rw_fp_cb_record_fail();
	}
	return res;
}

typedef id (*rw_xpc_init_mach_fn_t)(__attribute__((ns_consumed)) id, SEL, id, NSUInteger)
    __attribute__((ns_returns_retained));
typedef id (*rw_xpc_init_ep_fn_t)(__attribute__((ns_consumed)) id, SEL, id)
    __attribute__((ns_returns_retained));
static rw_xpc_init_mach_fn_t orig_fp_xpc_init_mach = NULL;
static volatile uint32_t g_fp_xpc_blocked = 0u;

__attribute__((ns_returns_retained))
static id
hook_fp_xpc_init_mach(__attribute__((ns_consumed)) id self, SEL _cmd, id serviceName, NSUInteger options)
{
	rw_xpc_init_mach_fn_t orig_fn = __atomic_load_n(&orig_fp_xpc_init_mach, __ATOMIC_ACQUIRE);
	const char *svc_c = [serviceName isKindOfClass:[NSString class]]
	    ? [(NSString *)serviceName UTF8String]
	    : NULL;
	if (rw_store_is_blocked_fairplay_xpc(!rw_fp_can_probe_native(), svc_c)) {
		Class listenerCls = objc_getClass("NSXPCListener");
		SEL s_anon = sel_registerName("anonymousListener");
		SEL s_ep = sel_registerName("endpoint");
		SEL s_init_ep = sel_registerName("initWithListenerEndpoint:");
		SEL s_inv = sel_registerName("invalidate");
		if (listenerCls != Nil &&
		    [(id)listenerCls respondsToSelector:s_anon] &&
		    [self respondsToSelector:s_init_ep]) {
			id listener = ((id (*)(id, SEL))objc_msgSend)((id)listenerCls, s_anon);
			id ep = (listener != nil && [listener respondsToSelector:s_ep])
			    ? ((id (*)(id, SEL))objc_msgSend)(listener, s_ep)
			    : nil;
			if (ep != nil) {
				id conn = ((rw_xpc_init_ep_fn_t)objc_msgSend)(self, s_init_ep, ep);
				if ([listener respondsToSelector:s_inv]) {
					((void (*)(id, SEL))objc_msgSend)(listener, s_inv);
				}
				if (conn != nil && [conn respondsToSelector:s_inv]) {
					((void (*)(id, SEL))objc_msgSend)(conn, s_inv);
				}
				uint32_t prior = __atomic_fetch_add(&g_fp_xpc_blocked, 1u, __ATOMIC_RELAXED);
				if (prior == 0u && g_store_verbose) {
					rw_log("redwood_store[%s]: short-circuited %s XPC lookup (fairplayd absent)\n",
					    g_proc, svc_c);
				}
				return conn;
			}
			if (listener != nil && [listener respondsToSelector:s_inv]) {
				((void (*)(id, SEL))objc_msgSend)(listener, s_inv);
			}
		}
	}
	return orig_fn != NULL ? orig_fn(self, _cmd, serviceName, options) : nil;
}

static id
hook_fp_devtype_nil_only(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return nil;
}

/*
 * v58-wave22: C-level libxpc FairPlay IPC short-circuit.
 * Obfuscated CoreADI/FairPlay C helpers (_XtCqEf5X, _CjHbHx, MusicLibrary/HomeSharing)
 * call bootstrap_look_up / bootstrap_look_up2 / xpc_connection_create_mach_service
 * directly in libxpc.dylib, bypassing ObjC hooks. All 3 23G90 prologues are verified
 * PAC-clean (pacibsp + sub/stp/add, 0 PC-relative instructions in first 4 insns).
 * For xpc_connection_create_mach_service, we synthesize a genuine cancelled client
 * connection via anonymous listener -> xpc_endpoint_create ->
 * xpc_connection_create_from_endpoint (never returning a raw listener, which would
 * SIGABRT on send) with +1 raw ownership matching C/ARC callers and zero launchd IPC.
 */
typedef int (*rw_bs_lookup_fn_t)(uint32_t bp, const char *service_name, uint32_t *sp);
typedef int (*rw_bs_lookup2_fn_t)(uint32_t bp, const char *service_name, uint32_t *sp,
    pid_t target_pid, uint64_t flags);
typedef void *(*rw_xpc_create_mach_fn_t)(const char *name, void *targetq, uint64_t flags);
typedef void *(*rw_xpc_create_anon_fn_t)(const char *name, void *targetq);
typedef void *(*rw_xpc_ep_create_fn_t)(void *listener);
typedef void *(*rw_xpc_create_from_ep_fn_t)(void *endpoint);
typedef void (*rw_xpc_set_tq_fn_t)(void *conn, void *targetq);
typedef void (*rw_xpc_set_ev_fn_t)(void *conn, void *handler_block);
typedef void (*rw_xpc_void_fn_t)(void *obj);

static rw_bs_lookup_fn_t orig_fp_bootstrap_look_up = NULL;
static rw_bs_lookup2_fn_t orig_fp_bootstrap_look_up2 = NULL;
static rw_xpc_create_mach_fn_t orig_fp_xpc_create_mach = NULL;
static rw_xpc_create_anon_fn_t g_fn_xpc_create = NULL;
static rw_xpc_ep_create_fn_t g_fn_xpc_ep_create = NULL;
static rw_xpc_create_from_ep_fn_t g_fn_xpc_create_from_ep = NULL;
static rw_xpc_set_tq_fn_t g_fn_xpc_set_tq = NULL;
static rw_xpc_set_ev_fn_t g_fn_xpc_set_ev = NULL;
static rw_xpc_void_fn_t g_fn_xpc_cancel = NULL;
static rw_xpc_void_fn_t g_fn_xpc_resume = NULL;
static rw_xpc_void_fn_t g_fn_xpc_release = NULL;
static pthread_mutex_t g_fp_ipc_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t g_fp_c_ipc_blocked = 0u;
static _Thread_local int t_in_fp_xpc_hook = 0;

static int
hook_fp_bootstrap_look_up(uint32_t bp, const char *service_name, uint32_t *sp)
{
	if (rw_store_should_short_circuit_bootstrap(!rw_fp_can_probe_native(), service_name)) {
		if (sp != NULL) {
			*sp = 0u;
		}
		uint32_t prior = __atomic_fetch_add(&g_fp_c_ipc_blocked, 1u, __ATOMIC_RELAXED);
		if (prior == 0u && g_store_verbose) {
			rw_log("redwood_store[%s]: short-circuited bootstrap_look_up(%s)\n",
			    g_proc, service_name);
		}
		return RW_FP_BOOTSTRAP_UNKNOWN_SERVICE;
	}
	rw_bs_lookup_fn_t orig_fn = __atomic_load_n(&orig_fp_bootstrap_look_up, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		return orig_fn(bp, service_name, sp);
	}
	if (sp != NULL) {
		*sp = 0u;
	}
	return RW_FP_BOOTSTRAP_UNKNOWN_SERVICE;
}

static int
hook_fp_bootstrap_look_up2(uint32_t bp, const char *service_name, uint32_t *sp,
    pid_t target_pid, uint64_t flags)
{
	if (rw_store_should_short_circuit_bootstrap(!rw_fp_can_probe_native(), service_name)) {
		if (sp != NULL) {
			*sp = 0u;
		}
		uint32_t prior = __atomic_fetch_add(&g_fp_c_ipc_blocked, 1u, __ATOMIC_RELAXED);
		if (prior == 0u && g_store_verbose) {
			rw_log("redwood_store[%s]: short-circuited bootstrap_look_up2(%s)\n",
			    g_proc, service_name);
		}
		return RW_FP_BOOTSTRAP_UNKNOWN_SERVICE;
	}
	rw_bs_lookup2_fn_t orig_fn = __atomic_load_n(&orig_fp_bootstrap_look_up2, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		return orig_fn(bp, service_name, sp, target_pid, flags);
	}
	if (sp != NULL) {
		*sp = 0u;
	}
	return RW_FP_BOOTSTRAP_UNKNOWN_SERVICE;
}

static void *
hook_fp_xpc_create_mach(const char *name, void *targetq, uint64_t flags)
{
	if (t_in_fp_xpc_hook == 0 &&
	    rw_store_should_short_circuit_bootstrap(!rw_fp_can_probe_native(), name)) {
		rw_xpc_create_anon_fn_t fn_create = __atomic_load_n(&g_fn_xpc_create, __ATOMIC_ACQUIRE);
		rw_xpc_ep_create_fn_t fn_ep = __atomic_load_n(&g_fn_xpc_ep_create, __ATOMIC_ACQUIRE);
		rw_xpc_create_from_ep_fn_t fn_from_ep = __atomic_load_n(&g_fn_xpc_create_from_ep, __ATOMIC_ACQUIRE);
		rw_xpc_set_tq_fn_t fn_set_tq = __atomic_load_n(&g_fn_xpc_set_tq, __ATOMIC_ACQUIRE);
		rw_xpc_set_ev_fn_t fn_set_ev = __atomic_load_n(&g_fn_xpc_set_ev, __ATOMIC_ACQUIRE);
		rw_xpc_void_fn_t fn_cancel = __atomic_load_n(&g_fn_xpc_cancel, __ATOMIC_ACQUIRE);
		rw_xpc_void_fn_t fn_resume = __atomic_load_n(&g_fn_xpc_resume, __ATOMIC_ACQUIRE);
		rw_xpc_void_fn_t fn_release = __atomic_load_n(&g_fn_xpc_release, __ATOMIC_ACQUIRE);
		if (fn_create != NULL && fn_ep != NULL && fn_from_ep != NULL &&
		    fn_set_ev != NULL && fn_cancel != NULL && fn_resume != NULL && fn_release != NULL) {
			static void (^const k_noop_ev)(void *) = ^(void *ev) {
				(void)ev;
			};
			t_in_fp_xpc_hook++;
			void *client = NULL;
			void *listener = fn_create(NULL, NULL);
			if (listener != NULL) {
				void *ep = fn_ep(listener);
				if (ep != NULL) {
					client = fn_from_ep(ep);
					if (client != NULL && targetq != NULL && fn_set_tq != NULL) {
						fn_set_tq(client, targetq);
					}
					fn_release(ep);
				}
				/*
				 * 23G90 __xpc_connection_dispose (0x197f88eec) enforces BOTH
				 * state==0x8 (cancelled+finalized) AND suspend_count==0 before
				 * final release; set a global no-op event handler, cancel, and
				 * resume listener so its receive right tears down cleanly with
				 * zero _xpc_api_misuse while client stays fresh and immediately
				 * observes XPC_ERROR_CONNECTION_INVALID upon caller resume.
				 */
				fn_set_ev(listener, (__bridge void *)k_noop_ev);
				fn_cancel(listener);
				fn_resume(listener);
				fn_release(listener);
			}
			t_in_fp_xpc_hook--;
			if (client != NULL) {
				uint32_t prior = __atomic_fetch_add(&g_fp_c_ipc_blocked, 1u, __ATOMIC_RELAXED);
				if (prior == 0u && g_store_verbose) {
					rw_log("redwood_store[%s]: short-circuited xpc_connection_create_mach_service(%s)\n",
					    g_proc, name);
				}
				return client;
			}
		}
	}
	rw_xpc_create_mach_fn_t orig_fn = __atomic_load_n(&orig_fp_xpc_create_mach, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(name, targetq, flags) : NULL;
}

static void
install_fp_ipc_hooks(void)
{
	static bool fp_ipc_done = false;
	if (!rw_store_should_install_fp_ipc_hooks(g_is_store_proc, g_is_passd, g_is_fp_guard_only,
	        rw_fp_daemon_files_present(), g_fp_force_probe)) {
		return;
	}
	pthread_mutex_lock(&g_fp_ipc_mu);
	if (fp_ipc_done) {
		pthread_mutex_unlock(&g_fp_ipc_mu);
		return;
	}
	fp_ipc_done = true;
	rw_mshook_fn_t mshook = rw_resolve_mshook();
	if (mshook == NULL) {
		pthread_mutex_unlock(&g_fp_ipc_mu);
		return;
	}
	int cnt = 0;
	void *sym_bs1 = dlsym(RTLD_DEFAULT, "bootstrap_look_up");
	void *sym_bs2 = dlsym(RTLD_DEFAULT, "bootstrap_look_up2");
	void *sym_xpc = dlsym(RTLD_DEFAULT, "xpc_connection_create_mach_service");
	if (sym_bs1 != NULL) {
		mshook(sym_bs1, (void *)hook_fp_bootstrap_look_up, (void **)&orig_fp_bootstrap_look_up);
		cnt++;
	}
	if (sym_bs2 != NULL && sym_bs2 != sym_bs1) {
		mshook(sym_bs2, (void *)hook_fp_bootstrap_look_up2, (void **)&orig_fp_bootstrap_look_up2);
		cnt++;
	}
	if (sym_xpc != NULL) {
		rw_xpc_create_anon_fn_t fn_create =
		    (rw_xpc_create_anon_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_create");
		rw_xpc_ep_create_fn_t fn_ep =
		    (rw_xpc_ep_create_fn_t)dlsym(RTLD_DEFAULT, "xpc_endpoint_create");
		rw_xpc_create_from_ep_fn_t fn_from_ep =
		    (rw_xpc_create_from_ep_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_create_from_endpoint");
		rw_xpc_set_tq_fn_t fn_set_tq =
		    (rw_xpc_set_tq_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_set_target_queue");
		rw_xpc_set_ev_fn_t fn_set_ev =
		    (rw_xpc_set_ev_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_set_event_handler");
		rw_xpc_void_fn_t fn_cancel =
		    (rw_xpc_void_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_cancel");
		rw_xpc_void_fn_t fn_resume =
		    (rw_xpc_void_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_resume");
		rw_xpc_void_fn_t fn_release =
		    (rw_xpc_void_fn_t)dlsym(RTLD_DEFAULT, "xpc_release");
		if (fn_create != NULL && fn_ep != NULL && fn_from_ep != NULL &&
		    fn_set_ev != NULL && fn_cancel != NULL && fn_resume != NULL && fn_release != NULL) {
			__atomic_store_n(&g_fn_xpc_create, fn_create, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_ep_create, fn_ep, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_create_from_ep, fn_from_ep, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_set_tq, fn_set_tq, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_set_ev, fn_set_ev, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_cancel, fn_cancel, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_resume, fn_resume, __ATOMIC_RELEASE);
			__atomic_store_n(&g_fn_xpc_release, fn_release, __ATOMIC_RELEASE);
			mshook(sym_xpc, (void *)hook_fp_xpc_create_mach, (void **)&orig_fp_xpc_create_mach);
			cnt++;
		}
	}
	__atomic_thread_fence(__ATOMIC_RELEASE);
	pthread_mutex_unlock(&g_fp_ipc_mu);
	if (cnt > 0) {
		rw_record_boot_hooks(RW_GRP_FP, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[%s]: installed FairPlay C-IPC short-circuit hooks (%d)\n",
			    g_proc, cnt);
		}
	}
}

/*
 * Native arm64e PAC dyld __DATA,__interpose for FairPlay C-IPC short-circuit
 * (replaces MSHookFunction on nezha where libsubstrate is absent).
 * Only blocks com.apple.fairplayd{,.versioned,.xpc}; never touches
 * com.apple.fairplaydeviceidentityd or any other Mach service.
 */
extern int bootstrap_look_up(uint32_t bp, const char *service_name, uint32_t *sp);
extern int bootstrap_look_up2(uint32_t bp, const char *service_name, uint32_t *sp,
    pid_t target_pid, uint64_t flags);
extern void *nezha_orig_xpc_connection_create_mach_service(const char *name, void *targetq, uint64_t flags)
    __asm("_xpc_connection_create_mach_service");

static void
rw_ensure_xpc_helper_syms(void)
{
	static dispatch_once_t xpcOnce;
	dispatch_once(&xpcOnce, ^{
		__atomic_store_n(&g_fn_xpc_create,
		    (rw_xpc_create_anon_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_create"), __ATOMIC_RELEASE);
		__atomic_store_n(&g_fn_xpc_ep_create,
		    (rw_xpc_ep_create_fn_t)dlsym(RTLD_DEFAULT, "xpc_endpoint_create"), __ATOMIC_RELEASE);
		__atomic_store_n(&g_fn_xpc_create_from_ep,
		    (rw_xpc_create_from_ep_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_create_from_endpoint"), __ATOMIC_RELEASE);
		__atomic_store_n(&g_fn_xpc_set_tq,
		    (rw_xpc_set_tq_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_set_target_queue"), __ATOMIC_RELEASE);
		__atomic_store_n(&g_fn_xpc_set_ev,
		    (rw_xpc_set_ev_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_set_event_handler"), __ATOMIC_RELEASE);
		__atomic_store_n(&g_fn_xpc_cancel,
		    (rw_xpc_void_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_cancel"), __ATOMIC_RELEASE);
		__atomic_store_n(&g_fn_xpc_resume,
		    (rw_xpc_void_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_resume"), __ATOMIC_RELEASE);
		__atomic_store_n(&g_fn_xpc_release,
		    (rw_xpc_void_fn_t)dlsym(RTLD_DEFAULT, "xpc_release"), __ATOMIC_RELEASE);
	});
}

#if defined(NEZHA_HAVE_INTERPOSE_BS1) && NEZHA_HAVE_INTERPOSE_BS1
static int
interpose_bootstrap_look_up(uint32_t bp, const char *service_name, uint32_t *sp)
{
	rw_ensure_proc_flags();
	if (g_needs_fp_ipc_guard && rw_store_should_short_circuit_bootstrap(true, service_name)) {
		if (sp != NULL) {
			*sp = 0u;
		}
		uint32_t prior = __atomic_fetch_add(&g_fp_c_ipc_blocked, 1u, __ATOMIC_RELAXED);
		if (prior < 4u) {
			os_log(OS_LOG_DEFAULT, "nezha_store27[%{public}s]: interpose short-circuited bootstrap_look_up(%{public}s) #%{public}u", g_proc, service_name, prior + 1u);
			rw_log("nezha_store27[%s]: interpose short-circuited bootstrap_look_up(%s) #%u\n",
			    g_proc, service_name, prior + 1u);
		}
		return RW_FP_BOOTSTRAP_UNKNOWN_SERVICE;
	}
	return bootstrap_look_up(bp, service_name, sp);
}
DYLD_INTERPOSE(interpose_bootstrap_look_up, bootstrap_look_up)
#endif

#if defined(NEZHA_HAVE_INTERPOSE_BS2) && NEZHA_HAVE_INTERPOSE_BS2
static int
interpose_bootstrap_look_up2(uint32_t bp, const char *service_name, uint32_t *sp,
    pid_t target_pid, uint64_t flags)
{
	rw_ensure_proc_flags();
	if (g_needs_fp_ipc_guard && rw_store_should_short_circuit_bootstrap(true, service_name)) {
		if (sp != NULL) {
			*sp = 0u;
		}
		uint32_t prior = __atomic_fetch_add(&g_fp_c_ipc_blocked, 1u, __ATOMIC_RELAXED);
		if (prior < 4u) {
			os_log(OS_LOG_DEFAULT, "nezha_store27[%{public}s]: interpose short-circuited bootstrap_look_up2(%{public}s) #%{public}u", g_proc, service_name, prior + 1u);
			rw_log("nezha_store27[%s]: interpose short-circuited bootstrap_look_up2(%s) #%u\n",
			    g_proc, service_name, prior + 1u);
		}
		return RW_FP_BOOTSTRAP_UNKNOWN_SERVICE;
	}
	return bootstrap_look_up2(bp, service_name, sp, target_pid, flags);
}
DYLD_INTERPOSE(interpose_bootstrap_look_up2, bootstrap_look_up2)
#endif

#if defined(NEZHA_HAVE_INTERPOSE_XPC_MACH) && NEZHA_HAVE_INTERPOSE_XPC_MACH
static void *
interpose_xpc_connection_create_mach_service(const char *name, void *targetq, uint64_t flags)
{
	rw_ensure_proc_flags();
	if (t_in_fp_xpc_hook == 0 && g_needs_fp_ipc_guard &&
	    rw_store_should_short_circuit_bootstrap(true, name)) {
		rw_ensure_xpc_helper_syms();
		rw_xpc_create_anon_fn_t fn_create = __atomic_load_n(&g_fn_xpc_create, __ATOMIC_ACQUIRE);
		rw_xpc_ep_create_fn_t fn_ep = __atomic_load_n(&g_fn_xpc_ep_create, __ATOMIC_ACQUIRE);
		rw_xpc_create_from_ep_fn_t fn_from_ep = __atomic_load_n(&g_fn_xpc_create_from_ep, __ATOMIC_ACQUIRE);
		rw_xpc_set_tq_fn_t fn_set_tq = __atomic_load_n(&g_fn_xpc_set_tq, __ATOMIC_ACQUIRE);
		rw_xpc_set_ev_fn_t fn_set_ev = __atomic_load_n(&g_fn_xpc_set_ev, __ATOMIC_ACQUIRE);
		rw_xpc_void_fn_t fn_cancel = __atomic_load_n(&g_fn_xpc_cancel, __ATOMIC_ACQUIRE);
		rw_xpc_void_fn_t fn_resume = __atomic_load_n(&g_fn_xpc_resume, __ATOMIC_ACQUIRE);
		rw_xpc_void_fn_t fn_release = __atomic_load_n(&g_fn_xpc_release, __ATOMIC_ACQUIRE);
		if (fn_create != NULL && fn_ep != NULL && fn_from_ep != NULL &&
		    fn_set_ev != NULL && fn_cancel != NULL && fn_resume != NULL && fn_release != NULL) {
			static void (^const k_noop_ev)(void *) = ^(void *ev) {
				(void)ev;
			};
			t_in_fp_xpc_hook++;
			void *client = NULL;
			void *listener = fn_create(NULL, NULL);
			if (listener != NULL) {
				void *ep = fn_ep(listener);
				if (ep != NULL) {
					client = fn_from_ep(ep);
					if (client != NULL && targetq != NULL && fn_set_tq != NULL) {
						fn_set_tq(client, targetq);
					}
					fn_release(ep);
				}
				fn_set_ev(listener, (__bridge void *)k_noop_ev);
				fn_cancel(listener);
				fn_resume(listener);
				fn_release(listener);
			}
			t_in_fp_xpc_hook--;
			if (client != NULL) {
				uint32_t prior = __atomic_fetch_add(&g_fp_c_ipc_blocked, 1u, __ATOMIC_RELAXED);
				if (prior < 4u) {
					os_log(OS_LOG_DEFAULT, "nezha_store27[%{public}s]: interpose short-circuited xpc_mach(%{public}s) #%{public}u", g_proc, name, prior + 1u);
					rw_log("nezha_store27[%s]: interpose short-circuited xpc_mach(%s) #%u\n",
					    g_proc, name, prior + 1u);
				}
				return client;
			}
		}
	}
	return nezha_orig_xpc_connection_create_mach_service(name, targetq, flags);
}
DYLD_INTERPOSE(interpose_xpc_connection_create_mach_service, nezha_orig_xpc_connection_create_mach_service)
#endif


static void
install_fp_guard_hooks(void)
{
	static int done_fp_ctx = 0;
	static int done_kb_fp = 0;
	static int done_ss_fp = 0;
	static int done_sap_ctx = 0;
	static int done_fp_xpc = 0;
	static int done_ua_nil = 0;

	if (!rw_store_proc_wants_fp_guard_w22(g_is_store_proc, g_is_passd, g_is_fp_guard_only)) {
		return;
	}
	if (!done_fp_ctx && objc_getClass("AMSFairPlayContext") != Nil) {
		if (rw_hook_method("AMSFairPlayContext", "fairplayContextIDWithError:", false,
		        (IMP)hook_ams_fp_ctx_id, (IMP *)&orig_ams_fp_ctx_id)) {
			done_fp_ctx = 1;
			rw_record_boot_hooks(RW_GRP_FP, 1);
		}
	}
	if (!done_kb_fp && objc_getClass("AMSKeybag") != Nil) {
		int cnt = 0;
		cnt += rw_hook_method("AMSKeybag", "fairplayContextWithError:", false,
		    (IMP)hook_kb_fp_ctx, (IMP *)&orig_kb_fp_ctx) ? 1 : 0;
		cnt += rw_hook_method("AMSKeybag", "fairplayContextWithErrorForSwift:", false,
		    (IMP)hook_kb_fp_ctx_swift, (IMP *)&orig_kb_fp_ctx_swift) ? 1 : 0;
		cnt += rw_hook_method("AMSKeybag", "importDiversityBagWithData:error:", false,
		    (IMP)hook_kb_import_div, (IMP *)&orig_kb_import_div) ? 1 : 0;
		if (cnt > 0) {
			done_kb_fp = 1;
			rw_record_boot_hooks(RW_GRP_FP, cnt);
		}
	}
	if (!done_ss_fp &&
	    (objc_getClass("SSDevice") != Nil || objc_getClass("SSVFairPlaySubscriptionController") != Nil)) {
		int cnt = 0;
		cnt += rw_hook_method("SSDevice", "_fairPlayDeviceTypeString", false,
		    (IMP)hook_ss_fp_devtype, (IMP *)&orig_ss_fp_devtype) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySubscriptionController", "_enumerateSubscriptionInfoUsingBlock:", false,
		    (IMP)hook_ssv_sub_enum, (IMP *)&orig_ssv_sub_enum) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySubscriptionController", "subscriptionStatusForAccountUniqueIdentifier:", false,
		    (IMP)hook_ssv_sub_status, (IMP *)&orig_ssv_sub_status) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySubscriptionController", "stopSubscriptionLease:", false,
		    (IMP)hook_ssv_sub_stop, (IMP *)&orig_ssv_sub_stop) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySubscriptionController", "importSubscriptionKeyBagData:returningError:", false,
		    (IMP)hook_ssv_sub_import1, (IMP *)&orig_ssv_sub_import1) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySubscriptionController", "importSubscriptionKeyBagData:leaseInfoData:returningError:", false,
		    (IMP)hook_ssv_sub_import2, (IMP *)&orig_ssv_sub_import2) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySubscriptionController",
		    "generateSubscriptionBagRequestWithAccountUniqueIdentifier:transactionType:machineIDData:returningSubscriptionBagData:error:",
		    false, (IMP)hook_ssv_sub_genbag, (IMP *)&orig_ssv_sub_genbag) ? 1 : 0;
		if (cnt > 0) {
			done_ss_fp = 1;
			rw_record_boot_hooks(RW_GRP_FP, cnt);
		}
	}
	if (!done_sap_ctx && objc_getClass("SSVFairPlaySAPContext") != Nil) {
		if (rw_hook_method("SSVFairPlaySAPContext", "initWithSAPVersion:", false,
		        (IMP)hook_ssv_sap_ctx_init, (IMP *)&orig_ssv_sap_ctx_init)) {
			done_sap_ctx = 1;
			rw_record_boot_hooks(RW_GRP_FP, 1);
		}
	}
	if (!done_fp_xpc && objc_getClass("NSXPCConnection") != Nil) {
		if (rw_hook_method("NSXPCConnection", "initWithMachServiceName:options:", false,
		        (IMP)hook_fp_xpc_init_mach, (IMP *)&orig_fp_xpc_init_mach)) {
			done_fp_xpc = 1;
			rw_record_boot_hooks(RW_GRP_FP, 1);
		}
	}
	if (!done_ua_nil && (g_is_passd || g_is_fp_guard_only) && objc_getClass("AMSUserAgent") != Nil) {
		if (rw_hook_method("AMSUserAgent", "_sharedComponentFairPlayDeviceType", false,
		        (IMP)hook_fp_devtype_nil_only, NULL)) {
			done_ua_nil = 1;
			rw_record_boot_hooks(RW_GRP_FP, 1);
		}
	}
	if (g_is_fp_guard_only && done_fp_ctx && done_kb_fp && done_ss_fp && done_sap_ctx && done_fp_xpc && done_ua_nil) {
		__atomic_store_n(&g_fp_guard_only_all_done, 1, __ATOMIC_RELEASE);
		if (g_is_itunescloudd) {
			__atomic_store_n(&g_itunescloudd_all_done, 1, __ATOMIC_RELEASE);
		}
	}
}

/* ============================================================================
 * PART 1B: RedwoodMetal NBFunction.functionConstantsDictionary -> MTLFunctionConstant
 * Fixes Swift VFX.framework Dictionary._unconditionallyBridgeFromObjectiveC
 * (swift_dynamicCastFailure because NBFunctionConstant inherits from NSObject).
 * ============================================================================ */
static id (*orig_nb_func_consts)(id, SEL);
static volatile int g_metal_vfx_hooked = 0;
static pthread_mutex_t g_metal_vfx_mu = PTHREAD_MUTEX_INITIALIZER;

static id
hook_nb_func_consts(id self, SEL _cmd)
{
	if (orig_nb_func_consts == NULL) {
		return nil;
	}
	static char kRwNbFuncConstsKey;
	id cached = objc_getAssociatedObject(self, &kRwNbFuncConstsKey);
	if (cached != nil) {
		if (cached == (id)kCFBooleanFalse) {
			return orig_nb_func_consts(self, _cmd);
		}
		return cached;
	}
	id raw = orig_nb_func_consts(self, _cmd);
	if (raw == nil || ![raw isKindOfClass:[NSDictionary class]]) {
		return raw;
	}
	NSDictionary *dict = (NSDictionary *)raw;
	if (dict.count == 0) {
		objc_setAssociatedObject(self, &kRwNbFuncConstsKey, (id)kCFBooleanFalse, OBJC_ASSOCIATION_RETAIN);
		return dict;
	}
	static Class s_mtlBaseCls = Nil;
	static Class s_mtlIntCls = Nil;
	static SEL s_initSel = NULL;
	static SEL s_nameSel = NULL;
	static SEL s_typeSel = NULL;
	static SEL s_indexSel = NULL;
	static SEL s_isReqSel = NULL;
	static SEL s_reqSel = NULL;
	static BOOL s_canInit = NO;
	static dispatch_once_t s_mtlOnce;
	dispatch_once(&s_mtlOnce, ^{
		s_mtlBaseCls = objc_getClass("MTLFunctionConstant");
		s_mtlIntCls = objc_getClass("MTLFunctionConstantInternal");
		s_initSel = sel_registerName("initWithName:type:index:required:");
		s_nameSel = sel_registerName("name");
		s_typeSel = sel_registerName("type");
		s_indexSel = sel_registerName("index");
		s_isReqSel = sel_registerName("isRequired");
		s_reqSel = sel_registerName("required");
		s_canInit = (s_mtlBaseCls != Nil && s_mtlIntCls != Nil &&
		    [s_mtlIntCls instancesRespondToSelector:s_initSel]);
	});
	if (!s_canInit) {
		return dict;
	}
	typedef id (*mtl_fc_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSString *, NSUInteger,
	    NSUInteger, BOOL) __attribute__((ns_returns_retained));
	BOOL needsWrap = NO;
	for (id k in dict) {
		id v = dict[k];
		if (![v isKindOfClass:s_mtlBaseCls]) {
			needsWrap = YES;
			break;
		}
	}
	if (!needsWrap) {
		objc_setAssociatedObject(self, &kRwNbFuncConstsKey, (id)kCFBooleanFalse, OBJC_ASSOCIATION_RETAIN);
		return dict;
	}
	NSMutableDictionary *out = [NSMutableDictionary dictionaryWithCapacity:dict.count];
	for (id k in dict) {
		id v = dict[k];
		if ([v isKindOfClass:s_mtlBaseCls]) {
			out[k] = v;
			continue;
		}
		NSString *cname = nil;
		if ([v respondsToSelector:s_nameSel]) {
			cname = ((NSString *(*)(id, SEL))objc_msgSend)(v, s_nameSel);
		}
		if (cname == nil && [k isKindOfClass:[NSString class]]) {
			cname = (NSString *)k;
		}
		if (cname == nil) {
			continue;
		}
		NSUInteger ctype = 0;
		if ([v respondsToSelector:s_typeSel]) {
			ctype = ((NSUInteger (*)(id, SEL))objc_msgSend)(v, s_typeSel);
		}
		NSUInteger cindex = 0;
		if ([v respondsToSelector:s_indexSel]) {
			cindex = ((NSUInteger (*)(id, SEL))objc_msgSend)(v, s_indexSel);
		}
		BOOL creq = NO;
		if ([v respondsToSelector:s_isReqSel]) {
			creq = ((BOOL (*)(id, SEL))objc_msgSend)(v, s_isReqSel);
		} else if ([v respondsToSelector:s_reqSel]) {
			creq = ((BOOL (*)(id, SEL))objc_msgSend)(v, s_reqSel);
		}
		id allocObj = ((rw_objc_alloc_fn_t)objc_msgSend)((id)s_mtlIntCls, sel_registerName("alloc"));
		id realFc = allocObj != nil
		    ? ((mtl_fc_init_fn_t)objc_msgSend)(allocObj, s_initSel, cname, ctype, cindex, creq)
		    : nil;
		if (realFc != nil) {
			out[k] = realFc;
		}
	}
	NSDictionary *immutable = [out copy];
	if (immutable != nil) {
		objc_setAssociatedObject(self, &kRwNbFuncConstsKey, immutable, OBJC_ASSOCIATION_RETAIN);
		return immutable;
	}
	return out;
}

static void
try_hook_metal_vfx(void)
{
	if (__atomic_load_n(&g_metal_vfx_hooked, __ATOMIC_ACQUIRE)) {
		return;
	}
	pthread_mutex_lock(&g_metal_vfx_mu);
	if (!__atomic_load_n(&g_metal_vfx_hooked, __ATOMIC_RELAXED) &&
	    objc_getClass("NBFunction") != Nil &&
	    rw_hook_method("NBFunction", "functionConstantsDictionary", false,
	        (IMP)hook_nb_func_consts, (IMP *)&orig_nb_func_consts)) {
		__atomic_store_n(&g_metal_vfx_hooked, 1, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&g_metal_vfx_mu);
		rw_record_boot_hooks(RW_GRP_VFX, 1);
		if (g_store_verbose) {
			rw_log("redwood_store[%s]: hooked NBFunction.functionConstantsDictionary -> MTLFunctionConstantInternal\n",
			    g_proc);
		}
		return;
	}
	pthread_mutex_unlock(&g_metal_vfx_mu);
}

/* NSPPrivateAccessTokenFetcher fast error (eliminates 30s timeout stall) */
static void (*orig_pat_fetch)(id, SEL, dispatch_queue_t, id);
static volatile int g_pat_hooked = 0;

static void
hook_pat_fetch(id self, SEL _cmd, dispatch_queue_t queue, id handler)
{
	(void)self;
	(void)_cmd;
	if (handler == nil) {
		return;
	}
	static int logged = 0;
	if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 2) {
		rw_log("redwood_store[%s]: PAT unavailable -> immediate fallback\n", g_proc);
	}
	void (^done)(NSData *, NSError *) = [(void (^)(NSData *, NSError *))handler copy];
	NSError *err = [NSError errorWithDomain:@"NSPErrorDomain"
	                                   code:1
	                               userInfo:@{ NSLocalizedDescriptionKey: @"PAT unavailable on device" }];
	dispatch_queue_t q = queue != nil ? queue : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
	dispatch_async(q, ^{
		done(nil, err);
	});
}

static void
try_hook_pat(void)
{
	if (g_pat_hooked) {
		return;
	}
	if (rw_hook_method("NSPPrivateAccessTokenFetcher", "fetchTokenWithQueue:completionHandler:",
	        false, (IMP)hook_pat_fetch, (IMP *)&orig_pat_fetch)) {
		g_pat_hooked = 1;
		rw_record_boot_hooks(RW_GRP_PAT, 1);
		if (g_store_verbose) {
			rw_log("redwood_store[%s]: hooked NSPPrivateAccessTokenFetcher\n", g_proc);
		}
	}
}

static void
install_mescal_hooks(void)
{
	static int done_ams = 0;
	static int done_ssv = 0;
	if (!done_ams &&
	    (objc_getClass("AMSMescalSession") != Nil ||
	     objc_getClass("AMSMescal") != Nil ||
	     objc_getClass("AMSMescalFairPlay") != Nil)) {
		int cnt = 0;
		cnt += rw_hook_method("AMSMescalSession", "signData:bag:error:", false,
		    (IMP)hook_mescal_session_signErr, (IMP *)&orig_mescal_session_signErr) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalSession", "signData:bag:", false,
		    (IMP)hook_mescal_session_signBag, (IMP *)&orig_mescal_session_signBag) ? 1 : 0;
		cnt += rw_hook_method("AMSMescal", "signaturePromiseFromData:type:bag:", true,
		    (IMP)hook_mescal_sigPromise, (IMP *)&orig_mescal_sigPromise) ? 1 : 0;
		cnt += rw_hook_method("AMSMescal", "signatureFromData:type:bag:error:", true,
		    (IMP)hook_mescal_sigData, (IMP *)&orig_mescal_sigData) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "signData:error:", false,
		    (IMP)hook_fp_signData, (IMP *)&orig_fp_signData) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "initWithMescalType:logKey:error:", false,
		    (IMP)hook_fp_initType, (IMP *)&orig_fp_initType) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "exchangeData:error:", false,
		    (IMP)hook_fp_exchangeData, (IMP *)&orig_fp_exchangeData) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "isComplete", false,
		    (IMP)hook_fp_isComplete, (IMP *)&orig_fp_isComplete) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "verifySignature:forData:error:", false,
		    (IMP)hook_fp_verifySig, (IMP *)&orig_fp_verifySig) ? 1 : 0;
		cnt += rw_hook_method("AMSMescalFairPlay", "verifyPrimeSignature:error:", false,
		    (IMP)hook_fp_verifyPrime, (IMP *)&orig_fp_verifyPrime) ? 1 : 0;
		if (cnt > 0) {
			done_ams = 1;
			if (g_is_weather_mescal) {
				__atomic_store_n(&g_weather_mescal_all_done, 1, __ATOMIC_RELEASE);
			}
			rw_record_boot_hooks(RW_GRP_MESCAL, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: mescal hooks installed (%d)\n", g_proc, cnt);
			}
		}
	}
	if (!done_ssv && g_is_store_proc && objc_getClass("SSVFairPlaySAPSession") != Nil) {
		int cnt = 0;
		cnt += rw_hook_method("SSVFairPlaySAPSession", "signatureWithData:error:", false,
		    (IMP)hook_ssv_sig_err, (IMP *)&orig_ssv_sig_err) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySAPSession", "_signData:error:", false,
		    (IMP)hook_ssv_isign_err, (IMP *)&orig_ssv_isign_err) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySAPSession", "signData:completionBlock:", false,
		    (IMP)hook_ssv_sign_comp, (IMP *)&orig_ssv_sign_comp) ? 1 : 0;
		cnt += rw_hook_method("SSVFairPlaySAPSession", "primed", false,
		    (IMP)hook_ssv_primed, (IMP *)&orig_ssv_primed) ? 1 : 0;
		if (cnt > 0) {
			done_ssv = 1;
			rw_record_boot_hooks(RW_GRP_SSV, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: SSVFairPlaySAPSession hooks installed (%d)\n", g_proc, cnt);
			}
		}
	}
	install_fp_guard_hooks();
}

/* ============================================================================
 * PART 2: App Store catalog / accountsd / icon / network compatibility
 * ============================================================================ */

static pthread_mutex_t g_token_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_token_cv = PTHREAD_COND_INITIALIZER;
static char g_api_token[1536] = "";

static void
rw_capture_api_token(NSData *data)
{
	if (data == nil || data.length < 40 || data.length > 65536) {
		return;
	}
	NSString *str = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
	if (str == nil) {
		return;
	}
	const char *body = str.UTF8String;
	if (body == NULL) {
		return;
	}
	char best[1536] = "";
	size_t best_len = 0;
	for (const char *p = body; *p != '\0'; p++) {
		if (*p == '"') {
			const char *end = strchr(p + 1, '"');
			if (end == NULL) {
				break;
			}
			size_t len = (size_t)(end - p - 1);
			if (len > best_len && len < sizeof(best)) {
				best_len = len;
				memcpy(best, p + 1, len);
				best[len] = '\0';
			}
			p = end;
		}
	}
	if (best_len > 40) {
		pthread_mutex_lock(&g_token_mu);
		bool changed = (strcmp(g_api_token, best) != 0);
		if (changed) {
			strlcpy(g_api_token, best, sizeof(g_api_token));
			pthread_cond_broadcast(&g_token_cv);
		}
		pthread_mutex_unlock(&g_token_mu);
		if (changed) {
			rw_log("redwood_store[%s]: captured storefront apiToken (%zu chars)\n", g_proc, best_len);
		}
	}
}

static id
rw_make_media_token(void)
{
	Class tokCls = objc_getClass("AMSMediaToken");
	if (tokCls == Nil) {
		return nil;
	}
	char buf[1536] = "";
	pthread_mutex_lock(&g_token_mu);
	strlcpy(buf, g_api_token, sizeof(buf));
	pthread_mutex_unlock(&g_token_mu);

	NSString *tokStr = buf[0] != '\0' ? [NSString stringWithUTF8String:buf] : @"redwood-media-token";
	NSDate *exp = [NSDate dateWithTimeIntervalSinceNow:36000.0];
	typedef id (*rw_media_tok_init_fn_t)(__attribute__((ns_consumed)) id, SEL, id, id, double, BOOL)
	    __attribute__((ns_returns_retained));
	id alloc = ((rw_objc_alloc_fn_t)objc_msgSend)((id)tokCls, sel_registerName("alloc"));
	if (alloc == nil) {
		return nil;
	}
	return ((rw_media_tok_init_fn_t)objc_msgSend)(
	    alloc, sel_registerName("initWithString:expirationDate:lifetime:valid:"),
	    tokStr, exp, 36000.0, YES);
}

/* accountsd: initialize iTunes Store account type once on daemon queue */
static id (*orig_acd_moc)(id, SEL);
static id
hook_acd_moc(id self, SEL _cmd)
{
	static int ran = 0;
	id ctx = orig_acd_moc != NULL ? orig_acd_moc(self, _cmd) : nil;
	if (__atomic_exchange_n(&ran, 1, __ATOMIC_ACQ_REL) == 0) {
		Class initCls = objc_getClass("ACDDatabaseInitializer");
		if (initCls != Nil) {
			id alloc = ((rw_objc_alloc_fn_t)objc_msgSend)((id)initCls, sel_registerName("alloc"));
			id initr = alloc != nil ? ((rw_objc_init1_fn_t)objc_msgSend)(
			    alloc, sel_registerName("initWithDatabaseConnection:"), self) : nil;
			if (initr != nil) {
				((void (*)(id, SEL))objc_msgSend)(initr, sel_registerName("_addiTunesStoreAccountType"));
				NSError *err = nil;
				BOOL ok = ((BOOL (*)(id, SEL, NSError *__autoreleasing *))objc_msgSend)(
				    self, sel_registerName("saveWithError:"), &err);
				if (rw_store_should_emit_routine_console(g_store_verbose, !ok || err != nil)) {
					rw_log("redwood_store[accountsd]: _addiTunesStoreAccountType saved=%d err=%s\n",
					    ok ? 1 : 0, err ? err.localizedDescription.UTF8String : "none");
				}
			}
		}
	}
	return ctx;
}

/* Storefront getters */
static id (*orig_ams_storefront)(id, SEL);
static id
hook_ams_storefront(id self, SEL _cmd)
{
	id was = orig_ams_storefront != NULL ? orig_ams_storefront(self, _cmd) : nil;
	return was != nil ? was : g_storefront;
}

static id (*orig_ams_storefront_media)(id, SEL, id);
static id
hook_ams_storefront_media(id self, SEL _cmd, id mediaType)
{
	id was = orig_ams_storefront_media != NULL ? orig_ams_storefront_media(self, _cmd, mediaType) : nil;
	return was != nil ? was : g_storefront;
}

static id (*orig_cached_storefront)(id, SEL);
static id
hook_cached_storefront(id self, SEL _cmd)
{
	id was = orig_cached_storefront != NULL ? orig_cached_storefront(self, _cmd) : nil;
	return was != nil ? was : g_storefront;
}

static id (*orig_bag_storefront_fixed)(id, SEL, id);
static id
hook_bag_storefront_fixed(id self, SEL _cmd, id mediaType)
{
	id was = orig_bag_storefront_fixed != NULL ? orig_bag_storefront_fixed(self, _cmd, mediaType) : nil;
	return was != nil ? was : g_storefront;
}

static id (*orig_bag_storefront_active)(id, SEL, id);
static id
hook_bag_storefront_active(id self, SEL _cmd, id mediaType)
{
	id was = orig_bag_storefront_active != NULL ? orig_bag_storefront_active(self, _cmd, mediaType) : nil;
	return was != nil ? was : g_storefront;
}

/* Deadlock & compatibility guards */
static id (*orig_fp_devtype)(id, SEL);
static id
hook_fp_devtype(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return @"REDWOOD-STORE-CLIENT";
}

/*
 * accountsd-specific -[AMSUserAgent _sharedComponentFairPlayDeviceType]:
 * 23G90 AppleMediaServices (0x1932ea7a0) formats "dt:%lu" or returns nil when
 * AMSFairPlayGetDeviceType fails (-42184). Returning nil directly suppresses the
 * -42184 FairPlay error while keeping the authentic Accounts/113 iOS/26.6.2 UA intact.
 */
static id (*orig_fp_devtype_acd)(id, SEL);
static id
hook_fp_devtype_accountsd(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return nil;
}

/* BEGIN NEZHA_ACCOUNT_MEDIA_LOOKUP
 * 24A446's ams_localiTunesAccount falls back to this method on a cache miss.
 * Calling that synchronous getter here recurses until storekitd's stack is
 * exhausted. The original implementation already builds the media-specific
 * promise through _accountTypeForMediaType: and thenWithBlock:; retain that
 * promise and its errors, without adding promise methods to ACAccount.
 */
static id (*orig_acct_for_media)(id, SEL, id, BOOL);
static id
hook_acct_for_media(id self, SEL _cmd, id mediaType, BOOL updateSf)
{
	if (orig_acct_for_media != NULL) {
		return orig_acct_for_media(self, _cmd, mediaType, updateSf);
	}
	return nil;
}
/* END NEZHA_ACCOUNT_MEDIA_LOOKUP */

static id (*orig_update_sf)(id, SEL, id);
static id
hook_update_sf(id self, SEL _cmd, id account)
{
	Class bpCls = objc_getClass("AMSBinaryPromise");
	if (bpCls != Nil) {
		return ((id (*)(id, SEL))objc_msgSend)((id)bpCls, sel_registerName("promiseWithSuccess"));
	}
	if (orig_update_sf != NULL) {
		return orig_update_sf(self, _cmd, account);
	}
	return nil;
}

static void (*orig_asd_start_purchase)(id, SEL, id, id);
static void
hook_asd_start_purchase(id self, SEL _cmd, id purchase, id handler)
{
	long long item_id = 0;
	NSString *bidStr = nil;
	if (purchase != nil) {
		SEL itemSel = sel_registerName("itemID");
		if ([purchase respondsToSelector:itemSel]) {
			id num = ((id (*)(id, SEL))objc_msgSend)(purchase, itemSel);
			if ([num isKindOfClass:[NSNumber class]]) {
				item_id = [(NSNumber *)num longLongValue];
			}
		}
		SEL bidSel = sel_registerName("bundleID");
		if ([purchase respondsToSelector:bidSel]) {
			id bid = ((id (*)(id, SEL))objc_msgSend)(purchase, bidSel);
			if ([bid isKindOfClass:[NSString class]]) {
				bidStr = (NSString *)bid;
			}
		}
	}
	const char *bundle = (bidStr != nil && bidStr.UTF8String != NULL && bidStr.UTF8String[0] != '\0')
	    ? bidStr.UTF8String : "nil";
	rw_log("redwood_store[%s]: ASDPurchaseManager startPurchase item=%lld bundle=%s\n",
	    g_proc, item_id, bundle);
	if (orig_asd_start_purchase != NULL) {
		orig_asd_start_purchase(self, _cmd, purchase, handler);
	}
}

static NSString *rw_anisette_configured_url(void);
static void rw_dd_capture_purchase_bag(id bag);

static id (*orig_ams_encode_purchase)(id, SEL);
static id
hook_ams_encode_purchase(id self, SEL _cmd)
{
	int has_acct = 0;
	int is_free = -1;
	int has_bp = 0;
	int stripped_thin = 0;
	SEL bagSel = sel_registerName("bag");
	if (g_is_appstored && self != nil && [self respondsToSelector:bagSel]) {
		id bag = ((id (*)(id, SEL))objc_msgSend)(self, bagSel);
		if (bag != nil) {
			rw_dd_capture_purchase_bag(bag);
		}
	}
	SEL infoSel = sel_registerName("purchaseInfo");
	id info = (self != nil && [self respondsToSelector:infoSel])
	    ? ((id (*)(id, SEL))objc_msgSend)(self, infoSel) : nil;
	if (info != nil) {
		SEL acctSel = sel_registerName("account");
		if ([info respondsToSelector:acctSel]) {
			has_acct = (((id (*)(id, SEL))objc_msgSend)(info, acctSel) != nil) ? 1 : 0;
		}
		SEL freeSel = sel_registerName("isFree");
		if ([info respondsToSelector:freeSel]) {
			is_free = ((BOOL (*)(id, SEL))objc_msgSend)(info, freeSel) ? 1 : 0;
		}
		SEL bpSel = sel_registerName("buyParams");
		if ([info respondsToSelector:bpSel]) {
			has_bp = (((id (*)(id, SEL))objc_msgSend)(info, bpSel) != nil) ? 1 : 0;
		}
		/* v58-wave12: Mirror 23G90 appstored universal-variant path ("Requesting universal variant,
		 * not adding thinning headers") BEFORE AMSMescal signs the native buyProduct request. */
		NSString *baseStr = g_is_appstored ? rw_anisette_configured_url() : nil;
		bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
		SEL ahSel = sel_registerName("additionalHeaders");
		SEL setAhSel = sel_registerName("setAdditionalHeaders:");
		if (loopback && [info respondsToSelector:ahSel] && [info respondsToSelector:setAhSel]) {
			id ahObj = ((id (*)(id, SEL))objc_msgSend)(info, ahSel);
			if ([ahObj isKindOfClass:[NSDictionary class]] && [(NSDictionary *)ahObj count] > 0) {
				NSDictionary *ah = (NSDictionary *)ahObj;
				NSMutableDictionary *cleanAh = [NSMutableDictionary dictionaryWithCapacity:ah.count];
				char strippedNames[128] = "";
				size_t spos = 0u;
				for (id k in ah) {
					if ([k isKindOfClass:[NSString class]] &&
					    rw_dd_is_thinning_header([(NSString *)k UTF8String])) {
						char kn[64];
						if (rw_dd_sanitize_key_name([(NSString *)k UTF8String], kn, sizeof(kn))) {
							size_t kl = strlen(kn);
							if (spos + kl + 2u < sizeof(strippedNames)) {
								if (spos > 0u) strippedNames[spos++] = ',';
								memcpy(strippedNames + spos, kn, kl);
								spos += kl;
								strippedNames[spos] = '\0';
							}
						}
						stripped_thin++;
						continue;
					}
					cleanAh[k] = ah[k];
				}
				if (stripped_thin > 0) {
					((void (*)(id, SEL, id))objc_msgSend)(info, setAhSel, cleanAh);
					rw_log("redwood_store[%s]: AMSPurchaseRequestEncoder stripped thinning headers (%d: %s)\n",
					    g_proc, stripped_thin, strippedNames[0] ? strippedNames : "unknown");
				}
			}
		}
	}
	rw_log("redwood_store[%s]: AMSPurchaseRequestEncoder encodeRequest acct=%d free=%d bp=%d thin_strip=%d\n",
	    g_proc, has_acct, is_free, has_bp, stripped_thin);
	return orig_ams_encode_purchase != NULL ? orig_ams_encode_purchase(self, _cmd) : nil;
}

static void (*orig_add_cookies4)(id, SEL, id, id, id, BOOL);
static void
hook_add_cookies4(id self, SEL _cmd, id account, id client, id bag, BOOL cleanup)
{
	/* Only skip anonymous/local catalog account to avoid accountsd deadlock; pass real signed-in Apple IDs through! */
	if (account == nil) {
		return;
	}
	SEL localSel = sel_registerName("ams_isLocalAccount");
	if ([account respondsToSelector:localSel] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(account, localSel)) {
		return;
	}
	if (orig_add_cookies4 != NULL) {
		orig_add_cookies4(self, _cmd, account, client, bag, cleanup);
	}
}

static void (*orig_add_cookies5)(id, SEL, id, id, id, BOOL, BOOL);
static void
hook_add_cookies5(id self, SEL _cmd, id account, id client, id bag, BOOL cleanup, BOOL excludeAcctId)
{
	/* iOS 27 (24A446) 5-arg AMS cookie selector: skip anonymous/local catalog account only. */
	if (account == nil) {
		return;
	}
	SEL localSel = sel_registerName("ams_isLocalAccount");
	if ([account respondsToSelector:localSel] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(account, localSel)) {
		return;
	}
	if (orig_add_cookies5 != NULL) {
		orig_add_cookies5(self, _cmd, account, client, bag, cleanup, excludeAcctId);
	}
}

static BOOL
hook_no_remote_signing(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

/* Network request hooks: disable AppSSO & disable HTTP/3 on amp-api/mzstatic */
static void
rw_apply_request_flags(id req, NSURL *url)
{
	if (req == nil) {
		return;
	}
	SEL ssoSel = sel_registerName("set_preventsAppSSO:");
	if ([req respondsToSelector:ssoSel]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(req, ssoSel, YES);
	}
	NSString *host = url.host;
	if (host != nil && ([host containsString:@"amp-api"] || [host containsString:@"mzstatic.com"])) {
		SEL h3Sel = sel_registerName("setAssumesHTTP3Capable:");
		if ([req respondsToSelector:h3Sel]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(req, h3Sel, NO);
		}
	}
}

/* ARC-safe init ABI: consumes +1 self and returns +1 retained without autorelease churn */
typedef id (*rw_mreq_init_fn_t)(__attribute__((ns_consumed)) id, SEL, NSURL *,
    NSURLRequestCachePolicy, NSTimeInterval) __attribute__((ns_returns_retained));
static rw_mreq_init_fn_t orig_mreq_initURL;
__attribute__((ns_returns_retained))
static id
hook_mreq_initURL(__attribute__((ns_consumed)) id self, SEL _cmd, NSURL *url,
    NSURLRequestCachePolicy policy, NSTimeInterval timeout)
{
	id r = orig_mreq_initURL != NULL ? orig_mreq_initURL(self, _cmd, url, policy, timeout) : nil;
	rw_apply_request_flags(r, url);
	return r;
}

static void (*orig_mreq_setURL)(id, SEL, NSURL *);
static void
hook_mreq_setURL(id self, SEL _cmd, NSURL *url)
{
	if (orig_mreq_setURL != NULL) {
		orig_mreq_setURL(self, _cmd, url);
	}
	rw_apply_request_flags(self, url);
}

static NSString *rw_anisette_configured_url(void);

/*
 * accountsd MZAuth legacy SAP v200 compatibility rewrite:
 * Strictly scoped to g_is_accountsd + active anisette_url + POST https://auth.itunes.apple.com/auth/v1/native.
 * Preserves all AMSURLRequestEncoder headers (X-Apple-AMD*, X-Apple-ActionSignature, X-Apple-GS-Token,
 * x-apple-age-area-compliance-id), cookies, and HTTP body verbatim on a mutableCopy.
 */
static volatile int g_auth_native_log_cnt = 0;

static void
rw_log_auth_native_result(id result, id error, const char *reqPath)
{
	static volatile uint32_t auth_res_cnt = 0u;
	if (__atomic_fetch_add(&auth_res_cnt, 1u, __ATOMIC_RELAXED) >= 12u) {
		return;
	}
	long httpSt = -1;
	size_t dataLen = 0u;
	char summary[256] = "";
	if (result != nil) {
		if ([result respondsToSelector:@selector(response)]) {
			id respObj = ((id (*)(id, SEL))objc_msgSend)(result, @selector(response));
			if ([respObj isKindOfClass:[NSHTTPURLResponse class]]) {
				httpSt = (long)[(NSHTTPURLResponse *)respObj statusCode];
			}
		}
		if ([result respondsToSelector:sel_registerName("data")]) {
			NSData *d = ((NSData *(*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
			if ([d isKindOfClass:[NSData class]]) {
				dataLen = (size_t)d.length;
				if (d.length > 0 && d.length <= 65536) {
					id obj = [NSPropertyListSerialization propertyListWithData:d options:0 format:NULL error:nil];
					if (obj == nil) {
						obj = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
					}
					if ([obj isKindOfClass:[NSDictionary class]]) {
						NSDictionary *dict = (NSDictionary *)obj;
						id ft = dict[@"failureType"];
						id st = dict[@"status"];
						id cm = dict[@"customerMessage"];
						id ma = dict[@"m-allowed"];
						id pb = dict[@"passwordToken"];
						id ac = dict[@"accountInfo"];
						snprintf(summary, sizeof(summary),
						    "keys=%lu ft=%s st=%s m_allowed=%s has_ptok=%d has_acct=%d msg=%.80s",
						    (unsigned long)dict.count,
						    ft != nil ? [[ft description] UTF8String] : "-",
						    st != nil ? [[st description] UTF8String] : "-",
						    ma != nil ? [[ma description] UTF8String] : "-",
						    pb != nil ? 1 : 0,
						    ac != nil ? 1 : 0,
						    [cm isKindOfClass:[NSString class]] ? [(NSString *)cm UTF8String] : "-");
					}
				}
			}
		}
	}
	const char *errDom = "-";
	long errCode = 0;
	if ([error isKindOfClass:[NSError class]]) {
		NSError *ne = (NSError *)error;
		errDom = ne.domain != nil ? ne.domain.UTF8String : "-";
		errCode = (long)ne.code;
	}
	rw_log("nezha_store27[accountsd]: auth_native resp path=%s http=%ld len=%zu err=%s:%ld %s\n",
	    reqPath != NULL ? reqPath : "?", httpSt, dataLen, errDom, errCode, summary);
}

static id
rw_rewrite_accountsd_auth_request(id req, const char *via)
{
	if (!g_is_accountsd || req == nil || ![req isKindOfClass:[NSURLRequest class]]) {
		return req;
	}
	NSURLRequest *urlReq = (NSURLRequest *)req;
	NSURL *url = urlReq.URL;
	NSString *method = urlReq.HTTPMethod;
	NSString *host = url.host;
	NSString *path = url.path;
	if (url == nil || method == nil || host == nil || path == nil) {
		return req;
	}
	/* Fast-path non-target requests without touching filesystem */
	if (rw_auth_native_should_rewrite(true, true, RW_AUTH_NATIVE_FAST,
	        method.UTF8String, host.UTF8String, path.UTF8String) == RW_AUTH_NATIVE_OFF) {
		return req;
	}
	if (rw_anisette_configured_url() == nil) {
		rw_log("nezha_store27[accountsd]: auth_native skip (no anisette url, via=%s)\n", via ? via : "?");
		return req;
	}
	rw_auth_native_mode_t rawMode = rw_auth_native_read_mode_uid(RW_AUTH_NATIVE_MODE_PATH, (uid_t)0);
	rw_auth_native_mode_t effMode = rw_auth_native_should_rewrite(
	    g_is_accountsd, true, rawMode, method.UTF8String, host.UTF8String, path.UTF8String);
	if (effMode == RW_AUTH_NATIVE_FAST) {
		NSURLComponents *comps = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
		if (comps == nil) {
			return req;
		}
		comps.path = @"/auth/v1/native/fast";
		NSURL *newURL = comps.URL;
		if (newURL == nil) {
			return req;
		}
		/* Preserve AMSURLRequest subclass when req is already mutable! */
		if ([req isKindOfClass:[NSMutableURLRequest class]]) {
			[(NSMutableURLRequest *)req setURL:newURL];
			if (__atomic_fetch_add(&g_auth_native_log_cnt, 1, __ATOMIC_RELAXED) < 12) {
				rw_log("nezha_store27[accountsd]: auth_native mode=fast(inplace) path=/auth/v1/native -> /auth/v1/native/fast via=%s\n",
				    via ? via : "?");
			}
			return req;
		}
		NSMutableURLRequest *mreq = [urlReq mutableCopy];
		if (mreq == nil) {
			return req;
		}
		mreq.URL = newURL;
		if (__atomic_fetch_add(&g_auth_native_log_cnt, 1, __ATOMIC_RELAXED) < 12) {
			rw_log("nezha_store27[accountsd]: auth_native mode=fast(copy) path=/auth/v1/native -> /auth/v1/native/fast via=%s\n",
			    via ? via : "?");
		}
		return mreq;
	}
	if (effMode == RW_AUTH_NATIVE_ITUNES_UA) {
		NSMutableURLRequest *mreq = [req isKindOfClass:[NSMutableURLRequest class]]
		    ? (NSMutableURLRequest *)req : [urlReq mutableCopy];
		if (mreq == nil) {
			return req;
		}
		[mreq setValue:@RW_AUTH_NATIVE_ITUNES_UA_STR forHTTPHeaderField:@"User-Agent"];
		if (__atomic_fetch_add(&g_auth_native_log_cnt, 1, __ATOMIC_RELAXED) < 12) {
			rw_log("nezha_store27[accountsd]: auth_native mode=itunes-ua path=/auth/v1/native ua=iTunes/12.13 via=%s\n",
			    via ? via : "?");
		}
		return mreq;
	}
	rw_log("nezha_store27[accountsd]: auth_native bypassed rawMode=%d effMode=%d via=%s\n",
	    (int)rawMode, (int)effMode, via ? via : "?");
	return req;
}

static id (*orig_sess_prepare_req)(id, SEL, id, id);
static id
hook_sess_prepare_req(id self, SEL _cmd, id req, id logUUID)
{
	id effReq = g_is_accountsd ? rw_rewrite_accountsd_auth_request(req, "prepare") : req;
	return orig_sess_prepare_req != NULL ? orig_sess_prepare_req(self, _cmd, effReq, logUUID) : effReq;
}

static void rw_dd_capture_request_headers(id req);
static void rw_dd_capture_response_cookies(id result);

/* Capture storefront apiToken (non-accountsd) or rewrite accountsd /auth/v1/native on AMSURLSession */
static void (*orig_sess_create)(id, SEL, id, unsigned long long, id, id, id);
static void
hook_sess_create(id self, SEL _cmd, id req, unsigned long long sp, id activity, id h1, id h2)
{
	if (g_is_accountsd) {
		id effReq = rw_rewrite_accountsd_auth_request(req, "create");
		bool isAuthHost = false;
		NSString *effPath = nil;
		if ([effReq isKindOfClass:[NSURLRequest class]]) {
			NSURL *u = [(NSURLRequest *)effReq URL];
			if (u.host != nil && [u.host caseInsensitiveCompare:@"auth.itunes.apple.com"] == NSOrderedSame) {
				isAuthHost = true;
				effPath = [u.path copy];
			}
		}
		if (isAuthHost && h2 != nil) {
			void (^origDone)(id, id) = [(void (^)(id, id))h2 copy];
			void (^wrapped)(id, id) = ^(id result, id error) {
				rw_log_auth_native_result(result, error, effPath != nil ? effPath.UTF8String : "?");
				origDone(result, error);
			};
			if (orig_sess_create != NULL) {
				orig_sess_create(self, _cmd, effReq, sp, activity, h1, wrapped);
			}
			return;
		}
		if (orig_sess_create != NULL) {
			orig_sess_create(self, _cmd, effReq, sp, activity, h1, h2);
		}
		return;
	}
	NSURL *u = [req respondsToSelector:@selector(URL)] ? ((NSURL *(*)(id, SEL))objc_msgSend)(req, @selector(URL)) : nil;
	NSString *us = u.absoluteString;
	bool want_api_tok = (us != nil && [us containsString:@"apiToken"]);
	bool want_dd_cap = false;
	if (g_is_appstored) {
		rw_dd_capture_request_headers(req);
		NSString *host = u.host;
		if (host != nil && rw_dd_cookie_host_allowed(host.UTF8String)) {
			want_dd_cap = true;
		}
	}
	if ((want_api_tok || want_dd_cap) && h2 != nil) {
		void (^origDone)(id, id) = [(void (^)(id, id))h2 copy];
		void (^wrapped)(id, id) = ^(id result, id error) {
			if (want_api_tok && result != nil && [result respondsToSelector:sel_registerName("data")]) {
				NSData *d = ((NSData *(*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
				rw_capture_api_token(d);
			}
			if (want_dd_cap && result != nil) {
				rw_dd_capture_response_cookies(result);
			}
			origDone(result, error);
		};
		if (orig_sess_create != NULL) {
			orig_sess_create(self, _cmd, req, sp, activity, h1, wrapped);
		}
		return;
	}
	if (orig_sess_create != NULL) {
		orig_sess_create(self, _cmd, req, sp, activity, h1, h2);
	}
}

/* AppStore fetchMediaToken: wait cleanly on condvar for real token or storefront apiToken */
static id (*orig_fetch_media_token)(id, SEL);
static id
hook_fetch_media_token(id self, SEL _cmd)
{
	if (orig_fetch_media_token == NULL) {
		return nil;
	}
	if (!g_is_appstore && !g_is_appstored) {
		return orig_fetch_media_token(self, _cmd);
	}
	Class mutCls = objc_getClass("AMSMutablePromise");
	id ours = mutCls != Nil ? [[mutCls alloc] init] : nil;
	id real = orig_fetch_media_token(self, _cmd);
	if (ours == nil || real == nil || ![real respondsToSelector:sel_registerName("addFinishBlock:")]) {
		return real;
	}
	void (^finishBlock)(id, id) = ^(id result, id error) {
		if (((BOOL (*)(id, SEL))objc_msgSend)(ours, sel_registerName("isFinished"))) {
			return;
		}
		if (result != nil) {
			((void (*)(id, SEL, id))objc_msgSend)(ours, sel_registerName("finishWithResult:"), result);
		} else {
			/* Wait on condvar (12s AppStore, 3s appstored) for storefront apiToken */
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
				int64_t wait_ms = g_is_appstore ? 12000LL : 3000LL;
				int64_t end_ms = rw_monotonic_ms() + wait_ms;
				pthread_mutex_lock(&g_token_mu);
				while (g_api_token[0] == '\0') {
					int64_t rem_ms = end_ms - rw_monotonic_ms();
					if (rem_ms <= 0LL) {
						break;
					}
#ifdef __APPLE__
					struct timespec rel;
					rel.tv_sec = (time_t)(rem_ms / 1000LL);
					rel.tv_nsec = (long)((rem_ms % 1000LL) * 1000000LL);
					if (pthread_cond_timedwait_relative_np(&g_token_cv, &g_token_mu, &rel) != 0) {
						break;
					}
#else
					struct timespec ts;
					struct timeval tv;
					gettimeofday(&tv, NULL);
					ts.tv_sec = tv.tv_sec + (time_t)(rem_ms / 1000LL);
					ts.tv_nsec = tv.tv_usec * 1000L + (long)((rem_ms % 1000LL) * 1000000LL);
					if (ts.tv_nsec >= 1000000000L) {
						ts.tv_sec++;
						ts.tv_nsec -= 1000000000L;
					}
					if (pthread_cond_timedwait(&g_token_cv, &g_token_mu, &ts) != 0) {
						break;
					}
#endif
				}
				pthread_mutex_unlock(&g_token_mu);

				if (!((BOOL (*)(id, SEL))objc_msgSend)(ours, sel_registerName("isFinished"))) {
					bool has_real_tok = false;
					pthread_mutex_lock(&g_token_mu);
					has_real_tok = (g_api_token[0] != '\0');
					pthread_mutex_unlock(&g_token_mu);
					id made = (g_is_appstore || has_real_tok) ? rw_make_media_token() : nil;
					if (made != nil) {
						((void (*)(id, SEL, id))objc_msgSend)(ours, sel_registerName("finishWithResult:"), made);
					} else if ([ours respondsToSelector:sel_registerName("finishWithError:")]) {
						NSError *ferr = [error isKindOfClass:[NSError class]]
						    ? (NSError *)error
						    : [NSError errorWithDomain:@"AMSErrorDomain"
						                          code:301
						                      userInfo:@{ NSLocalizedDescriptionKey: @"media token unavailable" }];
						((void (*)(id, SEL, id))objc_msgSend)(ours, sel_registerName("finishWithError:"), ferr);
					}
				}
			});
		}
	};
	((void (*)(id, SEL, id))objc_msgSend)(real, sel_registerName("addFinishBlock:"), finishBlock);
	return ours;
}

/* Fix Placeholder.mill iconArtwork URLs -> sibling real artwork URL */
static int
rw_fix_icons_walk(id obj, int depth)
{
	if (obj == nil || depth >= 32) {
		return 0;
	}
	int changed = 0;
	if ([obj isKindOfClass:[NSDictionary class]]) {
		static NSString *const iconKeys[4] = {
			@"iconArtwork", @"customIconArtwork", @"circularIconArtwork", @"ovalIconArtwork"
		};
		static NSString *const artKeys[4] = {
			@"artwork", @"customArtwork", @"circularArtwork", @"ovalArtwork"
		};
		NSDictionary *dict = (NSDictionary *)obj;
		for (int i = 0; i < 4; i++) {
			id ia = dict[iconKeys[i]];
			id aw = dict[artKeys[i]];
			if ([ia isKindOfClass:[NSMutableDictionary class]] && [aw isKindOfClass:[NSDictionary class]]) {
				id iau = ((NSDictionary *)ia)[@"url"];
				id awu = ((NSDictionary *)aw)[@"url"];
				if ([iau isKindOfClass:[NSString class]] && [awu isKindOfClass:[NSString class]] &&
				    [(NSString *)iau containsString:@"Placeholder.mill"] &&
				    ![(NSString *)awu containsString:@"Placeholder.mill"]) {
					((NSMutableDictionary *)ia)[@"url"] = awu;
					changed++;
				}
			}
		}
		for (id val in dict.allValues) {
			changed += rw_fix_icons_walk(val, depth + 1);
		}
	} else if ([obj isKindOfClass:[NSArray class]]) {
		for (id item in (NSArray *)obj) {
			changed += rw_fix_icons_walk(item, depth + 1);
		}
	}
	return changed;
}

static id (*orig_result_data)(id, SEL);
static id
hook_result_data(id self, SEL _cmd)
{
	if (orig_result_data == NULL) {
		return nil;
	}
	NSData *data = orig_result_data(self, _cmd);
	if (!g_is_appstore || data == nil) {
		return data;
	}
	static char kIconCacheKey;
	id cached = objc_getAssociatedObject(self, &kIconCacheKey);
	if (cached != nil) {
		return cached == (id)kCFBooleanFalse ? data : cached;
	}
	id resp = [self respondsToSelector:@selector(response)] ? ((id (*)(id, SEL))objc_msgSend)(self, @selector(response)) : nil;
	NSURL *u = [resp respondsToSelector:@selector(URL)] ? ((NSURL *(*)(id, SEL))objc_msgSend)(resp, @selector(URL)) : nil;
	NSString *us = u.absoluteString;
	NSData *patched = nil;
	if (us != nil && [us containsString:@"amp-api"] &&
	    data.length >= 16u && data.length <= 4u * 1024u * 1024u &&
	    memmem(data.bytes, data.length, "Placeholder.mill", 16u) != NULL) {
		NSError *err = nil;
		id root = [NSJSONSerialization JSONObjectWithData:data options:NSJSONReadingMutableContainers error:&err];
		if (root != nil && rw_fix_icons_walk(root, 0) > 0) {
			patched = [NSJSONSerialization dataWithJSONObject:root options:0 error:&err];
		}
	}
	objc_setAssociatedObject(self, &kIconCacheKey, patched != nil ? (id)patched : (id)kCFBooleanFalse, OBJC_ASSOCIATION_RETAIN);
	return patched != nil ? patched : data;
}

/* ISAMSBagShim absinthe-requests fallback */
static NSArray *
rw_absinthe_array(void)
{
	static NSArray *arr = nil;
	static dispatch_once_t onceToken;
	dispatch_once(&onceToken, ^{
		NSData *d = [NSData dataWithBytes:kAbsintheRequestsJSON length:strlen(kAbsintheRequestsJSON)];
		id obj = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
		if ([obj isKindOfClass:[NSArray class]]) {
			arr = (NSArray *)obj;
		}
	});
	return arr;
}

static id (*orig_shim_arrayForKey)(id, SEL, id);
static id
hook_shim_arrayForKey(id self, SEL _cmd, id key)
{
	id r = orig_shim_arrayForKey != NULL ? orig_shim_arrayForKey(self, _cmd, key) : nil;
	if (r == nil && [key isKindOfClass:[NSString class]] && [(NSString *)key isEqualToString:@"absinthe-requests"]) {
		return rw_absinthe_array();
	}
	return r;
}

static id (*orig_shim_bagVal)(id, SEL, id, NSInteger);
static id
hook_shim_bagVal(id self, SEL _cmd, id key, NSInteger valType)
{
	id r = orig_shim_bagVal != NULL ? orig_shim_bagVal(self, _cmd, key, valType) : nil;
	if (r == nil && [key isKindOfClass:[NSString class]] && [(NSString *)key isEqualToString:@"absinthe-requests"]) {
		return rw_absinthe_array();
	}
	return r;
}

static NSInteger (*orig_ams_reverse_push_enabled)(id, SEL);
static NSInteger
hook_ams_reverse_push_enabled(id self, SEL _cmd)
{
	if (rw_ams_should_disable_reverse_push(g_is_store_proc)) {
		return (NSInteger)rw_ams_reverse_push_override(g_is_store_proc);
	}
	return orig_ams_reverse_push_enabled != NULL ? orig_ams_reverse_push_enabled(self, _cmd) : 0;
}

static id (*orig_ams_should_enable_rp)(id, SEL, id);
static uint32_t g_rp_disable_log_cnt = 0;
static id
hook_ams_should_enable_rp(id self, SEL _cmd, id task)
{
	if (rw_ams_should_disable_reverse_push(g_is_store_proc)) {
		Class promiseCls = objc_getClass("AMSPromise");
		Class boolCls = objc_getClass("AMSBoolean");
		if (promiseCls != Nil && boolCls != Nil) {
			id noObj = ((id (*)(id, SEL, BOOL))objc_msgSend)(
			    (id)boolCls, sel_registerName("booleanWithBool:"), NO);
			id p = noObj != nil ? ((id (*)(id, SEL, id))objc_msgSend)(
			    (id)promiseCls, sel_registerName("promiseWithResult:"), noObj) : nil;
			if (p != nil) {
				if (g_store_verbose &&
				    __atomic_fetch_add(&g_rp_disable_log_cnt, 1u, __ATOMIC_RELAXED) < 1u) {
					rw_log("redwood_store[%s]: Reverse push disabled -> direct HTTPS (skip 35s APSR hang)\n",
					    g_proc);
				}
				return p;
			}
		}
	}
	return orig_ams_should_enable_rp != NULL ? orig_ams_should_enable_rp(self, _cmd, task) : nil;
}

/*
 * accountsd iOS 27 (24A446) AccountsDaemon ObjC Keychain hooks:
 * DYLD_INTERPOSE does not patch intra-DSC AccountsDaemon -> Security.framework SecItemAdd calls.
 * Hook ACDKeychainManager & ACDKeychain directly to strip requiresTouchID / SecAccessControl /
 * kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly and prevent -25330 / -25293 on GrandSlam tokens.
 */
static volatile uint32_t g_acd_kc_strip_cnt = 0u;
static volatile uint32_t g_acd_kc_retry_cnt = 0u;

static BOOL
rw_acd_is_passcode_accessibility(id acc)
{
	if (acc == nil || ![acc isKindOfClass:[NSString class]]) {
		return NO;
	}
	return [(NSString *)acc isEqualToString:(__bridge NSString *)kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly];
}

static NSDictionary *
rw_acd_sanitize_kc_options(NSDictionary *dict, BOOL force_cku, BOOL *changed_out)
{
	if (changed_out != NULL) {
		*changed_out = NO;
	}
	if (dict != nil && ![dict isKindOfClass:[NSDictionary class]]) {
		return dict;
	}
	id acKey = (__bridge id)kSecAttrAccessControl;
	id accKey = (__bridge id)kSecAttrAccessible;
	id authCtxKey = (__bridge id)kSecUseAuthenticationContext;
	BOOL hasAc = (dict != nil && dict[acKey] != nil);
	BOOL hasAuthCtx = (dict != nil && dict[authCtxKey] != nil);
	BOOL isPasscode = (dict != nil && rw_acd_is_passcode_accessibility(dict[accKey]));
	if (!force_cku && !hasAc && !hasAuthCtx && !isPasscode) {
		return dict;
	}
	NSMutableDictionary *md = dict != nil ? [dict mutableCopy] : [NSMutableDictionary dictionaryWithCapacity:2];
	if (md == nil) {
		return dict;
	}
	[md removeObjectForKey:acKey];
	[md removeObjectForKey:authCtxKey];
	md[accKey] = (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
	if (changed_out != NULL) {
		*changed_out = YES;
	}
	return md;
}

static BOOL
rw_acd_is_auth_kc_error(NSError *err)
{
	if (err == nil || ![err isKindOfClass:[NSError class]]) {
		return NO;
	}
	long c = (long)err.code;
	return (c == -25293 || c == -25330);
}

static void (*orig_acd_kcm_set_item)(id, SEL, id, id, id, id, id, BOOL, BOOL, id, NSError *__autoreleasing *);
static void
hook_acd_kcm_set_item(id self, SEL _cmd, id item, id service, id username, id accessGroup,
    id accessibility, BOOL syncable, BOOL requiresTouchID, id options, NSError *__autoreleasing *error)
{
	BOOL optChanged = NO;
	NSDictionary *effOpts = [options isKindOfClass:[NSDictionary class]]
	    ? rw_acd_sanitize_kc_options((NSDictionary *)options, requiresTouchID, &optChanged)
	    : options;
	BOOL touchDowngraded = requiresTouchID;
	BOOL accDowngraded = rw_acd_is_passcode_accessibility(accessibility);
	id effAcc = (touchDowngraded || accDowngraded)
	    ? (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
	    : accessibility;
	BOOL effTouch = NO;
	if ((touchDowngraded || accDowngraded || optChanged) &&
	    __atomic_fetch_add(&g_acd_kc_strip_cnt, 1u, __ATOMIC_RELAXED) < 12u) {
		rw_log("nezha_store27[accountsd]: ACDKeychainManager _setItem downgraded (touch=%d acc=%d opt=%d)\n",
		    touchDowngraded ? 1 : 0, accDowngraded ? 1 : 0, optChanged ? 1 : 0);
	}
	if (orig_acd_kcm_set_item != NULL) {
		orig_acd_kcm_set_item(self, _cmd, item, service, username, accessGroup,
		    effAcc, syncable, effTouch, effOpts, error);
	}
}

static void (*orig_acd_kcm_lock_add)(id, SEL, id, id, id, id, id, BOOL, BOOL, NSError *__autoreleasing *);
static void
hook_acd_kcm_lock_add(id self, SEL _cmd, id item, id service, id username, id accessGroup,
    id accessibility, BOOL syncable, BOOL requiresTouchID, NSError *__autoreleasing *error)
{
	BOOL touchDowngraded = requiresTouchID;
	BOOL accDowngraded = rw_acd_is_passcode_accessibility(accessibility);
	id effAcc = (touchDowngraded || accDowngraded)
	    ? (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
	    : accessibility;
	BOOL effTouch = NO;
	if ((touchDowngraded || accDowngraded) &&
	    __atomic_fetch_add(&g_acd_kc_strip_cnt, 1u, __ATOMIC_RELAXED) < 12u) {
		rw_log("nezha_store27[accountsd]: ACDKeychainManager _keychainLock_addItem downgraded (touch=%d acc=%d)\n",
		    touchDowngraded ? 1 : 0, accDowngraded ? 1 : 0);
	}
	if (orig_acd_kcm_lock_add != NULL) {
		orig_acd_kcm_lock_add(self, _cmd, item, service, username, accessGroup,
		    effAcc, syncable, effTouch, error);
	}
}

static void (*orig_acd_kc_add)(id, SEL, id, id, id, id, NSDictionary *, NSError *__autoreleasing *);
static void
hook_acd_kc_add(id self, SEL _cmd, id service, id username, id accessGroup,
    id passwordData, NSDictionary *options, NSError *__autoreleasing *error)
{
	BOOL optChanged = NO;
	NSDictionary *effOpts = rw_acd_sanitize_kc_options(options, NO, &optChanged);
	if (optChanged && __atomic_fetch_add(&g_acd_kc_strip_cnt, 1u, __ATOMIC_RELAXED) < 12u) {
		rw_log("nezha_store27[accountsd]: ACDKeychain addItem sanitized options\n");
	}
	__autoreleasing NSError *localErr = nil;
	NSError *__autoreleasing *errPtr = error != NULL ? error : &localErr;
	if (orig_acd_kc_add != NULL) {
		orig_acd_kc_add(self, _cmd, service, username, accessGroup, passwordData, effOpts, errPtr);
		if (rw_acd_is_auth_kc_error(*errPtr)) {
			long origCode = (long)(*errPtr).code;
			*errPtr = nil;
			BOOL forcedChanged = NO;
			NSDictionary *forcedOpts = rw_acd_sanitize_kc_options(options, YES, &forcedChanged);
			orig_acd_kc_add(self, _cmd, service, username, accessGroup, passwordData, forcedOpts, errPtr);
			if (__atomic_fetch_add(&g_acd_kc_retry_cnt, 1u, __ATOMIC_RELAXED) < 12u) {
				rw_log("nezha_store27[accountsd]: ACDKeychain addItem %ld retry(cku) -> err=%ld\n",
				    origCode, *errPtr != nil ? (long)(*errPtr).code : 0L);
			}
		}
	}
}

static void (*orig_acd_kc_update)(id, SEL, id, id, id, NSDictionary *, NSDictionary *, NSError *__autoreleasing *);
static void
hook_acd_kc_update(id self, SEL _cmd, id service, id username, id accessGroup,
    NSDictionary *newValues, NSDictionary *options, NSError *__autoreleasing *error)
{
	BOOL vChanged = NO, oChanged = NO;
	NSDictionary *effVals = rw_acd_sanitize_kc_options(newValues, NO, &vChanged);
	NSDictionary *effOpts = rw_acd_sanitize_kc_options(options, NO, &oChanged);
	if ((vChanged || oChanged) && __atomic_fetch_add(&g_acd_kc_strip_cnt, 1u, __ATOMIC_RELAXED) < 12u) {
		rw_log("nezha_store27[accountsd]: ACDKeychain updateItem sanitized (val=%d opt=%d)\n",
		    vChanged ? 1 : 0, oChanged ? 1 : 0);
	}
	__autoreleasing NSError *localErr = nil;
	NSError *__autoreleasing *errPtr = error != NULL ? error : &localErr;
	if (orig_acd_kc_update != NULL) {
		orig_acd_kc_update(self, _cmd, service, username, accessGroup, effVals, effOpts, errPtr);
		if (rw_acd_is_auth_kc_error(*errPtr)) {
			long origCode = (long)(*errPtr).code;
			*errPtr = nil;
			NSDictionary *forcedVals = rw_acd_sanitize_kc_options(newValues, YES, NULL);
			NSDictionary *forcedOpts = rw_acd_sanitize_kc_options(options, YES, NULL);
			orig_acd_kc_update(self, _cmd, service, username, accessGroup, forcedVals, forcedOpts, errPtr);
			if (__atomic_fetch_add(&g_acd_kc_retry_cnt, 1u, __ATOMIC_RELAXED) < 12u) {
				rw_log("nezha_store27[accountsd]: ACDKeychain updateItem %ld retry(cku) -> err=%ld\n",
				    origCode, *errPtr != nil ? (long)(*errPtr).code : 0L);
			}
		}
	}
}

/* BEGIN NEZHA_ACD_READ_COMPAT */
static volatile uint32_t g_acd_kc_read_public_cnt = 0u;
static volatile uint32_t g_acd_kc_read_private_cnt = 0u;
static volatile uint32_t g_acd_kc_read_stderr_cnt = 0u;

static BOOL
rw_acd_is_read_auth_kc_error(NSError *error)
{
	if (error == nil || ![error isKindOfClass:[NSError class]]) {
		return NO;
	}
	long code = (long)error.code;
	return code == -25293 || code == -25330 || code == -25308;
}

static void
rw_acd_kc_read_stderr(const char *path, uint32_t call_count, id result,
    NSError *first_error, NSError *final_error, BOOL changed,
    BOOL retried, BOOL retry_changed)
{
	if (__atomic_fetch_add(&g_acd_kc_read_stderr_cnt, 1u, __ATOMIC_RELAXED) >= 64u) {
		return;
	}
	BOOL first_valid = [first_error isKindOfClass:[NSError class]];
	BOOL final_valid = [final_error isKindOfClass:[NSError class]];
	const char *first_domain = first_valid ? first_error.domain.UTF8String : "none";
	const char *final_domain = final_valid ? final_error.domain.UTF8String : "none";
	dprintf(STDERR_FILENO,
	    "nezha_store27[accountsd]: ACDKeychain read=%s n=%u result=%d "
	    "first_domain=%.64s first_code=%ld domain=%.64s code=%ld "
	    "changed=%d retry=%d retry_changed=%d\n",
	    path, call_count, result != nil ? 1 : 0,
	    first_domain != NULL ? first_domain : "none",
	    first_valid ? (long)first_error.code : 0L,
	    final_domain != NULL ? final_domain : "none",
	    final_valid ? (long)final_error.code : 0L,
	    changed ? 1 : 0, retried ? 1 : 0, retry_changed ? 1 : 0);
}

static id (*orig_acd_kc_password)(id, SEL, id, id, id,
    NSDictionary *, NSError *__autoreleasing *);
static id
hook_acd_kc_password(id self, SEL _cmd, id service, id username,
    id accessGroup, NSDictionary *options, NSError *__autoreleasing *error)
{
	if (orig_acd_kc_password == NULL) {
		return nil;
	}
	BOOL changed = NO;
	NSDictionary *effective_options = rw_acd_sanitize_kc_options(options, NO, &changed);
	__autoreleasing NSError *local_error = nil;
	NSError *__autoreleasing *error_ptr = error != NULL ? error : &local_error;
	id result = orig_acd_kc_password(self, _cmd, service, username,
	    accessGroup, effective_options, error_ptr);
	uint32_t count = __atomic_fetch_add(&g_acd_kc_read_public_cnt, 1u,
	    __ATOMIC_RELAXED) + 1u;
	rw_acd_kc_read_stderr("public", count, result, *error_ptr, *error_ptr,
	    changed, NO, NO);
	return result;
}

static id (*orig_acd_kc_password_keybag)(id, SEL, id, id, id, BOOL,
    NSDictionary *, NSError *__autoreleasing *);
static id
hook_acd_kc_password_keybag(id self, SEL _cmd, id service, id username,
    id accessGroup, BOOL checkInKeybag, NSDictionary *options,
    NSError *__autoreleasing *error)
{
	if (orig_acd_kc_password_keybag == NULL) {
		return nil;
	}
	BOOL changed = NO;
	NSDictionary *effective_options = rw_acd_sanitize_kc_options(options, NO, &changed);
	__autoreleasing NSError *local_error = nil;
	NSError *__autoreleasing *error_ptr = error != NULL ? error : &local_error;
	id result = orig_acd_kc_password_keybag(self, _cmd, service, username,
	    accessGroup, checkInKeybag, effective_options, error_ptr);
	NSError *first_error = *error_ptr;
	BOOL retried = NO;
	BOOL retry_changed = NO;
	if (result == nil && rw_acd_is_read_auth_kc_error(first_error)) {
		NSDictionary *retry_options = rw_acd_sanitize_kc_options(options, YES, &retry_changed);
		*error_ptr = nil;
		retried = YES;
		result = orig_acd_kc_password_keybag(self, _cmd, service, username,
		    accessGroup, checkInKeybag, retry_options, error_ptr);
	}
	uint32_t count = __atomic_fetch_add(&g_acd_kc_read_private_cnt, 1u,
	    __ATOMIC_RELAXED) + 1u;
	rw_acd_kc_read_stderr("private", count, result, first_error, *error_ptr,
	    changed, retried, retry_changed);
	return result;
}

static int
rw_acd_install_kc_read_hooks(void)
{
	int count = 0;
	count += rw_hook_method("ACDKeychain",
	    "passwordForServiceName:username:accessGroup:options:error:",
	    true, (IMP)hook_acd_kc_password, (IMP *)&orig_acd_kc_password) ? 1 : 0;
	count += rw_hook_method("ACDKeychain",
	    "_passwordForServiceName:username:accessGroup:checkInKeybag:options:error:",
	    true, (IMP)hook_acd_kc_password_keybag,
	    (IMP *)&orig_acd_kc_password_keybag) ? 1 : 0;
	return count;
}

/* END NEZHA_ACD_READ_COMPAT */

static void
install_store_hooks(void)
{
	if (!g_is_store_proc) {
		return;
	}
	static bool done_acd = false;
	static bool done_acd_kc = false;
	static bool done_acd_ams = false;
	static bool done_ams = false;
	static bool done_rp = false;
	static bool done_asd = false;
	static bool done_req = false;
	static bool done_shim = false;

	if (g_is_accountsd && !done_acd) {
		if (rw_hook_method("ACDDatabaseConnection", "managedObjectContext", false,
		        (IMP)hook_acd_moc, (IMP *)&orig_acd_moc)) {
			done_acd = true;
			rw_record_boot_hooks(RW_GRP_ACD, 1);
			if (g_store_verbose) {
				rw_log("redwood_store[accountsd]: hooked ACDDatabaseConnection\n");
			}
		}
	}
	if (g_is_accountsd && !done_acd_kc &&
	    (objc_getClass("ACDKeychain") != Nil || objc_getClass("ACDKeychainManager") != Nil)) {
		int kcnt = 0;
		kcnt += rw_hook_method("ACDKeychainManager",
		    "_setItem:forServiceName:username:accessGroup:accessibility:syncable:requiresTouchID:options:error:",
		    true, (IMP)hook_acd_kcm_set_item, (IMP *)&orig_acd_kcm_set_item) ? 1 : 0;
		kcnt += rw_hook_method("ACDKeychainManager",
		    "_keychainLock_addItem:forServiceName:username:accessGroup:accessibility:syncable:requiresTouchID:error:",
		    true, (IMP)hook_acd_kcm_lock_add, (IMP *)&orig_acd_kcm_lock_add) ? 1 : 0;
		kcnt += rw_hook_method("ACDKeychain",
		    "addItemWithServiceName:username:accessGroup:passwordData:options:error:",
		    true, (IMP)hook_acd_kc_add, (IMP *)&orig_acd_kc_add) ? 1 : 0;
		kcnt += rw_hook_method("ACDKeychain",
		    "updateItemForServiceName:username:accessGroup:newValues:options:error:",
		    true, (IMP)hook_acd_kc_update, (IMP *)&orig_acd_kc_update) ? 1 : 0;
		kcnt += rw_acd_install_kc_read_hooks();
		if (kcnt > 0) {
			done_acd_kc = true;
			rw_record_boot_hooks(RW_GRP_KC, kcnt);
			rw_log("nezha_store27[accountsd]: hooked ACDKeychain/ACDKeychainManager (%d)\n", kcnt);
		}
	}
	if (g_is_accountsd && !done_acd_ams && objc_getClass("AMSURLSession") != Nil) {
		int cnt = 0;
		cnt += rw_hook_method("AMSURLSession",
		    "createDataTaskWithRequest:signpostID:activity:dataTaskCreationCompletionHandler:requestCompletionHandler:",
		    false, (IMP)hook_sess_create, (IMP *)&orig_sess_create) ? 1 : 0;
		cnt += rw_hook_method("AMSURLSession",
		    "_prepareRequest:logUUID:",
		    false, (IMP)hook_sess_prepare_req, (IMP *)&orig_sess_prepare_req) ? 1 : 0;
		cnt += rw_hook_method("AMSDefaults", "enableRemoteSecuritySigning", true,
		    (IMP)hook_no_remote_signing, NULL) ? 1 : 0;
		cnt += rw_hook_method("AMSURLRequestEncoder", "enableRemoteSecuritySigning", false,
		    (IMP)hook_no_remote_signing, NULL) ? 1 : 0;
		cnt += rw_hook_method("AMSUserAgent", "_sharedComponentFairPlayDeviceType", false,
		    (IMP)hook_fp_devtype_accountsd, (IMP *)&orig_fp_devtype_acd) ? 1 : 0;
		if (cnt > 0) {
			done_acd_ams = true;
			rw_record_boot_hooks(RW_GRP_ACD_AMS, cnt);
			rw_log("nezha_store27[accountsd]: auth_native/AMS hooks installed (%d)\n", cnt);
		}
	}
	if (!done_rp &&
	    (objc_getClass("AMSDefaults") != Nil || objc_getClass("AMSURLProtocolHandler") != Nil)) {
		int cnt = 0;
		cnt += rw_hook_method("AMSDefaults", "reversePushEnabled", true,
		    (IMP)hook_ams_reverse_push_enabled, (IMP *)&orig_ams_reverse_push_enabled) ? 1 : 0;
		cnt += rw_hook_method("AMSURLProtocolHandler", "shouldEnableReversePushForTask:", false,
		    (IMP)hook_ams_should_enable_rp, (IMP *)&orig_ams_should_enable_rp) ? 1 : 0;
		if (cnt > 0) {
			done_rp = true;
			rw_record_boot_hooks(RW_GRP_RP, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: AMS Reverse Push disabled (%d)\n", g_proc, cnt);
			}
		}
	}
	if (!done_req) {
		if (rw_hook_method("NSMutableURLRequest", "initWithURL:cachePolicy:timeoutInterval:", false,
		        (IMP)hook_mreq_initURL, (IMP *)&orig_mreq_initURL)) {
			rw_hook_method("NSMutableURLRequest", "setURL:", false,
			    (IMP)hook_mreq_setURL, (IMP *)&orig_mreq_setURL);
			done_req = true;
		}
	}
	if (!g_is_accountsd && !done_ams && objc_getClass("AMSBagNetworkDataSource") != Nil) {
		int cnt = 0;
		cnt += rw_hook_method("ACAccount", "ams_storefront", false, (IMP)hook_ams_storefront, (IMP *)&orig_ams_storefront) ? 1 : 0;
		cnt += rw_hook_method("ACAccount", "ams_storefrontForMediaType:", false, (IMP)hook_ams_storefront_media, (IMP *)&orig_ams_storefront_media) ? 1 : 0;
		cnt += rw_hook_method("AMSBagNetworkDataSource", "cachedStorefront", false, (IMP)hook_cached_storefront, (IMP *)&orig_cached_storefront) ? 1 : 0;
		cnt += rw_hook_method("AMSBagFixedAccountProvider", "bagStorefrontForAccountMediaType:", false, (IMP)hook_bag_storefront_fixed, (IMP *)&orig_bag_storefront_fixed) ? 1 : 0;
		cnt += rw_hook_method("AMSBagActiveAccountProvider", "bagStorefrontForAccountMediaType:", false, (IMP)hook_bag_storefront_active, (IMP *)&orig_bag_storefront_active) ? 1 : 0;
		cnt += rw_hook_method("AMSUserAgent", "_sharedComponentFairPlayDeviceType", false, (IMP)hook_fp_devtype, (IMP *)&orig_fp_devtype) ? 1 : 0;
		cnt += rw_hook_method("ACAccountStore", "_ams_localiTunesAccountForAccountMediaType:updateStorefront:", false, (IMP)hook_acct_for_media, (IMP *)&orig_acct_for_media) ? 1 : 0;
		cnt += rw_hook_method("ACAccountStore", "_updateStorefrontInLocalAccount:", false, (IMP)hook_update_sf, (IMP *)&orig_update_sf) ? 1 : 0;
		cnt += rw_hook_method("NSMutableURLRequest", "ams_addCookiesForAccount:clientInfo:bag:cleanupGlobalCookies:", false, (IMP)hook_add_cookies4, (IMP *)&orig_add_cookies4) ? 1 : 0;
		cnt += rw_hook_method("NSMutableURLRequest", "ams_addCookiesForAccount:clientInfo:bag:cleanupGlobalCookies:excludeAccountIdentifierCookies:", false, (IMP)hook_add_cookies5, (IMP *)&orig_add_cookies5) ? 1 : 0;
		cnt += rw_hook_method("AMSDefaults", "enableRemoteSecuritySigning", true, (IMP)hook_no_remote_signing, NULL) ? 1 : 0;
		cnt += rw_hook_method("AMSURLRequestEncoder", "enableRemoteSecuritySigning", false, (IMP)hook_no_remote_signing, NULL) ? 1 : 0;
		cnt += rw_hook_method("AMSURLSession", "createDataTaskWithRequest:signpostID:activity:dataTaskCreationCompletionHandler:requestCompletionHandler:", false,
		    (IMP)hook_sess_create, (IMP *)&orig_sess_create) ? 1 : 0;
		cnt += rw_hook_method("AMSMediaTokenService", "fetchMediaToken", false, (IMP)hook_fetch_media_token, (IMP *)&orig_fetch_media_token) ? 1 : 0;
		cnt += rw_hook_method("AMSURLResult", "data", false, (IMP)hook_result_data, (IMP *)&orig_result_data) ? 1 : 0;
		cnt += rw_hook_method("AMSPurchaseRequestEncoder", "encodeRequest", false, (IMP)hook_ams_encode_purchase, (IMP *)&orig_ams_encode_purchase) ? 1 : 0;
		if (cnt > 0) {
			done_ams = true;
			rw_record_boot_hooks(RW_GRP_AMS, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: store AMS hooks installed (%d, sf=%s)\n", g_proc, cnt, g_storefront.UTF8String);
			}
		}
	}
	if (!g_is_accountsd && !done_asd && objc_getClass("ASDPurchaseManager") != Nil) {
		if (rw_hook_method("ASDPurchaseManager", "startPurchase:withResultHandler:", false,
		        (IMP)hook_asd_start_purchase, (IMP *)&orig_asd_start_purchase)) {
			done_asd = true;
			rw_record_boot_hooks(RW_GRP_ASD, 1);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: ASDPurchaseManager purchase trace armed\n", g_proc);
			}
		}
	}
	if (!done_shim && objc_getClass("ISAMSBagShim") != Nil) {
		done_shim = true;
		rw_hook_method("ISAMSBagShim", "arrayForKey:", false, (IMP)hook_shim_arrayForKey, (IMP *)&orig_shim_arrayForKey);
		rw_hook_method("ISAMSBagShim", "_bagValueForKey:valueType:", false, (IMP)hook_shim_bagVal, (IMP *)&orig_shim_bagVal);
	}
}

/* ============================================================================
 * PART 3: akd protection-class compatibility (akpu/SecAccessControl -> cku)
 * ============================================================================ */

static OSStatus (*orig_SecItemAdd)(CFDictionaryRef, CFTypeRef *);
static OSStatus (*orig_SecItemUpdate)(CFDictionaryRef, CFDictionaryRef);
static pthread_mutex_t g_kc_hook_mu = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local int t_in_sec_item = 0;

static CFDictionaryRef
rw_adjust_kc_dict(CFDictionaryRef dict)
{
	if (dict == NULL || CFGetTypeID(dict) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	CFTypeRef ac = CFDictionaryGetValue(dict, kSecAttrAccessControl);
	CFTypeRef acc = CFDictionaryGetValue(dict, kSecAttrAccessible);
	CFTypeRef authCtx = CFDictionaryGetValue(dict, kSecUseAuthenticationContext);
	bool is_passcode_set = (acc != NULL && CFGetTypeID(acc) == CFStringGetTypeID() &&
	    CFEqual(acc, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly));
	if (ac != NULL || authCtx != NULL || is_passcode_set) {
		CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dict);
		if (copy != NULL) {
			if (ac != NULL) {
				CFDictionaryRemoveValue(copy, kSecAttrAccessControl);
			}
			if (authCtx != NULL) {
				CFDictionaryRemoveValue(copy, kSecUseAuthenticationContext);
			}
			if (ac != NULL || is_passcode_set) {
				CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
			}
		}
		return copy;
	}
	return NULL;
}

static CFDictionaryRef
rw_force_cku_kc_dict(CFDictionaryRef dict)
{
	if (dict == NULL || CFGetTypeID(dict) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, dict);
	if (copy != NULL) {
		CFDictionaryRemoveValue(copy, kSecAttrAccessControl);
		CFDictionaryRemoveValue(copy, kSecUseAuthenticationContext);
		CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
	}
	return copy;
}

static OSStatus
interpose_SecItemAdd(CFDictionaryRef attrs, CFTypeRef *result)
{
	rw_ensure_proc_flags();
	if (!g_needs_kc_compat || t_in_sec_item > 0) {
		return SecItemAdd(attrs, result);
	}
	t_in_sec_item++;
	CFDictionaryRef adj = rw_adjust_kc_dict(attrs);
	OSStatus st;
	if (adj != NULL) {
		st = SecItemAdd(adj, result);
		CFRelease(adj);
		uint32_t prior = __atomic_fetch_add(&g_kc_downgrade_cnt, 1u, __ATOMIC_RELAXED);
		if (prior < 6u) {
			rw_log("nezha_store27[%s]: SecItemAdd downgraded -> st=%d (#%u)\n", g_proc, (int)st, prior + 1u);
		}
	} else {
		st = SecItemAdd(attrs, result);
		if (st == errSecAuthFailed) {
			CFDictionaryRef forced = rw_force_cku_kc_dict(attrs);
			if (forced != NULL) {
				st = SecItemAdd(forced, result);
				CFRelease(forced);
				uint32_t prior = __atomic_fetch_add(&g_kc_retry_cnt, 1u, __ATOMIC_RELAXED);
				if (prior < 6u) {
					rw_log("nezha_store27[%s]: SecItemAdd -25293 retry(cku) -> st=%d (#%u)\n",
					    g_proc, (int)st, prior + 1u);
				}
			}
		}
	}
	t_in_sec_item--;
	return st;
}

static OSStatus
interpose_SecItemUpdate(CFDictionaryRef query, CFDictionaryRef attrs)
{
	rw_ensure_proc_flags();
	if (!g_needs_kc_compat || t_in_sec_item > 0) {
		return SecItemUpdate(query, attrs);
	}
	t_in_sec_item++;
	CFDictionaryRef adj = rw_adjust_kc_dict(attrs);
	OSStatus st;
	if (adj != NULL) {
		st = SecItemUpdate(query, adj);
		CFRelease(adj);
		uint32_t prior = __atomic_fetch_add(&g_kc_downgrade_cnt, 1u, __ATOMIC_RELAXED);
		if (prior < 6u) {
			rw_log("nezha_store27[%s]: SecItemUpdate downgraded -> st=%d (#%u)\n", g_proc, (int)st, prior + 1u);
		}
	} else {
		st = SecItemUpdate(query, attrs);
		if (st == errSecAuthFailed) {
			CFDictionaryRef forced = rw_force_cku_kc_dict(attrs);
			if (forced != NULL) {
				st = SecItemUpdate(query, forced);
				CFRelease(forced);
				uint32_t prior = __atomic_fetch_add(&g_kc_retry_cnt, 1u, __ATOMIC_RELAXED);
				if (prior < 6u) {
					rw_log("nezha_store27[%s]: SecItemUpdate -25293 retry(cku) -> st=%d (#%u)\n",
					    g_proc, (int)st, prior + 1u);
				}
			}
		}
	}
	t_in_sec_item--;
	return st;
}

DYLD_INTERPOSE(interpose_SecItemAdd, SecItemAdd)
DYLD_INTERPOSE(interpose_SecItemUpdate, SecItemUpdate)

/*
 * auth029: iOS 27 (24A446) libswift_Concurrency.dylib _swift_dispatchEnqueueWithDeadline
 * bypasses swift_task_enqueueGlobalWithDeadline_hook and hardcodes Apple Silicon 24 MHz
 * ticks = (nsec * 3) / 125, passing that value into dispatch_after_f (DSC GOT 0x1e8d123b0)
 * or dispatch_source_set_timer (DSC GOT 0x1e8d127e0). On SM8850 (19.2 MHz), this makes
 * every ContinuousClock/SuspendingClock sleep/debounce wait an extra 0.25 * uptime (20-136s).
 * Interpose both patchable DSC exports and rescale ONLY when return address is in
 * libswift_Concurrency.dylib __TEXT (and only when enabled for Preferences on non-24MHz host).
 */
static inline uint64_t rw_fix_swift_24mhz_dispatch_time(uint64_t when, uint32_t tb_numer, uint32_t tb_denom);
static uintptr_t g_swift_conc_text_start = 0;
static uintptr_t g_swift_conc_text_end = 0;
static uint32_t g_swift_tb_numer = 0;
static uint32_t g_swift_tb_denom = 0;
static int g_swift_24mhz_fix_enabled = 0;
static uint32_t g_swift_dispatch_fix_log_cnt = 0;

static void
rw_record_swift_conc_range_from_hdr(const struct mach_header_64 *hdr64, intptr_t slide)
{
	if (hdr64 == NULL || hdr64->magic != MH_MAGIC_64) return;
	if (__atomic_load_n(&g_swift_conc_text_end, __ATOMIC_ACQUIRE) != 0) return;
	const uint8_t *cmds_base = (const uint8_t *)(hdr64 + 1);
	uint32_t cmds_size = hdr64->sizeofcmds;
	uint32_t off = 0u;
	for (uint32_t i = 0; i < hdr64->ncmds && off <= cmds_size; i++) {
		if (cmds_size - off < sizeof(struct load_command)) break;
		const struct load_command *cmd = (const struct load_command *)(cmds_base + off);
		if (cmd->cmdsize < sizeof(struct load_command) || cmd->cmdsize > cmds_size - off) break;
		if (cmd->cmd == LC_SEGMENT_64 && cmd->cmdsize >= sizeof(struct segment_command_64)) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)cmd;
			if (strncmp(seg->segname, "__TEXT", 16) == 0 && seg->vmsize > 0) {
				uintptr_t start = (uintptr_t)(seg->vmaddr + (uint64_t)slide);
				uintptr_t end = start + (uintptr_t)seg->vmsize;
				g_swift_conc_text_start = start;
				__atomic_store_n(&g_swift_conc_text_end, end, __ATOMIC_RELEASE);
				return;
			}
		}
		off += cmd->cmdsize;
	}
}

static void
rw_init_swift_24mhz_dispatch_fix(void)
{
	if (!g_is_preferences && !g_is_mobilesms) return;
	mach_timebase_info_data_t tb = { 0, 0 };
	mach_timebase_info(&tb);
	g_swift_tb_numer = tb.numer;
	g_swift_tb_denom = tb.denom;
	uint32_t count = _dyld_image_count();
	for (uint32_t i = 0; i < count; i++) {
		const char *iname = _dyld_get_image_name(i);
		if (iname != NULL && strstr(iname, "libswift_Concurrency.dylib") != NULL) {
			const struct mach_header *mh = _dyld_get_image_header(i);
			intptr_t sl = _dyld_get_image_vmaddr_slide(i);
			if (mh != NULL && mh->magic == MH_MAGIC_64) {
				rw_record_swift_conc_range_from_hdr((const struct mach_header_64 *)mh, sl);
			}
			break;
		}
	}
	bool need_fix = (tb.numer > 0u && tb.denom > 0u &&
	    (uint64_t)tb.numer * 3ULL != (uint64_t)tb.denom * 125ULL);
	if (need_fix) {
		__atomic_store_n(&g_swift_24mhz_fix_enabled, 1, __ATOMIC_RELEASE);
	}
	rw_log("nezha_store27[%s]: Swift 24MHz->real dispatch interpose ready (tb=%u/%u enabled=%d sc=%p..%p)\n",
	    g_proc,
	    tb.numer, tb.denom, need_fix ? 1 : 0,
	    (void *)g_swift_conc_text_start,
	    (void *)__atomic_load_n(&g_swift_conc_text_end, __ATOMIC_ACQUIRE));
}

static inline bool
rw_retaddr_in_swift_concurrency(void *raw_ra)
{
	uintptr_t end = __atomic_load_n(&g_swift_conc_text_end, __ATOMIC_ACQUIRE);
	if (__builtin_expect(end == 0, 0)) return false;
	uintptr_t start = g_swift_conc_text_start;
#if __has_feature(ptrauth_calls) && __has_include(<ptrauth.h>)
	uintptr_t ra = (uintptr_t)ptrauth_strip(raw_ra, ptrauth_key_return_address);
#else
	uintptr_t ra = (uintptr_t)raw_ra;
#endif
	return (ra >= start && ra < end);
}

static void
interpose_dispatch_after_f(dispatch_time_t when, dispatch_queue_t queue, void *context, dispatch_function_t work)
{
	dispatch_time_t adj = when;
	if (__builtin_expect(__atomic_load_n(&g_swift_24mhz_fix_enabled, __ATOMIC_ACQUIRE) != 0, 0) &&
	    rw_retaddr_in_swift_concurrency(__builtin_return_address(0))) {
		adj = (dispatch_time_t)rw_fix_swift_24mhz_dispatch_time((uint64_t)when, g_swift_tb_numer, g_swift_tb_denom);
		if (adj != when) {
			uint32_t n = __atomic_fetch_add(&g_swift_dispatch_fix_log_cnt, 1u, __ATOMIC_RELAXED);
			if (n < 24u) {
				rw_log("nezha_store27[%s]: swift 24MHz->real dispatch_after_f 0x%llx -> 0x%llx (#%u)\n",
				    g_proc,
				    (unsigned long long)when, (unsigned long long)adj, n + 1u);
			}
		}
	}
	dispatch_after_f(adj, queue, context, work);
}

static void
interpose_dispatch_source_set_timer(dispatch_source_t source, dispatch_time_t start, uint64_t interval, uint64_t leeway)
{
	dispatch_time_t adj = start;
	if (__builtin_expect(__atomic_load_n(&g_swift_24mhz_fix_enabled, __ATOMIC_ACQUIRE) != 0, 0) &&
	    rw_retaddr_in_swift_concurrency(__builtin_return_address(0))) {
		adj = (dispatch_time_t)rw_fix_swift_24mhz_dispatch_time((uint64_t)start, g_swift_tb_numer, g_swift_tb_denom);
		if (adj != start) {
			uint32_t n = __atomic_fetch_add(&g_swift_dispatch_fix_log_cnt, 1u, __ATOMIC_RELAXED);
			if (n < 24u) {
				rw_log("nezha_store27[Preferences]: swift 24MHz->real dispatch_source_set_timer 0x%llx -> 0x%llx leeway=%llu (#%u)\n",
				    (unsigned long long)start, (unsigned long long)adj, (unsigned long long)leeway, n + 1u);
			}
		}
	}
	dispatch_source_set_timer(source, adj, interval, leeway);
}

DYLD_INTERPOSE(interpose_dispatch_after_f, dispatch_after_f)
DYLD_INTERPOSE(interpose_dispatch_source_set_timer, dispatch_source_set_timer)

static OSStatus
hook_SecItemAdd(CFDictionaryRef attrs, CFTypeRef *result)
{
	OSStatus (*fn)(CFDictionaryRef, CFTypeRef *) = __atomic_load_n(&orig_SecItemAdd, __ATOMIC_ACQUIRE);
	if (fn == NULL) {
		return errSecUnimplemented;
	}
	if (t_in_sec_item > 0) {
		return fn(attrs, result);
	}
	t_in_sec_item++;
	CFDictionaryRef adj = rw_adjust_kc_dict(attrs);
	OSStatus st;
	if (adj != NULL) {
		st = fn(adj, result);
		CFRelease(adj);
	} else {
		st = fn(attrs, result);
	}
	t_in_sec_item--;
	return st;
}

static OSStatus
hook_SecItemUpdate(CFDictionaryRef query, CFDictionaryRef attrs)
{
	OSStatus (*fn)(CFDictionaryRef, CFDictionaryRef) = __atomic_load_n(&orig_SecItemUpdate, __ATOMIC_ACQUIRE);
	if (fn == NULL) {
		return errSecUnimplemented;
	}
	if (t_in_sec_item > 0) {
		return fn(query, attrs);
	}
	t_in_sec_item++;
	CFDictionaryRef adj = rw_adjust_kc_dict(attrs);
	OSStatus st;
	if (adj != NULL) {
		st = fn(query, adj);
		CFRelease(adj);
	} else {
		st = fn(query, attrs);
	}
	t_in_sec_item--;
	return st;
}

static void
install_akd_kc_hooks(void)
{
	static bool kc_done = false;
	if (!g_needs_kc_compat) {
		return;
	}
	pthread_mutex_lock(&g_kc_hook_mu);
	if (kc_done) {
		pthread_mutex_unlock(&g_kc_hook_mu);
		return;
	}
	kc_done = true;
	rw_mshook_fn_t mshook = rw_resolve_mshook();
	if (mshook == NULL) {
		pthread_mutex_unlock(&g_kc_hook_mu);
		rw_log("redwood_store[%s]: libsubstrate not present, skipping inline SecItem hook\n", g_proc);
		return;
	}
	mshook((void *)SecItemAdd, (void *)hook_SecItemAdd, (void **)&orig_SecItemAdd);
	mshook((void *)SecItemUpdate, (void *)hook_SecItemUpdate, (void **)&orig_SecItemUpdate);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	pthread_mutex_unlock(&g_kc_hook_mu);
	rw_record_boot_hooks(RW_GRP_KC, 2);
	if (g_store_verbose) {
		rw_log("redwood_store[%s]: installed SecItemAdd/SecItemUpdate protection-class mapping\n", g_proc);
	}
}

/* ============================================================================
 * PART 3B: mobileactivationd local activation state (strictly scoped to mad)
 * ============================================================================ */

static BOOL (*orig_mad_should_hactivate)(id, SEL);
static BOOL
hook_mad_should_hactivate(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	static int logged = 0;
	if (g_store_verbose && __atomic_exchange_n(&logged, 1, __ATOMIC_ACQ_REL) == 0) {
		rw_log("redwood_store[mobileactivationd]: -[DeviceType should_hactivate] -> YES\n");
	}
	return YES;
}

static void (*orig_mad_get_state)(id, SEL, void (^)(id, id));
static void
hook_mad_get_state(id self, SEL _cmd, void (^completion)(id, id))
{
	if (orig_mad_get_state == NULL) {
		if (completion != nil) {
			completion(@"Activated", nil);
		}
		return;
	}
	if (completion == nil) {
		orig_mad_get_state(self, _cmd, completion);
		return;
	}
	void (^cb)(id, id) = [completion copy];
	void (^wrapped)(id, id) = ^(id state, id err) {
		if ([state isKindOfClass:[NSDictionary class]]) {
			NSDictionary *d = (NSDictionary *)state;
			id cur = d[@"ActivationState"];
			if ([cur isKindOfClass:[NSString class]] && [(NSString *)cur isEqualToString:@"Activated"] && err == nil) {
				cb(state, nil);
				return;
			}
			NSMutableDictionary *md = [d mutableCopy];
			md[@"ActivationState"] = @"Activated";
			cb(md, nil);
			return;
		}
		if ([state isKindOfClass:[NSString class]]) {
			cb(@"Activated", nil);
			return;
		}
		cb(state != nil ? state : @"Activated", state != nil ? err : nil);
	};
	orig_mad_get_state(self, _cmd, wrapped);
}

static void
install_mad_hooks(void)
{
	if (!g_is_mad) {
		return;
	}
	int cnt = 0;
	cnt += rw_hook_method("DeviceType", "should_hactivate", false,
	    (IMP)hook_mad_should_hactivate, (IMP *)&orig_mad_should_hactivate) ? 1 : 0;
	cnt += rw_hook_method("MobileActivationDaemon", "getActivationStateWithCompletionBlock:", false,
	    (IMP)hook_mad_get_state, (IMP *)&orig_mad_get_state) ? 1 : 0;
	rw_record_boot_hooks(RW_GRP_MAD, cnt);
	if (rw_store_should_log_boot_banner(false, false, g_store_verbose)) {
		rw_log("redwood_store[mobileactivationd]: loaded (mad=1 hooks=mad:%d)\n", cnt);
	}
}

/* ============================================================================
 * PART 4: Opt-in Anisette-v3 HTTP Relay (AKNativeAnisetteService /
 *         AKAnisetteProvisioningController / AMSAnisette)
 *
 * Default OFF (when /private/var/nezha_store/anisette_url.txt is absent or
 * "off", 100% passthrough to Apple's original implementation).
 * ============================================================================ */

static _Thread_local int t_in_anisette_fetch = 0;

static NSString *
rw_anisette_configured_url(void)
{
	char raw[320] = "";
	char clean[320] = "";
	int fd = rw_open_retry(RW_ANISETTE_URL_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd < 0) {
		return @"http://127.0.0.1:6969";
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		return nil;
	}
	ssize_t n;
	do {
		n = read(fd, raw, sizeof(raw) - 1u);
	} while (n < 0 && errno == EINTR);
	close(fd);
	if (n <= 0) {
		return nil;
	}
	raw[n] = '\0';
	if (!rw_anisette_sanitize_url(raw, clean, sizeof(clean))) {
		return nil;
	}
	return [NSString stringWithUTF8String:clean];
}

static void rw_srp_note_local_anisette_identity(id reply);

static NSDictionary *
rw_fetch_anisette_headers(void)
{
	if (t_in_anisette_fetch > 0 || rw_cb_is_open(&g_ani_cb_mu, &g_ani_cb)) {
		return nil;
	}
	NSString *urlStr = rw_anisette_configured_url();
	if (urlStr == nil) {
		return nil;
	}
	NSURL *url = [NSURL URLWithString:urlStr];
	if (url == nil) {
		return nil;
	}

	t_in_anisette_fetch++;
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
	req.HTTPMethod = @"GET";
	[req setValue:@"RedwoodAnisette/1.0" forHTTPHeaderField:@"User-Agent"];
	[req setValue:@"application/json" forHTTPHeaderField:@"Accept"];

	long status = 0;
	bool is_loopback = rw_anisette_is_loopback_url(urlStr.UTF8String);
	NSData *respData = nil;
	for (int attempt = 0; ; attempt++) {
		status = 0;
		respData = rw_sync_http_request(rw_sapd_session(), req, 18, 65536u, &status, NULL);
		if (!rw_anisette_should_retry_connect(is_loopback, status, attempt)) {
			break;
		}
		usleep(150000);
	}
	t_in_anisette_fetch--;

	if (status == 0 || status == 503) {
		rw_cb_fail(&g_ani_cb_mu, &g_ani_cb, 2000LL, 16000LL);
		return nil;
	}
	rw_cb_ok(&g_ani_cb_mu, &g_ani_cb);
	if (status != 200 || respData == nil) {
		return nil;
	}
	id parsed = [NSJSONSerialization JSONObjectWithData:respData options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		return nil;
	}
	NSDictionary *dict = (NSDictionary *)parsed;
	id otp = dict[@"X-Apple-I-MD"];
	id mid = dict[@"X-Apple-I-MD-M"];
	if (![otp isKindOfClass:[NSString class]] || [(NSString *)otp length] == 0 ||
	    ![mid isKindOfClass:[NSString class]] || [(NSString *)mid length] == 0) {
		return nil;
	}

	if (rw_anisette_is_loopback_url(urlStr.UTF8String)) {
		rw_srp_note_local_anisette_identity(dict);
	}
	NSMutableDictionary *out = [NSMutableDictionary dictionaryWithCapacity:10];
	static NSString *const kCopyKeys[] = {
		@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO",
		@"X-Apple-I-MD-LU", @"X-Apple-I-SRL-NO",
		@"X-Apple-I-Client-Time", @"X-Apple-I-TimeZone", @"X-Apple-Locale",
	};
	for (size_t i = 0; i < sizeof(kCopyKeys) / sizeof(kCopyKeys[0]); i++) {
		id v = dict[kCopyKeys[i]];
		if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
			out[kCopyKeys[i]] = v;
		} else if ([v isKindOfClass:[NSNumber class]]) {
			out[kCopyKeys[i]] = [(NSNumber *)v stringValue];
		}
	}
	/* Only propagate X-MMe-Client-Info when paired with X-Mme-Device-Id and free of edge-blocked "macOS;" */
	id ci = dict[@"X-MMe-Client-Info"];
	id devId = dict[@"X-Mme-Device-Id"];
	if ([ci isKindOfClass:[NSString class]] && [(NSString *)ci length] > 0 &&
	    [devId isKindOfClass:[NSString class]] && [(NSString *)devId length] > 0 &&
	    ![(NSString *)ci containsString:@"<macOS;"]) {
		out[@"X-MMe-Client-Info"] = ci;
		out[@"X-Mme-Device-Id"] = devId;
	}
	if (out[@"X-Apple-I-MD-RINFO"] == nil) {
		out[@"X-Apple-I-MD-RINFO"] = [NSString stringWithFormat:@"%llu", (unsigned long long)RW_ANISETTE_DEFAULT_RINFO];
	}
	return out;
}

static id
rw_build_ak_anisette_data(NSDictionary *hdrs)
{
	if (hdrs == nil) {
		return nil;
	}
	Class cls = objc_getClass("AKAnisetteData");
	if (cls == Nil) {
		return nil;
	}
	id allocObj = ((rw_objc_alloc_fn_t)objc_msgSend)((id)cls, sel_registerName("alloc"));
	id data = allocObj != nil ? ((rw_objc_init_fn_t)objc_msgSend)(allocObj, sel_registerName("init")) : nil;
	if (data == nil) {
		return nil;
	}
	NSString *mid = hdrs[@"X-Apple-I-MD-M"];
	NSString *otp = hdrs[@"X-Apple-I-MD"];
	NSString *rinfoStr = hdrs[@"X-Apple-I-MD-RINFO"];
	uint64_t rinfo = rw_anisette_parse_rinfo(rinfoStr != nil ? rinfoStr.UTF8String : NULL);

	((void (*)(id, SEL, id))objc_msgSend)(data, sel_registerName("setMachineID:"), mid);
	((void (*)(id, SEL, id))objc_msgSend)(data, sel_registerName("setOneTimePassword:"), otp);
	((void (*)(id, SEL, uint64_t))objc_msgSend)(data, sel_registerName("setRoutingInfo:"), rinfo);
	return data;
}

static id
rw_build_ak_attestation_data(NSDictionary *hdrs)
{
	if (hdrs == nil) {
		return nil;
	}
	Class cls = objc_getClass("AKAttestationData");
	if (cls == Nil) {
		return nil;
	}
	NSMutableDictionary *attDict = [NSMutableDictionary dictionaryWithCapacity:4];
	static NSString *const kAttKeys[] = {
		@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-RINFO", @"X-Apple-I-MD-LU"
	};
	for (size_t i = 0; i < sizeof(kAttKeys) / sizeof(kAttKeys[0]); i++) {
		id v = hdrs[kAttKeys[i]];
		if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
			attDict[kAttKeys[i]] = v;
		}
	}
	if (attDict[@"X-Apple-I-MD"] == nil || attDict[@"X-Apple-I-MD-M"] == nil) {
		return nil;
	}
	id allocObj = ((rw_objc_alloc_fn_t)objc_msgSend)((id)cls, sel_registerName("alloc"));
	return allocObj != nil
	    ? ((rw_objc_init1_fn_t)objc_msgSend)(allocObj, sel_registerName("initWithDictionary:"), attDict)
	    : nil;
}

/* BEGIN NEZHA_BAA_ANISETTE_HEADERS
 * 24A446 builds SRP client-provided data from AKBAAAttestationData. Its stock
 * _addAnisetteHeaders: obtains MD-LU through AKDevice.localUserUUID, whose iOS
 * implementation returns nil. Keep the relay's local-user header with the
 * exact MID/OTP pair used to construct this object, without changing AKDevice
 * or headers belonging to native, unmodified attestation objects.
 */
static char g_baa_anisette_headers_key;
static uint32_t g_baa_anisette_headers_log_count;
static uint32_t g_baa_xpc_lu_log_count;
static NSString *(*g_baa_xpc_local_user_resolver)(NSString *mid) = NULL;
static void (*orig_baa_add_anisette_headers)(id, SEL, id);

static void
rw_baa_pair_anisette_headers(id object, NSDictionary *headers)
{
	if (object == nil) {
		return;
	}
	objc_setAssociatedObject(object, &g_baa_anisette_headers_key, nil,
	    OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	if (![headers isKindOfClass:[NSDictionary class]]) {
		return;
	}
	id mid = headers[@"X-Apple-I-MD-M"];
	id otp = headers[@"X-Apple-I-MD"];
	id localUser = headers[@"X-Apple-I-MD-LU"];
	if (![mid isKindOfClass:[NSString class]] || [(NSString *)mid length] == 0 ||
	    ![otp isKindOfClass:[NSString class]] || [(NSString *)otp length] == 0 ||
	    ![localUser isKindOfClass:[NSString class]] || [(NSString *)localUser length] == 0) {
		return;
	}
	NSDictionary *paired = @{
		@"X-Apple-I-MD-M": [mid copy],
		@"X-Apple-I-MD": [otp copy],
		@"X-Apple-I-MD-LU": [localUser copy],
	};
	objc_setAssociatedObject(object, &g_baa_anisette_headers_key, paired,
	    OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

static void
hook_baa_add_anisette_headers(id self, SEL _cmd, id headers)
{
	if (orig_baa_add_anisette_headers == NULL) {
		return;
	}
	orig_baa_add_anisette_headers(self, _cmd, headers);
	if (![headers isKindOfClass:[NSMutableDictionary class]]) {
		return;
	}
	NSDictionary *paired = objc_getAssociatedObject(self, &g_baa_anisette_headers_key);
	if (paired != nil) {
		BOOL matches = [paired[@"X-Apple-I-MD-M"] isEqual:headers[@"X-Apple-I-MD-M"]] &&
		    [paired[@"X-Apple-I-MD"] isEqual:headers[@"X-Apple-I-MD"]];
		if (matches) {
			headers[@"X-Apple-I-MD-LU"] = paired[@"X-Apple-I-MD-LU"];
		}
		if (__atomic_fetch_add(&g_baa_anisette_headers_log_count, 1, __ATOMIC_RELAXED) < 8) {
			rw_log("nezha_store27: BAA relay header pair=%d local_user_present=%d supplied=%d\n",
			    matches ? 1 : 0, headers[@"X-Apple-I-MD-LU"] != nil ? 1 : 0, matches ? 1 : 0);
		}
		return;
	}
	NSString *(*resolver)(NSString *) = __atomic_load_n(&g_baa_xpc_local_user_resolver, __ATOMIC_ACQUIRE);
	if (resolver != NULL && headers[@"X-Apple-I-MD-LU"] == nil) {
		id midObj = headers[@"X-Apple-I-MD-M"];
		id otpObj = headers[@"X-Apple-I-MD"];
		if ([midObj isKindOfClass:[NSString class]] && [(NSString *)midObj length] > 0 &&
		    [otpObj isKindOfClass:[NSString class]] && [(NSString *)otpObj length] > 0) {
			NSString *lu = resolver((NSString *)midObj);
			if ([lu isKindOfClass:[NSString class]] && lu.length > 0) {
				headers[@"X-Apple-I-MD-LU"] = lu;
				if (__atomic_fetch_add(&g_baa_xpc_lu_log_count, 1, __ATOMIC_RELAXED) < 8) {
					rw_log("nezha_store27: BAA xpc local-user restored mid_len=%lu lu_len=%lu\n",
					    (unsigned long)[(NSString *)midObj length], (unsigned long)lu.length);
				}
			}
		}
	}
}
/* END NEZHA_BAA_ANISETTE_HEADERS */

static id
rw_build_ak_baa_attestation_data(NSDictionary *hdrs)
{
	id akd = rw_build_ak_anisette_data(hdrs);
	if (akd == nil) {
		return nil;
	}
	Class cls = objc_getClass("AKBAAAttestationData");
	if (cls == Nil) {
		return nil;
	}
	id allocObj = ((rw_objc_alloc_fn_t)objc_msgSend)((id)cls, sel_registerName("alloc"));
	id baa = allocObj != nil ? ((rw_objc_init_fn_t)objc_msgSend)(allocObj, sel_registerName("init")) : nil;
	if (baa == nil) {
		return nil;
	}
	SEL updSel = sel_registerName("updateFromAnisetteData:");
	if ([baa respondsToSelector:updSel]) {
		((void (*)(id, SEL, id))objc_msgSend)(baa, updSel, akd);
	} else {
		NSString *mid = hdrs[@"X-Apple-I-MD-M"];
		NSString *otp = hdrs[@"X-Apple-I-MD"];
		NSString *rinfoStr = hdrs[@"X-Apple-I-MD-RINFO"];
		uint64_t rinfo = rw_anisette_parse_rinfo(rinfoStr != nil ? rinfoStr.UTF8String : NULL);
		((void (*)(id, SEL, id))objc_msgSend)(baa, sel_registerName("setMachineID:"), mid);
		((void (*)(id, SEL, id))objc_msgSend)(baa, sel_registerName("setOneTimePassword:"), otp);
		((void (*)(id, SEL, uint64_t))objc_msgSend)(baa, sel_registerName("setRoutingInfo:"), rinfo);
	}
	SEL exclSel = sel_registerName("setClientOrHostExcludesBAA:");
	if ([baa respondsToSelector:exclSel]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(baa, exclSel, YES);
	}
	rw_baa_pair_anisette_headers(baa, hdrs);
	return baa;
}

/* AKNativeAnisetteService hooks (inside akd) */
static void (*orig_nat_fetch)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_nat_fetch(id self, SEL _cmd, BOOL prov, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSDictionary *hdrs = rw_fetch_anisette_headers();
			id akd = rw_build_ak_anisette_data(hdrs);
			if (akd != nil) {
				id riObj = hdrs[@"X-Apple-I-MD-RINFO"];
				const char *ris = ([riObj isKindOfClass:[NSString class]] && [(NSString *)riObj UTF8String] != NULL)
				    ? [(NSString *)riObj UTF8String] : "none";
				rw_log("redwood_store[%s]: AKNativeAnisetteService relay OK (rinfo=%s)\n",
				    g_proc, ris);
				cb(akd, nil);
				return;
			}
			if (orig_nat_fetch != NULL) {
				orig_nat_fetch(self, _cmd, prov, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_nat_fetch != NULL) {
		orig_nat_fetch(self, _cmd, prov, completion);
	}
}

/* AKAnisetteProvisioningService XPC delegate hooks (inside akd) */
static void (*orig_svc_fetch)(id, SEL, id, BOOL, void (^)(id, NSError *));
static void
hook_svc_fetch(id self, SEL _cmd, id ctx, BOOL prov, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSDictionary *hdrs = rw_fetch_anisette_headers();
			id akd = rw_build_ak_anisette_data(hdrs);
			if (akd != nil) {
				id riObj = hdrs[@"X-Apple-I-MD-RINFO"];
				const char *ris = ([riObj isKindOfClass:[NSString class]] && [(NSString *)riObj UTF8String] != NULL)
				    ? [(NSString *)riObj UTF8String] : "none";
				rw_log("redwood_store[%s]: AKAnisetteProvisioningService XPC relay OK (rinfo=%s)\n",
				    g_proc, ris);
				cb(akd, nil);
				return;
			}
			if (orig_svc_fetch != NULL) {
				orig_svc_fetch(self, _cmd, ctx, prov, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_svc_fetch != NULL) {
		orig_svc_fetch(self, _cmd, ctx, prov, completion);
	}
}

static void (*orig_svc_prov)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_prov(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig_svc_prov != NULL) {
				orig_svc_prov(self, _cmd, ctx, cb);
			} else {
				cb(NO, nil);
			}
		});
		return;
	}
	if (orig_svc_prov != NULL) {
		orig_svc_prov(self, _cmd, ctx, completion);
	}
}

static void (*orig_svc_sync)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_svc_sync(id self, SEL _cmd, id ctx, id simData, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig_svc_sync != NULL) {
				orig_svc_sync(self, _cmd, ctx, simData, cb);
			} else {
				cb(NO, nil);
			}
		});
		return;
	}
	if (orig_svc_sync != NULL) {
		orig_svc_sync(self, _cmd, ctx, simData, completion);
	}
}

static void (*orig_nat_prov)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_nat_prov(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig_nat_prov != NULL) {
				orig_nat_prov(self, _cmd, cb);
			} else {
				cb(NO, nil);
			}
		});
		return;
	}
	if (orig_nat_prov != NULL) {
		orig_nat_prov(self, _cmd, completion);
	}
}

static void (*orig_nat_sync)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_nat_sync(id self, SEL _cmd, id simData, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig_nat_sync != NULL) {
				orig_nat_sync(self, _cmd, simData, cb);
			} else {
				cb(NO, nil);
			}
		});
		return;
	}
	if (orig_nat_sync != NULL) {
		orig_nat_sync(self, _cmd, simData, completion);
	}
}

static void (*orig_nat_legacy)(id, SEL, id, void (^)(id, NSError *));
static void
hook_nat_legacy(id self, SEL _cmd, id dsid, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig_nat_legacy != NULL) {
				orig_nat_legacy(self, _cmd, dsid, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_nat_legacy != NULL) {
		orig_nat_legacy(self, _cmd, dsid, completion);
	}
}

static void (*orig_nat_att_req)(id, SEL, id, void (^)(id, NSError *));
static void
hook_nat_att_req(id self, SEL _cmd, id reqData, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id baa = rw_build_ak_baa_attestation_data(rw_fetch_anisette_headers());
			if (baa != nil) {
				cb(baa, nil);
				return;
			}
			if (orig_nat_att_req != NULL) {
				orig_nat_att_req(self, _cmd, reqData, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_nat_att_req != NULL) {
		orig_nat_att_req(self, _cmd, reqData, completion);
	}
}

/* iOS 26 AKAnisetteProvisioningDaemonProtocol XPC hooks on AKAnisetteProvisioningService */
static void (*orig_svc_fetch_dev)(id, SEL, BOOL, id, void (^)(id, NSError *));
static void
hook_svc_fetch_dev(id self, SEL _cmd, BOOL prov, id device, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			NSDictionary *hdrs = rw_fetch_anisette_headers();
			id akd = rw_build_ak_anisette_data(hdrs);
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig_svc_fetch_dev != NULL) {
				orig_svc_fetch_dev(self, _cmd, prov, device, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_svc_fetch_dev != NULL) {
		orig_svc_fetch_dev(self, _cmd, prov, device, completion);
	}
}

static void (*orig_svc_prov_dev)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_svc_prov_dev(id self, SEL _cmd, id device, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig_svc_prov_dev != NULL) {
				orig_svc_prov_dev(self, _cmd, device, cb);
			} else {
				cb(NO, nil);
			}
		});
		return;
	}
	if (orig_svc_prov_dev != NULL) {
		orig_svc_prov_dev(self, _cmd, device, completion);
	}
}

static void (*orig_svc_sync_dev)(id, SEL, id, id, void (^)(BOOL, NSError *));
static void
hook_svc_sync_dev(id self, SEL _cmd, id simData, id device, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig_svc_sync_dev != NULL) {
				orig_svc_sync_dev(self, _cmd, simData, device, cb);
			} else {
				cb(NO, nil);
			}
		});
		return;
	}
	if (orig_svc_sync_dev != NULL) {
		orig_svc_sync_dev(self, _cmd, simData, device, completion);
	}
}

static void (*orig_svc_legacy_dev)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_legacy_dev(id self, SEL _cmd, id dsid, id device, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig_svc_legacy_dev != NULL) {
				orig_svc_legacy_dev(self, _cmd, dsid, device, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_svc_legacy_dev != NULL) {
		orig_svc_legacy_dev(self, _cmd, dsid, device, completion);
	}
}

static void (*orig_svc_legacy_ctx)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_legacy_ctx(id self, SEL _cmd, id ctx, id dsid, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig_svc_legacy_ctx != NULL) {
				orig_svc_legacy_ctx(self, _cmd, ctx, dsid, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_svc_legacy_ctx != NULL) {
		orig_svc_legacy_ctx(self, _cmd, ctx, dsid, completion);
	}
}

static void (*orig_svc_att_req)(id, SEL, id, void (^)(id, NSError *));
static void
hook_svc_att_req(id self, SEL _cmd, id reqData, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id baa = rw_build_ak_baa_attestation_data(rw_fetch_anisette_headers());
			if (baa != nil) {
				cb(baa, nil);
				return;
			}
			if (orig_svc_att_req != NULL) {
				orig_svc_att_req(self, _cmd, reqData, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_svc_att_req != NULL) {
		orig_svc_att_req(self, _cmd, reqData, completion);
	}
}

static void (*orig_svc_att_dev)(id, SEL, id, id, void (^)(id, NSError *));
static void
hook_svc_att_dev(id self, SEL _cmd, id device, id req, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id att = rw_build_ak_attestation_data(rw_fetch_anisette_headers());
			if (att != nil) {
				cb(att, nil);
				return;
			}
			if (orig_svc_att_dev != NULL) {
				orig_svc_att_dev(self, _cmd, device, req, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_svc_att_dev != NULL) {
		orig_svc_att_dev(self, _cmd, device, req, completion);
	}
}

/* AKAnisetteProvisioningController hooks (client-side AuthKit.framework) */
static id (*orig_apc_data_err)(id, SEL, NSError *__autoreleasing *);
static id
hook_apc_data_err(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (rw_anisette_configured_url() != nil) {
		id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
	}
	return orig_apc_data_err != NULL ? orig_apc_data_err(self, _cmd, error) : nil;
}

static void (*orig_apc_data_comp)(id, SEL, void (^)(id, NSError *));
static void
hook_apc_data_comp(id self, SEL _cmd, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig_apc_data_comp != NULL) {
				orig_apc_data_comp(self, _cmd, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_apc_data_comp != NULL) {
		orig_apc_data_comp(self, _cmd, completion);
	}
}

static id (*orig_apc_req_err)(id, SEL, id, NSError *__autoreleasing *);
static id
hook_apc_req_err(id self, SEL _cmd, id req, NSError *__autoreleasing *error)
{
	if (rw_anisette_configured_url() != nil) {
		id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
	}
	return orig_apc_req_err != NULL ? orig_apc_req_err(self, _cmd, req, error) : nil;
}

static void (*orig_apc_req_comp)(id, SEL, id, void (^)(id, NSError *));
static void
hook_apc_req_comp(id self, SEL _cmd, id req, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig_apc_req_comp != NULL) {
				orig_apc_req_comp(self, _cmd, req, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_apc_req_comp != NULL) {
		orig_apc_req_comp(self, _cmd, req, completion);
	}
}

static id (*orig_apc_fetch_err)(id, SEL, BOOL, NSError *__autoreleasing *);
static id
hook_apc_fetch_err(id self, SEL _cmd, BOOL prov, NSError *__autoreleasing *error)
{
	if (rw_anisette_configured_url() != nil) {
		id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
	}
	return orig_apc_fetch_err != NULL ? orig_apc_fetch_err(self, _cmd, prov, error) : nil;
}

static void (*orig_apc_fetch_comp)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_apc_fetch_comp(id self, SEL _cmd, BOOL prov, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig_apc_fetch_comp != NULL) {
				orig_apc_fetch_comp(self, _cmd, prov, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_apc_fetch_comp != NULL) {
		orig_apc_fetch_comp(self, _cmd, prov, completion);
	}
}

static id (*orig_apc_ifetch_err)(id, SEL, BOOL, NSError *__autoreleasing *);
static id
hook_apc_ifetch_err(id self, SEL _cmd, BOOL prov, NSError *__autoreleasing *error)
{
	if (rw_anisette_configured_url() != nil) {
		id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
		if (akd != nil) {
			if (error != NULL) *error = nil;
			return akd;
		}
	}
	return orig_apc_ifetch_err != NULL ? orig_apc_ifetch_err(self, _cmd, prov, error) : nil;
}

static void (*orig_apc_ifetch_comp)(id, SEL, BOOL, void (^)(id, NSError *));
static void
hook_apc_ifetch_comp(id self, SEL _cmd, BOOL prov, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig_apc_ifetch_comp != NULL) {
				orig_apc_ifetch_comp(self, _cmd, prov, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_apc_ifetch_comp != NULL) {
		orig_apc_ifetch_comp(self, _cmd, prov, completion);
	}
}

static void (*orig_apc_legacy_comp)(id, SEL, id, void (^)(id, NSError *));
static void
hook_apc_legacy_comp(id self, SEL _cmd, id dsid, void (^completion)(id, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			id akd = rw_build_ak_anisette_data(rw_fetch_anisette_headers());
			if (akd != nil) {
				cb(akd, nil);
				return;
			}
			if (orig_apc_legacy_comp != NULL) {
				orig_apc_legacy_comp(self, _cmd, dsid, cb);
			} else {
				cb(nil, nil);
			}
		});
		return;
	}
	if (orig_apc_legacy_comp != NULL) {
		orig_apc_legacy_comp(self, _cmd, dsid, completion);
	}
}

static void (*orig_apc_sync_comp)(id, SEL, id, void (^)(BOOL, NSError *));
static void
hook_apc_sync_comp(id self, SEL _cmd, id simData, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig_apc_sync_comp != NULL) {
				orig_apc_sync_comp(self, _cmd, simData, cb);
			} else {
				cb(NO, nil);
			}
		});
		return;
	}
	if (orig_apc_sync_comp != NULL) {
		orig_apc_sync_comp(self, _cmd, simData, completion);
	}
}

static void (*orig_apc_prov_comp)(id, SEL, void (^)(BOOL, NSError *));
static void
hook_apc_prov_comp(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
	if (completion != nil && rw_anisette_configured_url() != nil) {
		void (^cb)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (rw_fetch_anisette_headers() != nil) {
				cb(YES, nil);
				return;
			}
			if (orig_apc_prov_comp != NULL) {
				orig_apc_prov_comp(self, _cmd, cb);
			} else {
				cb(NO, nil);
			}
		});
		return;
	}
	if (orig_apc_prov_comp != NULL) {
		orig_apc_prov_comp(self, _cmd, completion);
	}
}

static NSDictionary *
rw_fetch_store_amd_headers(void)
{
	if (t_in_anisette_fetch > 0 || rw_cb_is_open(&g_ani_cb_mu, &g_ani_cb)) {
		return nil;
	}
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr == nil) {
		return nil;
	}
	/* Only hit /store on local redwood_anisetted loopback; fallback cleanly for remote servers */
	if (![baseStr hasPrefix:@"http://127.0.0.1:"] && ![baseStr hasPrefix:@"http://localhost:"]) {
		return rw_fetch_anisette_headers();
	}
	NSString *trimmed = [baseStr hasSuffix:@"/"] ? [baseStr substringToIndex:baseStr.length - 1] : baseStr;
	NSURL *url = [NSURL URLWithString:[trimmed stringByAppendingString:@"/store"]];
	if (url == nil) {
		return nil;
	}

	t_in_anisette_fetch++;
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
	req.HTTPMethod = @"GET";
	[req setValue:@"RedwoodAnisette/1.0" forHTTPHeaderField:@"User-Agent"];
	[req setValue:@"application/json" forHTTPHeaderField:@"Accept"];

	long status = 0;
	bool is_loopback = rw_anisette_is_loopback_url(baseStr.UTF8String);
	NSData *respData = nil;
	for (int attempt = 0; ; attempt++) {
		status = 0;
		respData = rw_sync_http_request(rw_sapd_session(), req, 18, 65536u, &status, NULL);
		if (!rw_anisette_should_retry_connect(is_loopback, status, attempt)) {
			break;
		}
		usleep(150000);
	}
	t_in_anisette_fetch--;

	if (status == 0 || status == 503) {
		rw_cb_fail(&g_ani_cb_mu, &g_ani_cb, 2000LL, 16000LL);
		return nil;
	}
	rw_cb_ok(&g_ani_cb_mu, &g_ani_cb);
	if (status != 200 || respData == nil) {
		return nil;
	}
	id parsed = [NSJSONSerialization JSONObjectWithData:respData options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		return nil;
	}
	NSDictionary *dict = (NSDictionary *)parsed;
	id otp = dict[@"X-Apple-AMD"];
	id mid = dict[@"X-Apple-AMD-M"];
	if (![otp isKindOfClass:[NSString class]] || [(NSString *)otp length] == 0 ||
	    ![mid isKindOfClass:[NSString class]] || [(NSString *)mid length] == 0) {
		return nil;
	}
	/* Stock 23G90 AMSAnisette +_headersForRequest:account:type: (type == 2) emits ONLY X-Apple-AMD and X-Apple-AMD-M. */
	return @{
		@"X-Apple-AMD": otp,
		@"X-Apple-AMD-M": mid,
	};
}

/* AMSAnisette + AMSAnisetteProvisionTask hooks:
 * - Stock 23G90 +[AMSAnisette headersForRequest:account:type:bag:] (0x193402844) checks BOTH
 *   md-domains (type=1) and amd-domains (type=2), calls +_headersForRequest:account:type:, and merges both.
 *   Do NOT short-circuit headersForRequest:account:type:bag:; hook ONLY +_headersForRequest:account:type:
 *   so buyProduct receives both X-Apple-AMD* (type=2, dsid=-1) and per-DSID Store V1 X-Apple-MD* (type=1).
 * - Hook AMSAnisetteProvisionTask's two CoreADI leaves (_startProvisioningWithOutputSessionID:error: and
 *   _processFinishProvisioningResult:sessionID:error:) so stock AMS executes md-finish-provisioning /
 *   amd-finish-provisioning with genuine account tokens, cookies, guid, kbsync, and keybag import. */

static uint64_t
rw_account_extract_dsid(id account)
{
	if (account == nil) {
		return 0ULL;
	}
	SEL dsidSel = sel_registerName("ams_DSID");
	if (![account respondsToSelector:dsidSel]) {
		return 0ULL;
	}
	id d = ((id (*)(id, SEL))objc_msgSend)(account, dsidSel);
	if ([d isKindOfClass:[NSNumber class]]) {
		return [(NSNumber *)d unsignedLongLongValue];
	}
	if ([d isKindOfClass:[NSString class]]) {
		uint64_t v = 0ULL;
		if (rw_anisette_parse_u64_strict([(NSString *)d UTF8String], &v)) {
			return v;
		}
	}
	return 0ULL;
}

static NSData *
rw_anisette_loopback_req(NSString *method, NSString *pathSuffix, NSString *contentType,
    NSData *reqBody, long *statusOut)
{
	if (statusOut != NULL) {
		*statusOut = 0;
	}
	if (t_in_anisette_fetch > 0 || method == nil || pathSuffix == nil) {
		return nil;
	}
	if (rw_cb_is_open(&g_ani_cb_mu, &g_ani_cb) && [method isEqualToString:@"GET"]) {
		return nil;
	}
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr == nil || !rw_anisette_is_loopback_url(baseStr.UTF8String)) {
		return nil;
	}
	NSString *trimmed = [baseStr hasSuffix:@"/"] ? [baseStr substringToIndex:baseStr.length - 1] : baseStr;
	NSURL *url = [NSURL URLWithString:[trimmed stringByAppendingString:pathSuffix]];
	if (url == nil) {
		return nil;
	}

	t_in_anisette_fetch++;
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
	req.HTTPMethod = method;
	[req setValue:@"RedwoodAnisette/1.0" forHTTPHeaderField:@"User-Agent"];
	[req setValue:@"application/json" forHTTPHeaderField:@"Accept"];
	if (contentType != nil) {
		[req setValue:contentType forHTTPHeaderField:@"Content-Type"];
	}
	if (reqBody != nil) {
		req.HTTPBody = reqBody;
	}

	long respStatus = 0;
	NSData *respData = rw_sync_http_request(rw_sapd_session(), req, 18, 65536u, &respStatus, NULL);
	t_in_anisette_fetch--;

	if (respStatus == 0 || respStatus == 503) {
		rw_cb_fail(&g_ani_cb_mu, &g_ani_cb, 2000LL, 16000LL);
	} else {
		rw_cb_ok(&g_ani_cb_mu, &g_ani_cb);
	}
	if (statusOut != NULL) {
		*statusOut = respStatus;
	}
	return respData;
}

static uint32_t g_md_unprov_log_cnt = 0;

static NSDictionary *
rw_ams_anisette_headers_for_type(long type, id account)
{
	NSString *baseStr = rw_anisette_configured_url();
	rw_ams_ani_mode_t mode = rw_ams_anisette_decide(baseStr != nil, type);
	if (mode == RW_AMS_ANI_TYPE2_AMD) {
		return rw_fetch_store_amd_headers();
	}
	if (mode == RW_AMS_ANI_TYPE1_MD && baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String)) {
		uint64_t dsid = rw_account_extract_dsid(account);
		if (dsid == 0ULL || dsid == UINT64_MAX || dsid == (UINT64_MAX - 1ULL)) {
			return @{};
		}
		long st = 0;
		NSString *suffix = [NSString stringWithFormat:@"/md?dsid=%llu", (unsigned long long)dsid];
		NSData *resp = rw_anisette_loopback_req(@"GET", suffix, nil, nil, &st);
		id otp = nil, mid = nil;
		if (st == 200 && resp.length > 0) {
			id parsed = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
			if ([parsed isKindOfClass:[NSDictionary class]]) {
				otp = ((NSDictionary *)parsed)[@"X-Apple-MD"];
				mid = ((NSDictionary *)parsed)[@"X-Apple-MD-M"];
			}
		}
		bool hasOtp = [otp isKindOfClass:[NSString class]] && [(NSString *)otp length] > 0;
		bool hasMid = [mid isKindOfClass:[NSString class]] && [(NSString *)mid length] > 0;
		rw_ams_md_http_action_t act = rw_ams_md_http_decide(st, hasMid, hasOtp);
		if (act == RW_AMS_MD_RETURN_HEADERS) {
			/* Stock 23G90 +[AMSAnisette _headersForRequest:account:type:] (0x1938bb24c..0x1938bb2e0, type == 1)
			 * emits ONLY X-Apple-MD and X-Apple-MD-M (24B Store V4 OTP envelope for account.ams_DSID). */
			return @{
				@"X-Apple-MD": otp,
				@"X-Apple-MD-M": mid,
			};
		}
		if (act == RW_AMS_MD_RETURN_EMPTY) {
			if (__atomic_fetch_add(&g_md_unprov_log_cnt, 1, __ATOMIC_RELAXED) < 6) {
				rw_log("redwood_store[%s]: AMSAnisette type=1 dsid=%llu unprovisioned (404) -> empty dict (await SP)\n",
				    g_proc, (unsigned long long)dsid);
			}
			return @{};
		}
	}
	return nil;
}

static id (*orig_ams_anisette_ihdrs)(id, SEL, id, id, long);
static id
hook_ams_anisette_ihdrs(id self, SEL _cmd, id req, id account, long type)
{
	NSDictionary *hdrs = rw_ams_anisette_headers_for_type(type, account);
	if (hdrs != nil) {
		return hdrs;
	}
	return orig_ams_anisette_ihdrs != NULL ? orig_ams_anisette_ihdrs(self, _cmd, req, account, type) : nil;
}

static id (*orig_ams_ani_handle_action)(id, SEL, id, id, id, long, id);
static uint32_t g_ams_act_log_cnt = 0;
static id
hook_ams_ani_handle_action(id self, SEL _cmd, id actionName, id actionData, id account, long type, id bag)
{
	if (__atomic_fetch_add(&g_ams_act_log_cnt, 1, __ATOMIC_RELAXED) < 12) {
		const char *an = [actionName isKindOfClass:[NSString class]] ? [(NSString *)actionName UTF8String] : "(nil)";
		unsigned long dlen = [actionData isKindOfClass:[NSData class]] ? (unsigned long)[(NSData *)actionData length] : 0UL;
		uint64_t dsid = rw_account_extract_dsid(account);
		rw_log("redwood_store[%s]: AMSAnisette _handleActionName=%s type=%ld data=%lu B dsid=%llu\n",
		    g_proc, an ? an : "(nil)", type, dlen, (unsigned long long)dsid);
	}
	return orig_ams_ani_handle_action != NULL
	    ? orig_ams_ani_handle_action(self, _cmd, actionName, actionData, account, type, bag) : nil;
}

static pthread_mutex_t g_reprov_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_last_reprov[4] = { 0, 0, 0, 0 };

static bool
rw_trigger_local_erase(long type, id account, bool *rate_limited_out)
{
	if (rate_limited_out != NULL) {
		*rate_limited_out = false;
	}
	if (t_in_anisette_fetch > 0 || (type != 1 && type != 2)) {
		return false;
	}
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr == nil || !rw_anisette_is_loopback_url(baseStr.UTF8String)) {
		return false;
	}
	uint64_t dsid = (type == 1) ? rw_account_extract_dsid(account) : 0ULL;
	if (type == 1 && (dsid == 0ULL || dsid == UINT64_MAX || dsid == (UINT64_MAX - 1ULL))) {
		return false;
	}
	int64_t now = (int64_t)time(NULL);
	pthread_mutex_lock(&g_reprov_mu);
	if (!rw_ams_rp_rate_allow(g_last_reprov[type], now, 15LL)) {
		pthread_mutex_unlock(&g_reprov_mu);
		if (rate_limited_out != NULL) {
			*rate_limited_out = true;
		}
		return false;
	}
	g_last_reprov[type] = now;
	pthread_mutex_unlock(&g_reprov_mu);

	NSString *suffix = (type == 2)
	    ? @"/store/erase"
	    : [NSString stringWithFormat:@"/md/erase?dsid=%llu", (unsigned long long)dsid];
	long st = 0;
	(void)rw_anisette_loopback_req(@"POST", suffix, nil, nil, &st);
	if (st == 200) {
		rw_log("redwood_store[%s]: AMSAnisette local erase OK (type=%ld dsid=%llu)\n",
		    g_proc, type, (unsigned long long)dsid);
		return true;
	}
	return false;
}

static id (*orig_ams_ani_erase)(id, SEL, long, id);
static id
hook_ams_ani_erase(id self, SEL _cmd, long type, id account)
{
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String) && (type == 1 || type == 2)) {
		bool limited = false;
		if (rw_trigger_local_erase(type, account, &limited)) {
			Class actCls = objc_getClass("AMSURLAction");
			if (actCls != Nil) {
				id retry = ((id (*)(id, SEL))objc_msgSend)((id)actCls, sel_registerName("retryAction"));
				if (retry != nil) {
					return retry;
				}
			}
		}
		if (limited) {
			rw_log("redwood_store[%s]: AMSAnisette RP rate-limited (type=%ld) -> stop retry loop\n", g_proc, type);
			return nil;
		}
	}
	return orig_ams_ani_erase != NULL ? orig_ams_ani_erase(self, _cmd, type, account) : nil;
}

static id (*orig_ams_ani_sync)(id, SEL, id, long, id, id);
static id
hook_ams_ani_sync(id self, SEL _cmd, id actionData, long type, id account, id bag)
{
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String) && (type == 1 || type == 2)) {
		bool limited = false;
		if (rw_trigger_local_erase(type, account, &limited)) {
			Class actCls = objc_getClass("AMSURLAction");
			if (actCls != Nil) {
				id retry = ((id (*)(id, SEL))objc_msgSend)((id)actCls, sel_registerName("retryAction"));
				if (retry != nil) {
					return retry;
				}
			}
		}
		if (limited) {
			rw_log("redwood_store[%s]: AMSAnisette SM rate-limited (type=%ld) -> stop retry loop\n", g_proc, type);
			return nil;
		}
	}
	return orig_ams_ani_sync != NULL ? orig_ams_ani_sync(self, _cmd, actionData, type, account, bag) : nil;
}

/*
 * AMSAnisetteProvisionTask CoreADI leaves (23G90 0x1938bc920 & 0x1938bc484):
 * Stock AMSAnisetteProvisionTask performs POST md-finish-provisioning / amd-finish-provisioning
 * with real account tokens, cookies, guid, kbsync and dsId; we bridge ONLY the two CoreADI leaves
 * to redwood_anisetted (/md/start + /md/finish for type=1, /store/start + /store/finish for type=2).
 */
static NSData *(*orig_ams_prov_start)(id, SEL, uint32_t *, NSError *__autoreleasing *);
static NSData *
hook_ams_prov_start(id self, SEL _cmd, uint32_t *outSessionID, NSError *__autoreleasing *error)
{
	NSString *baseStr = rw_anisette_configured_url();
	bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
	long type = [self respondsToSelector:sel_registerName("type")]
	    ? ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("type")) : 0L;
	id account = [self respondsToSelector:sel_registerName("account")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("account")) : nil;
	id dataObj = [self respondsToSelector:sel_registerName("data")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("data")) : nil;
	NSData *spim = [dataObj isKindOfClass:[NSData class]] ? (NSData *)dataObj : nil;
	uint64_t dsid = (type == 1L) ? rw_account_extract_dsid(account) : 0ULL;

	if (!rw_ams_prov_task_should_relay(loopback, type, dsid, spim != nil ? (size_t)spim.length : 0u)) {
		return orig_ams_prov_start != NULL ? orig_ams_prov_start(self, _cmd, outSessionID, error) : nil;
	}

	NSString *suffix = (type == 2L)
	    ? @"/store/start"
	    : [NSString stringWithFormat:@"/md/start?dsid=%llu", (unsigned long long)dsid];
	long st = 0;
	NSData *resp = rw_anisette_loopback_req(@"POST", suffix, @"application/octet-stream", spim, &st);
	if (st == 200 && resp.length > 0) {
		id parsed = [NSJSONSerialization JSONObjectWithData:resp options:0 error:nil];
		if ([parsed isKindOfClass:[NSDictionary class]]) {
			id sidObj = ((NSDictionary *)parsed)[@"session_id"];
			id cpimB64 = ((NSDictionary *)parsed)[@"cpim"];
			uint32_t sid = [sidObj isKindOfClass:[NSNumber class]] ? [(NSNumber *)sidObj unsignedIntValue] : 0u;
			NSData *cpim = [cpimB64 isKindOfClass:[NSString class]]
			    ? [[NSData alloc] initWithBase64EncodedString:(NSString *)cpimB64 options:NSDataBase64DecodingIgnoreUnknownCharacters] : nil;
			if (sid > 0u && cpim.length > 0) {
				if (outSessionID != NULL) *outSessionID = sid;
				if (error != NULL) *error = nil;
				rw_log("redwood_store[%s]: AMSAnisetteProvisionTask start OK (type=%ld dsid=%llu sid=%u spim=%lu -> cpim=%lu B)\n",
				    g_proc, type, (unsigned long long)dsid, sid, (unsigned long)spim.length, (unsigned long)cpim.length);
				return cpim;
			}
		}
	}
	NSString *detail = resp.length > 0 ? [[NSString alloc] initWithData:resp encoding:NSUTF8StringEncoding] : @"";
	rw_log("redwood_store[%s]: AMSAnisetteProvisionTask start FAIL (type=%ld dsid=%llu http=%ld %.120s)\n",
	    g_proc, type, (unsigned long long)dsid, st, detail.UTF8String ? detail.UTF8String : "");
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"AMSErrorDomain"
		                             code:307
		                         userInfo:@{ NSLocalizedDescriptionKey: @"redwood_anisetted start provisioning failed" }];
	}
	return nil;
}

static BOOL (*orig_ams_prov_finish)(id, SEL, id, uint32_t, NSError *__autoreleasing *);
static BOOL
hook_ams_prov_finish(id self, SEL _cmd, id result, uint32_t sessionID, NSError *__autoreleasing *error)
{
	NSString *baseStr = rw_anisette_configured_url();
	bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
	long type = [self respondsToSelector:sel_registerName("type")]
	    ? ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("type")) : 0L;
	id account = [self respondsToSelector:sel_registerName("account")]
	    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("account")) : nil;
	uint64_t dsid = (type == 1L) ? rw_account_extract_dsid(account) : 0ULL;

	if (!rw_ams_prov_task_should_relay(loopback, type, dsid, sessionID > 0u ? 1u : 0u)) {
		return orig_ams_prov_finish != NULL ? orig_ams_prov_finish(self, _cmd, result, sessionID, error) : NO;
	}

	id obj = (result != nil && [result respondsToSelector:sel_registerName("object")])
	    ? ((id (*)(id, SEL))objc_msgSend)(result, sel_registerName("object")) : nil;
	NSDictionary *dict = [obj isKindOfClass:[NSDictionary class]] ? (NSDictionary *)obj : nil;
	id si = dict[@"settingInfo"];
	id tk = dict[@"transportKey"];
	id kb = dict[@"keybag"];

	/* Exact match to 23G90 0x1938bc5f8..0x1938bc638: import optional keybag into AMSKeybag */
	NSData *kbData = nil;
	if ([kb isKindOfClass:[NSData class]] && [(NSData *)kb length] > 0) {
		kbData = (NSData *)kb;
	} else if ([kb isKindOfClass:[NSString class]] && [(NSString *)kb length] > 0) {
		kbData = [[NSData alloc] initWithBase64EncodedString:(NSString *)kb options:NSDataBase64DecodingIgnoreUnknownCharacters];
	}
	if (kbData.length > 0) {
		Class kbCls = objc_getClass("AMSKeybag");
		if (kbCls != Nil) {
			id kbInst = ((id (*)(id, SEL))objc_msgSend)((id)kbCls, sel_registerName("sharedInstance"));
			if (kbInst != nil && [kbInst respondsToSelector:sel_registerName("importKeybagWithData:error:")]) {
				NSError *kbErr = nil;
				BOOL kbOk = ((BOOL (*)(id, SEL, id, NSError *__autoreleasing *))objc_msgSend)(
				    kbInst, sel_registerName("importKeybagWithData:error:"), kbData, &kbErr);
				if (!kbOk) {
					rw_log("redwood_store[%s]: AMSAnisetteProvisionTask importKeybag failed\n", g_proc);
					if (error != NULL) *error = kbErr;
					return NO;
				}
			}
		}
	}

	NSString *siStr = [si isKindOfClass:[NSString class]] ? (NSString *)si
	    : ([si isKindOfClass:[NSData class]] ? [(NSData *)si base64EncodedStringWithOptions:0] : nil);
	NSString *tkStr = [tk isKindOfClass:[NSString class]] ? (NSString *)tk
	    : ([tk isKindOfClass:[NSData class]] ? [(NSData *)tk base64EncodedStringWithOptions:0] : nil);
	if (siStr.length == 0 || tkStr.length == 0) {
		rw_log("redwood_store[%s]: AMSAnisetteProvisionTask finish missing settingInfo/transportKey (type=%ld dsid=%llu)\n",
		    g_proc, type, (unsigned long long)dsid);
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:307
			                         userInfo:@{ NSLocalizedDescriptionKey: @"finish provisioning response missing settingInfo/transportKey" }];
		}
		return NO;
	}

	NSDictionary *payload = @{ @"settingInfo": siStr, @"transportKey": tkStr };
	NSData *jsonBody = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
	NSString *suffix = (type == 2L)
	    ? [NSString stringWithFormat:@"/store/finish?session_id=%u", sessionID]
	    : [NSString stringWithFormat:@"/md/finish?dsid=%llu&session_id=%u", (unsigned long long)dsid, sessionID];
	long st = 0;
	NSData *resp = rw_anisette_loopback_req(@"POST", suffix, @"application/json", jsonBody, &st);
	if (st == 200) {
		if (error != NULL) *error = nil;
		rw_log("redwood_store[%s]: AMSAnisetteProvisionTask finish OK (type=%ld dsid=%llu sid=%u)\n",
		    g_proc, type, (unsigned long long)dsid, sessionID);
		return YES;
	}
	NSString *detail = resp.length > 0 ? [[NSString alloc] initWithData:resp encoding:NSUTF8StringEncoding] : @"";
	rw_log("redwood_store[%s]: AMSAnisetteProvisionTask finish FAIL (type=%ld dsid=%llu sid=%u http=%ld %.140s)\n",
	    g_proc, type, (unsigned long long)dsid, sessionID, st, detail.UTF8String ? detail.UTF8String : "");
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"AMSErrorDomain"
		                             code:307
		                         userInfo:@{ NSLocalizedDescriptionKey: @"redwood_anisetted finish provisioning failed" }];
	}
	return NO;
}

/* ============================================================================
 * PART 4B: Opt-in AMSKeybag (kbsync / importKeybag) loopback fallback
 * Only activates when local loopback redwood_anisetted is enabled AND native
 * FairPlay keybag fails (AMSErrorDomain/505 on non-FairPlay silicon).
 * ============================================================================ */

static _Thread_local int t_in_kb_sync = 0;
static _Thread_local int t_in_kb_import = 0;

static NSData *
rw_fetch_local_kbsync_for_hw(uint64_t dsid, NSString *explicitHw, bool force_store_guid,
    char *guid_out, size_t guid_cap)
{
	if (guid_out != NULL && guid_cap > 0u) {
		guid_out[0] = '\0';
	}
	if (dsid == 0ULL || t_in_anisette_fetch > 0 || rw_cb_is_open(&g_ani_cb_mu, &g_ani_cb)) {
		return nil;
	}
	NSString *baseStr = rw_anisette_configured_url();
	if (baseStr == nil || !rw_anisette_is_loopback_url(baseStr.UTF8String)) {
		return nil;
	}
	NSString *trimmed = [baseStr hasSuffix:@"/"] ? [baseStr substringToIndex:baseStr.length - 1] : baseStr;
	char hw_buf[41] = "";
	if (!force_store_guid && [explicitHw isKindOfClass:[NSString class]] && explicitHw.length > 0) {
		(void)rw_kbsync_select_hw_mode(explicitHw.UTF8String, false, hw_buf, sizeof(hw_buf));
	}
	if (!force_store_guid && hw_buf[0] == '\0') {
		Class devCls = objc_getClass("AMSDevice");
		SEL guidSel = sel_registerName("deviceGUID");
		if (devCls != Nil && [(id)devCls respondsToSelector:guidSel]) {
			id guidObj = ((id (*)(id, SEL))objc_msgSend)((id)devCls, guidSel);
			if ([guidObj isKindOfClass:[NSString class]]) {
				(void)rw_kbsync_select_hw_mode([(NSString *)guidObj UTF8String],
				    false, hw_buf, sizeof(hw_buf));
			}
		}
	}
	NSString *full = (hw_buf[0] != '\0')
	    ? [NSString stringWithFormat:@"%@/kbsync?dsid=%llu&hw=%s", trimmed, (unsigned long long)dsid, hw_buf]
	    : [NSString stringWithFormat:@"%@/kbsync?dsid=%llu", trimmed, (unsigned long long)dsid];
	NSURL *url = [NSURL URLWithString:full];
	if (url == nil) {
		return nil;
	}

	t_in_anisette_fetch++;
	NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
	req.HTTPMethod = @"GET";
	[req setValue:@"RedwoodAnisette/1.0" forHTTPHeaderField:@"User-Agent"];
	[req setValue:@"application/json" forHTTPHeaderField:@"Accept"];

	long status = 0;
	NSData *respData = rw_sync_http_request(rw_sapd_session(), req, 4, 16384u, &status, NULL);
	t_in_anisette_fetch--;

	if (status == 0 || status == 503) {
		rw_cb_fail(&g_ani_cb_mu, &g_ani_cb, 2000LL, 16000LL);
		return nil;
	}
	rw_cb_ok(&g_ani_cb_mu, &g_ani_cb);
	if (status != 200 || respData == nil) {
		return nil;
	}
	id parsed = [NSJSONSerialization JSONObjectWithData:respData options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		return nil;
	}
	NSDictionary *dict = (NSDictionary *)parsed;
	id b64 = dict[@"kbsync"];
	if (![b64 isKindOfClass:[NSString class]] || [(NSString *)b64 length] < 64) {
		return nil;
	}
	NSData *pkt = [[NSData alloc] initWithBase64EncodedString:(NSString *)b64 options:0];
	if (pkt.length < 64) {
		return nil;
	}
	if (guid_out != NULL && guid_cap > 0u) {
		id g = dict[@"guid"];
		if ([g isKindOfClass:[NSString class]] && [(NSString *)g UTF8String] != NULL) {
			strlcpy(guid_out, [(NSString *)g UTF8String], guid_cap);
		}
	}
	return pkt;
}

static NSData *
rw_fetch_local_kbsync_ex(uint64_t dsid, bool force_store_guid, char *guid_out, size_t guid_cap)
{
	return rw_fetch_local_kbsync_for_hw(dsid, nil, force_store_guid, guid_out, guid_cap);
}

static NSData *
rw_fetch_local_kbsync(uint64_t dsid)
{
	return rw_fetch_local_kbsync_ex(dsid, false, NULL, 0u);
}

static uint64_t
rw_extract_dsid(id accountID)
{
	if ([accountID isKindOfClass:[NSNumber class]]) {
		return [(NSNumber *)accountID unsignedLongLongValue];
	}
	if ([accountID isKindOfClass:[NSString class]]) {
		uint64_t v = 0ULL;
		if (rw_anisette_parse_u64_strict([(NSString *)accountID UTF8String], &v)) {
			return v;
		}
	}
	return 0ULL;
}

typedef id (*rw_kb_sync_fn_t)(id, SEL, id, unsigned int, NSError *__autoreleasing *);
static rw_kb_sync_fn_t orig_kb_sync_acct = NULL;
static rw_kb_sync_fn_t orig_kb_sync_legacy = NULL;
static rw_kb_sync_fn_t orig_kb_sync_swift = NULL;

static id
rw_kb_sync_common(rw_kb_sync_fn_t orig_fn, id self, SEL _cmd, id accountID,
    unsigned int txType, NSError *__autoreleasing *error)
{
	if (orig_fn == NULL) {
		return nil;
	}
	if (t_in_kb_sync > 0) {
		return orig_fn(self, _cmd, accountID, txType, error);
	}
	NSError *origErr = nil;
	uint64_t dsid = rw_extract_dsid(accountID);
	NSString *baseStr = rw_anisette_configured_url();
	bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
	bool can_probe = rw_fp_can_probe_native();
	if (!rw_store_kb_should_call_orig(can_probe)) {
		if (loopback && dsid != 0ULL) {
			NSData *pkt = rw_fetch_local_kbsync(dsid);
			if (pkt.length > 0) {
				rw_log("redwood_store[%s]: AMSKeybag kbsync fallback OK (dsid=%llu tx=%u -> %lu B)\n",
				    g_proc, (unsigned long long)dsid, txType, (unsigned long)pkt.length);
				if (error != NULL) *error = nil;
				return pkt;
			}
		}
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay keybag unavailable" }];
		}
		return nil;
	}
	t_in_kb_sync++;
	id res = orig_fn(self, _cmd, accountID, txType, &origErr);
	t_in_kb_sync--;
	if (res != nil && [res isKindOfClass:[NSData class]] && [(NSData *)res length] > 0) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
		if (error != NULL) *error = origErr;
		return res;
	}
	rw_fp_cb_record_fail();
	if (dsid != 0ULL) {
		NSData *pkt = rw_fetch_local_kbsync(dsid);
		if (pkt.length > 0) {
			rw_log("redwood_store[%s]: AMSKeybag kbsync fallback OK (dsid=%llu tx=%u -> %lu B)\n",
			    g_proc, (unsigned long long)dsid, txType, (unsigned long)pkt.length);
			if (error != NULL) *error = nil;
			return pkt;
		}
	}
	if (error != NULL) *error = origErr;
	return res;
}

static id hook_kb_sync_acct(id self, SEL _cmd, id accountID, unsigned int txType, NSError *__autoreleasing *error) {
	return rw_kb_sync_common(orig_kb_sync_acct, self, _cmd, accountID, txType, error);
}
static id hook_kb_sync_legacy(id self, SEL _cmd, id accountID, unsigned int txType, NSError *__autoreleasing *error) {
	return rw_kb_sync_common(orig_kb_sync_legacy, self, _cmd, accountID, txType, error);
}
static id hook_kb_sync_swift(id self, SEL _cmd, id accountID, unsigned int txType, NSError *__autoreleasing *error) {
	return rw_kb_sync_common(orig_kb_sync_swift, self, _cmd, accountID, txType, error);
}

typedef BOOL (*rw_kb_import_fn_t)(id, SEL, id, NSError *__autoreleasing *);
static rw_kb_import_fn_t orig_kb_import = NULL;
static rw_kb_import_fn_t orig_kb_import_legacy = NULL;

static BOOL
rw_kb_import_common(rw_kb_import_fn_t orig_fn, id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
	if (orig_fn == NULL) {
		return NO;
	}
	if (t_in_kb_import > 0) {
		return orig_fn(self, _cmd, data, error);
	}
	NSString *baseStr = rw_anisette_configured_url();
	bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
	bool can_probe = rw_fp_can_probe_native();
	if (!rw_store_kb_should_call_orig(can_probe)) {
		if (loopback &&
		    [data isKindOfClass:[NSData class]] && [(NSData *)data length] > 0) {
			if (error != NULL) *error = nil;
			return YES;
		}
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"AMSErrorDomain"
			                             code:505
			                         userInfo:@{ NSLocalizedDescriptionKey: @"FairPlay keybag unavailable" }];
		}
		return NO;
	}
	NSError *origErr = nil;
	t_in_kb_import++;
	BOOL ok = orig_fn(self, _cmd, data, &origErr);
	t_in_kb_import--;
	if (ok) {
		rw_cb_ok(&g_fp_cb_mu, &g_fp_native_cb);
		if (error != NULL) *error = origErr;
		return YES;
	}
	rw_fp_cb_record_fail();
	if (loopback &&
	    [data isKindOfClass:[NSData class]] && [(NSData *)data length] > 0) {
		static int logged = 0;
		if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 4) {
			rw_log("redwood_store[%s]: AMSKeybag importKeybag accepted (%lu B)\n",
			    g_proc, (unsigned long)[(NSData *)data length]);
		}
		if (error != NULL) *error = nil;
		return YES;
	}
	if (error != NULL) *error = origErr;
	return NO;
}

static BOOL hook_kb_import(id self, SEL _cmd, id data, NSError *__autoreleasing *error) {
	return rw_kb_import_common(orig_kb_import, self, _cmd, data, error);
}
static BOOL hook_kb_import_legacy(id self, SEL _cmd, id data, NSError *__autoreleasing *error) {
	return rw_kb_import_common(orig_kb_import_legacy, self, _cmd, data, error);
}

static void rw_gsa_apply_paired_headers_to_request(NSMutableURLRequest *mreq, BOOL isAkd);

/* NSMutableURLRequest (AuthKit) -ak_addAnisetteHeaders: injects paired MD/MD-M/RINFO/LU/SRL/Client-Info */
static void (*orig_ak_add_anisette_hdrs)(id, SEL);
static void
hook_ak_add_anisette_hdrs(id self, SEL _cmd)
{
	if (rw_anisette_configured_url() != nil && [self isKindOfClass:[NSMutableURLRequest class]]) {
		NSDictionary *hdrs = rw_fetch_anisette_headers();
		if (hdrs != nil) {
			NSMutableURLRequest *mreq = (NSMutableURLRequest *)self;
			for (NSString *k in hdrs) {
				id v = hdrs[k];
				if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
					[mreq setValue:(NSString *)v forHTTPHeaderField:k];
				}
			}
			rw_gsa_apply_paired_headers_to_request(mreq, g_is_akd);
			return;
		}
	}
	if (orig_ak_add_anisette_hdrs != NULL) {
		orig_ak_add_anisette_hdrs(self, _cmd);
	}
}

/*
 * akd: -[AKAppleIDPushHelperService _publicAPSToken] fast-nil guard.
 * 23G90 akd (0x100195ea4 / sub_1001964d8) calls dispatch_sync(_pushServiceQueue, ...) and
 * waits up to AKTimeout (30s) on _apsTokenSemaphore whenever _apsConnection != nil and
 * [_apsConnection publicToken] == nil. Probe [_apsConnection publicToken] on _pushServiceQueue:
 * if non-nil, pass through 100% to orig (zero regression if APNs works); if nil, return nil
 * immediately (identical return value to post-30s timeout without touching AKTimeout).
 */
/* BEGIN NEZHA_SRP_REQUEST_METADATA
 * Record the shape of the existing SRP request and the two error-status
 * sources. Header contents and authentication credentials are not emitted.
 */
static int
rw_srp_field_kind(id value)
{
	if (value == nil) return 0;
	if ([value isKindOfClass:[NSString class]]) return 1;
	if ([value isKindOfClass:[NSNumber class]]) return 2;
	if ([value isKindOfClass:[NSData class]]) return 3;
	return 4;
}

static int
rw_srp_dictionary_kind(id value)
{
	return value == nil ? 0 : ([value isKindOfClass:[NSDictionary class]] ? 1 : 2);
}

static id
rw_srp_header_value(NSDictionary *headers, NSString *key)
{
	id exact = headers[key];
	if (exact != nil) return exact;
	for (id candidate in headers) {
		if ([candidate isKindOfClass:[NSString class]] &&
		    [(NSString *)candidate caseInsensitiveCompare:key] == NSOrderedSame) {
			return headers[candidate];
		}
	}
	return nil;
}

static NSArray *
rw_srp_field_shape(id value)
{
	NSUInteger length = 0;
	if ([value isKindOfClass:[NSString class]]) length = [(NSString *)value length];
	else if ([value isKindOfClass:[NSData class]]) length = [(NSData *)value length];
	return @[@(rw_srp_field_kind(value)), @(length)];
}

static long long
rw_srp_integer_value(id value)
{
	return [value respondsToSelector:@selector(longLongValue)] ? [value longLongValue] : 0;
}

static NSDictionary *
rw_srp_request_metadata(id parameters)
{
	id cpdValue = [parameters isKindOfClass:[NSDictionary class]] ? parameters[@"cpd"] : nil;
	id headerValue = [parameters isKindOfClass:[NSDictionary class]] ? parameters[@"kAppleIDAuthSupportAdditionalHeaders"] : nil;
	NSDictionary *cpd = [cpdValue isKindOfClass:[NSDictionary class]] ? cpdValue : nil;
	NSDictionary *headers = [headerValue isKindOfClass:[NSDictionary class]] ? headerValue : nil;
	NSMutableDictionary *c = [NSMutableDictionary dictionary];
	NSMutableDictionary *h = [NSMutableDictionary dictionary];
	NSMutableDictionary *equal = [NSMutableDictionary dictionary];
	NSArray *keys = @[@"X-Apple-I-MD-M", @"X-Apple-I-MD", @"X-Apple-I-MD-LU",
	    @"X-Apple-I-MD-RINFO", @"X-Mme-Device-Id", @"X-MMe-Client-Info", @"X-Apple-I-Client-Time"];
	NSArray *tags = @[@"mid", @"otp", @"lu", @"rinfo", @"device", @"info", @"time"];
	for (NSUInteger i = 0; i < keys.count; i++) {
		id cv = rw_srp_header_value(cpd, keys[i]);
		id hv = rw_srp_header_value(headers, keys[i]);
		c[tags[i]] = rw_srp_field_shape(cv);
		h[tags[i]] = rw_srp_field_shape(hv);
		equal[tags[i]] = @(cv != nil && hv != nil && [cv isEqual:hv]);
	}
	return @{@"params_kind": @(rw_srp_dictionary_kind(parameters)),
	    @"cpd_kind": @(rw_srp_dictionary_kind(cpdValue)), @"headers_kind": @(rw_srp_dictionary_kind(headerValue)),
	    @"cpd_count": @(cpd.count), @"headers_count": @(headers.count),
	    @"cpd": c, @"headers": h, @"eq": equal,
	    @"cpd_routing": @(rw_srp_integer_value(rw_srp_header_value(cpd, @"X-Apple-I-MD-RINFO"))),
	    @"header_routing": @(rw_srp_integer_value(rw_srp_header_value(headers, @"X-Apple-I-MD-RINFO")))};
}

static NSDictionary *
rw_srp_error_metadata(id response, id error)
{
	BOOL isError = [error isKindOfClass:[NSError class]];
	id status = isError ? [(NSError *)error userInfo][@"Status"] : nil;
	id code = [status isKindOfClass:[NSDictionary class]] ? status[@"ec"] : nil;
	id httpStatus = [status isKindOfClass:[NSDictionary class]] ? status[@"hsc"] : nil;
	SEL secondarySelector = sel_registerName("isSecondaryActionRequired");
	BOOL hasSecondary = [response respondsToSelector:secondarySelector];
	BOOL needsSecondary = hasSecondary ? ((BOOL (*)(id, SEL))objc_msgSend)(response, secondarySelector) : NO;
	SEL selector = sel_registerName("errorCode");
	BOOL hasStored = [response respondsToSelector:selector];
	NSInteger stored = hasStored ? ((NSInteger (*)(id, SEL))objc_msgSend)(response, selector) : 0;
	return @{@"error_is_nserror": @(isError), @"local_code": @(isError ? [(NSError *)error code] : 0),
	    @"local_domain_aias": @(isError && [[(NSError *)error domain] isEqualToString:@"com.apple.AppleIDAuthSupport"]),
	    @"last_status_kind": @(rw_srp_dictionary_kind(status)), @"last_ec_kind": @(rw_srp_field_kind(code)),
	    @"last_ec": @(rw_srp_integer_value(code)), @"stored_ec_available": @(hasStored), @"stored_ec": @(stored),
	    @"last_hsc_kind": @(rw_srp_field_kind(httpStatus)), @"last_hsc": @(rw_srp_integer_value(httpStatus)),
	    @"secondary_available": @(hasSecondary), @"secondary_required": @(needsSecondary)};
}

static void
rw_srp_log_metadata(const char *kind, NSDictionary *metadata)
{
	NSData *json = [NSJSONSerialization dataWithJSONObject:metadata options:0 error:nil];
	NSString *text = json != nil ? [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding] : nil;
	if (text != nil) rw_log("nezha_store27[akd]: SRP %s metadata %s\n", kind, text.UTF8String);
}

static void (*orig_ak_srp_failed_response)(id, SEL, id, id, id, id);
static uint32_t g_ak_srp_error_metadata_log_count;
static void
hook_ak_srp_failed_response(id self, SEL _cmd, id response, id error, id context, id completion)
{
	if (__atomic_fetch_add(&g_ak_srp_error_metadata_log_count, 1, __ATOMIC_RELAXED) < 8) {
		rw_srp_log_metadata("response", rw_srp_error_metadata(response, error));
	}
	if (orig_ak_srp_failed_response != NULL) {
		orig_ak_srp_failed_response(self, _cmd, response, error, context, completion);
	}
}
/* END NEZHA_SRP_REQUEST_METADATA */

/* BEGIN NEZHA_SRP_LOCAL_ADI_IDENTITY
 * Compare the native SRP device field with the UUID of the local GSA profile.
 * Capture only a validated loopback reply and match its four Anisette fields
 * to BOTH native parameter dictionaries before changing their copies.
 * No AKDevice, MobileGestalt, provisioning state, account or APNs mutation.
 */
static pthread_mutex_t g_srp_local_identity_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableArray *g_srp_local_identity_samples;
static NSString *g_srp_local_identity_uuid;
static BOOL g_srp_local_identity_changed;
static uint32_t g_srp_local_identity_log_count;

static NSArray *
rw_srp_local_identity_pair_keys(void)
{
    return @[@"X-Apple-I-MD-M", @"X-Apple-I-MD", @"X-Apple-I-MD-LU", @"X-Apple-I-MD-RINFO"];
}

static BOOL
rw_srp_local_identity_valid_uuid(id value)
{
    if (![value isKindOfClass:[NSString class]] || [(NSString *)value length] != 36) return NO;
    NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:value];
    return uuid != nil && [uuid.UUIDString caseInsensitiveCompare:value] == NSOrderedSame;
}

static void
rw_srp_note_local_anisette_identity(id reply)
{
    if (![reply isKindOfClass:[NSDictionary class]]) return;
    id device = rw_srp_header_value(reply, @"X-Mme-Device-Id");
    if (!rw_srp_local_identity_valid_uuid(device)) return;
    NSMutableDictionary *sample = [NSMutableDictionary dictionaryWithCapacity:5];
    for (NSString *key in rw_srp_local_identity_pair_keys()) {
        id value = rw_srp_header_value(reply, key);
        if (![value isKindOfClass:[NSString class]] || [(NSString *)value length] == 0) return;
        sample[key] = [value copy];
    }
    sample[@"X-Mme-Device-Id"] = [device copy];
    BOOL stable;
    NSUInteger count;
    pthread_mutex_lock(&g_srp_local_identity_mu);
    if (g_srp_local_identity_uuid == nil) g_srp_local_identity_uuid = [device copy];
    else if (![g_srp_local_identity_uuid isEqual:device]) g_srp_local_identity_changed = YES;
    stable = !g_srp_local_identity_changed;
    if (stable) {
        if (g_srp_local_identity_samples == nil) g_srp_local_identity_samples = [NSMutableArray arrayWithCapacity:8];
        if (![g_srp_local_identity_samples.lastObject isEqual:sample]) {
            [g_srp_local_identity_samples addObject:[sample copy]];
            if (g_srp_local_identity_samples.count > 8) [g_srp_local_identity_samples removeObjectAtIndex:0];
        }
    } else g_srp_local_identity_samples = nil;
    count = g_srp_local_identity_samples.count;
    pthread_mutex_unlock(&g_srp_local_identity_mu);
    if (__atomic_fetch_add(&g_srp_local_identity_log_count, 1, __ATOMIC_RELAXED) < 8) {
        rw_log("nezha_store27[akd]: local ADI identity paired=1 stable=%d device_len=%lu cached=%lu\n",
            stable ? 1 : 0, (unsigned long)[device length], (unsigned long)count);
    }
}

static void
rw_srp_replace_existing_device(NSMutableDictionary *dictionary, NSString *device)
{
    for (id key in dictionary.allKeys) {
        if ([key isKindOfClass:[NSString class]] &&
            [(NSString *)key caseInsensitiveCompare:@"X-Mme-Device-Id"] == NSOrderedSame) {
            dictionary[key] = device;
        }
    }
}

static id
rw_srp_parameters_with_local_adi_identity(id parameters)
{
    if (![parameters isKindOfClass:[NSDictionary class]]) return parameters;
    id cpd = parameters[@"cpd"];
    id headers = parameters[@"kAppleIDAuthSupportAdditionalHeaders"];
    if (![cpd isKindOfClass:[NSDictionary class]] || ![headers isKindOfClass:[NSDictionary class]]) return parameters;
    id cpdDevice = rw_srp_header_value(cpd, @"X-Mme-Device-Id");
    id headerDevice = rw_srp_header_value(headers, @"X-Mme-Device-Id");
    if (![cpdDevice isKindOfClass:[NSString class]] || [(NSString *)cpdDevice length] == 0 ||
        ![headerDevice isKindOfClass:[NSString class]] || [(NSString *)headerDevice length] == 0) return parameters;
    NSString *device = nil;
    pthread_mutex_lock(&g_srp_local_identity_mu);
    if (!g_srp_local_identity_changed) {
        for (NSDictionary *sample in [g_srp_local_identity_samples reverseObjectEnumerator]) {
            BOOL matched = YES;
            for (NSString *key in rw_srp_local_identity_pair_keys()) {
                id expected = sample[key];
                if (![expected isEqual:rw_srp_header_value(cpd, key)] ||
                    ![expected isEqual:rw_srp_header_value(headers, key)]) {
                    matched = NO;
                    break;
                }
            }
            if (matched) {
                device = sample[@"X-Mme-Device-Id"];
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_srp_local_identity_mu);
    if (device == nil || ([cpdDevice isEqual:device] && [headerDevice isEqual:device])) return parameters;
    NSMutableDictionary *copy = [parameters mutableCopy];
    NSMutableDictionary *clientCopy = [cpd mutableCopy];
    NSMutableDictionary *headerCopy = [headers mutableCopy];
    rw_srp_replace_existing_device(clientCopy, device);
    rw_srp_replace_existing_device(headerCopy, device);
    copy[@"cpd"] = clientCopy;
    copy[@"kAppleIDAuthSupportAdditionalHeaders"] = headerCopy;
    return copy;
}
/* END NEZHA_SRP_LOCAL_ADI_IDENTITY */

/* BEGIN NEZHA_SRP_PARAMETERS_APNS_COMPAT
 * The native 24A446 helper is void + completion(params, error), not a promise.
 * A standalone APNs identity can be used by apsd independently of the IDMS
 * device identity. This candidate omits only its optional SRP cpd.ptkn field
 * for the device comparison, preserving the native header and error paths.
 */
static id
rw_srp_parameters_without_push_token(id parameters)
{
	if (![parameters isKindOfClass:[NSDictionary class]]) {
		return parameters;
	}
	id clientData = [(NSDictionary *)parameters objectForKey:@"cpd"];
	if (![clientData isKindOfClass:[NSDictionary class]] ||
	    [(NSDictionary *)clientData objectForKey:@"ptkn"] == nil) {
		return parameters;
	}
	NSMutableDictionary *copy = [(NSDictionary *)parameters mutableCopy];
	NSMutableDictionary *clientCopy = [(NSDictionary *)clientData mutableCopy];
	[clientCopy removeObjectForKey:@"ptkn"];
	copy[@"cpd"] = clientCopy;
	return copy;
}

static void (*orig_ak_srp_parameters)(id, SEL, id);
static uint32_t g_ak_srp_parameters_log_count;
static void
hook_ak_srp_parameters(id self, SEL _cmd, id completion)
{
	if (orig_ak_srp_parameters == NULL) {
		return;
	}
	if (completion == nil) {
		orig_ak_srp_parameters(self, _cmd, nil);
		return;
	}
	void (^next)(id, id) = (void (^)(id, id))completion;
	id wrapped = [^(id parameters, id error) {
		id output = error == nil ? rw_srp_parameters_without_push_token(parameters) : parameters;
		id deviceOutput = error == nil ? rw_srp_parameters_with_local_adi_identity(output) : output;
		if (__atomic_fetch_add(&g_ak_srp_parameters_log_count, 1, __ATOMIC_RELAXED) < 8) {
			rw_log("nezha_store27[akd]: SRP optional push token removed=%d error=%d\n",
			    output != parameters ? 1 : 0, error != nil ? 1 : 0);
			rw_log("nezha_store27[akd]: SRP local ADI device applied=%d error=%d\n",
			    deviceOutput != output ? 1 : 0, error != nil ? 1 : 0);
			rw_srp_log_metadata("request", rw_srp_request_metadata(deviceOutput));
		}
		next(deviceOutput, error);
	} copy];
	orig_ak_srp_parameters(self, _cmd, wrapped);
}
/* END NEZHA_SRP_PARAMETERS_APNS_COMPAT */

/* BEGIN NEZHA_GSA_CLIENT_INFO_PAIR
 * Pair GSA/IDMSA outbound X-MMe-Client-Info and X-Mme-Device-Id with the local
 * Mac-provisioned ADI profile (matching nezha-stored RW_ANI_PROV_CLIENT_INFO
 * and persisted state.json device_id).
 * Scoped strictly to akd or gsa.apple.com / gsas.apple.com / idmsa.apple.com;
 * leaves appstored (buy.itunes.apple.com), accountsd (auth.itunes.apple.com),
 * Preferences (setup.icloud.com), AKDevice, MobileGestalt and APNs untouched.
 */
#define RW_ANI_GSA_CLIENT_INFO_PREFIX "<MacBookPro13,3> <Mac OS X;26.6;25F84>"
#define RW_ANI_GSA_CLIENT_INFO "<MacBookPro13,3> <Mac OS X;26.6;25F84> <com.apple.AuthKit/1 (com.apple.akd/1.0)>"

static NSString *(*g_gsa_device_id_resolver)(void) = NULL;
static uint32_t g_aias_init_log_count = 0u;
static uint32_t g_gsa_req_hdr_log_count = 0u;

static BOOL
rw_gsa_is_loopback_host(NSString *host)
{
	if (![host isKindOfClass:[NSString class]] || host.length == 0u) {
		return NO;
	}
	NSString *lower = [host lowercaseString];
	return [lower isEqualToString:@"127.0.0.1"] ||
	    [lower isEqualToString:@"localhost"] ||
	    [lower isEqualToString:@"::1"] ||
	    [lower isEqualToString:@"[::1]"];
}

static BOOL
rw_gsa_is_gsa_host(NSURL *url)
{
	if (![url isKindOfClass:[NSURL class]]) {
		return NO;
	}
	NSString *host = url.host;
	if (![host isKindOfClass:[NSString class]] || host.length == 0u) {
		return NO;
	}
	NSString *lower = [host lowercaseString];
	return [lower isEqualToString:@"gsa.apple.com"] ||
	    [lower hasSuffix:@".gsa.apple.com"] ||
	    [lower isEqualToString:@"gsas.apple.com"] ||
	    [lower hasSuffix:@".gsas.apple.com"] ||
	    [lower isEqualToString:@"gsa-gpk.apple.com"] ||
	    [lower hasSuffix:@".gsa-gpk.apple.com"] ||
	    [lower isEqualToString:@"idmsa.apple.com"] ||
	    [lower hasSuffix:@".idmsa.apple.com"] ||
	    [lower isEqualToString:@"appleid.apple.com"] ||
	    [lower hasSuffix:@".appleid.apple.com"] ||
	    [lower isEqualToString:@"account.apple.com"] ||
	    [lower hasSuffix:@".account.apple.com"] ||
	    [lower isEqualToString:@"amp-account.itunes.apple.com"] ||
	    [lower hasSuffix:@".amp-account.itunes.apple.com"] ||
	    [lower isEqualToString:@"setup.icloud.com"] ||
	    [lower hasSuffix:@".setup.icloud.com"] ||
	    [lower isEqualToString:@"setup.icloud.com.cn"] ||
	    [lower hasSuffix:@".setup.icloud.com.cn"];
}

static BOOL
rw_gsa_is_icloud_setup_host(NSURL *url)
{
	if (![url isKindOfClass:[NSURL class]]) {
		return NO;
	}
	NSString *host = url.host;
	if (![host isKindOfClass:[NSString class]] || host.length == 0u || rw_gsa_is_loopback_host(host)) {
		return NO;
	}
	NSString *lower = [host lowercaseString];
	if ([lower isEqualToString:@"icloud.com"] ||
	    [lower hasSuffix:@".icloud.com"] ||
	    [lower isEqualToString:@"icloud.com.cn"] ||
	    [lower hasSuffix:@".icloud.com.cn"] ||
	    [lower isEqualToString:@"icloud-content.com"] ||
	    [lower hasSuffix:@".icloud-content.com"] ||
	    [lower isEqualToString:@"me.com"] ||
	    [lower hasSuffix:@".me.com"] ||
	    [lower isEqualToString:@"apple-cloudkit.com"] ||
	    [lower hasSuffix:@".apple-cloudkit.com"]) {
		return YES;
	}
	if (([lower isEqualToString:@"apple.com"] || [lower hasSuffix:@".apple.com"]) &&
	    ![lower isEqualToString:@"itunes.apple.com"] &&
	    ![lower hasSuffix:@".itunes.apple.com"] &&
	    ![lower isEqualToString:@"apps.apple.com"] &&
	    ![lower hasSuffix:@".apps.apple.com"]) {
		return YES;
	}
	return NO;
}

static NSString *
rw_gsa_pair_client_info_preserving_app(NSString *existingCi)
{
	if ([existingCi isKindOfClass:[NSString class]] && existingCi.length > 0u) {
		NSRange r1 = [existingCi rangeOfString:@">"];
		if (r1.location != NSNotFound && NSMaxRange(r1) < existingCi.length) {
			NSRange tail1 = NSMakeRange(NSMaxRange(r1), existingCi.length - NSMaxRange(r1));
			NSRange r2 = [existingCi rangeOfString:@">" options:0 range:tail1];
			if (r2.location != NSNotFound && NSMaxRange(r2) < existingCi.length) {
				NSRange tail2 = NSMakeRange(NSMaxRange(r2), existingCi.length - NSMaxRange(r2));
				NSRange r3 = [existingCi rangeOfString:@"<" options:0 range:tail2];
				if (r3.location != NSNotFound) {
					NSString *suffix = [existingCi substringFromIndex:r3.location];
					return [NSString stringWithFormat:@"%@ %@", @RW_ANI_GSA_CLIENT_INFO_PREFIX, suffix];
				}
			}
		}
	}
	return @RW_ANI_GSA_CLIENT_INFO;
}

static BOOL
rw_gsa_should_pair_identity(NSURL *url, BOOL isAkd)
{
	if (url != nil && rw_gsa_is_loopback_host(url.host)) {
		return NO;
	}
	if (isAkd) {
		return YES;
	}
	return rw_gsa_is_gsa_host(url) || rw_gsa_is_icloud_setup_host(url);
}

static NSString *
rw_gsa_cached_local_adi_device_id(void)
{
	NSString *dev = nil;
	pthread_mutex_lock(&g_srp_local_identity_mu);
	if (!g_srp_local_identity_changed && g_srp_local_identity_uuid != nil) {
		dev = [g_srp_local_identity_uuid copy];
	}
	pthread_mutex_unlock(&g_srp_local_identity_mu);
	return dev;
}

static NSString *
rw_gsa_resolve_local_adi_device_id(void)
{
	NSString *(*resolver)(void) = __atomic_load_n(&g_gsa_device_id_resolver, __ATOMIC_ACQUIRE);
	if (resolver != NULL) {
		return resolver();
	}
	return rw_gsa_cached_local_adi_device_id();
}

static id
rw_gsa_rewrite_aias_data(id data, NSString *deviceId, NSString *clientInfo,
    BOOL *didRewriteCpdDevice, BOOL *didRewriteCpdInfo)
{
	if (didRewriteCpdDevice != NULL) *didRewriteCpdDevice = NO;
	if (didRewriteCpdInfo != NULL) *didRewriteCpdInfo = NO;
	if (![data isKindOfClass:[NSDictionary class]] || deviceId.length == 0u || clientInfo.length == 0u) {
		return data;
	}
	id cpdObj = [(NSDictionary *)data objectForKey:@"cpd"];
	if (![cpdObj isKindOfClass:[NSDictionary class]]) {
		return data;
	}
	NSDictionary *cpd = (NSDictionary *)cpdObj;
	NSMutableDictionary *cpdCopy = nil;
	BOOL changedDev = NO;
	BOOL changedInfo = NO;
	for (id key in cpd) {
		if (![key isKindOfClass:[NSString class]]) {
			continue;
		}
		NSString *ks = (NSString *)key;
		if ([ks caseInsensitiveCompare:@"X-Mme-Device-Id"] == NSOrderedSame) {
			if (![cpd[key] isEqual:deviceId]) {
				if (cpdCopy == nil) cpdCopy = [cpd mutableCopy];
				cpdCopy[key] = deviceId;
				changedDev = YES;
			}
		} else if ([ks caseInsensitiveCompare:@"X-MMe-Client-Info"] == NSOrderedSame) {
			if (![cpd[key] isEqual:clientInfo]) {
				if (cpdCopy == nil) cpdCopy = [cpd mutableCopy];
				cpdCopy[key] = clientInfo;
				changedInfo = YES;
			}
		}
	}
	if (cpdCopy == nil) {
		return data;
	}
	if (didRewriteCpdDevice != NULL) *didRewriteCpdDevice = changedDev;
	if (didRewriteCpdInfo != NULL) *didRewriteCpdInfo = changedInfo;
	NSMutableDictionary *dataCopy = [(NSDictionary *)data mutableCopy];
	dataCopy[@"cpd"] = cpdCopy;
	return dataCopy;
}

static id
rw_gsa_rewrite_aias_headers(id additionalHeaders, NSString *deviceId,
    BOOL *didRewriteHeaderDevice, BOOL *didStripHeaderInfo)
{
	if (didRewriteHeaderDevice != NULL) *didRewriteHeaderDevice = NO;
	if (didStripHeaderInfo != NULL) *didStripHeaderInfo = NO;
	if (![additionalHeaders isKindOfClass:[NSDictionary class]] || deviceId.length == 0u) {
		return additionalHeaders;
	}
	NSDictionary *hdrs = (NSDictionary *)additionalHeaders;
	NSMutableDictionary *hdrCopy = nil;
	BOOL sawDevice = NO;
	BOOL hasMid = NO;
	BOOL changedDev = NO;
	BOOL strippedInfo = NO;
	for (id key in hdrs) {
		if (![key isKindOfClass:[NSString class]]) {
			continue;
		}
		NSString *ks = (NSString *)key;
		if ([ks caseInsensitiveCompare:@"X-Apple-I-MD-M"] == NSOrderedSame) {
			hasMid = YES;
		} else if ([ks caseInsensitiveCompare:@"X-Mme-Device-Id"] == NSOrderedSame) {
			sawDevice = YES;
			if (![hdrs[key] isEqual:deviceId]) {
				if (hdrCopy == nil) hdrCopy = [hdrs mutableCopy];
				hdrCopy[key] = deviceId;
				changedDev = YES;
			}
		} else if ([ks caseInsensitiveCompare:@"X-MMe-Client-Info"] == NSOrderedSame) {
			if (hdrCopy == nil) hdrCopy = [hdrs mutableCopy];
			[hdrCopy removeObjectForKey:key];
			strippedInfo = YES;
		}
	}
	if (hasMid && !sawDevice) {
		if (hdrCopy == nil) hdrCopy = [hdrs mutableCopy];
		hdrCopy[@"X-Mme-Device-Id"] = deviceId;
		changedDev = YES;
	}
	if (hdrCopy == nil) {
		return additionalHeaders;
	}
	if (didRewriteHeaderDevice != NULL) *didRewriteHeaderDevice = changedDev;
	if (didStripHeaderInfo != NULL) *didStripHeaderInfo = strippedInfo;
	return hdrCopy;
}

typedef id (*rw_aias_init_fn_t)(__attribute__((ns_consumed)) id, SEL,
    id, id, id, id, id, id, id, id) __attribute__((ns_returns_retained));
static rw_aias_init_fn_t orig_aias_init = NULL;

__attribute__((ns_returns_retained))
static id
hook_aias_init(__attribute__((ns_consumed)) id self, SEL _cmd, id url, id data, id clientInfo,
    id proxiedClientInfo, id companionClientInfo,
    id appleITeamId, id appleIClientId, id additionalHeaders)
{
	NSURL *nsurl = [url isKindOfClass:[NSURL class]] ? (NSURL *)url : nil;
	id effData = data;
	id effClientInfo = clientInfo;
	id effHeaders = additionalHeaders;
	BOOL paired = NO;
	BOOL cpdDev = NO;
	BOOL cpdInfo = NO;
	BOOL hdrDev = NO;
	BOOL hdrStripInfo = NO;
	if (rw_gsa_should_pair_identity(nsurl, g_is_akd)) {
		NSString *devId = rw_gsa_resolve_local_adi_device_id();
		if (devId != nil) {
			NSString *macCi = @RW_ANI_GSA_CLIENT_INFO;
			effClientInfo = macCi;
			effData = rw_gsa_rewrite_aias_data(data, devId, macCi, &cpdDev, &cpdInfo);
			effHeaders = rw_gsa_rewrite_aias_headers(additionalHeaders, devId, &hdrDev, &hdrStripInfo);
			paired = YES;
		}
	}
	id res = orig_aias_init != NULL ?
	    orig_aias_init(self, _cmd, url, effData, effClientInfo,
	        proxiedClientInfo, companionClientInfo,
	        appleITeamId, appleIClientId, effHeaders) : nil;
	if (res != nil && __atomic_fetch_add(&g_aias_init_log_count, 1u, __ATOMIC_RELAXED) < 16u) {
		id op = [effData isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)effData)[@"o"] : nil;
		SEL reqSel = sel_registerName("URLRequest");
		id reqObj = [res respondsToSelector:reqSel] ? ((id (*)(id, SEL))objc_msgSend)(res, reqSel) : nil;
		NSDictionary *fh = [reqObj isKindOfClass:[NSURLRequest class]] ? ((NSURLRequest *)reqObj).allHTTPHeaderFields : nil;
		id fciObj = rw_srp_header_value(fh, @"X-MMe-Client-Info");
		id fdevObj = rw_srp_header_value(fh, @"X-Mme-Device-Id");
		id fmidObj = rw_srp_header_value(fh, @"X-Apple-I-MD-M");
		id fotpObj = rw_srp_header_value(fh, @"X-Apple-I-MD");
		id frinfoObj = rw_srp_header_value(fh, @"X-Apple-I-MD-RINFO");
		NSString *fci = [fciObj isKindOfClass:[NSString class]] ? (NSString *)fciObj : @"-";
		NSUInteger fdevLen = [fdevObj isKindOfClass:[NSString class]] ? [(NSString *)fdevObj length] : 0u;
		NSUInteger fmidLen = [fmidObj isKindOfClass:[NSString class]] ? [(NSString *)fmidObj length] : 0u;
		NSUInteger fotpLen = [fotpObj isKindOfClass:[NSString class]] ? [(NSString *)fotpObj length] : 0u;
		NSString *frinfo = [frinfoObj isKindOfClass:[NSString class]] ? (NSString *)frinfoObj : @"-";
		rw_log("nezha_store27[%s]: AIASRequest init host=%s op=%s paired=%d cpd_dev=%d cpd_ci=%d hdr_dev=%d hdr_strip_ci=%d final_dev_len=%lu mid_len=%lu otp_len=%lu rinfo=%s ci_prefix=%.36s\n",
		    g_proc,
		    nsurl.host ? nsurl.host.UTF8String : "-",
		    [op isKindOfClass:[NSString class]] ? ((NSString *)op).UTF8String : "-",
		    paired ? 1 : 0, cpdDev ? 1 : 0, cpdInfo ? 1 : 0, hdrDev ? 1 : 0, hdrStripInfo ? 1 : 0,
		    (unsigned long)fdevLen, (unsigned long)fmidLen, (unsigned long)fotpLen,
		    frinfo.UTF8String, fci.UTF8String);
	}
	return res;
}

static void
rw_gsa_apply_paired_client_info_to_request(NSMutableURLRequest *mreq, BOOL isAkd)
{
	if (mreq == nil || !rw_gsa_should_pair_identity(mreq.URL, isAkd)) {
		return;
	}
	NSString *devId = rw_gsa_resolve_local_adi_device_id();
	if (devId == nil) {
		return;
	}
	NSString *pairedCi = rw_gsa_pair_client_info_preserving_app([mreq valueForHTTPHeaderField:@"X-MMe-Client-Info"]);
	[mreq setValue:pairedCi forHTTPHeaderField:@"X-MMe-Client-Info"];
	if (__atomic_fetch_add(&g_gsa_req_hdr_log_count, 1u, __ATOMIC_RELAXED) < 16u) {
		rw_log("nezha_store27[%s]: GSA req paired field=client_info host=%s path=%.48s\n",
		    g_proc,
		    mreq.URL.host ? mreq.URL.host.UTF8String : "-",
		    mreq.URL.path ? mreq.URL.path.UTF8String : "-");
	}
}

static void
rw_gsa_apply_paired_device_id_to_request(NSMutableURLRequest *mreq, BOOL isAkd)
{
	if (mreq == nil || !rw_gsa_should_pair_identity(mreq.URL, isAkd)) {
		return;
	}
	NSString *devId = rw_gsa_resolve_local_adi_device_id();
	if (devId == nil) {
		return;
	}
	[mreq setValue:devId forHTTPHeaderField:@"X-Mme-Device-Id"];
	if (__atomic_fetch_add(&g_gsa_req_hdr_log_count, 1u, __ATOMIC_RELAXED) < 16u) {
		rw_log("nezha_store27[%s]: GSA req paired field=device_id host=%s path=%.48s dev_len=%lu\n",
		    g_proc,
		    mreq.URL.host ? mreq.URL.host.UTF8String : "-",
		    mreq.URL.path ? mreq.URL.path.UTF8String : "-",
		    (unsigned long)devId.length);
	}
}

static void
rw_gsa_apply_paired_headers_to_request(NSMutableURLRequest *mreq, BOOL isAkd)
{
	if (mreq == nil || !rw_gsa_should_pair_identity(mreq.URL, isAkd)) {
		return;
	}
	NSString *devId = rw_gsa_resolve_local_adi_device_id();
	if (devId == nil) {
		return;
	}
	NSString *pairedCi = rw_gsa_pair_client_info_preserving_app([mreq valueForHTTPHeaderField:@"X-MMe-Client-Info"]);
	[mreq setValue:pairedCi forHTTPHeaderField:@"X-MMe-Client-Info"];
	[mreq setValue:devId forHTTPHeaderField:@"X-Mme-Device-Id"];
	if (__atomic_fetch_add(&g_gsa_req_hdr_log_count, 1u, __ATOMIC_RELAXED) < 16u) {
		rw_log("nezha_store27[%s]: GSA req paired field=anisette+ci+dev host=%s path=%.48s dev_len=%lu\n",
		    g_proc,
		    mreq.URL.host ? mreq.URL.host.UTF8String : "-",
		    mreq.URL.path ? mreq.URL.path.UTF8String : "-",
		    (unsigned long)devId.length);
	}
}

static void (*orig_ak_add_client_info_hdr)(id, SEL) = NULL;
static void
hook_ak_add_client_info_hdr(id self, SEL _cmd)
{
	if (orig_ak_add_client_info_hdr != NULL) {
		orig_ak_add_client_info_hdr(self, _cmd);
	}
	if ([self isKindOfClass:[NSMutableURLRequest class]]) {
		rw_gsa_apply_paired_client_info_to_request((NSMutableURLRequest *)self, g_is_akd);
	}
}

static void (*orig_ak_add_device_udid_hdr)(id, SEL) = NULL;
static void
hook_ak_add_device_udid_hdr(id self, SEL _cmd)
{
	if (orig_ak_add_device_udid_hdr != NULL) {
		orig_ak_add_device_udid_hdr(self, _cmd);
	}
	if ([self isKindOfClass:[NSMutableURLRequest class]]) {
		rw_gsa_apply_paired_device_id_to_request((NSMutableURLRequest *)self, g_is_akd);
	}
}
static uint32_t g_aa_pair_log_count = 0u;

static void
rw_gsa_apply_paired_aa_request(id req)
{
	if (req == nil || ![req isKindOfClass:[NSMutableURLRequest class]]) {
		return;
	}
	NSMutableURLRequest *mreq = (NSMutableURLRequest *)req;
	NSURL *url = mreq.URL;
	if (url != nil && rw_gsa_is_loopback_host(url.host)) {
		return;
	}
	if (url != nil && !rw_gsa_is_icloud_setup_host(url) && !rw_gsa_is_gsa_host(url)) {
		return;
	}
	NSString *devId = rw_gsa_resolve_local_adi_device_id();
	if (devId == nil) {
		return;
	}
	NSString *origCi = [mreq valueForHTTPHeaderField:@"X-MMe-Client-Info"];
	NSString *pairedCi = rw_gsa_pair_client_info_preserving_app(origCi);
	[mreq setValue:pairedCi forHTTPHeaderField:@"X-MMe-Client-Info"];
	[mreq setValue:devId forHTTPHeaderField:@"X-Mme-Device-Id"];
	BOOL rewroteUdid = NO;
	if ([mreq valueForHTTPHeaderField:@"Device-UDID"] != nil) {
		[mreq setValue:devId forHTTPHeaderField:@"Device-UDID"];
		rewroteUdid = YES;
	}
	if (__atomic_fetch_add(&g_aa_pair_log_count, 1u, __ATOMIC_RELAXED) < 16u) {
		rw_log("nezha_store27[%s]: AA req paired host=%s path=%.48s dev_len=%lu udid_rw=%d ci=%.60s\n",
		    g_proc,
		    url.host ? url.host.UTF8String : "-",
		    url.path ? url.path.UTF8String : "-",
		    (unsigned long)devId.length,
		    rewroteUdid ? 1 : 0,
		    pairedCi.UTF8String);
	}
}

static id (*orig_aa_req_urlreq)(id, SEL) = NULL;
static id
hook_aa_req_urlreq(id self, SEL _cmd)
{
	id req = orig_aa_req_urlreq != NULL ? orig_aa_req_urlreq(self, _cmd) : nil;
	rw_gsa_apply_paired_aa_request(req);
	return req;
}

static void (*orig_aa_add_client_info_hdrs)(id, SEL) = NULL;
static void
hook_aa_add_client_info_hdrs(id self, SEL _cmd)
{
	if (orig_aa_add_client_info_hdrs != NULL) {
		orig_aa_add_client_info_hdrs(self, _cmd);
	}
	rw_gsa_apply_paired_aa_request(self);
}

static void (*orig_aa_add_device_id_hdr)(id, SEL) = NULL;
static void
hook_aa_add_device_id_hdr(id self, SEL _cmd)
{
	if (orig_aa_add_device_id_hdr != NULL) {
		orig_aa_add_device_id_hdr(self, _cmd);
	}
	rw_gsa_apply_paired_aa_request(self);
}

static void
rw_gsa_dict_set_header_ci(NSMutableDictionary *dict, NSString *canonicalKey, NSString *value)
{
	if (dict == nil || canonicalKey == nil || value == nil) {
		return;
	}
	NSMutableArray *toRemove = nil;
	for (id k in dict) {
		if ([k isKindOfClass:[NSString class]] &&
		    [(NSString *)k caseInsensitiveCompare:canonicalKey] == NSOrderedSame &&
		    ![(NSString *)k isEqualToString:canonicalKey]) {
			if (toRemove == nil) {
				toRemove = [NSMutableArray array];
			}
			[toRemove addObject:k];
		}
	}
	if (toRemove != nil) {
		[dict removeObjectsForKeys:toRemove];
	}
	dict[canonicalKey] = value;
}

static NSDictionary *
rw_gsa_pair_appleid_session_headers(NSDictionary *addHdrs, NSURL *url)
{
	if (url != nil && rw_gsa_is_loopback_host(url.host)) {
		return addHdrs;
	}
	if (url == nil) {
		if (!g_is_akd) {
			return addHdrs;
		}
	} else if (!rw_gsa_is_icloud_setup_host(url) && !rw_gsa_is_gsa_host(url)) {
		return addHdrs;
	}
	NSString *devId = rw_gsa_resolve_local_adi_device_id();
	if (devId == nil) {
		return addHdrs;
	}
	NSMutableDictionary *m = [addHdrs isKindOfClass:[NSDictionary class]] ?
	    [addHdrs mutableCopy] : [NSMutableDictionary dictionary];
	id ciObj = rw_srp_header_value(m, @"X-MMe-Client-Info");
	NSString *origCi = [ciObj isKindOfClass:[NSString class]] ? (NSString *)ciObj : nil;
	NSString *pairedCi = rw_gsa_pair_client_info_preserving_app(origCi);
	rw_gsa_dict_set_header_ci(m, @"X-MMe-Client-Info", pairedCi);
	rw_gsa_dict_set_header_ci(m, @"X-Mme-Device-Id", devId);
	if (rw_srp_header_value(m, @"Device-UDID") != nil) {
		rw_gsa_dict_set_header_ci(m, @"Device-UDID", devId);
	}
	return [m copy];
}

static BOOL
rw_gsa_request_has_apple_auth_headers(NSDictionary *hdrs)
{
	if (![hdrs isKindOfClass:[NSDictionary class]] || hdrs.count == 0u) {
		return NO;
	}
	return rw_srp_header_value(hdrs, @"X-MMe-Client-Info") != nil ||
	    rw_srp_header_value(hdrs, @"X-Mme-Device-Id") != nil ||
	    rw_srp_header_value(hdrs, @"X-Apple-I-MD-M") != nil ||
	    rw_srp_header_value(hdrs, @"X-Apple-I-MD") != nil ||
	    rw_srp_header_value(hdrs, @"X-Apple-MD-M") != nil ||
	    rw_srp_header_value(hdrs, @"X-Apple-MD") != nil ||
	    rw_srp_header_value(hdrs, @"X-Apple-I-MD-LU") != nil ||
	    rw_srp_header_value(hdrs, @"X-Apple-GS-Token") != nil ||
	    rw_srp_header_value(hdrs, @"Device-UDID") != nil ||
	    rw_srp_header_value(hdrs, @"Authorization") != nil;
}

static NSURLRequest *
rw_gsa_pair_outgoing_icloud_request(NSURLRequest *req)
{
	if (![req isKindOfClass:[NSURLRequest class]]) {
		return req;
	}
	NSURL *url = req.URL;
	if (url == nil || rw_gsa_is_loopback_host(url.host)) {
		return req;
	}
	if (!rw_gsa_is_icloud_setup_host(url) && !rw_gsa_is_gsa_host(url)) {
		return req;
	}
	NSDictionary *hdrs = req.allHTTPHeaderFields;
	if (!rw_gsa_request_has_apple_auth_headers(hdrs)) {
		return req;
	}
	NSString *devId = rw_gsa_resolve_local_adi_device_id();
	if (devId == nil) {
		return req;
	}
	NSMutableURLRequest *mreq = [req mutableCopy];
	if (mreq == nil) {
		return req;
	}
	id ciObj = rw_srp_header_value(hdrs, @"X-MMe-Client-Info");
	NSString *origCi = [ciObj isKindOfClass:[NSString class]] ? (NSString *)ciObj : nil;
	NSString *pairedCi = rw_gsa_pair_client_info_preserving_app(origCi);
	[mreq setValue:pairedCi forHTTPHeaderField:@"X-MMe-Client-Info"];
	[mreq setValue:devId forHTTPHeaderField:@"X-Mme-Device-Id"];
	if (rw_srp_header_value(hdrs, @"Device-UDID") != nil) {
		[mreq setValue:devId forHTTPHeaderField:@"Device-UDID"];
	}
	return [mreq copy];
}

/* ============================================================================
 * Auth026 helpers:
 * 1) No-SEP CDP local-secret / LAUI crash guard scope (cdpd + Preferences)
 * 2) Checkpoint.plist binary cache seeder (eliminates 408s checkpointd->fairplayd.H2
 *    deadlock in assetsd that left synced iCloud photo thumbnails gray)
 * 3) Preferences sidebar refresh trigger predicate after AIDA sign-out / sign-in
 * ============================================================================ */

static inline bool
rw_proc_wants_cdp_nosep_guard(const char *proc)
{
	if (proc == NULL) return false;
	return strcmp(proc, "cdpd") == 0 || strcmp(proc, "Preferences") == 0;
}

static inline bool
rw_proc_wants_checkpoint_seed(const char *proc)
{
	if (proc == NULL) return false;
	return strcmp(proc, "accountsd") == 0 ||
	    strcmp(proc, "Preferences") == 0 ||
	    strcmp(proc, "cloudphotod") == 0;
}

static inline bool
rw_aida_service_triggers_sidebar_refresh(NSString *svc)
{
	if (svc == nil || ![svc isKindOfClass:[NSString class]]) return false;
	return [svc isEqualToString:@"com.apple.AppleID.Service.Cloud"] ||
	    [svc isEqualToString:@"com.apple.AppleID.Service.Store"] ||
	    [svc isEqualToString:@"com.apple.AppleID.Service.GameCenter"];
}

static inline bool
rw_checkpoint_mtime_matches(const struct stat *xml_st, const struct stat *cache_st)
{
	if (xml_st == NULL || cache_st == NULL) return false;
	return cache_st->st_size > 256 &&
	    cache_st->st_mtimespec.tv_sec == xml_st->st_mtimespec.tv_sec &&
	    cache_st->st_mtimespec.tv_nsec == xml_st->st_mtimespec.tv_nsec;
}

/*
 * Returns:
 *   0  -> cache already exists and st_mtimespec matches Checkpoint.xml (no write needed)
 *   1  -> cache newly generated and atomically renamed with exact st_mtimespec
 *  -1  -> error (outErrno populated when non-NULL)
 */
static int
rw_seed_checkpoint_plist_at_paths(const char *xmlPath, const char *cachePath,
    int *outErrno, unsigned long *outBytes)
{
	if (outErrno != NULL) *outErrno = 0;
	if (outBytes != NULL) *outBytes = 0UL;
	if (xmlPath == NULL || cachePath == NULL || *xmlPath == '\0' || *cachePath == '\0') {
		if (outErrno != NULL) *outErrno = EINVAL;
		return -1;
	}
	struct stat xml_st;
	if (stat(xmlPath, &xml_st) != 0) {
		if (outErrno != NULL) *outErrno = errno;
		return -1;
	}
	struct stat cache_st;
	if (stat(cachePath, &cache_st) == 0 && rw_checkpoint_mtime_matches(&xml_st, &cache_st)) {
		if (outBytes != NULL) *outBytes = (unsigned long)cache_st.st_size;
		return 0;
	}

	NSData *xmlData = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:xmlPath]];
	if (xmlData == nil || xmlData.length == 0) {
		if (outErrno != NULL) *outErrno = ENOENT;
		return -1;
	}
	NSError *plistErr = nil;
	id parsed = [NSPropertyListSerialization propertyListWithData:xmlData
	    options:NSPropertyListMutableContainersAndLeaves
	     format:NULL
	      error:&plistErr];
	if (![parsed isKindOfClass:[NSMutableDictionary class]]) {
		if (outErrno != NULL) *outErrno = EFTYPE;
		return -1;
	}
	NSMutableDictionary *dict = (NSMutableDictionary *)parsed;
	if (dict[@"FamilyID"] == nil) dict[@"FamilyID"] = @(10001);
	if (dict[@"ScreenWidth"] == nil) dict[@"ScreenWidth"] = @(1200);
	if (dict[@"ScreenHeight"] == nil) dict[@"ScreenHeight"] = @(2608);
	if (dict[@"ScreenScaleFactor"] == nil) dict[@"ScreenScaleFactor"] = @(3);
	if (dict[@"HomeScreenIconWidth"] == nil) dict[@"HomeScreenIconWidth"] = @(60);
	if (dict[@"HomeScreenIconHeight"] == nil) dict[@"HomeScreenIconHeight"] = @(60);
	if (dict[@"HomeScreenIconRows"] == nil) dict[@"HomeScreenIconRows"] = @(6);
	if (dict[@"HomeScreenIconColumns"] == nil) dict[@"HomeScreenIconColumns"] = @(4);
	if (dict[@"HomeScreenIconDockMaxCount"] == nil) dict[@"HomeScreenIconDockMaxCount"] = @(4);
	if (dict[@"SupportsCarrierBundleInstall"] == nil) dict[@"SupportsCarrierBundleInstall"] = @YES;
	if (dict[@"Ringtones"] == nil) dict[@"Ringtones"] = @YES;
	if (dict[@"MinITunesVersion"] == nil) dict[@"MinITunesVersion"] = @"12.0";

	NSError *serErr = nil;
	NSData *binData = [NSPropertyListSerialization dataWithPropertyList:dict
	    format:NSPropertyListBinaryFormat_v1_0
	   options:0
	     error:&serErr];
	if (binData == nil || binData.length < 256) {
		if (outErrno != NULL) *outErrno = EIO;
		return -1;
	}

	/* Ensure parent directory exists */
	NSString *cacheStr = [NSString stringWithUTF8String:cachePath];
	NSString *parentDir = [cacheStr stringByDeletingLastPathComponent];
	if (parentDir.length > 1) {
		(void)mkdir(parentDir.UTF8String, 0755);
	}

	char tmpPath[512];
	int pn = snprintf(tmpPath, sizeof(tmpPath), "%s.tmp.%d", cachePath, (int)getpid());
	if (pn <= 0 || (size_t)pn >= sizeof(tmpPath)) {
		if (outErrno != NULL) *outErrno = ENAMETOOLONG;
		return -1;
	}

	int fd = open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		if (outErrno != NULL) *outErrno = errno;
		return -1;
	}
	const uint8_t *bytes = (const uint8_t *)binData.bytes;
	size_t total = (size_t)binData.length;
	size_t written = 0;
	while (written < total) {
		ssize_t nw = write(fd, bytes + written, total - written);
		if (nw <= 0) {
			if (nw < 0 && errno == EINTR) continue;
			int err = errno;
			close(fd);
			unlink(tmpPath);
			if (outErrno != NULL) *outErrno = err;
			return -1;
		}
		written += (size_t)nw;
	}
	(void)fchmod(fd, 0644);
	struct timespec times[2];
	times[0] = xml_st.st_mtimespec;
	times[1] = xml_st.st_mtimespec;
	if (futimens(fd, times) != 0) {
		(void)utimensat(AT_FDCWD, tmpPath, times, 0);
	}
	close(fd);
	/* Re-apply exact st_mtimespec after close so libMobileCheckpoint __cacheValid() matches ns-exact */
	(void)utimensat(AT_FDCWD, tmpPath, times, 0);

	if (rename(tmpPath, cachePath) != 0) {
		int err = errno;
		unlink(tmpPath);
		if (outErrno != NULL) *outErrno = err;
		return -1;
	}
	if (outBytes != NULL) *outBytes = (unsigned long)total;
	return 1;
}
static inline bool
rw_aida_signin_result_cloud_ok(id resultsObj)
{
	if (resultsObj == nil || ![resultsObj isKindOfClass:[NSDictionary class]]) return false;
	id cloudRes = [(NSDictionary *)resultsObj objectForKey:@"com.apple.AppleID.Service.Cloud"];
	if (cloudRes == nil) return false;
	SEL succSel = sel_registerName("success");
	if ([cloudRes respondsToSelector:succSel]) {
		return ((BOOL (*)(id, SEL))objc_msgSend)(cloudRes, succSel) ? true : false;
	}
	if ([cloudRes isKindOfClass:[NSNumber class]]) {
		return [(NSNumber *)cloudRes boolValue] ? true : false;
	}
	return false;
}

static inline bool
rw_pref_should_notify_sidebar_delegate(id obj)
{
	if (obj == nil) return false;
	return [obj respondsToSelector:sel_registerName("accountWasAdded:")] ||
	    [obj respondsToSelector:sel_registerName("accountWasRemoved:")] ||
	    [obj respondsToSelector:sel_registerName("accountWasModified:")];
}

static inline bool
rw_swift_compute_deadline_delta_ns(long long sec, long long nsec,
    long long now_sec, long long now_nsec, int64_t *delta_ns_out)
{
	if (delta_ns_out == NULL) return false;
	if (sec < 0LL || nsec < 0LL || nsec >= 1000000000LL) return false;
	if (now_sec < 0LL || now_nsec < 0LL || now_nsec >= 1000000000LL) return false;
	long long dsec = sec - now_sec;
	if (dsec > 315360000LL) return false;
	if (dsec < -315360000LL) {
		*delta_ns_out = 0LL;
		return true;
	}
	int64_t delta = (int64_t)dsec * 1000000000LL + (int64_t)(nsec - now_nsec);
	*delta_ns_out = delta > 0LL ? delta : 0LL;
	return true;
}

static inline uint64_t
rw_fix_swift_24mhz_dispatch_time(uint64_t when, uint32_t tb_numer, uint32_t tb_denom)
{
	if (tb_numer == 0u || tb_denom == 0u) return when;
	if ((uint64_t)tb_numer * 3ULL == (uint64_t)tb_denom * 125ULL) return when;
	if (when == 0ULL || when == ~0ULL) return when;
	uint64_t top2 = when & 0xC000000000000000ULL;
	if (top2 == 0xC000000000000000ULL || top2 == 0x4000000000000000ULL) {
		/* Walltime (dispatch_walltime negative int64) or unexpected bits: untouched. */
		return when;
	}
	uint64_t ticks24 = when & 0x3FFFFFFFFFFFFFFFULL;
	if (ticks24 == 0ULL) return when;
	uint64_t ticks_real = (uint64_t)(((__uint128_t)ticks24 * 125ULL * (uint64_t)tb_denom) /
	    (3ULL * (uint64_t)tb_numer));
	if (ticks_real == 0ULL) ticks_real = 1ULL;
	if (ticks_real > 0x3FFFFFFFFFFFFFFFULL) ticks_real = 0x3FFFFFFFFFFFFFFFULL;
	return (top2 == 0x8000000000000000ULL)
	    ? (ticks_real | 0x8000000000000000ULL)
	    : ticks_real;
}
static inline bool
rw_proc_is_mobilesms_only(const char *proc)
{
	return proc != NULL && strcmp(proc, "MobileSMS") == 0;
}

static inline id
rw_mobilesms_ebid_guard_container(id orig_container, id fallback_item, const char *prop_attrs)
{
	if (orig_container != nil &&
	    [orig_container respondsToSelector:@selector(count)] &&
	    ((NSUInteger (*)(id, SEL))objc_msgSend)(orig_container, @selector(count)) > 0u) {
		return orig_container;
	}
	if (fallback_item == nil) {
		return orig_container;
	}
	if (orig_container != nil) {
		if ([orig_container isKindOfClass:[NSOrderedSet class]]) {
			return [NSOrderedSet orderedSetWithObject:fallback_item];
		}
		if ([orig_container isKindOfClass:[NSSet class]]) {
			return [NSSet setWithObject:fallback_item];
		}
		if ([orig_container isKindOfClass:[NSArray class]]) {
			return @[fallback_item];
		}
	}
	if (prop_attrs != NULL) {
		if (strstr(prop_attrs, "NSOrderedSet") != NULL) {
			return [NSOrderedSet orderedSetWithObject:fallback_item];
		}
		if (strstr(prop_attrs, "NSSet") != NULL) {
			return [NSSet setWithObject:fallback_item];
		}
	}
	return @[fallback_item];
}
static inline bool
rw_mobilesms_should_skip_ids_block(bool is_mobilesms, bool is_connected)
{
	return is_mobilesms && !is_connected;
}
static inline bool
rw_proc_is_incallservice_only(const char *proc)
{
	return proc != NULL && strcmp(proc, "InCallService") == 0;
}

static inline bool
rw_proc_uses_ids_nonblock_guard(const char *proc)
{
	return rw_proc_is_mobilesms_only(proc) || rw_proc_is_incallservice_only(proc);
}
/* END NEZHA_GSA_CLIENT_INFO_PAIR */

static NSString *g_state_json_device_id = nil;
static NSString *g_state_json_local_user = nil;
static bool g_state_json_loaded = false;

static bool
rw_extract_json_string_field(const char *json, const char *key, char *out, size_t outsz)
{
	if (json == NULL || key == NULL || out == NULL || outsz < 2u) return false;
	char pat[64];
	int pn = snprintf(pat, sizeof(pat), "\"%s\"", key);
	if (pn <= 0 || (size_t)pn >= sizeof(pat)) return false;
	const char *p = strstr(json, pat);
	if (p == NULL) return false;
	p += (size_t)pn;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
	if (*p != ':') return false;
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
	if (*p != '"') return false;
	p++;
	size_t n = 0u;
	while (*p != '\0' && *p != '"' && *p != '\\' && n + 1u < outsz) {
		out[n++] = *p++;
	}
	if (*p != '"') return false;
	out[n] = '\0';
	return n > 0u;
}

static void
rw_gsa_maybe_load_state_json(void)
{
	pthread_mutex_lock(&g_srp_local_identity_mu);
	bool loaded = g_state_json_loaded;
	pthread_mutex_unlock(&g_srp_local_identity_mu);
	if (loaded) return;

	int fd = open("/private/var/nezha_store/adi/state.json", O_RDONLY);
	if (fd < 0) {
		pthread_mutex_lock(&g_srp_local_identity_mu);
		g_state_json_loaded = true;
		pthread_mutex_unlock(&g_srp_local_identity_mu);
		return;
	}
	char buf[4096];
	ssize_t nr = read(fd, buf, sizeof(buf) - 1u);
	close(fd);
	NSString *dev = nil;
	NSString *lu = nil;
	if (nr > 0) {
		buf[nr] = '\0';
		char vdev[64];
		if (rw_extract_json_string_field(buf, "device_id", vdev, sizeof(vdev)) && strlen(vdev) == 36u) {
			dev = [[NSString alloc] initWithUTF8String:vdev];
		}
		char vlu[128];
		if (rw_extract_json_string_field(buf, "local_user_hash", vlu, sizeof(vlu)) && strlen(vlu) >= 32u) {
			lu = [[NSString alloc] initWithUTF8String:vlu];
		}
	}
	pthread_mutex_lock(&g_srp_local_identity_mu);
	if (dev != nil && g_state_json_device_id == nil) g_state_json_device_id = dev;
	if (lu != nil && g_state_json_local_user == nil) g_state_json_local_user = lu;
	g_state_json_loaded = true;
	pthread_mutex_unlock(&g_srp_local_identity_mu);
}

static NSString *
rw_gsa_runtime_resolve_device_id(void)
{
	NSString *dev = rw_gsa_cached_local_adi_device_id();
	if (dev != nil) {
		return dev;
	}
	rw_gsa_maybe_load_state_json();
	pthread_mutex_lock(&g_srp_local_identity_mu);
	dev = [g_state_json_device_id copy];
	pthread_mutex_unlock(&g_srp_local_identity_mu);
	if (dev != nil) {
		return dev;
	}
	NSString *urlStr = rw_anisette_configured_url();
	if (urlStr != nil && rw_anisette_is_loopback_url(urlStr.UTF8String) && t_in_anisette_fetch == 0) {
		(void)rw_fetch_anisette_headers();
		dev = rw_gsa_cached_local_adi_device_id();
	}
	return dev;
}

static NSString *
rw_baa_cached_local_user_for_mid(NSString *mid)
{
	if (![mid isKindOfClass:[NSString class]] || mid.length == 0u) {
		return nil;
	}
	NSString *lu = nil;
	pthread_mutex_lock(&g_srp_local_identity_mu);
	if (!g_srp_local_identity_changed) {
		for (NSDictionary *sample in [g_srp_local_identity_samples reverseObjectEnumerator]) {
			id smid = sample[@"X-Apple-I-MD-M"];
			id slu = sample[@"X-Apple-I-MD-LU"];
			if ([smid isKindOfClass:[NSString class]] && [(NSString *)smid isEqualToString:mid] &&
			    [slu isKindOfClass:[NSString class]] && [(NSString *)slu length] > 0u) {
				lu = [(NSString *)slu copy];
				break;
			}
		}
	}
	pthread_mutex_unlock(&g_srp_local_identity_mu);
	return lu;
}

static NSString *
rw_baa_runtime_resolve_local_user_for_mid(NSString *mid)
{
	NSString *lu = rw_baa_cached_local_user_for_mid(mid);
	if (lu != nil) {
		return lu;
	}
	rw_gsa_maybe_load_state_json();
	pthread_mutex_lock(&g_srp_local_identity_mu);
	lu = [g_state_json_local_user copy];
	pthread_mutex_unlock(&g_srp_local_identity_mu);
	if (lu != nil) {
		return lu;
	}
	NSString *urlStr = rw_anisette_configured_url();
	if (urlStr != nil && rw_anisette_is_loopback_url(urlStr.UTF8String) && t_in_anisette_fetch == 0) {
		(void)rw_fetch_anisette_headers();
		lu = rw_baa_cached_local_user_for_mid(mid);
	}
	return lu;
}

static NSData *(*orig_ak_public_aps_token)(id, SEL);
static _Thread_local int t_in_ak_aps_probe = 0;
static uint32_t g_ak_aps_skip_log_cnt = 0;

static NSData *
hook_ak_public_aps_token(id self, SEL _cmd)
{
	if (t_in_ak_aps_probe > 0 || self == nil) {
		return orig_ak_public_aps_token != NULL ? orig_ak_public_aps_token(self, _cmd) : nil;
	}
	Class cls = object_getClass(self);
	Ivar q_ivar = cls != Nil ? class_getInstanceVariable(cls, "_pushServiceQueue") : NULL;
	Ivar conn_ivar = cls != Nil ? class_getInstanceVariable(cls, "_apsConnection") : NULL;
	bool has_ivars = (q_ivar != NULL && conn_ivar != NULL &&
	    ivar_getOffset(q_ivar) > 0 && ivar_getOffset(conn_ivar) > 0);
	if (!has_ivars) {
		return orig_ak_public_aps_token != NULL ? orig_ak_public_aps_token(self, _cmd) : nil;
	}
	id q_obj = object_getIvar(self, q_ivar);
	if (q_obj == nil) {
		return orig_ak_public_aps_token != NULL ? orig_ak_public_aps_token(self, _cmd) : nil;
	}
	dispatch_queue_t q = (dispatch_queue_t)q_obj;
	__block bool has_conn = false;
	__block bool has_tok = false;
	SEL pub_sel = sel_registerName("publicToken");

	t_in_ak_aps_probe++;
	const char *cur_lbl = dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL);
	const char *q_lbl = dispatch_queue_get_label(q);
	if (cur_lbl != NULL && q_lbl != NULL && q_lbl[0] != '\0' && strcmp(cur_lbl, q_lbl) == 0) {
		id conn = object_getIvar(self, conn_ivar);
		has_conn = (conn != nil);
		if (conn != nil && [conn respondsToSelector:pub_sel]) {
			NSData *tok = ((NSData *(*)(id, SEL))objc_msgSend)(conn, pub_sel);
			has_tok = (tok != nil);
		}
	} else {
		dispatch_sync(q, ^{
			id conn = object_getIvar(self, conn_ivar);
			has_conn = (conn != nil);
			if (conn != nil && [conn respondsToSelector:pub_sel]) {
				NSData *tok = ((NSData *(*)(id, SEL))objc_msgSend)(conn, pub_sel);
				has_tok = (tok != nil);
			}
		});
	}
	t_in_ak_aps_probe--;

	if (rw_akd_aps_token_decide(false, true, true, has_conn, has_tok) == RW_APS_ACTION_PASSTHROUGH) {
		return orig_ak_public_aps_token != NULL ? orig_ak_public_aps_token(self, _cmd) : nil;
	}
	if (__atomic_fetch_add(&g_ak_aps_skip_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
		rw_log("redwood_store[akd]: _publicAPSToken fast-nil (conn=%d, skip 30s APSTokenPopulate wait)\n",
		    has_conn ? 1 : 0);
	}
	return nil;
}

/*
 * akd: -[AKAppleIDPushHelperService _shouldProcessPushMessage:withAccount:].
 * Suppress ONLY command == 100 (AKPushMessageCommandShowLoginCode) on non-SEP hardware
 * so ADIGenerateOTPCode (-45017 -> AKAnisetteError -8004) popup is eliminated while
 * FollowUp/device-list/PCS/circle pushes pass through untouched.
 */
static BOOL (*orig_ak_should_process_push)(id, SEL, id, id);
static uint32_t g_ak_push_suppress_log_cnt = 0;

static BOOL
hook_ak_should_process_push(id self, SEL _cmd, id message, id account)
{
	if (g_is_akd && message != nil) {
		SEL cmd_sel = sel_registerName("command");
		if ([message respondsToSelector:cmd_sel]) {
			uint64_t cmd = ((NSUInteger (*)(id, SEL))objc_msgSend)(message, cmd_sel);
			if (rw_ak_push_should_suppress_cmd(rw_anisette_configured_url() != nil, cmd)) {
				if (__atomic_fetch_add(&g_ak_push_suppress_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
					rw_log("nezha_store27[akd]: suppress 2FA login-code push cmd=%llu (non-SEP adid unavailable)\n",
					    (unsigned long long)cmd);
				}
				return NO;
			}
		}
	}
	BOOL (*orig_fn)(id, SEL, id, id) = __atomic_load_n(&orig_ak_should_process_push, __ATOMIC_ACQUIRE);
	return orig_fn != NULL ? orig_fn(self, _cmd, message, account) : NO;
}

/* Source: GIT-LINCC/nx789j-hakios-ios26 0ced619/404d307, NAC callback and framing. */
#define RW_NAC_SIGNER_CONF_PATH       "/private/var/nezha_store/nac_signer.conf"
#define RW_NAC_SIGNER_CONF_MAX_BYTES  512LL
#define RW_NAC_SIGNER_CONF_CACHE_MS   5000LL
#define RW_NAC_SIGNER_MAX_BODY_BYTES  (1024u * 1024u)
#define RW_NAC_SIGNER_MAX_REPLY_BYTES 32768u
#define RW_NAC_SIGNER_NONCE_MIN_LEN   8u
#define RW_NAC_SIGNER_NONCE_MAX_LEN   128u

#define RW_POSIX_MODE_IFMT            0170000u
#define RW_POSIX_MODE_IFREG           0100000u
#define RW_POSIX_MODE_IWGRP           0000020u
#define RW_POSIX_MODE_IROTH           0000004u
#define RW_POSIX_MODE_IWOTH           0000002u

static inline __attribute__((unused)) bool
rw_proc_wants_nac_signer_hooks(const char *proc)
{
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	return strcmp(proc, "Preferences") == 0 ||
	       strcmp(proc, "appleaccountd") == 0 ||
	       strcmp(proc, "accountsd") == 0 ||
	       strcmp(proc, "ind") == 0;
}

static inline __attribute__((unused)) bool
rw_proc_wants_signout_hooks(const char *proc)
{
	if (proc == NULL || proc[0] == '\0') {
		return false;
	}
	return strcmp(proc, "Preferences") == 0 ||
	       strcmp(proc, "appleaccountd") == 0;
}

static inline __attribute__((unused)) bool
rw_acd_should_allow_remove_override(const char *acct_type, const char *err_domain, long err_code)
{
	if (acct_type == NULL || err_domain == NULL) {
		return false;
	}
	return strcmp(acct_type, "com.apple.account.AppleAccount") == 0 &&
	       strcmp(err_domain, "com.apple.accounts") == 0 &&
	       err_code == 17L;
}

static inline __attribute__((unused)) bool
rw_aa_should_skip_absinthe_ex(bool anisette_enabled, bool has_completion, bool nac_bridge_active)
{
	if (nac_bridge_active) {
		return false;
	}
	return rw_aa_should_skip_absinthe(anisette_enabled, has_completion);
}

static inline __attribute__((unused)) bool
rw_cache_is_fresh(int64_t cached_at_ms, int64_t now_ms, int64_t ttl_ms)
{
	if (cached_at_ms <= 0LL || ttl_ms <= 0LL || now_ms < cached_at_ms) {
		return false;
	}
	return (now_ms - cached_at_ms) < ttl_ms;
}

typedef struct {
	bool bridge_enabled;
	bool diag_enabled;
	uint16_t port;
	uint32_t address;
	char nonce[RW_NAC_SIGNER_NONCE_MAX_LEN + 1u];
} rw_nac_signer_conf_t;

static inline __attribute__((unused)) bool
rw_nac_conf_validate_stat(uint32_t st_mode, uint32_t st_uid, int64_t st_size)
{
	if ((st_mode & RW_POSIX_MODE_IFMT) != RW_POSIX_MODE_IFREG) {
		return false;
	}
	if (st_uid != 0u) {
		return false;
	}
	if ((st_mode & (RW_POSIX_MODE_IWGRP | RW_POSIX_MODE_IWOTH)) != 0u) {
		return false;
	}
	if (st_size <= 0LL || st_size > RW_NAC_SIGNER_CONF_MAX_BYTES) {
		return false;
	}
	return true;
}

/* The Nezha host connection uses Wi-Fi; accept an explicitly configured
 * loopback or RFC1918 IPv4 peer while preserving the upstream nonce protocol. */
static inline __attribute__((unused)) bool
rw_nac_parse_endpoint(const char *val, size_t len, uint16_t *port_out, uint32_t *address_out)
{
    if (port_out != NULL) *port_out = 0u;
    if (address_out != NULL) *address_out = 0u;
    if (val == NULL || port_out == NULL || address_out == NULL || len < 9u || len > 21u) return false;
    const char *colon = (const char *)memchr(val, ':', len);
    if (colon == NULL) return false;
    size_t host_len = (size_t)(colon - val);
    size_t port_len = len - host_len - 1u;
    if (host_len == 0u || host_len > 15u || port_len == 0u || port_len > 5u) return false;
    char host[16];
    memcpy(host, val, host_len);
    host[host_len] = '\0';
    struct in_addr address;
    if (inet_pton(AF_INET, host, &address) != 1) return false;
    uint32_t ip = ntohl(address.s_addr);
    bool local = ip == 0x7f000001u || (ip >> 24) == 10u ||
        (ip >> 20) == 0xac1u || (ip >> 16) == 0xc0a8u;
    if (!local) return false;
    uint32_t port = 0u;
    for (size_t i = host_len + 1u; i < len; i++) {
        unsigned char c = (unsigned char)val[i];
        if (c < '0' || c > '9') return false;
        port = port * 10u + (uint32_t)(c - '0');
    }
    if (port == 0u || port > 65535u) return false;
    *port_out = (uint16_t)port;
    *address_out = address.s_addr;
    return true;
}

static inline __attribute__((unused)) bool
rw_nac_validate_nonce(const char *val, size_t len, char *out, size_t cap)
{
	if (out != NULL && cap > 0u) {
		out[0] = '\0';
	}
	if (val == NULL || out == NULL || cap <= RW_NAC_SIGNER_NONCE_MAX_LEN) {
		return false;
	}
	if (len < RW_NAC_SIGNER_NONCE_MIN_LEN || len > RW_NAC_SIGNER_NONCE_MAX_LEN) {
		return false;
	}
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)val[i];
		bool ok = (c >= '0' && c <= '9') ||
		    (c >= 'a' && c <= 'z') ||
		    (c >= 'A' && c <= 'Z') ||
		    c == '-' || c == '_' || c == '.';
		if (!ok) {
			out[0] = '\0';
			return false;
		}
		out[i] = (char)c;
	}
	out[len] = '\0';
	return true;
}

static inline __attribute__((unused)) bool
rw_nac_parse_bool_tok(const char *val, size_t len, bool *out_val)
{
	if (val == NULL || out_val == NULL || len == 0u || len > 5u) {
		return false;
	}
	if (len == 1u && val[0] == '1') {
		*out_val = true;
		return true;
	}
	if (len == 1u && val[0] == '0') {
		*out_val = false;
		return true;
	}
	char lo[8];
	for (size_t i = 0u; i < len; i++) {
		unsigned char c = (unsigned char)val[i];
		lo[i] = (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : (char)c;
	}
	lo[len] = '\0';
	if (strcmp(lo, "on") == 0 || strcmp(lo, "true") == 0 || strcmp(lo, "yes") == 0) {
		*out_val = true;
		return true;
	}
	if (strcmp(lo, "off") == 0 || strcmp(lo, "false") == 0 || strcmp(lo, "no") == 0) {
		*out_val = false;
		return true;
	}
	return false;
}

/*
 * Parse /private/var/nezha_store/nac_signer.conf:
 *   Supported key=value lines (comments start with '#', blank lines ignored):
 *     endpoint=127.0.0.1:<port>
 *     nonce=<8..128 safe ASCII token>
 *     diag=0|1|on|off|true|false
 *     enabled=0|1|on|off|true|false  (optional; defaults to enabled when endpoint+nonce present)
 *   Also accepts a single-line shorthand: "127.0.0.1:<port> <nonce>"
 *   Bridge activates ONLY when a valid loopback/RFC1918 IPv4 endpoint AND a valid nonce are both configured
 *   and enabled is not explicitly false. Any malformed endpoint/nonce disables bridge safely.
 */
static inline __attribute__((unused)) bool
rw_nac_signer_parse_conf(const char *raw, size_t raw_len, rw_nac_signer_conf_t *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (raw == NULL || raw_len == 0u || raw_len > (size_t)RW_NAC_SIGNER_CONF_MAX_BYTES) {
		return false;
	}
	bool has_endpoint = false;
	bool has_nonce = false;
	bool explicitly_disabled = false;
	bool invalid_bridge_field = false;
	uint16_t parsed_port = 0u;
	uint32_t parsed_address = 0u;
	char parsed_nonce[RW_NAC_SIGNER_NONCE_MAX_LEN + 1u];
	parsed_nonce[0] = '\0';

	size_t pos = 0u;
	while (pos < raw_len) {
		size_t line_start = pos;
		while (pos < raw_len && raw[pos] != '\n') {
			if (raw[pos] == '\0') {
				memset(out, 0, sizeof(*out));
				return false;
			}
			pos++;
		}
		size_t line_end = pos;
		if (pos < raw_len && raw[pos] == '\n') {
			pos++;
		}
		if (line_end > line_start && raw[line_end - 1u] == '\r') {
			line_end--;
		}
		while (line_start < line_end && (raw[line_start] == ' ' || raw[line_start] == '\t')) {
			line_start++;
		}
		while (line_end > line_start && (raw[line_end - 1u] == ' ' || raw[line_end - 1u] == '\t')) {
			line_end--;
		}
		if (line_start >= line_end || raw[line_start] == '#') {
			continue;
		}
		const char *line = raw + line_start;
		size_t llen = line_end - line_start;

		const char *eq = (const char *)memchr(line, '=', llen);
		if (eq != NULL) {
			size_t klen = (size_t)(eq - line);
			while (klen > 0u && (line[klen - 1u] == ' ' || line[klen - 1u] == '\t')) {
				klen--;
			}
			const char *val = eq + 1;
			size_t vlen = llen - (size_t)(val - line);
			while (vlen > 0u && (*val == ' ' || *val == '\t')) {
				val++;
				vlen--;
			}
			while (vlen > 0u && (val[vlen - 1u] == ' ' || val[vlen - 1u] == '\t')) {
				vlen--;
			}
			if (klen == 8u && memcmp(line, "endpoint", 8u) == 0) {
				if (rw_nac_parse_endpoint(val, vlen, &parsed_port, &parsed_address)) {
					has_endpoint = true;
				} else {
					invalid_bridge_field = true;
				}
			} else if (klen == 5u && memcmp(line, "nonce", 5u) == 0) {
				if (rw_nac_validate_nonce(val, vlen, parsed_nonce, sizeof(parsed_nonce))) {
					has_nonce = true;
				} else {
					invalid_bridge_field = true;
				}
			} else if (klen == 4u && memcmp(line, "diag", 4u) == 0) {
				bool dv = false;
				if (rw_nac_parse_bool_tok(val, vlen, &dv)) {
					out->diag_enabled = dv;
				}
			} else if (klen == 7u && memcmp(line, "enabled", 7u) == 0) {
				bool ev = false;
				if (rw_nac_parse_bool_tok(val, vlen, &ev)) {
					if (!ev) {
						explicitly_disabled = true;
					}
				} else {
					invalid_bridge_field = true;
				}
			}
		} else {
			/* Shorthand: "127.0.0.1:<port> <nonce>" */
			size_t sp = 0u;
			while (sp < llen && line[sp] != ' ' && line[sp] != '\t') {
				sp++;
			}
			if (sp == 0u || sp >= llen) {
				bool ev = false;
				if (rw_nac_parse_bool_tok(line, llen, &ev) && !ev) {
					explicitly_disabled = true;
				} else {
					invalid_bridge_field = true;
				}
				continue;
			}
			size_t nstart = sp;
			while (nstart < llen && (line[nstart] == ' ' || line[nstart] == '\t')) {
				nstart++;
			}
			if (rw_nac_parse_endpoint(line, sp, &parsed_port, &parsed_address) &&
			    rw_nac_validate_nonce(line + nstart, llen - nstart, parsed_nonce, sizeof(parsed_nonce))) {
				has_endpoint = true;
				has_nonce = true;
			} else {
				invalid_bridge_field = true;
			}
		}
	}

	if (!explicitly_disabled && !invalid_bridge_field && has_endpoint && has_nonce) {
		out->bridge_enabled = true;
		out->port = parsed_port;
		out->address = parsed_address;
		memcpy(out->nonce, parsed_nonce, strlen(parsed_nonce) + 1u);
	}
	return out->bridge_enabled || out->diag_enabled;
}

/*
 * Stage 1 AAAbsintheSigner diagnostic observer + optional loopback NAC signer bridge
 * (Preferences / appleaccountd only). Default OFF: activates only when root-owned
 * /private/var/nezha_store/nac_signer.conf explicitly configures a loopback/RFC1918 endpoint + nonce.
 * Never logs account identifiers, passwords, nonces, request bodies, or raw signatures.
 */
static pthread_mutex_t g_nac_conf_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_nac_conf_cached_at_ms = 0LL;
static rw_nac_signer_conf_t g_nac_conf_cache;
static pthread_mutex_t g_nac_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static rw_backoff_state_t g_nac_cb = { 0u, 0LL };
static uint64_t g_nac_req_seq = 0ULL;
static uint32_t g_nac_diag_log_cnt = 0;

static void
rw_read_cached_nac_conf(rw_nac_signer_conf_t *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	int64_t now_ms = rw_monotonic_ms();
	pthread_mutex_lock(&g_nac_conf_mu);
	if (rw_cache_is_fresh(g_nac_conf_cached_at_ms, now_ms, RW_NAC_SIGNER_CONF_CACHE_MS)) {
		*out = g_nac_conf_cache;
		pthread_mutex_unlock(&g_nac_conf_mu);
		return;
	}
	pthread_mutex_unlock(&g_nac_conf_mu);

	rw_nac_signer_conf_t parsed;
	memset(&parsed, 0, sizeof(parsed));
	int fd = rw_open_retry(RW_NAC_SIGNER_CONF_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd < 0 && errno != ENOENT) {
		static uint32_t read_error_count;
		int read_errno = errno;
		if (__atomic_fetch_add(&read_error_count, 1u, __ATOMIC_RELAXED) < 4u) {
			rw_log("nezha_store27[%s]: NAC config read failed uid=%u gid=%u errno=%d\n",
			       g_proc, (unsigned)getuid(), (unsigned)getgid(), read_errno);
		}
	}
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 &&
		    rw_nac_conf_validate_stat((uint32_t)st.st_mode, (uint32_t)st.st_uid, (int64_t)st.st_size)) {
			char raw[RW_NAC_SIGNER_CONF_MAX_BYTES + 1];
			ssize_t n;
			do {
				n = read(fd, raw, (size_t)RW_NAC_SIGNER_CONF_MAX_BYTES);
			} while (n < 0 && errno == EINTR);
			if (n > 0) {
				raw[n] = '\0';
				(void)rw_nac_signer_parse_conf(raw, (size_t)n, &parsed);
			}
		}
		close(fd);
	}

	pthread_mutex_lock(&g_nac_conf_mu);
	g_nac_conf_cached_at_ms = now_ms;
	g_nac_conf_cache = parsed;
	*out = parsed;
	pthread_mutex_unlock(&g_nac_conf_mu);
}

static bool
rw_nac_read_all(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	size_t off = 0u;
	while (off < len) {
		ssize_t nr = read(fd, p + off, len - off);
		if (nr < 0 && errno == EINTR) {
			continue;
		}
		if (nr <= 0) {
			return false;
		}
		off += (size_t)nr;
	}
	return true;
}

static bool
rw_nac_write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0u;
	while (off < len) {
		ssize_t nw = write(fd, p + off, len - off);
		if (nw < 0 && errno == EINTR) {
			continue;
		}
		if (nw <= 0) {
			return false;
		}
		off += (size_t)nw;
	}
	return true;
}

static NSData *
rw_nac_bridge_sign(const rw_nac_signer_conf_t *conf, NSData *body)
{
	if (conf == NULL || !conf->bridge_enabled || conf->port == 0u || conf->nonce[0] == '\0' ||
	    body == nil || body.length == 0u || body.length > RW_NAC_SIGNER_MAX_BODY_BYTES) {
		return nil;
	}
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return nil;
	}
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
		close(fd);
		return nil;
	}

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_len = sizeof(addr);
	addr.sin_family = AF_INET;
	addr.sin_port = htons(conf->port);
	addr.sin_addr.s_addr = conf->address;

	int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
	if (rc != 0) {
		if (errno != EINPROGRESS) {
			close(fd);
			return nil;
		}
		struct pollfd pfd;
		pfd.fd = fd;
		pfd.events = POLLOUT;
		pfd.revents = 0;
		int pr;
		do {
			pr = poll(&pfd, 1, 2000);
		} while (pr < 0 && errno == EINTR);
		int so_err = 0;
		socklen_t so_len = sizeof(so_err);
		if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
			close(fd);
			return nil;
		}
	}
	if (fcntl(fd, F_SETFL, flags) != 0) {
		close(fd);
		return nil;
	}
	struct timeval snd_tv = { 5, 0 };
	struct timeval rcv_tv = { 45, 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));

	uint64_t req_id = __atomic_add_fetch(&g_nac_req_seq, 1ULL, __ATOMIC_RELAXED);
	NSString *nonceStr = [NSString stringWithUTF8String:conf->nonce];
	NSString *bodyEnc = [body base64EncodedStringWithOptions:0];
	if (nonceStr == nil || bodyEnc == nil) {
		close(fd);
		return nil;
	}
	NSDictionary *reqObj = @{
		@"op": @"nac-sign",
		@"nonce": nonceStr,
		@"request": @(req_id),
		@"body": bodyEnc,
	};
	NSData *wireReq = [NSJSONSerialization dataWithJSONObject:reqObj options:0 error:nil];
	if (wireReq == nil || wireReq.length == 0u || wireReq.length > 1500000u) {
		close(fd);
		return nil;
	}
	uint32_t reqLenNet = htonl((uint32_t)wireReq.length);
	if (!rw_nac_write_all(fd, &reqLenNet, sizeof(reqLenNet)) ||
	    !rw_nac_write_all(fd, wireReq.bytes, wireReq.length)) {
		close(fd);
		return nil;
	}

	uint32_t repLenNet = 0u;
	if (!rw_nac_read_all(fd, &repLenNet, sizeof(repLenNet))) {
		close(fd);
		return nil;
	}
	uint32_t repLen = ntohl(repLenNet);
	if (repLen == 0u || repLen > RW_NAC_SIGNER_MAX_REPLY_BYTES) {
		close(fd);
		return nil;
	}
	NSMutableData *wireRep = [NSMutableData dataWithLength:repLen];
	if (wireRep == nil || !rw_nac_read_all(fd, wireRep.mutableBytes, repLen)) {
		close(fd);
		return nil;
	}
	close(fd);

	id parsed = [NSJSONSerialization JSONObjectWithData:wireRep options:0 error:nil];
	if (![parsed isKindOfClass:[NSDictionary class]]) {
		return nil;
	}
	NSDictionary *rep = (NSDictionary *)parsed;
	id repNonce = rep[@"nonce"];
	id repReq = rep[@"request"];
	id repSig = rep[@"signature"];
	if (![repNonce isKindOfClass:[NSString class]] || ![(NSString *)repNonce isEqualToString:nonceStr] ||
	    ![repReq isKindOfClass:[NSNumber class]] || [(NSNumber *)repReq unsignedLongLongValue] != req_id ||
	    ![repSig isKindOfClass:[NSString class]] || [(NSString *)repSig length] == 0u) {
		return nil;
	}
	NSData *outSig = [[NSData alloc] initWithBase64EncodedString:(NSString *)repSig options:0];
	if (outSig == nil || outSig.length == 0u || outSig.length > 16384u) {
		return nil;
	}
	return outSig;
}

static void (*orig_aa_absinthe_signer_sig)(id, SEL, NSData *, void (^)(NSData *, NSError *));
static void
hook_aa_absinthe_signer_sig(id self, SEL _cmd, NSData *data, void (^completion)(NSData *, NSError *))
{
	void (*orig_fn)(id, SEL, NSData *, void (^)(NSData *, NSError *)) =
	    __atomic_load_n(&orig_aa_absinthe_signer_sig, __ATOMIC_ACQUIRE);
	rw_nac_signer_conf_t conf;
	rw_read_cached_nac_conf(&conf);
	bool diag = conf.diag_enabled || g_store_verbose;
	size_t in_len = [data isKindOfClass:[NSData class]] ? (size_t)data.length : 0u;

	if (!rw_proc_wants_nac_signer_hooks(g_proc) && rw_anisette_configured_url() != nil && completion != nil) {
		if (diag && __atomic_fetch_add(&g_nac_diag_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
			rw_log("nezha_store27[%s]: AAAbsintheSigner non-NAC daemon -> 0ms fast-nil (no 770s deadlock, in_len=%zu)\n",
			    g_proc, in_len);
		}
		void (^cb)(NSData *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil, nil);
		});
		return;
	}

	if (conf.bridge_enabled && completion != nil &&
	    [data isKindOfClass:[NSData class]] && in_len > 0u && in_len <= RW_NAC_SIGNER_MAX_BODY_BYTES &&
	    !rw_cb_is_open(&g_nac_cb_mu, &g_nac_cb)) {
		void (^cb)(NSData *, NSError *) = [completion copy];
		NSData *bodyCopy = [data copy];
		rw_nac_signer_conf_t confCopy = conf;
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			@autoreleasepool {
				NSData *outSig = rw_nac_bridge_sign(&confCopy, bodyCopy);
				if (outSig != nil) {
					rw_cb_ok(&g_nac_cb_mu, &g_nac_cb);
					if (__atomic_fetch_add(&g_nac_diag_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
						rw_log("nezha_store27[%s]: AAAbsintheSigner bridge OK (in_len=%zu out_len=%lu)\n",
						    g_proc, in_len, (unsigned long)outSig.length);
					}
					cb(outSig, nil);
					return;
				}
				rw_cb_fail(&g_nac_cb_mu, &g_nac_cb, 2000LL, 15000LL);
				if (__atomic_fetch_add(&g_nac_diag_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
					rw_log("nezha_store27[%s]: AAAbsintheSigner bridge unavailable/timeout -> fast-nil (no orig Absinthe deadlock, in_len=%zu)\n",
					    g_proc, in_len);
				}
				cb(nil, nil);
			}
		});
		return;
	}

	if (rw_anisette_configured_url() != nil && completion != nil) {
		if (__atomic_fetch_add(&g_nac_diag_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
			rw_log("nezha_store27[%s]: AAAbsintheSigner bridge skipped/cb-open -> fast-nil (in_len=%zu enabled=%d)\n",
			    g_proc, in_len, conf.bridge_enabled ? 1 : 0);
		}
		void (^cb)(NSData *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil, nil);
		});
		return;
	}

	if (diag && completion != nil && orig_fn != NULL) {
		void (^orig_cb)(NSData *, NSError *) = [completion copy];
		orig_fn(self, _cmd, data, ^(NSData *sigOut, NSError *errOut) {
			if (__atomic_fetch_add(&g_nac_diag_log_cnt, 1, __ATOMIC_RELAXED) < 16) {
				const char *edom = (errOut != nil && errOut.domain != nil && errOut.domain.UTF8String != NULL)
				    ? errOut.domain.UTF8String : "none";
				long ecode = errOut != nil ? (long)errOut.code : 0L;
				unsigned long slen = [sigOut isKindOfClass:[NSData class]] ? (unsigned long)sigOut.length : 0UL;
				rw_log("nezha_store27[%s]: AAAbsintheSigner orig done (in_len=%zu sig_len=%lu err=%s:%ld)\n",
				    g_proc, in_len, slen, edom, ecode);
			}
			orig_cb(sigOut, errOut);
		});
		return;
	}

	if (orig_fn != NULL) {
		orig_fn(self, _cmd, data, completion);
	}
}

/*
 * Phase B: Clean Settings Sign-Out & Fast Sign-In hooks (adapted from GIT-LINCC/nx789j-hakios-ios26
 * & tiann/iauth src/auth_compat.mm). Non-SEP iOS 27 has no MobileActivation UCRT/FMIP activation lock
 * or backupd; without AAUIDeviceLocatorService.isEnabled=NO, Settings Sign-Out fails immediately with
 * AAUITheftAndLossErrorDomain -13001 / MobileActivation -6 / com.apple.appleaccount -2.
 */
static void (*orig_aa_so_start)(id, SEL, id, id);
static void
hook_aa_so_start(id self, SEL _cmd, id acct, id comp)
{
	rw_log("nezha_store27[%s]: SignOut signOutAppleAccount:start\n", g_proc);
	void (^origCb)(BOOL, NSError *) = [comp copy];
	void (^wrap)(BOOL, NSError *) = ^(BOOL ok, NSError *err) {
		const char *edom = (err != nil && err.domain != nil && err.domain.UTF8String != NULL)
		    ? err.domain.UTF8String : "none";
		rw_log("nezha_store27[%s]: SignOut signOutAppleAccount:done ok=%d err=%s:%ld\n",
		    g_proc, ok ? 1 : 0, edom, err != nil ? (long)err.code : 0L);
		if (origCb != nil) {
			origCb(ok, err);
		}
	};
	void (*orig_fn)(id, SEL, id, id) = __atomic_load_n(&orig_aa_so_start, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, acct, wrap);
	}
}

static void (*orig_aaui_completed_restore)(id, SEL, id);
static void
hook_aaui_completed_restore(id self, SEL _cmd, id comp)
{
	(void)self;
	(void)_cmd;
	rw_log("nezha_store27[%s]: SignOut _completedRestoreFromiCloud -> YES (no backupd)\n", g_proc);
	void (^cb)(BOOL) = comp;
	if (cb != nil) {
		cb(YES);
	}
}

static void (*orig_aaui_conv_completed_restore)(id, SEL, id);
static void
hook_aaui_conv_completed_restore(id self, SEL _cmd, id comp)
{
	(void)self;
	(void)_cmd;
	rw_log("nezha_store27[%s]: SignOut conv._completedRestoreFromiCloud -> YES\n", g_proc);
	void (^cb)(BOOL) = comp;
	if (cb != nil) {
		cb(YES);
	}
}

static BOOL (*orig_aaui_dls_state_known)(id, SEL);
static uint32_t g_dls_known_log_cnt = 0u;
static BOOL
hook_aaui_dls_state_known(id self, SEL _cmd)
{
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_aaui_dls_state_known, __ATOMIC_ACQUIRE);
	BOOL orig = (orig_fn != NULL) ? orig_fn(self, _cmd) : NO;
	if (!orig && __atomic_fetch_add(&g_dls_known_log_cnt, 1u, __ATOMIC_RELAXED) < 6u) {
		rw_log("nezha_store27[%s]: AAUIDeviceLocatorService.isStateKnown orig=0 -> YES\n", g_proc);
	}
	return YES;
}

static BOOL (*orig_aaui_dls_enabled)(id, SEL);
static uint32_t g_dls_en_log_cnt = 0u;
static BOOL
hook_aaui_dls_enabled(id self, SEL _cmd)
{
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_aaui_dls_enabled, __ATOMIC_ACQUIRE);
	BOOL en = (orig_fn != NULL) ? orig_fn(self, _cmd) : NO;
	if (__atomic_fetch_add(&g_dls_en_log_cnt, 1u, __ATOMIC_RELAXED) < 6u) {
		rw_log("nezha_store27[%s]: AAUIDeviceLocatorService.isEnabled orig=%d -> NO\n",
		    g_proc, en ? 1 : 0);
	}
	return NO;
}

static BOOL (*orig_aa_better_signout)(id, SEL);
static BOOL
hook_aa_better_signout(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

static BOOL (*orig_aaui_signout_redesign)(id, SEL);
static BOOL
hook_aaui_signout_redesign(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

static id (*orig_aaui_so_dataclass_opts)(id, SEL);
static id
hook_aaui_so_dataclass_opts(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return @{};
}

static BOOL (*orig_acd_can_remove)(id, SEL, id, id, NSError *__autoreleasing *);
static BOOL
hook_acd_can_remove(id self, SEL _cmd, id account, id store, NSError *__autoreleasing *error)
{
	NSError *localErr = nil;
	BOOL (*orig_fn)(id, SEL, id, id, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_acd_can_remove, __ATOMIC_ACQUIRE);
	BOOL ok = (orig_fn != NULL) ? orig_fn(self, _cmd, account, store, &localErr) : YES;
	if (!ok && localErr != nil) {
		const char *acctTypeC = NULL;
		if (account != nil && [account respondsToSelector:sel_registerName("accountType")]) {
			id at = ((id (*)(id, SEL))objc_msgSend)(account, sel_registerName("accountType"));
			if (at != nil && [at respondsToSelector:sel_registerName("identifier")]) {
				id ident = ((id (*)(id, SEL))objc_msgSend)(at, sel_registerName("identifier"));
				if ([ident isKindOfClass:[NSString class]]) {
					acctTypeC = [(NSString *)ident UTF8String];
				}
			}
		}
		const char *domC = (localErr.domain != nil) ? localErr.domain.UTF8String : NULL;
		long code = (long)localErr.code;
		if (rw_acd_should_allow_remove_override(acctTypeC, domC, code)) {
			rw_log("nezha_store27[%s]: ACDAccountNotifier.canRemoveAccount override AppleAccount ACErrorDeniedByPlugin(17) -> YES\n",
			    g_proc);
			if (error != NULL) {
				*error = nil;
			}
			return YES;
		}
	}
	if (error != NULL) {
		*error = localErr;
	}
	return ok;
}

static double (*orig_ids_signin_timeout)(id, SEL);
static double
hook_ids_signin_timeout(id self, SEL _cmd)
{
	double (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ids_signin_timeout, __ATOMIC_ACQUIRE);
	double orig = (orig_fn != NULL) ? orig_fn(self, _cmd) : 5.0;
	return (orig > 5.0 || orig <= 0.0) ? 5.0 : orig;
}

static void (*orig_ids_signin_cred)(id, SEL, id, id, unsigned long long, BOOL, id);
static void
hook_ids_signin_cred(id self, SEL _cmd, id user, id cred, unsigned long long svc, BOOL waitReg, id comp)
{
	if (waitReg) {
		rw_log("nezha_store27[%s]: IDSSignInController svc=%llu waitReg=1 -> NO\n", g_proc, svc);
	}
	void (*orig_fn)(id, SEL, id, id, unsigned long long, BOOL, id) =
	    __atomic_load_n(&orig_ids_signin_cred, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, user, cred, svc, NO, comp);
	}
}

static void (*orig_ids_signin_user)(id, SEL, id, unsigned long long, BOOL, id);
static void
hook_ids_signin_user(id self, SEL _cmd, id user, unsigned long long svc, BOOL waitReg, id comp)
{
	if (waitReg) {
		rw_log("nezha_store27[%s]: IDSSignInController(noCred) svc=%llu waitReg=1 -> NO\n", g_proc, svc);
	}
	void (*orig_fn)(id, SEL, id, unsigned long long, BOOL, id) =
	    __atomic_load_n(&orig_ids_signin_user, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd, user, svc, NO, comp);
	}
}

/*
 * AppleAccount (Preferences / appleaccountd / accountsd):
 * 23G90 -[AADeviceProvisioningSession deviceProvisioningInfo] (0x1b953417c) calls static
 * CoreADI _qi864985u0 in-process and returns @{@"mid_data": b64NSString, @"otp_data": b64NSString}
 * consumed by addProvisioningInfoToURLRequest:sendEmptyValues: (X-Apple-MD-M / X-Apple-MD) and
 * addProvisioningInfoToAARequest:withFallback:. Relay paired GSA MID/OTP when opt-in enabled.
 */
static NSDictionary *(*orig_aa_dev_prov_info)(id, SEL);
static uint32_t g_aa_prov_log_cnt = 0;

static NSDictionary *
hook_aa_dev_prov_info(id self, SEL _cmd)
{
	bool enabled = (rw_anisette_configured_url() != nil);
	if (!enabled) {
		return orig_aa_dev_prov_info != NULL ? orig_aa_dev_prov_info(self, _cmd) : nil;
	}
	Class cls = object_getClass(self);
	Ivar dsid_ivar = cls != Nil ? class_getInstanceVariable(cls, "_dsid") : NULL;
	bool has_dsid_ivar = (dsid_ivar != NULL && ivar_getOffset(dsid_ivar) > 0);
	bool dsid_nonnil = has_dsid_ivar ? (object_getIvar(self, dsid_ivar) != nil) : true;
	if (has_dsid_ivar && !dsid_nonnil) {
		return nil;
	}
	NSDictionary *hdrs = rw_fetch_anisette_headers();
	NSString *mid = [hdrs[@"X-Apple-I-MD-M"] isKindOfClass:[NSString class]] ? hdrs[@"X-Apple-I-MD-M"] : nil;
	NSString *otp = [hdrs[@"X-Apple-I-MD"] isKindOfClass:[NSString class]] ? hdrs[@"X-Apple-I-MD"] : nil;
	rw_aa_prov_action_t act = rw_aa_dev_prov_decide(enabled, has_dsid_ivar, dsid_nonnil,
	    mid != nil ? (size_t)mid.length : 0, otp != nil ? (size_t)otp.length : 0);
	if (act == RW_AA_PROV_NIL_NO_DSID) {
		return nil;
	}
	if (act == RW_AA_PROV_RELAY_DICT) {
		if (__atomic_fetch_add(&g_aa_prov_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
			rw_log("redwood_store[%s]: AADeviceProvisioningSession relay OK (mid_len=%lu otp_len=%lu)\n",
			    g_proc, (unsigned long)mid.length, (unsigned long)otp.length);
		}
		return @{
			@"mid_data": mid,
			@"otp_data": otp,
		};
	}
	return orig_aa_dev_prov_info != NULL ? orig_aa_dev_prov_info(self, _cmd) : nil;
}

/*
 * AppleAccount (Preferences / appleaccountd / accountsd):
 * 23G90 -[AAURLSessionContext _additionalAbsintheHeadersForData:withFlowID:completion:] (0x1b950dfd0)
 * runs in-process static NAC _KxmB0CKvgWt (fails -42184) and its callback (0x1b950e0b8) injects
 * poison header X-MMe-Nas-E: -42184. Caller's completion block_invoke_2 (0x1b950de68) calls
 * dispatch_sync(self->_signingQueue, ...), so invoke completion(nil, nil) asynchronously to
 * guarantee zero deadlock while cleanly omitting X-MMe-Nas-E.
 */
static void (*orig_aa_absinthe_hdrs)(id, SEL, id, id, void (^)(NSDictionary *, NSError *));
static uint32_t g_aa_absinthe_log_cnt = 0;

static void
hook_aa_absinthe_hdrs(id self, SEL _cmd, id data, id flowID, void (^completion)(NSDictionary *, NSError *))
{
	bool nac_bridge_active = false;
	if (rw_proc_wants_nac_signer_hooks(g_proc)) {
		rw_nac_signer_conf_t nac_conf;
		rw_read_cached_nac_conf(&nac_conf);
		nac_bridge_active = nac_conf.bridge_enabled;
	}
	if (rw_aa_should_skip_absinthe_ex(rw_anisette_configured_url() != nil, completion != nil, nac_bridge_active)) {
		if (__atomic_fetch_add(&g_aa_absinthe_log_cnt, 1, __ATOMIC_RELAXED) < 4) {
			rw_log("redwood_store[%s]: AAURLSessionContext skip local Absinthe (omit X-MMe-Nas-E)\n",
			    g_proc);
		}
		void (^cb)(NSDictionary *, NSError *) = [completion copy];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			cb(nil, nil);
		});
		return;
	}
	if (orig_aa_absinthe_hdrs != NULL) {
		orig_aa_absinthe_hdrs(self, _cmd, data, flowID, completion);
	}
}

/* Non-PII diagnostic for Preferences AALoginAccountResponse >= 400 & AALoginAccountRequest header keys */
typedef id (*rw_aa_login_resp_init_fn_t)(__attribute__((ns_consumed)) id, SEL, id, id) __attribute__((ns_returns_retained));
static rw_aa_login_resp_init_fn_t orig_aa_login_resp_init;
static volatile uint32_t g_aa_login_diag_cnt = 0u;

__attribute__((ns_returns_retained))
static id
hook_aa_login_resp_init(__attribute__((ns_consumed)) id self, SEL _cmd, id httpResp, id data)
{
	id obj = orig_aa_login_resp_init != NULL ? orig_aa_login_resp_init(self, _cmd, httpResp, data) : nil;
	if (g_is_preferences && __atomic_fetch_add(&g_aa_login_diag_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
		long code = -1;
		const char *path = "?";
		if ([httpResp isKindOfClass:[NSHTTPURLResponse class]]) {
			NSHTTPURLResponse *hr = (NSHTTPURLResponse *)httpResp;
			code = (long)hr.statusCode;
			if (hr.URL.path != nil) path = hr.URL.path.UTF8String;
		}
		size_t dlen = [data isKindOfClass:[NSData class]] ? (size_t)[(NSData *)data length] : 0u;
		char bodyDiag[256] = "";
		if ([data isKindOfClass:[NSData class]] && dlen > 0 && dlen <= 32768) {
			id parsed = [NSPropertyListSerialization propertyListWithData:(NSData *)data options:0 format:NULL error:nil];
			if (parsed == nil) {
				parsed = [NSJSONSerialization JSONObjectWithData:(NSData *)data options:0 error:nil];
			}
			if ([parsed isKindOfClass:[NSDictionary class]]) {
				NSDictionary *d = (NSDictionary *)parsed;
				id st = d[@"status"];
				id sm = d[@"status-message"] ?: d[@"message"] ?: d[@"localizedError"] ?: d[@"error"] ?: d[@"title"];
				NSMutableString *ks = [NSMutableString string];
				for (id k in d) {
					if (ks.length > 0) [ks appendString:@","];
					if (ks.length > 100) break;
					[ks appendFormat:@"%@", k];
				}
				snprintf(bodyDiag, sizeof(bodyDiag), "st=%s msg=%.80s keys=[%.100s]",
				    st != nil ? [[st description] UTF8String] : "-",
				    [sm isKindOfClass:[NSString class]] ? [(NSString *)sm UTF8String] : "-",
				    ks.UTF8String);
			} else if (code >= 400) {
				NSString *txt = [[NSString alloc] initWithData:(NSData *)data encoding:NSUTF8StringEncoding];
				if (txt != nil) {
					snprintf(bodyDiag, sizeof(bodyDiag), "raw=%.120s", txt.UTF8String);
				}
			}
		}
		NSMutableString *rh = [NSMutableString string];
		if ([httpResp isKindOfClass:[NSHTTPURLResponse class]]) {
			NSDictionary *ah = ((NSHTTPURLResponse *)httpResp).allHeaderFields;
			for (id hk in ah) {
				NSString *ks2 = [hk isKindOfClass:[NSString class]] ? (NSString *)hk : [hk description];
				NSString *kl = [ks2 lowercaseString];
				if ([kl containsString:@"cookie"] || [kl containsString:@"token"] || [kl containsString:@"auth"]) {
					continue;
				}
				id hv = ah[hk];
				NSString *vs = [hv isKindOfClass:[NSString class]] ? (NSString *)hv : [hv description];
				if (rh.length > 0) [rh appendString:@";"];
				if (rh.length > 220) break;
				[rh appendFormat:@"%@=%.40s", ks2, vs.UTF8String ?: ""];
			}
		}
		rw_log("nezha_store27[Preferences]: AALoginAccountResponse path=%s http=%ld len=%zu %s rhdr=[%.220s]\n",
		    path, code, dlen, bodyDiag, rh.UTF8String);
	}
	return obj;
}

static id (*orig_aa_login_req_urlreq)(id, SEL);
static volatile uint32_t g_aa_req_diag_cnt = 0u;
static id
hook_aa_login_req_urlreq(id self, SEL _cmd)
{
	id req = orig_aa_login_req_urlreq != NULL ? orig_aa_login_req_urlreq(self, _cmd) : nil;
	rw_gsa_apply_paired_aa_request(req);
	if (g_is_preferences && [req isKindOfClass:[NSURLRequest class]] &&
	    __atomic_fetch_add(&g_aa_req_diag_cnt, 1u, __ATOMIC_RELAXED) < 6u) {
		NSURLRequest *r = (NSURLRequest *)req;
		NSDictionary *hdrs = r.allHTTPHeaderFields;
		NSMutableString *ks = [NSMutableString string];
		for (id k in hdrs) {
			if (ks.length > 0) [ks appendString:@","];
			if (ks.length > 200) break;
			[ks appendFormat:@"%@", k];
		}
		NSString *ci = hdrs[@"X-MMe-Client-Info"];
		NSString *auth = hdrs[@"Authorization"];
		char authScheme[80] = "-";
		if ([auth isKindOfClass:[NSString class]] && auth.length > 0) {
			NSRange sp = [auth rangeOfString:@" "];
			NSString *pref = (sp.location != NSNotFound) ? [auth substringToIndex:sp.location] : @"raw";
			char basicInfo[48] = "";
			if (sp.location != NSNotFound && [pref isEqualToString:@"Basic"] && sp.location + 1u < auth.length) {
				NSString *b64 = [auth substringFromIndex:sp.location + 1u];
				NSData *dec = [[NSData alloc] initWithBase64EncodedString:b64 options:NSDataBase64DecodingIgnoreUnknownCharacters];
				if (dec != nil && dec.length > 0u) {
					const unsigned char *bytes = (const unsigned char *)dec.bytes;
					size_t total = (size_t)dec.length;
					const unsigned char *colon = (const unsigned char *)memchr(bytes, ':', total);
					if (colon != NULL) {
						size_t ulen = (size_t)(colon - bytes);
						size_t plen = total - ulen - 1u;
						const unsigned char *pbytes = colon + 1;
						const char *pkind = "other";
						if (plen >= 5u && memcmp(pbytes, "AQAAA", 5u) == 0) pkind = "aqaaa";
						else if (plen >= 4u && memcmp(pbytes, "PET-", 4u) == 0) pkind = "pet";
						else if (plen < 64u) pkind = "short";
						snprintf(basicInfo, sizeof(basicInfo), "/u=%zu,p=%zu:%s", ulen, plen, pkind);
					}
				}
			}
			snprintf(authScheme, sizeof(authScheme), "%.16s(%lu)%s", pref.UTF8String ?: "?", (unsigned long)auth.length, basicInfo);
		}
		NSMutableString *bkeys = [NSMutableString string];
		if (r.HTTPBody.length > 0 && r.HTTPBody.length <= 16384) {
			id bp = [NSPropertyListSerialization propertyListWithData:r.HTTPBody options:0 format:NULL error:nil];
			if ([bp isKindOfClass:[NSDictionary class]]) {
				for (id bk in (NSDictionary *)bp) {
					if (bkeys.length > 0) [bkeys appendString:@","];
					if (bkeys.length > 140) break;
					[bkeys appendFormat:@"%@", bk];
				}
			}
		}
		NSString *udid = hdrs[@"Device-UDID"];
		NSString *devId = hdrs[@"X-Mme-Device-Id"];
		rw_log("nezha_store27[Preferences]: AALoginAccountRequest url=%s%s body=%lu auth=%s udid_len=%lu devid_len=%lu bkeys=[%.140s] hdr_keys=[%.200s] ci=%.90s\n",
		    r.URL.host ? r.URL.host.UTF8String : "?",
		    r.URL.path ? r.URL.path.UTF8String : "?",
		    (unsigned long)r.HTTPBody.length,
		    authScheme,
		    (unsigned long)([udid isKindOfClass:[NSString class]] ? udid.length : 0),
		    (unsigned long)([devId isKindOfClass:[NSString class]] ? devId.length : 0),
		    bkeys.UTF8String,
		    ks.UTF8String,
		    [ci isKindOfClass:[NSString class]] ? ci.UTF8String : "-");
	}
	return req;
}

typedef void (*rw_aa_get_hdrs_fn_t)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *));
static rw_aa_get_hdrs_fn_t orig_aa_session_ctx_get_headers = NULL;
static volatile uint32_t g_aa_wire_diag_cnt = 0u;

static NSUInteger
rw_diag_hdr_len(NSDictionary *dict, NSString *name)
{
	if (![dict isKindOfClass:[NSDictionary class]] || name == nil) return 0u;
	id v = rw_srp_header_value(dict, name);
	return [v isKindOfClass:[NSString class]] ? [(NSString *)v length] : 0u;
}

static void (*orig_ak_session_get_headers)(id, SEL, id, id, id, void (^)(BOOL, NSDictionary *)) = NULL;
static void (*orig_ak_session_get_req_or_headers)(id, SEL, id, id, id, void (^)(BOOL, id, id)) = NULL;
static id (*orig_ak_session_appleid_headers_for_req)(id, SEL, id) = NULL;
static void (*orig_ak_session_appleid_headers_for_req_cb)(id, SEL, id, void (^)(NSDictionary *, NSError *)) = NULL;
static id (*orig_nsurlconn_init_req_del)(__attribute__((ns_consumed)) id, SEL, id, id) __attribute__((ns_returns_retained)) = NULL;
static id (*orig_nsurlconn_init_req_del_start)(__attribute__((ns_consumed)) id, SEL, id, id, BOOL) __attribute__((ns_returns_retained)) = NULL;
static BOOL (*orig_ids_phone_cert_supported)(id, SEL) = NULL;
static volatile uint32_t g_ids_phone_skip_log_cnt = 0u;
static id (*orig_about_model_region_str)(id, SEL) = NULL;
static id (*orig_about_reg_model_str)(id, SEL) = NULL;
static void (*orig_about_add_key_val)(id, SEL, id, id, id, BOOL) = NULL;
static void (*orig_about_set_val_for_key)(id, SEL, id, id) = NULL;
static id (*orig_about_val_for_spec)(id, SEL, id) = NULL;
static volatile int g_pref_about_done = 0;
static volatile uint32_t g_about_fill_log_cnt = 0u;
static id (*orig_rui_sanitize_data)(id, SEL, id, NSError *__autoreleasing *) = NULL;
static volatile uint32_t g_rui_diag_log_cnt = 0u;
typedef id (*rw_xml_init_data_fn_t)(__attribute__((ns_consumed)) id, SEL, id) __attribute__((ns_returns_retained));
static rw_xml_init_data_fn_t orig_nsxml_init_data = NULL;
static volatile uint32_t g_nsxml_diag_log_cnt = 0u;
static BOOL (*orig_mb_prebuddy_will_change)(id, SEL, id, int, id, id) = NULL;
static void (*orig_mb_prebuddy_did_perform)(id, SEL, id, id) = NULL;
static BOOL (*orig_mb_prebuddy_should_update)(id, SEL, id) = NULL;
static void (*orig_mb_prebuddy_update_fu)(id, SEL) = NULL;
static void (*orig_mb_prebuddy_mgr_cancel)(id, SEL) = NULL;
static void (*orig_mb_prebuddy_mgr_update)(id, SEL) = NULL;
static id (*orig_mb_conn_send_sync)(id, SEL, id, NSError *__autoreleasing *) = NULL;
static id (*orig_mb_mgr_restore_state)(id, SEL) = NULL;
static id (*orig_mb_mgr_restore_state_err)(id, SEL, NSError *__autoreleasing *) = NULL;
static id (*orig_mb_mgr_backup_state)(id, SEL) = NULL;
static id (*orig_mb_mgr_backup_state_err)(id, SEL, NSError *__autoreleasing *) = NULL;
static BOOL (*orig_mb_mgr_is_backup_enabled)(id, SEL) = NULL;
static id (*orig_mb_mgr_date_last_backup)(id, SEL) = NULL;
static id (*orig_mb_mgr_date_last_backup_err)(id, SEL, NSError *__autoreleasing *) = NULL;
static void (*orig_mb_mgr_fetch_restore_complete)(id, SEL, void (^)(BOOL, NSError *)) = NULL;
static uint32_t g_mb_mgr_idle_log_cnt = 0u;
static volatile int g_acd_mb_done = 0;
static volatile uint32_t g_mb_skip_log_cnt = 0u;
static void (*orig_ak_res_delegate_sign_req)(id, SEL, id) = NULL;
static void (*orig_ak_res_delegate_sign_req_cb)(id, SEL, id, void (^)(BOOL, NSError *)) = NULL;
static id (*orig_nsurlsession_data_task_req)(id, SEL, id) = NULL;
static id (*orig_nsurlsession_data_task_req_cb)(id, SEL, id, id) = NULL;
static id (*orig_nsurlsession_upload_task_req_data)(id, SEL, id, id) = NULL;
static id (*orig_nsurlsession_upload_task_req_data_cb)(id, SEL, id, id, id) = NULL;
static volatile uint32_t g_ak_wire_diag_cnt = 0u;
static volatile uint32_t g_net_wire_diag_cnt = 0u;

static void
hook_aa_session_ctx_get_headers(id self, SEL _cmd, id session, id task, id response,
    void (^completion)(BOOL, NSDictionary *))
{
	if (orig_aa_session_ctx_get_headers == NULL) {
		return;
	}
	NSURLRequest *req = [task respondsToSelector:@selector(currentRequest)] ?
	    ((NSURLRequest *(*)(id, SEL))objc_msgSend)(task, @selector(currentRequest)) : nil;
	NSURL *url = [req isKindOfClass:[NSURLRequest class]] ? req.URL : nil;
	BOOL shouldPair = (completion != nil && url != nil &&
	    !rw_gsa_is_loopback_host(url.host) &&
	    (rw_gsa_is_icloud_setup_host(url) || rw_gsa_is_gsa_host(url)));
	if (!shouldPair) {
		orig_aa_session_ctx_get_headers(self, _cmd, session, task, response, completion);
		return;
	}
	void (^origCb)(BOOL, NSDictionary *) = [completion copy];
	NSDictionary *reqHdrs = [req.allHTTPHeaderFields copy];
	NSURL *urlCopy = [url copy];
	NSString *pathCopy = [url.path copy] ?: @"?";
	orig_aa_session_ctx_get_headers(self, _cmd, session, task, response, ^(BOOL cont, NSDictionary *addHdrs) {
		NSDictionary *pairedHdrs = rw_gsa_pair_appleid_session_headers(addHdrs, urlCopy);
		if ((g_is_preferences || rw_proc_wants_aa_hooks(g_proc)) &&
		    __atomic_fetch_add(&g_aa_wire_diag_cnt, 1u, __ATOMIC_RELAXED) < 24u) {
			NSMutableString *aks = [NSMutableString string];
			if ([pairedHdrs isKindOfClass:[NSDictionary class]]) {
				for (id k in pairedHdrs) {
					if (aks.length > 0) [aks appendString:@","];
					if (aks.length > 220) break;
					[aks appendFormat:@"%@", k];
				}
			}
			id ciObj = rw_srp_header_value(pairedHdrs, @"X-MMe-Client-Info") ?: rw_srp_header_value(reqHdrs, @"X-MMe-Client-Info");
			id uaObj = rw_srp_header_value(pairedHdrs, @"User-Agent") ?: rw_srp_header_value(reqHdrs, @"User-Agent");
			id riObj = rw_srp_header_value(pairedHdrs, @"X-Apple-I-MD-RINFO");
			rw_log("nezha_store27[%s]: AAWire path=%s cont=%d dev=%lu udid=%lu auth=%lu mdm=%lu md=%lu mid=%lu otp=%lu lu=%lu rinfo=%s nas=%lu ci=%.90s ua=%.48s add_keys=[%.220s]\n",
			    g_proc,
			    pathCopy.UTF8String,
			    cont ? 1 : 0,
			    (unsigned long)(rw_diag_hdr_len(pairedHdrs, @"X-Mme-Device-Id") ?: rw_diag_hdr_len(reqHdrs, @"X-Mme-Device-Id")),
			    (unsigned long)(rw_diag_hdr_len(pairedHdrs, @"Device-UDID") ?: rw_diag_hdr_len(reqHdrs, @"Device-UDID")),
			    (unsigned long)rw_diag_hdr_len(reqHdrs, @"Authorization"),
			    (unsigned long)rw_diag_hdr_len(reqHdrs, @"X-Apple-MD-M"),
			    (unsigned long)rw_diag_hdr_len(reqHdrs, @"X-Apple-MD"),
			    (unsigned long)rw_diag_hdr_len(pairedHdrs, @"X-Apple-I-MD-M"),
			    (unsigned long)rw_diag_hdr_len(pairedHdrs, @"X-Apple-I-MD"),
			    (unsigned long)rw_diag_hdr_len(pairedHdrs, @"X-Apple-I-MD-LU"),
			    [riObj isKindOfClass:[NSString class]] ? [(NSString *)riObj UTF8String] : "-",
			    (unsigned long)rw_diag_hdr_len(pairedHdrs, @"X-MMe-Nas-Qualify"),
			    [ciObj isKindOfClass:[NSString class]] ? [(NSString *)ciObj UTF8String] : "-",
			    [uaObj isKindOfClass:[NSString class]] ? [(NSString *)uaObj UTF8String] : "-",
			    aks.UTF8String);
		}
		origCb(cont, pairedHdrs);
	});
}

static void
hook_ak_session_get_headers(id self, SEL _cmd, id session, id task, id response,
    void (^completion)(BOOL, NSDictionary *))
{
	if (orig_ak_session_get_headers == NULL) {
		return;
	}
	NSURLRequest *req = [task respondsToSelector:@selector(currentRequest)] ?
	    ((NSURLRequest *(*)(id, SEL))objc_msgSend)(task, @selector(currentRequest)) : nil;
	NSURL *url = [req isKindOfClass:[NSURLRequest class]] ? req.URL : nil;
	BOOL shouldPair = (completion != nil && url != nil &&
	    !rw_gsa_is_loopback_host(url.host) &&
	    (rw_gsa_is_icloud_setup_host(url) || rw_gsa_is_gsa_host(url)));
	if (!shouldPair) {
		orig_ak_session_get_headers(self, _cmd, session, task, response, completion);
		return;
	}
	void (^origCb)(BOOL, NSDictionary *) = [completion copy];
	NSURL *urlCopy = [url copy];
	orig_ak_session_get_headers(self, _cmd, session, task, response, ^(BOOL cont, NSDictionary *addHdrs) {
		NSDictionary *pairedHdrs = rw_gsa_pair_appleid_session_headers(addHdrs, urlCopy);
		origCb(cont, pairedHdrs);
	});
}

static void
hook_ak_session_get_req_or_headers(id self, SEL _cmd, id session, id task, id response,
    void (^completion)(BOOL, id, id))
{
	if (orig_ak_session_get_req_or_headers == NULL) {
		return;
	}
	NSURLRequest *req = [task respondsToSelector:@selector(currentRequest)] ?
	    ((NSURLRequest *(*)(id, SEL))objc_msgSend)(task, @selector(currentRequest)) : nil;
	NSURL *url = [req isKindOfClass:[NSURLRequest class]] ? req.URL : nil;
	BOOL shouldPair = (completion != nil && url != nil &&
	    !rw_gsa_is_loopback_host(url.host) &&
	    (rw_gsa_is_icloud_setup_host(url) || rw_gsa_is_gsa_host(url)));
	if (!shouldPair) {
		orig_ak_session_get_req_or_headers(self, _cmd, session, task, response, completion);
		return;
	}
	void (^origCb)(BOOL, id, id) = [completion copy];
	NSURL *urlCopy = [url copy];
	NSString *hostCopy = [url.host copy] ?: @"-";
	NSString *pathCopy = [url.path copy] ?: @"?";
	orig_ak_session_get_req_or_headers(self, _cmd, session, task, response, ^(BOOL cont, id a1, id a2) {
		id out1 = a1;
		id out2 = a2;
		NSDictionary *diagHdrs = nil;
		if ([a1 isKindOfClass:[NSDictionary class]]) {
			NSDictionary *paired = rw_gsa_pair_appleid_session_headers((NSDictionary *)a1, urlCopy);
			out1 = paired;
			diagHdrs = paired;
		} else if ([a1 isKindOfClass:[NSURLRequest class]]) {
			NSURLRequest *pairedReq = rw_gsa_pair_outgoing_icloud_request((NSURLRequest *)a1);
			out1 = pairedReq;
			diagHdrs = pairedReq.allHTTPHeaderFields;
		}
		if ([a2 isKindOfClass:[NSDictionary class]]) {
			NSDictionary *paired = rw_gsa_pair_appleid_session_headers((NSDictionary *)a2, urlCopy);
			out2 = paired;
			if (diagHdrs == nil) diagHdrs = paired;
		} else if ([a2 isKindOfClass:[NSURLRequest class]]) {
			NSURLRequest *pairedReq = rw_gsa_pair_outgoing_icloud_request((NSURLRequest *)a2);
			out2 = pairedReq;
			if (diagHdrs == nil) diagHdrs = pairedReq.allHTTPHeaderFields;
		}
		if (__atomic_fetch_add(&g_ak_wire_diag_cnt, 1u, __ATOMIC_RELAXED) < 24u) {
			id ciObj = rw_srp_header_value(diagHdrs, @"X-MMe-Client-Info");
			rw_log("nezha_store27[%s]: AKWire host=%s path=%.48s cont=%d dev=%lu mid=%lu otp=%lu lu=%lu ci=%.60s\n",
			    g_proc, hostCopy.UTF8String, pathCopy.UTF8String, cont ? 1 : 0,
			    (unsigned long)rw_diag_hdr_len(diagHdrs, @"X-Mme-Device-Id"),
			    (unsigned long)rw_diag_hdr_len(diagHdrs, @"X-Apple-I-MD-M"),
			    (unsigned long)rw_diag_hdr_len(diagHdrs, @"X-Apple-I-MD"),
			    (unsigned long)rw_diag_hdr_len(diagHdrs, @"X-Apple-I-MD-LU"),
			    [ciObj isKindOfClass:[NSString class]] ? [(NSString *)ciObj UTF8String] : "-");
		}
		origCb(cont, out1, out2);
	});
}

static id
hook_ak_session_appleid_headers_for_req(id self, SEL _cmd, id req)
{
	id hdrs = orig_ak_session_appleid_headers_for_req != NULL ?
	    orig_ak_session_appleid_headers_for_req(self, _cmd, req) : nil;
	if ([hdrs isKindOfClass:[NSDictionary class]] && [req isKindOfClass:[NSURLRequest class]]) {
		NSDictionary *paired = rw_gsa_pair_appleid_session_headers((NSDictionary *)hdrs, ((NSURLRequest *)req).URL);
		return [hdrs isKindOfClass:[NSMutableDictionary class]] ? [paired mutableCopy] : paired;
	}
	return hdrs;
}

static void
hook_ak_session_appleid_headers_for_req_cb(id self, SEL _cmd, id req, void (^completion)(NSDictionary *, NSError *))
{
	if (orig_ak_session_appleid_headers_for_req_cb == NULL) {
		return;
	}
	NSURL *url = [req isKindOfClass:[NSURLRequest class]] ? ((NSURLRequest *)req).URL : nil;
	if (completion == nil || url == nil || rw_gsa_is_loopback_host(url.host) ||
	    (!rw_gsa_is_icloud_setup_host(url) && !rw_gsa_is_gsa_host(url))) {
		orig_ak_session_appleid_headers_for_req_cb(self, _cmd, req, completion);
		return;
	}
	void (^origCb)(NSDictionary *, NSError *) = [completion copy];
	NSURL *urlCopy = [url copy];
	orig_ak_session_appleid_headers_for_req_cb(self, _cmd, req, ^(NSDictionary *hdrs, NSError *err) {
		NSDictionary *paired = [hdrs isKindOfClass:[NSDictionary class]] ?
		    rw_gsa_pair_appleid_session_headers(hdrs, urlCopy) : hdrs;
		origCb(paired, err);
	});
}

static BOOL
hook_ids_phone_cert_supported(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	if (__atomic_fetch_add(&g_ids_phone_skip_log_cnt, 1u, __ATOMIC_RELAXED) < 4u) {
		rw_log("nezha_store27[akd]: IDSPhoneCertificateVendor _isPhoneCertificateVendorSupported -> NO (0ms fast-fail)\n");
	}
	return NO;
}

static BOOL
rw_about_value_is_missing(id val)
{
	if (val == nil || ![val isKindOfClass:[NSString class]]) {
		return YES;
	}
	NSString *s = (NSString *)val;
	return s.length == 0u ||
	    [s isEqualToString:@"N/A"] ||
	    [s isEqualToString:@"--"] ||
	    [s containsString:@"不适用"];
}

static NSString *
rw_about_fallback_for_key(id keyObj)
{
	if (![keyObj isKindOfClass:[NSString class]]) {
		return nil;
	}
	NSString *k = (NSString *)keyObj;
	if ([k caseInsensitiveCompare:@"MODELNUMBER"] == NSOrderedSame ||
	    [k caseInsensitiveCompare:@"ProductModel"] == NSOrderedSame) {
		return @"MYX03CH/A";
	}
	if ([k caseInsensitiveCompare:@"REGULATORYMODELNUMBER"] == NSOrderedSame) {
		return @"A3408";
	}
	if ([k caseInsensitiveCompare:@"SERIALNUMBER"] == NSOrderedSame) {
		return @"K7Q4M9R2X8";
	}
	return nil;
}

static id
hook_about_model_region_str(id self, SEL _cmd)
{
	id v = orig_about_model_region_str != NULL ? orig_about_model_region_str(self, _cmd) : nil;
	return rw_about_value_is_missing(v) ? @"MYX03CH/A" : v;
}

static id
hook_about_reg_model_str(id self, SEL _cmd)
{
	id v = orig_about_reg_model_str != NULL ? orig_about_reg_model_str(self, _cmd) : nil;
	return rw_about_value_is_missing(v) ? @"A3408" : v;
}

static void
hook_about_add_key_val(id self, SEL _cmd, id key, id locStr, id val, BOOL isCopyable)
{
	id outVal = val;
	if (rw_about_value_is_missing(val)) {
		NSString *fb = rw_about_fallback_for_key(key);
		if (fb != nil) {
			outVal = fb;
			if (__atomic_fetch_add(&g_about_fill_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
				rw_log("nezha_store27[Preferences]: PSGAboutDataSource _addKey filled key=%s val=%s\n",
				    [(NSString *)key UTF8String], fb.UTF8String);
			}
		}
	}
	if (orig_about_add_key_val != NULL) {
		orig_about_add_key_val(self, _cmd, key, locStr, outVal, isCopyable);
	}
}

static void
hook_about_set_val_for_key(id self, SEL _cmd, id val, id key)
{
	id outVal = val;
	if (rw_about_value_is_missing(val)) {
		NSString *fb = rw_about_fallback_for_key(key);
		if (fb != nil) {
			outVal = fb;
			if (__atomic_fetch_add(&g_about_fill_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
				rw_log("nezha_store27[Preferences]: PSGAboutDataSource _setValue filled key=%s val=%s\n",
				    [(NSString *)key UTF8String], fb.UTF8String);
			}
		}
	}
	if (orig_about_set_val_for_key != NULL) {
		orig_about_set_val_for_key(self, _cmd, outVal, key);
	}
}

static id
hook_about_val_for_spec(id self, SEL _cmd, id spec)
{
	id v = orig_about_val_for_spec != NULL ? orig_about_val_for_spec(self, _cmd, spec) : nil;
	if (rw_about_value_is_missing(v) && spec != nil && [spec respondsToSelector:@selector(identifier)]) {
		id ident = ((id (*)(id, SEL))objc_msgSend)(spec, @selector(identifier));
		NSString *fb = rw_about_fallback_for_key(ident);
		if (fb != nil) {
			if (__atomic_fetch_add(&g_about_fill_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
				rw_log("nezha_store27[Preferences]: PSGAboutDataSource valueForSpecifier filled id=%s val=%s\n",
				    [(NSString *)ident UTF8String], fb.UTF8String);
			}
			return fb;
		}
	}
	return v;
}

/* Observational non-PII diagnostic for RUIXMLSanitizer parse errors in Preferences */
static id
hook_rui_sanitize_data(id self, SEL _cmd, id dataObj, NSError *__autoreleasing *errOut)
{
	NSError *localErr = nil;
	id res = orig_rui_sanitize_data != NULL ? orig_rui_sanitize_data(self, _cmd, dataObj, &localErr) : nil;
	if (errOut != NULL) {
		*errOut = localErr;
	}
	if (g_is_preferences && (res == nil || localErr != nil) &&
	    __atomic_fetch_add(&g_rui_diag_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
		unsigned long dlen = [dataObj isKindOfClass:[NSData class]] ? (unsigned long)((NSData *)dataObj).length : 0UL;
		char preview[97];
		size_t pi = 0u;
		if ([dataObj isKindOfClass:[NSData class]] && dlen > 0UL) {
			const uint8_t *b = (const uint8_t *)((NSData *)dataObj).bytes;
			size_t scan = dlen < 240UL ? (size_t)dlen : 240u;
			bool inTag = false;
			bool inQuote = false;
			for (size_t i = 0u; i < scan && pi < 96u; i++) {
				uint8_t c = b[i];
				if (c == '<') { inTag = true; inQuote = false; preview[pi++] = '<'; }
				else if (c == '>') { inTag = false; inQuote = false; preview[pi++] = '>'; }
				else if (inTag && (c == '"' || c == '\'')) { inQuote = !inQuote; preview[pi++] = '"'; }
				else if (inTag && !inQuote && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
				    (c >= '0' && c <= '9') || c == '/' || c == '!' || c == '?' || c == '-' || c == '_' || c == '=' || c == ' ')) {
					preview[pi++] = (char)c;
				}
			}
		}
		preview[pi] = '\0';
		const char *edom = (localErr != nil && localErr.domain.UTF8String != NULL) ? localErr.domain.UTF8String : "none";
		long ecode = localErr != nil ? (long)localErr.code : 0L;
		rw_log("nezha_store27[Preferences]: RUIXMLSanitizer err=%s:%ld len=%lu tags=%.96s\n",
		    edom, ecode, dlen, preview);
	}
	return res;
}

/* BEGIN RW_HTML5_CORS_SANITIZE */
typedef struct {
	uint32_t script_tags;
	uint32_t link_tags;
	uint32_t stripped_co;
	uint32_t stripped_sri;
	uint32_t mod_bust;
} rw_html5_cors_stats_t;

static inline bool
rw_html5_is_space(uint8_t c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f';
}

static inline bool
rw_html5_ieq_n(const uint8_t *a, size_t n, const char *lit)
{
	size_t k = 0u;
	while (k < n && lit[k] != '\0') {
		int ca = (a[k] >= 'A' && a[k] <= 'Z') ? (a[k] + ('a' - 'A')) : (int)a[k];
		int cb = (lit[k] >= 'A' && lit[k] <= 'Z') ? (lit[k] + ('a' - 'A')) : (int)(unsigned char)lit[k];
		if (ca != cb) return false;
		k++;
	}
	return k == n && lit[k] == '\0';
}

static inline bool
rw_html5_icontains(const uint8_t *hay, size_t hlen, const char *needle)
{
	size_t nlen = strlen(needle);
	if (nlen == 0u || hlen < nlen) return false;
	for (size_t i = 0u; i + nlen <= hlen; i++) {
		if (rw_html5_ieq_n(hay + i, nlen, needle)) return true;
	}
	return false;
}

typedef struct {
	uint8_t *data;
	size_t len;
	size_t cap;
	bool oom;
} rw_html5_buf_t;

static bool
rw_html5_buf_append(rw_html5_buf_t *buf, const uint8_t *p, size_t n)
{
	if (buf->oom) return false;
	if (n == 0u) return true;
	if (buf->len + n < buf->len) {
		buf->oom = true;
		return false;
	}
	if (buf->len + n > buf->cap) {
		size_t ncap = buf->cap ? buf->cap : 1024u;
		while (ncap < buf->len + n) {
			if (ncap > (SIZE_MAX >> 1)) {
				ncap = buf->len + n;
				break;
			}
			ncap <<= 1;
		}
		uint8_t *nd = (uint8_t *)realloc(buf->data, ncap);
		if (nd == NULL) {
			buf->oom = true;
			return false;
		}
		buf->data = nd;
		buf->cap = ncap;
	}
	memcpy(buf->data + buf->len, p, n);
	buf->len += n;
	return true;
}

/*
 * Sanitize opening <script ...> and <link ...> tags in Apple HTML5 /manage* pages
 * wrapped for Preferences RemoteUI (Origin: https://gsa.apple.com).
 * China CDN edges for appleid.cdn-apple.com omit Vary: Origin and serve 30-day cached
 * Access-Control-Allow-Origin: https://appleid.apple.com, causing WebKit to abort
 * settingsGraphite-*.js with AccessControl (-999) and render a blank page.
 * - Classic <script> / non-modulepreload <link>: strip crossorigin + integrity so WebKit
 *   loads in no-cors mode (immune to CDN & local NetworkCache CORS poisoning).
 * - ES module <script type="module"> / <link rel="modulepreload">: preserve CORS and
 *   append ?_o=gsa (or &_o=gsa) to cdn-apple.com URLs to bypass poisoned edge cache.
 * - Inline <script>...</script> bodies and HTML comments are copied byte-for-byte untouched.
 */
static uint8_t *
rw_html5_sanitize_cors_for_rui(const uint8_t *in, size_t in_len,
    size_t *out_len_p, rw_html5_cors_stats_t *stats_p)
{
	if (out_len_p != NULL) *out_len_p = 0u;
	if (stats_p != NULL) memset(stats_p, 0, sizeof(*stats_p));
	if (in == NULL || in_len == 0u || in_len > (16u * 1024u * 1024u)) {
		return NULL;
	}
	rw_html5_buf_t out = { NULL, 0u, 0u, false };
	out.data = (uint8_t *)malloc(in_len + 256u);
	if (out.data == NULL) return NULL;
	out.cap = in_len + 256u;

	rw_html5_cors_stats_t st = { 0u, 0u, 0u, 0u, 0u };
	size_t i = 0u;
	while (i < in_len && !out.oom) {
		if (in[i] != '<') {
			size_t start = i;
			while (i < in_len && in[i] != '<') i++;
			rw_html5_buf_append(&out, in + start, i - start);
			continue;
		}
		/* HTML comment <!-- ... --> copied verbatim */
		if (i + 4u <= in_len && memcmp(in + i, "<!--", 4u) == 0) {
			size_t start = i;
			i += 4u;
			while (i + 3u <= in_len && memcmp(in + i, "-->", 3u) != 0) i++;
			if (i + 3u <= in_len) i += 3u; else i = in_len;
			rw_html5_buf_append(&out, in + start, i - start);
			continue;
		}
		bool is_script = false;
		bool is_link = false;
		size_t name_len = 0u;
		if (i + 7u < in_len && rw_html5_ieq_n(in + i + 1u, 6u, "script") &&
		    (rw_html5_is_space(in[i + 7u]) || in[i + 7u] == '>' || in[i + 7u] == '/')) {
			is_script = true;
			name_len = 6u;
		} else if (i + 5u < in_len && rw_html5_ieq_n(in + i + 1u, 4u, "link") &&
		    (rw_html5_is_space(in[i + 5u]) || in[i + 5u] == '>' || in[i + 5u] == '/')) {
			is_link = true;
			name_len = 4u;
		}
		if (!is_script && !is_link) {
			rw_html5_buf_append(&out, in + i, 1u);
			i++;
			continue;
		}
		/* Locate end of opening tag, respecting quoted attribute values */
		size_t attrs_start = i + 1u + name_len;
		size_t pos = attrs_start;
		uint8_t q = 0u;
		while (pos < in_len) {
			uint8_t c = in[pos];
			if (q != 0u) {
				if (c == q) q = 0u;
			} else {
				if (c == '"' || c == '\'') q = c;
				else if (c == '>') break;
			}
			pos++;
		}
		if (pos >= in_len) {
			rw_html5_buf_append(&out, in + i, in_len - i);
			i = in_len;
			break;
		}
		size_t tag_end = pos; /* points to '>' */
		if (is_script) st.script_tags++; else st.link_tags++;

		/* Determine if self-closing (/>) */
		size_t trim_end = tag_end;
		while (trim_end > attrs_start && rw_html5_is_space(in[trim_end - 1u])) trim_end--;
		bool self_closing = (trim_end > attrs_start && in[trim_end - 1u] == '/');

		/* Pass 1: detect ES module (<script type="module"> or <link rel="modulepreload">) */
		bool is_module = false;
		size_t p = attrs_start;
		while (p < tag_end) {
			while (p < tag_end && (rw_html5_is_space(in[p]) || in[p] == '/')) p++;
			if (p >= tag_end) break;
			size_t ns = p;
			while (p < tag_end && !rw_html5_is_space(in[p]) && in[p] != '=' && in[p] != '/') p++;
			size_t ne = p;
			size_t p_after_name = p;
			while (p < tag_end && rw_html5_is_space(in[p])) p++;
			size_t vs = 0u, ve = 0u;
			if (p < tag_end && in[p] == '=') {
				p++;
				while (p < tag_end && rw_html5_is_space(in[p])) p++;
				if (p < tag_end && (in[p] == '"' || in[p] == '\'')) {
					uint8_t aq = in[p++];
					vs = p;
					while (p < tag_end && in[p] != aq) p++;
					ve = p;
					if (p < tag_end && in[p] == aq) p++;
				} else {
					vs = p;
					while (p < tag_end && !rw_html5_is_space(in[p])) p++;
					ve = p;
				}
			} else {
				p = p_after_name;
			}
			if (ne > ns && ve > vs) {
				size_t tvs = vs, tve = ve;
				while (tvs < tve && rw_html5_is_space(in[tvs])) tvs++;
				while (tve > tvs && rw_html5_is_space(in[tve - 1u])) tve--;
				if (is_script && rw_html5_ieq_n(in + ns, ne - ns, "type") &&
				    rw_html5_ieq_n(in + tvs, tve - tvs, "module")) {
					is_module = true;
				} else if (is_link && rw_html5_ieq_n(in + ns, ne - ns, "rel") &&
				    rw_html5_icontains(in + tvs, tve - tvs, "modulepreload")) {
					is_module = true;
				}
			}
		}

		/* Pass 2: emit opening tag with CORS/SRI sanitized */
		rw_html5_buf_append(&out, in + i, 1u + name_len);
		p = attrs_start;
		while (p < tag_end) {
			size_t ws_start = p;
			while (p < tag_end && rw_html5_is_space(in[p])) p++;
			if (p >= tag_end) {
				rw_html5_buf_append(&out, in + ws_start, p - ws_start);
				break;
			}
			if (in[p] == '/') {
				rw_html5_buf_append(&out, in + ws_start, (p + 1u) - ws_start);
				p++;
				continue;
			}
			size_t ns = p;
			while (p < tag_end && !rw_html5_is_space(in[p]) && in[p] != '=' && in[p] != '/') p++;
			size_t ne = p;
			size_t p_after_name = p;
			while (p < tag_end && rw_html5_is_space(in[p])) p++;
			bool has_val = false;
			size_t vs = 0u, ve = 0u;
			uint8_t aq = 0u;
			if (p < tag_end && in[p] == '=') {
				has_val = true;
				p++;
				while (p < tag_end && rw_html5_is_space(in[p])) p++;
				if (p < tag_end && (in[p] == '"' || in[p] == '\'')) {
					aq = in[p++];
					vs = p;
					while (p < tag_end && in[p] != aq) p++;
					ve = p;
					if (p < tag_end && in[p] == aq) p++;
				} else {
					vs = p;
					while (p < tag_end && !rw_html5_is_space(in[p])) p++;
					ve = p;
				}
			} else {
				p = p_after_name;
			}
			size_t attr_end = p;

			if (!is_module && ne > ns && rw_html5_ieq_n(in + ns, ne - ns, "crossorigin")) {
				st.stripped_co++;
				continue;
			}
			if (!is_module && ne > ns && rw_html5_ieq_n(in + ns, ne - ns, "integrity")) {
				st.stripped_sri++;
				continue;
			}
			if (is_module && has_val && ve > vs && ne > ns &&
			    ((is_script && rw_html5_ieq_n(in + ns, ne - ns, "src")) ||
			     (is_link && rw_html5_ieq_n(in + ns, ne - ns, "href"))) &&
			    rw_html5_icontains(in + vs, ve - vs, "cdn-apple.com/") &&
			    !rw_html5_icontains(in + vs, ve - vs, "_o=gsa")) {
				bool has_q = (memchr(in + vs, '?', ve - vs) != NULL);
				const char *sfx = has_q ? "&_o=gsa" : "?_o=gsa";
				rw_html5_buf_append(&out, in + ws_start, ve - ws_start);
				rw_html5_buf_append(&out, (const uint8_t *)sfx, strlen(sfx));
				if (aq != 0u && ve < attr_end) {
					rw_html5_buf_append(&out, in + ve, attr_end - ve);
				}
				st.mod_bust++;
				continue;
			}
			rw_html5_buf_append(&out, in + ws_start, attr_end - ws_start);
		}
		rw_html5_buf_append(&out, in + tag_end, 1u); /* '>' */
		i = tag_end + 1u;

		/* For non-self-closing <script>, copy raw script body verbatim up to </script> */
		if (is_script && !self_closing) {
			size_t body_start = i;
			while (i < in_len) {
				if (in[i] == '<' && i + 8u <= in_len && in[i + 1u] == '/' &&
				    rw_html5_ieq_n(in + i + 2u, 6u, "script") &&
				    (i + 8u == in_len || rw_html5_is_space(in[i + 8u]) ||
				     in[i + 8u] == '>' || in[i + 8u] == '/')) {
					break;
				}
				i++;
			}
			rw_html5_buf_append(&out, in + body_start, i - body_start);
		}
	}

	if (out.oom) {
		free(out.data);
		return NULL;
	}
	if (out_len_p != NULL) *out_len_p = out.len;
	if (stats_p != NULL) *stats_p = st;
	return out.data;
}
/* END RW_HTML5_CORS_SANITIZE */

__attribute__((ns_returns_retained))
static id
hook_nsxml_init_data(__attribute__((ns_consumed)) id self, SEL _cmd, id dataObj)
{
	if (g_is_preferences && [dataObj isKindOfClass:[NSData class]] &&
	    ((NSData *)dataObj).length >= 8192UL &&
	    __atomic_fetch_add(&g_nsxml_diag_log_cnt, 1u, __ATOMIC_RELAXED) < 12u) {
		unsigned long dlen = (unsigned long)((NSData *)dataObj).length;
		const uint8_t *b = (const uint8_t *)((NSData *)dataObj).bytes;
		unsigned long lines = 1UL;
		for (size_t i = 0u; i < (size_t)dlen; i++) {
			if (b[i] == '\n') lines++;
		}
		char head[81], tail[81];
		size_t hi = 0u, ti = 0u;
		size_t hscan = dlen < 1024UL ? (size_t)dlen : 1024u;
		bool inTag = false, inName = false;
		for (size_t i = 0u; i < hscan && hi < 78u; i++) {
			uint8_t c = b[i];
			if (c == '<') { inTag = true; inName = true; head[hi++] = '<'; }
			else if (c == '>') { if (inTag) { head[hi++] = '>'; } inTag = false; inName = false; }
			else if (inTag && inName) {
				if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
				    (c >= '0' && c <= '9') || c == '/' || c == '!' || c == '?' || c == '-' || c == '_') {
					head[hi++] = (char)c;
				} else {
					inName = false;
				}
			}
		}
		head[hi] = '\0';
		size_t tstart = dlen > 1024UL ? (size_t)(dlen - 1024UL) : 0u;
		inTag = false; inName = false;
		for (size_t i = tstart; i < (size_t)dlen && ti < 78u; i++) {
			uint8_t c = b[i];
			if (c == '<') { inTag = true; inName = true; tail[ti++] = '<'; }
			else if (c == '>') { if (inTag) { tail[ti++] = '>'; } inTag = false; inName = false; }
			else if (inTag && inName) {
				if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
				    (c >= '0' && c <= '9') || c == '/' || c == '!' || c == '?' || c == '-' || c == '_') {
					tail[ti++] = (char)c;
				} else {
					inName = false;
				}
			}
		}
		tail[ti] = '\0';
		rw_log("nezha_store27[Preferences]: NSXMLParser big-doc len=%lu lines=%lu head=%.80s tail=%.80s\n",
		    dlen, lines, head, tail);
	}
	id effectiveData = dataObj;
	if (g_is_preferences && [dataObj isKindOfClass:[NSData class]] && ((NSData *)dataObj).length >= 16384UL) {
		const uint8_t *b = (const uint8_t *)((NSData *)dataObj).bytes;
		size_t dlen = (size_t)((NSData *)dataObj).length;
		size_t off = 0u;
		while (off < dlen && (b[off] == ' ' || b[off] == '\t' || b[off] == '\r' || b[off] == '\n')) {
			off++;
		}
		BOOL isHtml = NO;
		if (off + 9u <= dlen && strncasecmp((const char *)(b + off), "<!DOCTYPE", 9u) == 0) {
			isHtml = YES;
		} else if (off + 5u <= dlen && strncasecmp((const char *)(b + off), "<html", 5u) == 0) {
			isHtml = YES;
		}
		if (isHtml) {
			rw_html5_cors_stats_t cstats = { 0u, 0u, 0u, 0u, 0u };
			size_t san_len = 0u;
			uint8_t *san_buf = rw_html5_sanitize_cors_for_rui(b, dlen, &san_len, &cstats);
			const uint8_t *src_b = (san_buf != NULL) ? san_buf : b;
			size_t src_len = (san_buf != NULL) ? san_len : dlen;
			static const char kPrefix[] =
			    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
			    "<xmlui action=\"push\"><page><navigationBar/><html><![CDATA[";
			static const char kSuffix[] = "]]></html></page></xmlui>";
			static const char kEscCdata[] = "]]]]><![CDATA[>";
			NSMutableData *wrapped = [NSMutableData dataWithCapacity:src_len + sizeof(kPrefix) + sizeof(kSuffix) + 64u];
			[wrapped appendBytes:kPrefix length:sizeof(kPrefix) - 1u];
			size_t seg = 0u;
			for (size_t i = 0u; i + 2u < src_len; i++) {
				if (src_b[i] == ']' && src_b[i + 1u] == ']' && src_b[i + 2u] == '>') {
					if (i > seg) {
						[wrapped appendBytes:(src_b + seg) length:(i - seg)];
					}
					[wrapped appendBytes:kEscCdata length:sizeof(kEscCdata) - 1u];
					i += 2u;
					seg = i + 1u;
				}
			}
			if (seg < src_len) {
				[wrapped appendBytes:(src_b + seg) length:(src_len - seg)];
			}
			[wrapped appendBytes:kSuffix length:sizeof(kSuffix) - 1u];
			if (san_buf != NULL) {
				free(san_buf);
			}
			effectiveData = wrapped;
			rw_log("nezha_store27[Preferences]: NSXMLParser wrapped HTML5 -> xmlui/RUIWebView orig_len=%lu san_len=%lu wrapped_len=%lu scripts=%u links=%u stripped_co=%u stripped_sri=%u mod_bust=%u\n",
			    (unsigned long)dlen, (unsigned long)src_len, (unsigned long)wrapped.length,
			    cstats.script_tags, cstats.link_tags, cstats.stripped_co, cstats.stripped_sri, cstats.mod_bust);
		}
	}
	return orig_nsxml_init_data != NULL ? orig_nsxml_init_data(self, _cmd, effectiveData) : nil;
}

/* MobileBackup (com.apple.backupd) crash-loop guard:
 * backupd aborts on launch with MBException 'Unable to connect to CryptoAcceleratorEncrypt'
 * (no Apple SEP hardware on SM8850), causing launchd exponential backoff up to 356s and
 * hanging Sign-Out & Sign-In synchronous XPC in accountsd/Preferences/ind. Fail fast in 0ms
 * with the exact same MBErrorDomain Code=20 error that MBConnection returns after timing out.
 */
static BOOL
hook_mb_prebuddy_will_change(id self, SEL _cmd, id acct, int changeType, id store, id oldAcct)
{
	(void)self; (void)_cmd; (void)acct; (void)changeType; (void)store; (void)oldAcct;
	if (__atomic_fetch_add(&g_mb_skip_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
		rw_log("nezha_store27[%s]: MBPrebuddyAccountNotificationPlugin willChange -> NO (0ms fast-skip backupd)\n", g_proc);
	}
	return NO;
}

static void
hook_mb_prebuddy_did_perform(id self, SEL _cmd, id acct, id dataclasses)
{
	(void)self; (void)_cmd; (void)acct; (void)dataclasses;
}

static BOOL
hook_mb_prebuddy_should_update(id self, SEL _cmd, id dataclasses)
{
	(void)self; (void)_cmd; (void)dataclasses;
	return NO;
}

static void
hook_mb_prebuddy_update_fu(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
}

static void
hook_mb_prebuddy_mgr_cancel(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
}

static void
hook_mb_prebuddy_mgr_update(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
}

static id
rw_mb_make_idle_state_info(void)
{
	Class stCls = objc_getClass("MBStateInfo");
	SEL stSel = sel_registerName("initWithState:progress:estimatedTimeRemaining:error:errors:");
	if (stCls == Nil) {
		return nil;
	}
	Method m = class_getInstanceMethod(stCls, stSel);
	if (m == NULL || method_getNumberOfArguments(m) != 7) {
		return nil;
	}
	typedef id (*rw_alloc_fn_t)(id, SEL) __attribute__((ns_returns_retained));
	typedef id (*rw_mb_state_init_fn_t)(__attribute__((ns_consumed)) id, SEL, int, float, NSUInteger, id, id) __attribute__((ns_returns_retained));
	id allocObj = ((rw_alloc_fn_t)objc_msgSend)(stCls, sel_registerName("alloc"));
	if (allocObj == nil) {
		return nil;
	}
	return ((rw_mb_state_init_fn_t)objc_msgSend)(allocObj, stSel, 0, 0.0f, (NSUInteger)0, nil, nil);
}

static id
hook_mb_mgr_restore_state(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	if (__atomic_fetch_add(&g_mb_mgr_idle_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
		rw_log("nezha_store27[%s]: MBManager restoreState -> idle(0) (0ms)\n", g_proc);
	}
	return rw_mb_make_idle_state_info();
}

static id
hook_mb_mgr_restore_state_err(id self, SEL _cmd, NSError *__autoreleasing *errOut)
{
	(void)self; (void)_cmd;
	if (errOut != NULL) {
		*errOut = nil;
	}
	if (__atomic_fetch_add(&g_mb_mgr_idle_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
		rw_log("nezha_store27[%s]: MBManager restoreStateWithError -> idle(0) (0ms)\n", g_proc);
	}
	return rw_mb_make_idle_state_info();
}

static id
hook_mb_mgr_backup_state(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return rw_mb_make_idle_state_info();
}

static id
hook_mb_mgr_backup_state_err(id self, SEL _cmd, NSError *__autoreleasing *errOut)
{
	(void)self; (void)_cmd;
	if (errOut != NULL) {
		*errOut = nil;
	}
	return rw_mb_make_idle_state_info();
}

static BOOL
hook_mb_mgr_is_backup_enabled(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return NO;
}

static id
hook_mb_mgr_date_last_backup(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return nil;
}

static id
hook_mb_mgr_date_last_backup_err(id self, SEL _cmd, NSError *__autoreleasing *errOut)
{
	(void)self; (void)_cmd;
	if (errOut != NULL) {
		*errOut = nil;
	}
	return nil;
}

static void
hook_mb_mgr_fetch_restore_complete(id self, SEL _cmd, void (^completion)(BOOL, NSError *))
{
	(void)self; (void)_cmd;
	if (__atomic_fetch_add(&g_mb_mgr_idle_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
		rw_log("nezha_store27[%s]: MBManager fetchiCloudRestoreIsComplete -> YES (0ms)\n", g_proc);
	}
	if (completion != NULL) {
		completion(YES, nil);
	}
}

static id
hook_mb_conn_send_sync(id self, SEL _cmd, id msg, NSError *__autoreleasing *errOut)
{
	(void)self; (void)_cmd;
	const char *mname = "(unknown)";
	if ([msg respondsToSelector:sel_registerName("name")]) {
		id nm = ((id (*)(id, SEL))objc_msgSend)(msg, sel_registerName("name"));
		if ([nm isKindOfClass:[NSString class]]) {
			mname = [(NSString *)nm UTF8String] ?: "(unknown)";
		}
	}
	if (strcmp(mname, "kMBMessageRestoreState") == 0 || strcmp(mname, "kMBMessageBackupState") == 0) {
		id idle = rw_mb_make_idle_state_info();
		if (idle != nil) {
			if (errOut != NULL) *errOut = nil;
			if (__atomic_fetch_add(&g_mb_mgr_idle_log_cnt, 1u, __ATOMIC_RELAXED) < 12u) {
				rw_log("nezha_store27[%s]: MBConnection msg=%s -> idle MBStateInfo(0) (0ms)\n", g_proc, mname);
			}
			return idle;
		}
	}
	if (strcmp(mname, "kMBMessageIsBackupEnabled") == 0) {
		if (errOut != NULL) *errOut = nil;
		return @NO;
	}
	if (strcmp(mname, "kMBMessageDateOfLastBackup") == 0 || strcmp(mname, "kMBMessageDateOfNextBackup") == 0) {
		if (errOut != NULL) *errOut = nil;
		return nil;
	}
	if (errOut != NULL) {
		*errOut = [NSError errorWithDomain:@"MBErrorDomain" code:20 userInfo:nil];
	}
	if (__atomic_fetch_add(&g_mb_skip_log_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
		rw_log("nezha_store27[%s]: MBConnection sendMessageWithReplyAndSync msg=%s -> MBErrorDomain:20 (0ms)\n",
		    g_proc, mname);
	}
	return nil;
}

static void
hook_ak_res_delegate_sign_req(id self, SEL _cmd, id req)
{
	if (orig_ak_res_delegate_sign_req != NULL) {
		orig_ak_res_delegate_sign_req(self, _cmd, req);
	}
	rw_gsa_apply_paired_aa_request(req);
}

static void
hook_ak_res_delegate_sign_req_cb(id self, SEL _cmd, id req, void (^completion)(BOOL, NSError *))
{
	if (orig_ak_res_delegate_sign_req_cb == NULL) {
		return;
	}
	if (completion == nil) {
		orig_ak_res_delegate_sign_req_cb(self, _cmd, req, completion);
		rw_gsa_apply_paired_aa_request(req);
		return;
	}
	void (^origCb)(BOOL, NSError *) = [completion copy];
	id reqRef = req;
	orig_ak_res_delegate_sign_req_cb(self, _cmd, req, ^(BOOL ok, NSError *err) {
		rw_gsa_apply_paired_aa_request(reqRef);
		origCb(ok, err);
	});
}

static NSURLRequest *
rw_pair_nsurlsession_request_runtime(id reqObj)
{
	if (![reqObj isKindOfClass:[NSURLRequest class]]) {
		return reqObj;
	}
	NSURLRequest *req = (NSURLRequest *)reqObj;
	NSURLRequest *paired = rw_gsa_pair_outgoing_icloud_request(req);
	if (paired == req) {
		return req;
	}
	NSDictionary *ph = paired.allHTTPHeaderFields;
	id midObj = rw_srp_header_value(ph, @"X-Apple-I-MD-M");
	id luObj = rw_srp_header_value(ph, @"X-Apple-I-MD-LU");
	if ([midObj isKindOfClass:[NSString class]] && [(NSString *)midObj length] > 0u &&
	    (![luObj isKindOfClass:[NSString class]] || [(NSString *)luObj length] == 0u)) {
		NSString *lu = rw_baa_runtime_resolve_local_user_for_mid((NSString *)midObj);
		if (lu != nil && lu.length > 0u) {
			NSMutableURLRequest *m = [paired mutableCopy];
			if (m != nil) {
				[m setValue:lu forHTTPHeaderField:@"X-Apple-I-MD-LU"];
				paired = [m copy];
				ph = paired.allHTTPHeaderFields;
			}
		}
	}
	if (__atomic_fetch_add(&g_net_wire_diag_cnt, 1u, __ATOMIC_RELAXED) < 24u) {
		NSURL *u = paired.URL;
		id ciObj = rw_srp_header_value(ph, @"X-MMe-Client-Info");
		rw_log("nezha_store27[%s]: NetWire host=%s path=%.48s dev=%lu mdm=%lu mid=%lu lu=%lu gs=%lu ci=%.52s\n",
		    g_proc,
		    u.host ? u.host.UTF8String : "-",
		    u.path ? u.path.UTF8String : "-",
		    (unsigned long)rw_diag_hdr_len(ph, @"X-Mme-Device-Id"),
		    (unsigned long)rw_diag_hdr_len(ph, @"X-Apple-MD-M"),
		    (unsigned long)rw_diag_hdr_len(ph, @"X-Apple-I-MD-M"),
		    (unsigned long)rw_diag_hdr_len(ph, @"X-Apple-I-MD-LU"),
		    (unsigned long)rw_diag_hdr_len(ph, @"X-Apple-GS-Token"),
		    [ciObj isKindOfClass:[NSString class]] ? [(NSString *)ciObj UTF8String] : "-");
	}
	return paired;
}

static id
hook_nsurlsession_data_task_req(id self, SEL _cmd, id req)
{
	id paired = rw_pair_nsurlsession_request_runtime(req);
	return orig_nsurlsession_data_task_req != NULL ? orig_nsurlsession_data_task_req(self, _cmd, paired) : nil;
}

static id
hook_nsurlsession_data_task_req_cb(id self, SEL _cmd, id req, id cb)
{
	id paired = rw_pair_nsurlsession_request_runtime(req);
	return orig_nsurlsession_data_task_req_cb != NULL ? orig_nsurlsession_data_task_req_cb(self, _cmd, paired, cb) : nil;
}

static id
hook_nsurlsession_upload_task_req_data(id self, SEL _cmd, id req, id data)
{
	id paired = rw_pair_nsurlsession_request_runtime(req);
	return orig_nsurlsession_upload_task_req_data != NULL ? orig_nsurlsession_upload_task_req_data(self, _cmd, paired, data) : nil;
}

static id
hook_nsurlsession_upload_task_req_data_cb(id self, SEL _cmd, id req, id data, id cb)
{
	id paired = rw_pair_nsurlsession_request_runtime(req);
	return orig_nsurlsession_upload_task_req_data_cb != NULL ? orig_nsurlsession_upload_task_req_data_cb(self, _cmd, paired, data, cb) : nil;
}

__attribute__((ns_returns_retained))
static id
hook_nsurlconn_init_req_del(__attribute__((ns_consumed)) id self, SEL _cmd, id req, id del)
{
	id paired = rw_pair_nsurlsession_request_runtime(req);
	return orig_nsurlconn_init_req_del != NULL ? orig_nsurlconn_init_req_del(self, _cmd, paired, del) : nil;
}

__attribute__((ns_returns_retained))
static id
hook_nsurlconn_init_req_del_start(__attribute__((ns_consumed)) id self, SEL _cmd, id req, id del, BOOL startNow)
{
	id paired = rw_pair_nsurlsession_request_runtime(req);
	return orig_nsurlconn_init_req_del_start != NULL ? orig_nsurlconn_init_req_del_start(self, _cmd, paired, del, startNow) : nil;
}

typedef id (*rw_aida_acct_fn_t)(id, SEL, id);
typedef void (*rw_aida_svc_fn_t)(id, SEL, id, id, void (^)(BOOL, NSError *));
typedef void (*rw_aida_svcs_fn_t)(id, SEL, id, id, id);
typedef void (*rw_aida_all_fn_t)(id, SEL, id, id);
static rw_aida_acct_fn_t orig_aida_account_for_service = NULL;
static rw_aida_svc_fn_t orig_aida_signin_service = NULL;
static rw_aida_svc_fn_t orig_aida_signout_service = NULL;
static rw_aida_svcs_fn_t orig_aida_signin_services = NULL;
static rw_aida_svcs_fn_t orig_aida_signout_services = NULL;
static rw_aida_all_fn_t orig_aida_signout_all = NULL;
static volatile uint32_t g_aida_acct_nil_log_cnt = 0u;
static void rw_pref_schedule_sidebar_refresh(const char *reason, BOOL expectSignedOut);

static inline BOOL
rw_aida_is_ids_service(id service)
{
	if (![service isKindOfClass:[NSString class]]) return NO;
	NSString *s = (NSString *)service;
	return [s isEqualToString:@"com.apple.AppleID.Service.Messages"] ||
	    [s isEqualToString:@"com.apple.AppleID.Service.FaceTime"];
}

static id
hook_aida_account_for_service(id self, SEL _cmd, id service)
{
	if (rw_aida_is_ids_service(service)) {
		if (__atomic_fetch_add(&g_aida_acct_nil_log_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
			rw_log("nezha_store27[Preferences]: AIDA accountForService fast-nil service=%s\n",
			    [(NSString *)service UTF8String]);
		}
		return nil;
	}
	return orig_aida_account_for_service != NULL ? orig_aida_account_for_service(self, _cmd, service) : nil;
}

static void
rw_aida_format_services(id servicesObj, char *buf, size_t bufsz)
{
	size_t pos = 0u;
	if (bufsz == 0u) return;
	buf[0] = '\0';
	if ([servicesObj isKindOfClass:[NSArray class]]) {
		for (id item in (NSArray *)servicesObj) {
			const char *s = [item isKindOfClass:[NSString class]] ? [(NSString *)item UTF8String] : "?";
			int n = snprintf(buf + pos, bufsz - pos, "%s%s", pos > 0u ? "," : "", s ? s : "?");
			if (n <= 0 || (size_t)n >= bufsz - pos) break;
			pos += (size_t)n;
		}
	} else if ([servicesObj isKindOfClass:[NSSet class]]) {
		for (id item in (NSSet *)servicesObj) {
			const char *s = [item isKindOfClass:[NSString class]] ? [(NSString *)item UTF8String] : "?";
			int n = snprintf(buf + pos, bufsz - pos, "%s%s", pos > 0u ? "," : "", s ? s : "?");
			if (n <= 0 || (size_t)n >= bufsz - pos) break;
			pos += (size_t)n;
		}
	} else {
		strlcpy(buf, "(none)", bufsz);
	}
}

static void
hook_aida_signin_service(id self, SEL _cmd, id service, id context, void (^completion)(BOOL, NSError *))
{
	NSString *svcCopy = [service isKindOfClass:[NSString class]] ? [(NSString *)service copy] : @"(non-string)";
	int64_t t0 = rw_monotonic_ms();
	if (rw_aida_is_ids_service(service)) {
		rw_log("nezha_store27[Preferences]: AIDA signInService fast-ok service=%s\n", svcCopy.UTF8String);
		if (completion != nil) {
			void (^origComp)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				origComp(YES, nil);
			});
		}
		return;
	}
	rw_log("nezha_store27[Preferences]: AIDA signInService ENTER service=%s\n", svcCopy.UTF8String);
	if (orig_aida_signin_service == NULL) {
		if (completion != nil) completion(YES, nil);
		return;
	}
	if (completion == nil) {
		orig_aida_signin_service(self, _cmd, service, context, nil);
		return;
	}
	BOOL isCloud = [svcCopy isEqualToString:@"com.apple.AppleID.Service.Cloud"];
	BOOL isGameCenter = [svcCopy isEqualToString:@"com.apple.AppleID.Service.GameCenter"];
	void (^origComp)(BOOL, NSError *) = [completion copy];
	__block volatile int fired = 0;
	void (^wrapped)(BOOL, NSError *) = ^(BOOL ok, NSError *err) {
		int64_t dt = rw_monotonic_ms() - t0;
		if (__atomic_exchange_n(&fired, 1, __ATOMIC_ACQ_REL) != 0) {
			rw_log("nezha_store27[Preferences]: AIDA signInService LATE-DONE service=%s ok=%d elapsed=%lldms (ignored)\n",
			    svcCopy.UTF8String, (int)ok, (long long)dt);
			return;
		}
		rw_log("nezha_store27[Preferences]: AIDA signInService DONE service=%s ok=%d err=%s/%ld elapsed=%lldms\n",
		    svcCopy.UTF8String, (int)ok,
		    (err != nil && err.domain != nil) ? err.domain.UTF8String : "none",
		    err != nil ? (long)err.code : 0L,
		    (long long)dt);
		origComp(ok, err);
		if (ok && rw_aida_service_triggers_sidebar_refresh(svcCopy)) {
			rw_pref_schedule_sidebar_refresh(isCloud ? "aida-signin-cloud-done" : "aida-signin-svc-done", NO);
		}
	};
	if (!isCloud) {
		int64_t timeoutSec = isGameCenter ? 5LL : 8LL;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, timeoutSec * (int64_t)NSEC_PER_SEC),
		    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (__atomic_exchange_n(&fired, 1, __ATOMIC_ACQ_REL) == 0) {
				int64_t dt = rw_monotonic_ms() - t0;
				rw_log("nezha_store27[Preferences]: AIDA signInService WATCHDOG FIRED service=%s elapsed=%lldms -> completing(YES, nil)\n",
				    svcCopy.UTF8String, (long long)dt);
				origComp(YES, nil);
			}
		});
	}
	orig_aida_signin_service(self, _cmd, service, context, wrapped);
}

static void
hook_aida_signout_service(id self, SEL _cmd, id service, id context, void (^completion)(BOOL, NSError *))
{
	NSString *svcCopy = [service isKindOfClass:[NSString class]] ? [(NSString *)service copy] : @"(non-string)";
	int64_t t0 = rw_monotonic_ms();
	if (rw_aida_is_ids_service(service)) {
		rw_log("nezha_store27[Preferences]: AIDA signOutService fast-ok service=%s\n", svcCopy.UTF8String);
		if (completion != nil) {
			void (^origComp)(BOOL, NSError *) = [completion copy];
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
				origComp(YES, nil);
			});
		}
		return;
	}
	rw_log("nezha_store27[Preferences]: AIDA signOutService ENTER service=%s\n", svcCopy.UTF8String);
	if (orig_aida_signout_service == NULL) {
		if (completion != nil) completion(YES, nil);
		return;
	}
	if (completion == nil) {
		orig_aida_signout_service(self, _cmd, service, context, nil);
		return;
	}
	BOOL isCloud = [svcCopy isEqualToString:@"com.apple.AppleID.Service.Cloud"];
	BOOL isGameCenter = [svcCopy isEqualToString:@"com.apple.AppleID.Service.GameCenter"];
	void (^origComp)(BOOL, NSError *) = [completion copy];
	__block volatile int fired = 0;
	void (^wrapped)(BOOL, NSError *) = ^(BOOL ok, NSError *err) {
		int64_t dt = rw_monotonic_ms() - t0;
		if (__atomic_exchange_n(&fired, 1, __ATOMIC_ACQ_REL) != 0) {
			rw_log("nezha_store27[Preferences]: AIDA signOutService LATE-DONE service=%s ok=%d elapsed=%lldms (ignored)\n",
			    svcCopy.UTF8String, (int)ok, (long long)dt);
			return;
		}
		rw_log("nezha_store27[Preferences]: AIDA signOutService DONE service=%s ok=%d err=%s/%ld elapsed=%lldms\n",
		    svcCopy.UTF8String, (int)ok,
		    (err != nil && err.domain != nil) ? err.domain.UTF8String : "none",
		    err != nil ? (long)err.code : 0L,
		    (long long)dt);
		origComp(ok, err);
		if (rw_aida_service_triggers_sidebar_refresh(svcCopy)) {
			rw_pref_schedule_sidebar_refresh("aida-signout-done", YES);
		}
	};
	if (!isCloud) {
		int64_t timeoutSec = isGameCenter ? 5LL : 8LL;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, timeoutSec * (int64_t)NSEC_PER_SEC),
		    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			if (__atomic_exchange_n(&fired, 1, __ATOMIC_ACQ_REL) == 0) {
				int64_t dt = rw_monotonic_ms() - t0;
				rw_log("nezha_store27[Preferences]: AIDA signOutService WATCHDOG FIRED service=%s elapsed=%lldms -> completing(YES, nil)\n",
				    svcCopy.UTF8String, (long long)dt);
				origComp(YES, nil);
				if (rw_aida_service_triggers_sidebar_refresh(svcCopy)) {
					rw_pref_schedule_sidebar_refresh("aida-signout-watchdog", YES);
				}
			}
		});
	}
	orig_aida_signout_service(self, _cmd, service, context, wrapped);
}

static void
hook_aida_signin_services(id self, SEL _cmd, id services, id context, id completion)
{
	char sbuf[320];
	rw_aida_format_services(services, sbuf, sizeof(sbuf));
	rw_log("nezha_store27[Preferences]: AIDA signInToServices ENTER services=[%s]\n", sbuf);
	if (orig_aida_signin_services != NULL) {
		orig_aida_signin_services(self, _cmd, services, context, completion);
	}
}

static void
hook_aida_signout_services(id self, SEL _cmd, id services, id context, id completion)
{
	char sbuf[320];
	rw_aida_format_services(services, sbuf, sizeof(sbuf));
	rw_log("nezha_store27[Preferences]: AIDA signOutOfServices ENTER services=[%s]\n", sbuf);
	if (orig_aida_signout_services != NULL) {
		orig_aida_signout_services(self, _cmd, services, context, completion);
	}
}

static void
hook_aida_signout_all(id self, SEL _cmd, id context, id completion)
{
	rw_log("nezha_store27[Preferences]: AIDA signOutOfAllServices ENTER\n");
	if (orig_aida_signout_all != NULL) {
		orig_aida_signout_all(self, _cmd, context, completion);
	}
}

/* ============================================================================
 * Auth026 Runtime Fixes:
 *   1) Checkpoint.plist async cache seeder (accountsd/Preferences/cloudphotod)
 *   2) Preferences ACMonitoredAccountStore tracker + sign-out/sign-in sidebar refresh
 *   3) CoreCDP / CoreCDPInternal / CoreCDPUI no-SEP passcode crash guard
 * ============================================================================ */

static void
rw_maybe_seed_checkpoint_plist_async(void)
{
	if (!rw_proc_wants_checkpoint_seed(g_proc)) return;
	static volatile int seeded_once = 0;
	if (__atomic_exchange_n(&seeded_once, 1, __ATOMIC_ACQ_REL) != 0) return;
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		@autoreleasepool {
			int err = 0;
			unsigned long bytes = 0UL;
			int rc = rw_seed_checkpoint_plist_at_paths(
			    "/System/Library/CoreServices/Checkpoint.xml",
			    "/var/mobile/Library/Caches/Checkpoint.plist",
			    &err, &bytes);
			if (rc == 1) {
				rw_log("nezha_store27[%s]: Checkpoint.plist cache seeded (bytes=%lu)\n", g_proc, bytes);
			} else if (rc == 0) {
				rw_log("nezha_store27[%s]: Checkpoint.plist cache already valid (bytes=%lu)\n", g_proc, bytes);
			} else {
				rw_log("nezha_store27[%s]: Checkpoint.plist cache seed failed rc=%d errno=%d\n", g_proc, rc, err);
			}
		}
	});
}

/* --- Fix #3 (Auth027): Preferences AccountsStateProvider / MonitoredAccountStoreDelegateAdaptor auto-refresh --- */
static pthread_mutex_t g_pref_mon_mu = PTHREAD_MUTEX_INITIALIZER;
static NSHashTable *g_pref_mon_stores = nil;
static NSHashTable *g_pref_mon_delegates = nil;
static volatile int g_pref_refresh_running = 0;
static volatile int64_t g_pref_notif_last_ms = 0LL;
static volatile uint32_t g_pref_adaptor_log_cnt = 0u;

typedef id (*rw_acmon_init_td_fn_t)(__attribute__((ns_consumed)) id, SEL, id, id)
    __attribute__((ns_returns_retained));
typedef id (*rw_acmon_init_tpd_fn_t)(__attribute__((ns_consumed)) id, SEL, id, id, id)
    __attribute__((ns_returns_retained));
typedef id (*rw_acmon_init_full_fn_t)(__attribute__((ns_consumed)) id, SEL, id, id, id, id, id)
    __attribute__((ns_returns_retained));
typedef id (*rw_pref_adaptor_init_fn_t)(__attribute__((ns_consumed)) id, SEL)
    __attribute__((ns_returns_retained));

static rw_acmon_init_td_fn_t orig_acmon_init_td = NULL;
static rw_acmon_init_tpd_fn_t orig_acmon_init_tpd = NULL;
static rw_acmon_init_full_fn_t orig_acmon_init_full = NULL;
static void (*orig_acmon_add_del)(id, SEL, id) = NULL;
static void (*orig_acmon_reg_comp)(id, SEL, id) = NULL;
static BOOL (*orig_acmon_reg_sync)(id, SEL, NSError *__autoreleasing *) = NULL;
static id (*orig_acmon_accounts)(id, SEL) = NULL;

static rw_pref_adaptor_init_fn_t orig_pref_adaptor_init = NULL;
static void (*orig_pref_adaptor_added)(id, SEL, id) = NULL;
static void (*orig_pref_adaptor_removed)(id, SEL, id) = NULL;
static void (*orig_pref_adaptor_modified)(id, SEL, id) = NULL;
static void (*orig_pref_signin_did_complete)(id, SEL, id, id) = NULL;

static void
rw_pref_track_monitored_store(id store)
{
	if (!g_is_preferences || store == nil) return;
	pthread_mutex_lock(&g_pref_mon_mu);
	if (g_pref_mon_stores == nil) {
		g_pref_mon_stores = [NSHashTable weakObjectsHashTable];
	}
	[g_pref_mon_stores addObject:store];
	pthread_mutex_unlock(&g_pref_mon_mu);
}

static void
rw_pref_track_monitored_delegate(id delegateObj)
{
	if (!g_is_preferences || delegateObj == nil) return;
	if (!rw_pref_should_notify_sidebar_delegate(delegateObj)) return;
	pthread_mutex_lock(&g_pref_mon_mu);
	if (g_pref_mon_delegates == nil) {
		g_pref_mon_delegates = [NSHashTable weakObjectsHashTable];
	}
	[g_pref_mon_delegates addObject:delegateObj];
	pthread_mutex_unlock(&g_pref_mon_mu);
}

static id __attribute__((ns_returns_retained))
hook_acmon_init_td(__attribute__((ns_consumed)) id self, SEL _cmd, id types, id delegateObj)
{
	rw_pref_track_monitored_delegate(delegateObj);
	id ret = orig_acmon_init_td != NULL ? orig_acmon_init_td(self, _cmd, types, delegateObj) : nil;
	rw_pref_track_monitored_store(ret);
	return ret;
}

static id __attribute__((ns_returns_retained))
hook_acmon_init_tpd(__attribute__((ns_consumed)) id self, SEL _cmd, id types, id props, id delegateObj)
{
	rw_pref_track_monitored_delegate(delegateObj);
	id ret = orig_acmon_init_tpd != NULL ? orig_acmon_init_tpd(self, _cmd, types, props, delegateObj) : nil;
	rw_pref_track_monitored_store(ret);
	return ret;
}

static id __attribute__((ns_returns_retained))
hook_acmon_init_full(__attribute__((ns_consumed)) id self, SEL _cmd, id ep, id bid, id types, id props, id delegateObj)
{
	rw_pref_track_monitored_delegate(delegateObj);
	id ret = orig_acmon_init_full != NULL ? orig_acmon_init_full(self, _cmd, ep, bid, types, props, delegateObj) : nil;
	rw_pref_track_monitored_store(ret);
	return ret;
}

static void
hook_acmon_add_del(id self, SEL _cmd, id delegateObj)
{
	rw_pref_track_monitored_store(self);
	rw_pref_track_monitored_delegate(delegateObj);
	if (orig_acmon_add_del != NULL) {
		orig_acmon_add_del(self, _cmd, delegateObj);
	}
}

static void
hook_acmon_reg_comp(id self, SEL _cmd, id completion)
{
	rw_pref_track_monitored_store(self);
	if (orig_acmon_reg_comp != NULL) {
		orig_acmon_reg_comp(self, _cmd, completion);
	}
}

static BOOL
hook_acmon_reg_sync(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	rw_pref_track_monitored_store(self);
	return orig_acmon_reg_sync != NULL ? orig_acmon_reg_sync(self, _cmd, error) : NO;
}

static id
hook_acmon_accounts(id self, SEL _cmd)
{
	rw_pref_track_monitored_store(self);
	return orig_acmon_accounts != NULL ? orig_acmon_accounts(self, _cmd) : nil;
}

static id __attribute__((ns_returns_retained))
hook_pref_adaptor_init(__attribute__((ns_consumed)) id self, SEL _cmd)
{
	id ret = orig_pref_adaptor_init != NULL ? orig_pref_adaptor_init(self, _cmd) : nil;
	rw_pref_track_monitored_delegate(ret);
	return ret;
}

static void
hook_pref_adaptor_added(id self, SEL _cmd, id acct)
{
	rw_pref_track_monitored_delegate(self);
	if (__atomic_fetch_add(&g_pref_adaptor_log_cnt, 1u, __ATOMIC_RELAXED) < 24u) {
		rw_log("nezha_store27[Preferences]: MonitoredAccountStoreDelegateAdaptor accountWasAdded (acct=%d)\n", acct != nil ? 1 : 0);
	}
	if (orig_pref_adaptor_added != NULL) {
		orig_pref_adaptor_added(self, _cmd, acct);
	}
}

static void
hook_pref_adaptor_removed(id self, SEL _cmd, id acct)
{
	rw_pref_track_monitored_delegate(self);
	if (__atomic_fetch_add(&g_pref_adaptor_log_cnt, 1u, __ATOMIC_RELAXED) < 24u) {
		rw_log("nezha_store27[Preferences]: MonitoredAccountStoreDelegateAdaptor accountWasRemoved (acct=%d)\n", acct != nil ? 1 : 0);
	}
	if (orig_pref_adaptor_removed != NULL) {
		orig_pref_adaptor_removed(self, _cmd, acct);
	}
}

static void
hook_pref_adaptor_modified(id self, SEL _cmd, id acct)
{
	rw_pref_track_monitored_delegate(self);
	if (__atomic_fetch_add(&g_pref_adaptor_log_cnt, 1u, __ATOMIC_RELAXED) < 24u) {
		rw_log("nezha_store27[Preferences]: MonitoredAccountStoreDelegateAdaptor accountWasModified (acct=%d)\n", acct != nil ? 1 : 0);
	}
	if (orig_pref_adaptor_modified != NULL) {
		orig_pref_adaptor_modified(self, _cmd, acct);
	}
}

/* --- Fix #4 (Auth028): Swift ContinuousClock/SuspendingClock 19.2MHz deadline drift fix --- */
typedef void (*rw_swift_deadline_orig_fn)(long long sec, long long nsec,
    long long tsec, long long tnsec, int clock, void *job);
typedef void (*rw_swift_deadline_hook_fn)(long long sec, long long nsec,
    long long tsec, long long tnsec, int clock, void *job,
    rw_swift_deadline_orig_fn original);
typedef void (*rw_swift_get_time_fn)(long long *sec, long long *nsec, int clock);
typedef void (*rw_swift_enqueue_global_fn)(void *job);

static rw_swift_get_time_fn g_swift_get_time = NULL;
static rw_swift_enqueue_global_fn g_swift_enqueue_global = NULL;
static rw_swift_deadline_hook_fn g_swift_deadline_prev_hook = NULL;
static volatile uint32_t g_swift_deadline_log_cnt = 0u;

static void
rw_pref_swift_enqueue_trampoline(void *ctx)
{
	if (g_swift_enqueue_global != NULL && ctx != NULL) {
		g_swift_enqueue_global(ctx);
	}
}

static void
rw_pref_swift_enqueue_with_deadline(long long sec, long long nsec,
    long long tsec, long long tnsec, int clock, void *job,
    rw_swift_deadline_orig_fn original)
{
	if ((clock == 1 || clock == 2) && job != NULL &&
	    g_swift_get_time != NULL && g_swift_enqueue_global != NULL) {
		long long now_sec = 0LL, now_nsec = 0LL;
		g_swift_get_time(&now_sec, &now_nsec, clock);
		int64_t delta_ns = 0LL;
		if (rw_swift_compute_deadline_delta_ns(sec, nsec, now_sec, now_nsec, &delta_ns)) {
			if (__atomic_fetch_add(&g_swift_deadline_log_cnt, 1u, __ATOMIC_RELAXED) < 24u) {
				rw_log("nezha_store27[Preferences]: swift deadline fix clock=%d now=%lld.%03lld target=%lld.%03lld delta_ms=%lld\n",
				    clock, now_sec, now_nsec / 1000000LL, sec, nsec / 1000000LL, (long long)(delta_ns / 1000000LL));
			}
			if (delta_ns <= 0LL) {
				g_swift_enqueue_global(job);
			} else {
				dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, delta_ns),
				    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
				    job, rw_pref_swift_enqueue_trampoline);
			}
			return;
		}
	}
	if (g_swift_deadline_prev_hook != NULL) {
		g_swift_deadline_prev_hook(sec, nsec, tsec, tnsec, clock, job, original);
	} else if (original != NULL) {
		original(sec, nsec, tsec, tnsec, clock, job);
	}
}

static volatile int g_pref_last_primary_state = -1;
static void (*orig_aaui_signin_did_complete)(id, SEL, id, id) = NULL;
static void (*orig_ac_primary_with_comp)(id, SEL, id) = NULL;
static volatile uint32_t g_pref_primary_comp_log_cnt = 0u;

static void
rw_pref_run_sidebar_refresh_once(NSString *reasonStr, BOOL allowReregister)
{
	if (__atomic_exchange_n(&g_pref_refresh_running, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	@autoreleasepool {
		int cacheCleared = 0;
		int aaCacheSync = 0;
		Class storeCacheCls = objc_getClass("ACAccountStoreCache");
		if (storeCacheCls != Nil) {
			SEL sharedSel = sel_registerName("sharedCache");
			if ([storeCacheCls respondsToSelector:sharedSel]) {
				id sc = ((id (*)(id, SEL))objc_msgSend)(storeCacheCls, sharedSel);
				if (sc != nil) {
					SEL clearAllSel = sel_registerName("_clearAllCaches");
					SEL clearTypeSel = sel_registerName("clearCachedAccountsForType:");
					if ([sc respondsToSelector:clearAllSel]) {
						((void (*)(id, SEL))objc_msgSend)(sc, clearAllSel);
						cacheCleared |= 1;
					} else if ([sc respondsToSelector:clearTypeSel]) {
						((void (*)(id, SEL, id))objc_msgSend)(sc, clearTypeSel, @"com.apple.account.AppleAccount");
						cacheCleared |= 1;
					}
				}
			}
		}
		id prim = nil;
		Class acStoreCls = objc_getClass("ACAccountStore");
		if (acStoreCls != Nil) {
			SEL defSel = sel_registerName("defaultStore");
			if ([acStoreCls respondsToSelector:defSel]) {
				id defStore = ((id (*)(id, SEL))objc_msgSend)(acStoreCls, defSel);
				SEL pacSel = sel_registerName("_primaryAppleAccountCache");
				if (defStore != nil && [defStore respondsToSelector:pacSel]) {
					id pac = ((id (*)(id, SEL))objc_msgSend)(defStore, pacSel);
					SEL clrSel = sel_registerName("clearCachedAccounts");
					if (pac != nil && [pac respondsToSelector:clrSel]) {
						((void (*)(id, SEL))objc_msgSend)(pac, clrSel);
						cacheCleared |= 2;
					}
				}
			}
			id freshStore = [[acStoreCls alloc] init];
			SEL primSel = sel_registerName("aa_primaryAppleAccount");
			if (freshStore != nil && [freshStore respondsToSelector:primSel]) {
				prim = ((id (*)(id, SEL))objc_msgSend)(freshStore, primSel);
			}
		}
		BOOL hasPrimary = (prim != nil);
		int curState = hasPrimary ? 1 : 0;
		int prevState = __atomic_exchange_n(&g_pref_last_primary_state, curState, __ATOMIC_ACQ_REL);
		BOOL stateFlipped = (prevState != -1 && prevState != curState);
		BOOL isNotifOnly = (reasonStr != nil && [reasonStr isEqualToString:@"ac-store-did-change"]);
		if (isNotifOnly && !stateFlipped && prevState != -1) {
			__atomic_store_n(&g_pref_refresh_running, 0, __ATOMIC_RELEASE);
			return;
		}

		Class aaCacheCls = objc_getClass("AAAppleAccountInformationCache");
		if (aaCacheCls != Nil) {
			id aaCache = [[aaCacheCls alloc] init];
			if (aaCache != nil) {
				if (!hasPrimary) {
					SEL resetSel = sel_registerName("resetAccountInfoToSignedOutState");
					if ([aaCache respondsToSelector:resetSel]) {
						((void (*)(id, SEL))objc_msgSend)(aaCache, resetSel);
						aaCacheSync = 1;
					}
				} else {
					SEL updSel = sel_registerName("updateAccountInformationCacheForAppleAccount:");
					if ([aaCache respondsToSelector:updSel]) {
						((void (*)(id, SEL, id))objc_msgSend)(aaCache, updSel, prim);
						aaCacheSync = 2;
					}
				}
			}
		}

		NSArray *stores = nil;
		NSArray *trackedDels = nil;
		pthread_mutex_lock(&g_pref_mon_mu);
		if (g_pref_mon_stores != nil) stores = [g_pref_mon_stores allObjects];
		if (g_pref_mon_delegates != nil) trackedDels = [g_pref_mon_delegates allObjects];
		pthread_mutex_unlock(&g_pref_mon_mu);

		NSMutableArray *allDels = [NSMutableArray array];
		for (id d in trackedDels) {
			if (rw_pref_should_notify_sidebar_delegate(d) && [allDels indexOfObjectIdenticalTo:d] == NSNotFound) {
				[allDels addObject:d];
			}
		}
		SEL allDelsSel = sel_registerName("_allDelegates");
		unsigned long refreshedStores = 0UL;
		SEL reregSel = sel_registerName("_reregisterForAccountType:");
		for (id ms in stores) {
			if (ms == nil) continue;
			if ([ms respondsToSelector:allDelsSel]) {
				id ds = ((id (*)(id, SEL))objc_msgSend)(ms, allDelsSel);
				if ([ds isKindOfClass:[NSArray class]]) {
					for (id d in (NSArray *)ds) {
						if (rw_pref_should_notify_sidebar_delegate(d) && [allDels indexOfObjectIdenticalTo:d] == NSNotFound) {
							[allDels addObject:d];
						}
					}
				}
			}
			if (allowReregister && [ms respondsToSelector:reregSel]) {
				((void (*)(id, SEL, id))objc_msgSend)(ms, reregSel, @"com.apple.account.AppleAccount");
				refreshedStores++;
			}
		}

		unsigned long wokenDels = 0UL;
		SEL addSel = sel_registerName("accountWasAdded:");
		SEL remSel = sel_registerName("accountWasRemoved:");
		SEL modSel = sel_registerName("accountWasModified:");
		for (id d in allDels) {
			if (hasPrimary && [d respondsToSelector:addSel]) {
				((void (*)(id, SEL, id))objc_msgSend)(d, addSel, prim);
				wokenDels++;
			} else if (!hasPrimary && [d respondsToSelector:remSel]) {
				((void (*)(id, SEL, id))objc_msgSend)(d, remSel, nil);
				wokenDels++;
			} else if ([d respondsToSelector:modSel]) {
				((void (*)(id, SEL, id))objc_msgSend)(d, modSel, prim);
				wokenDels++;
			}
		}
		if (stateFlipped) {
			dispatch_async(dispatch_get_main_queue(), ^{
				[[NSNotificationCenter defaultCenter] postNotificationName:@"AAUIProfilePictureStoreDidChangeNotification" object:nil];
			});
		}
		rw_log("nezha_store27[Preferences]: sidebar refresh (%s) primary=%d flip=%d cache_cleared=%d aa_cache=%d delegates=%lu stores=%lu\n",
		    reasonStr != nil ? reasonStr.UTF8String : "?",
		    hasPrimary ? 1 : 0, stateFlipped ? 1 : 0, cacheCleared, aaCacheSync, wokenDels, refreshedStores);
	}
	__atomic_store_n(&g_pref_refresh_running, 0, __ATOMIC_RELEASE);
}

static void
rw_pref_schedule_sidebar_refresh(const char *reason, BOOL expectSignedOut)
{
	(void)expectSignedOut;
	if (!g_is_preferences) return;
	NSString *reasonStr = reason != NULL ? [NSString stringWithUTF8String:reason] : @"refresh";
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		rw_pref_run_sidebar_refresh_once(reasonStr, YES);
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300LL * (int64_t)NSEC_PER_MSEC),
	    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		rw_pref_run_sidebar_refresh_once(reasonStr, NO);
	});
}

static void
hook_pref_signin_did_complete(id self, SEL _cmd, id controller, id results)
{
	BOOL cloudOk = rw_aida_signin_result_cloud_ok(results) ? YES : NO;
	rw_log("nezha_store27[Preferences]: AppleAccountSignInSheet didComplete cloud_ok=%d\n", cloudOk ? 1 : 0);
	if (cloudOk && orig_pref_signin_did_complete != NULL) {
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			rw_pref_run_sidebar_refresh_once(@"signin-sheet-did-complete", YES);
		});
		id selfRef = self;
		id ctrlRef = controller;
		id resRef = results;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300LL * (int64_t)NSEC_PER_MSEC),
		    dispatch_get_main_queue(), ^{
			orig_pref_signin_did_complete(selfRef, _cmd, ctrlRef, resRef);
		});
		return;
	}
	if (orig_pref_signin_did_complete != NULL) {
		orig_pref_signin_did_complete(self, _cmd, controller, results);
	}
}

static void
hook_aaui_signin_did_complete(id self, SEL _cmd, id serviceCtrl, id results)
{
	BOOL cloudOk = rw_aida_signin_result_cloud_ok(results) ? YES : NO;
	rw_log("nezha_store27[Preferences]: AAUISignInController didComplete cloud_ok=%d\n", cloudOk ? 1 : 0);
	if (cloudOk && orig_aaui_signin_did_complete != NULL) {
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			rw_pref_run_sidebar_refresh_once(@"aaui-signin-complete", YES);
		});
		id selfRef = self;
		id svcRef = serviceCtrl;
		id resRef = results;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300LL * (int64_t)NSEC_PER_MSEC),
		    dispatch_get_main_queue(), ^{
			orig_aaui_signin_did_complete(selfRef, _cmd, svcRef, resRef);
		});
		return;
	}
	if (orig_aaui_signin_did_complete != NULL) {
		orig_aaui_signin_did_complete(self, _cmd, serviceCtrl, results);
	}
}

static void
hook_pref_ac_primary_with_completion(id self, SEL _cmd, id completion)
{
	if (orig_ac_primary_with_comp == NULL) return;
	if (completion == nil) {
		orig_ac_primary_with_comp(self, _cmd, completion);
		return;
	}
	void (^origComp)(id, id) = [completion copy];
	void (^wrapped)(id, id) = ^(id acct, id err) {
		if (__atomic_fetch_add(&g_pref_primary_comp_log_cnt, 1u, __ATOMIC_RELAXED) < 24u) {
			unsigned long fnLen = 0UL;
			if (acct != nil) {
				SEL fnSel = sel_registerName("userFullName");
				if ([acct respondsToSelector:fnSel]) {
					id fn = ((id (*)(id, SEL))objc_msgSend)(acct, fnSel);
					if ([fn isKindOfClass:[NSString class]]) fnLen = [(NSString *)fn length];
				}
			}
			rw_log("nezha_store27[Preferences]: aa_primaryAppleAccountWithCompletion -> acct=%d fullName_len=%lu err=%d\n",
			    acct != nil ? 1 : 0, fnLen, err != nil ? 1 : 0);
		}
		origComp(acct, err);
	};
	orig_ac_primary_with_comp(self, _cmd, wrapped);
}

/* --- Fix #1: CoreCDP / CoreCDPInternal / CoreCDPUI no-SEP passcode crash guard --- */
static volatile int g_pref_cdp_done = 0;
static volatile uint32_t g_cdp_no_secret_log_cnt = 0u;
static volatile uint32_t g_cdp_laui_log_cnt = 0u;

static BOOL (*orig_cdp_proxy_has_local_secret)(id, SEL) = NULL;
static BOOL (*orig_cdp_dev_has_local_secret)(id, SEL) = NULL;
static BOOL (*orig_cdp_laui_avail)(id, SEL) = NULL;
static void (*orig_cdp_ui_prompt_local)(id, SEL, id, id) = NULL;
static void (*orig_cdp_ui_create_local)(id, SEL, id, id) = NULL;

static BOOL
hook_cdp_proxy_has_local_secret(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	if (__atomic_fetch_add(&g_cdp_no_secret_log_cnt, 1u, __ATOMIC_RELAXED) < 12u) {
		rw_log("nezha_store27[%s]: CDPDLocalDeviceSecretProxyImpl hasLocalSecret -> NO (no SEP)\n", g_proc);
	}
	return NO;
}

static BOOL
hook_cdp_dev_has_local_secret(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	if (__atomic_fetch_add(&g_cdp_no_secret_log_cnt, 1u, __ATOMIC_RELAXED) < 12u) {
		rw_log("nezha_store27[%s]: CDPLocalDevice hasLocalSecret -> NO (no SEP)\n", g_proc);
	}
	return NO;
}

static BOOL
hook_cdp_laui_avail(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	if (__atomic_fetch_add(&g_cdp_laui_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
		rw_log("nezha_store27[Preferences]: CDPLAUIService isLAUIAvailableForCurrentProcess -> NO (no SEP)\n");
	}
	return NO;
}

static void
hook_cdp_ui_prompt_local(id self, SEL _cmd, id ctx, void (^completion)(id, NSError *))
{
	(void)self;
	(void)_cmd;
	(void)ctx;
	rw_log("nezha_store27[Preferences]: CDPUIController promptForLocalSecret -> fast-fail CDPStateError:-5306 (no SEP)\n");
	if (completion != nil) {
		void (^comp)(id, NSError *) = [completion copy];
		dispatch_async(dispatch_get_main_queue(), ^{
			NSError *err = [NSError errorWithDomain:@"CDPStateError" code:-5306 userInfo:nil];
			comp(nil, err);
		});
	}
}

static void
hook_cdp_ui_create_local(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *))
{
	(void)self;
	(void)_cmd;
	(void)ctx;
	rw_log("nezha_store27[Preferences]: CDPUIController createLocalSecret -> fast-cancel CDPStateError:-5307 (no SEP)\n");
	if (completion != nil) {
		void (^comp)(BOOL, NSError *) = [completion copy];
		dispatch_async(dispatch_get_main_queue(), ^{
			NSError *err = [NSError errorWithDomain:@"CDPStateError" code:-5307 userInfo:nil];
			comp(NO, err);
		});
	}
}

static volatile int g_passd_all_done = 0;
static volatile int g_pref_all_done = 0;
static volatile int g_akd_all_done = 0;
static bool g_wants_vfx = false;

static void
install_anisette_hooks(void)
{
	static bool done_nat = false;
	static bool done_svc = false;
	static bool done_apc = false;
	static bool done_ams_ani = false;
	static bool done_ams_kb = false;
	static bool done_req_ani = false;
	static bool done_akd_aps = false;
	static bool done_akd_srp_parameters = false;
	static bool done_akd_srp_error_metadata = false;
	static bool done_akd_aias = false;
	static bool done_req_gsa_hdrs = false;
	static bool done_baa_headers = false;
	__atomic_store_n(&g_gsa_device_id_resolver, rw_gsa_runtime_resolve_device_id, __ATOMIC_RELEASE);
	__atomic_store_n(&g_baa_xpc_local_user_resolver, rw_baa_runtime_resolve_local_user_for_mid, __ATOMIC_RELEASE);
	static bool done_aa_prov = false;
	static bool done_aa_abs = false;
	static bool done_aa_pair = false;
	static bool done_aa_nac = false;

	if (!done_akd_aias && objc_getClass("AIASRequest") != Nil) {
		if (rw_hook_method("AIASRequest",
		        "initWithURL:data:clientInfo:proxiedClientInfo:companionClientInfo:appleITeamId:appleIClientId:additionalHeaders:",
		        false, (IMP)hook_aias_init, (IMP *)&orig_aias_init)) {
			done_akd_aias = true;
			rw_record_boot_hooks(RW_GRP_AK_APS, 1);
			rw_log("nezha_store27[%s]: AIASRequest GSA client-info/device pairing armed\n", g_proc);
		}
	}

	if (g_is_akd && !done_akd_srp_error_metadata && objc_getClass("AKSRPService") != Nil) {
		if (rw_hook_method("AKSRPService", "_parseFailedServerResponse:withError:context:completion:",
		        false, (IMP)hook_ak_srp_failed_response, (IMP *)&orig_ak_srp_failed_response)) {
			done_akd_srp_error_metadata = true;
			rw_record_boot_hooks(RW_GRP_AK_APS, 1);
		}
	}

	if (!done_baa_headers && objc_getClass("AKBAAAttestationData") != Nil) {
		if (rw_hook_method("AKBAAAttestationData", "_addAnisetteHeaders:",
		        false, (IMP)hook_baa_add_anisette_headers, (IMP *)&orig_baa_add_anisette_headers)) {
			done_baa_headers = true;
			rw_record_boot_hooks(RW_GRP_AK_NAT, 1);
		}
	}

	if (g_is_akd && !done_akd_srp_parameters &&
	    objc_getClass("AKSRPAuthenticationContextHelper") != Nil) {
		if (rw_hook_method("AKSRPAuthenticationContextHelper", "_authenticationParameters:",
		        false, (IMP)hook_ak_srp_parameters, (IMP *)&orig_ak_srp_parameters)) {
			done_akd_srp_parameters = true;
			rw_record_boot_hooks(RW_GRP_AK_APS, 1);
		}
	}

	if (g_is_akd && !done_akd_aps && objc_getClass("AKAppleIDPushHelperService") != Nil) {
		done_akd_aps = true;
		int pcnt = 0;
		if (rw_hook_method("AKAppleIDPushHelperService", "_publicAPSToken",
		        false, (IMP)hook_ak_public_aps_token, (IMP *)&orig_ak_public_aps_token)) {
			pcnt++;
		}
		if (rw_hook_method("AKAppleIDPushHelperService", "_shouldProcessPushMessage:withAccount:",
		        false, (IMP)hook_ak_should_process_push, (IMP *)&orig_ak_should_process_push)) {
			pcnt++;
		}
		if (pcnt > 0) {
			rw_record_boot_hooks(RW_GRP_AK_APS, pcnt);
			if (g_store_verbose) {
				rw_log("nezha_store27[akd]: AKAppleIDPushHelperService hooks armed (%d)\n", pcnt);
			}
		}
	}
	static bool done_akd_ids_phone = false;
	if (g_is_akd && !done_akd_ids_phone && objc_getClass("IDSPhoneCertificateVendor") != Nil) {
		if (rw_hook_method("IDSPhoneCertificateVendor", "_isPhoneCertificateVendorSupported",
		        false, (IMP)hook_ids_phone_cert_supported, (IMP *)&orig_ids_phone_cert_supported)) {
			done_akd_ids_phone = true;
			rw_record_boot_hooks(RW_GRP_AK_APS, 1);
			rw_log("nezha_store27[akd]: IDSPhoneCertificateVendor _isPhoneCertificateVendorSupported fast-NO armed\n");
		}
	}
	if (rw_proc_wants_aa_hooks(g_proc)) {
		if (!done_aa_prov && objc_getClass("AADeviceProvisioningSession") != Nil) {
			done_aa_prov = true;
			if (rw_hook_method("AADeviceProvisioningSession", "deviceProvisioningInfo",
			        false, (IMP)hook_aa_dev_prov_info, (IMP *)&orig_aa_dev_prov_info)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
				if (g_store_verbose) {
					rw_log("redwood_store[%s]: AADeviceProvisioningSession opt-in relay armed\n", g_proc);
				}
			}
		}
		if (!done_aa_abs && objc_getClass("AAURLSessionContext") != Nil) {
			done_aa_abs = true;
			if (rw_hook_method("AAURLSessionContext", "_additionalAbsintheHeadersForData:withFlowID:completion:",
			        false, (IMP)hook_aa_absinthe_hdrs, (IMP *)&orig_aa_absinthe_hdrs)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
				if (g_store_verbose) {
					rw_log("redwood_store[%s]: AAURLSessionContext opt-in Absinthe skip armed\n", g_proc);
				}
			}
		}
		if (!done_aa_pair && objc_getClass("AARequest") != Nil) {
			int pcnt = 0;
			pcnt += rw_hook_method("AARequest", "urlRequest", false,
			    (IMP)hook_aa_req_urlreq, (IMP *)&orig_aa_req_urlreq) ? 1 : 0;
			pcnt += rw_hook_method("NSMutableURLRequest", "aa_addClientInfoHeaders", false,
			    (IMP)hook_aa_add_client_info_hdrs, (IMP *)&orig_aa_add_client_info_hdrs) ? 1 : 0;
			pcnt += rw_hook_method("NSMutableURLRequest", "aa_addDeviceIDHeader", false,
			    (IMP)hook_aa_add_device_id_hdr, (IMP *)&orig_aa_add_device_id_hdr) ? 1 : 0;
			if (!g_is_preferences && objc_getClass("AALoginAccountRequest") != Nil) {
				pcnt += rw_hook_method("AALoginAccountRequest", "urlRequest", false,
				    (IMP)hook_aa_login_req_urlreq, (IMP *)&orig_aa_login_req_urlreq) ? 1 : 0;
			}
			if (objc_getClass("AAURLSessionContext") != Nil) {
				pcnt += rw_hook_method("AAURLSessionContext", "URLSession:task:getAppleIDHeadersForResponse:completionHandler:", false,
				    (IMP)hook_aa_session_ctx_get_headers, (IMP *)&orig_aa_session_ctx_get_headers) ? 1 : 0;
			}
			if (pcnt > 0) {
				done_aa_pair = true;
				rw_record_boot_hooks(RW_GRP_AA, pcnt);
				rw_log("nezha_store27[%s]: AppleAccount iCloud client-info/device pairing armed (%d)\n", g_proc, pcnt);
			}
		}
		static bool done_aa_login_diag = false;
		if (g_is_preferences && !done_aa_login_diag && objc_getClass("AALoginAccountResponse") != Nil) {
			int dcnt = 0;
			dcnt += rw_hook_method("AALoginAccountResponse", "initWithHTTPResponse:data:", false,
			    (IMP)hook_aa_login_resp_init, (IMP *)&orig_aa_login_resp_init) ? 1 : 0;
			dcnt += rw_hook_method("AALoginAccountRequest", "urlRequest", false,
			    (IMP)hook_aa_login_req_urlreq, (IMP *)&orig_aa_login_req_urlreq) ? 1 : 0;
			if (dcnt > 0) {
				done_aa_login_diag = true;
				rw_log("nezha_store27[Preferences]: AALoginAccountResponse/Request diag armed (%d)\n", dcnt);
			}
		}
	}
	static bool done_ak_session_pair = false;
	if (!done_ak_session_pair && objc_getClass("AKAppleIDSession") != Nil) {
		int scnt = 0;
		scnt += rw_hook_method("AKAppleIDSession", "URLSession:task:getAppleIDHeadersForResponse:completionHandler:", false,
		    (IMP)hook_ak_session_get_headers, (IMP *)&orig_ak_session_get_headers) ? 1 : 0;
		scnt += rw_hook_method("AKAppleIDSession", "URLSession:task:getAppleIDRequestOrHeadersForResponse:completionHandler:", false,
		    (IMP)hook_ak_session_get_req_or_headers, (IMP *)&orig_ak_session_get_req_or_headers) ? 1 : 0;
		scnt += rw_hook_method("AKAppleIDSession", "appleIDHeadersForRequest:", false,
		    (IMP)hook_ak_session_appleid_headers_for_req, (IMP *)&orig_ak_session_appleid_headers_for_req) ? 1 : 0;
		scnt += rw_hook_method("AKAppleIDSession", "appleIDHeadersForRequest:completion:", false,
		    (IMP)hook_ak_session_appleid_headers_for_req_cb, (IMP *)&orig_ak_session_appleid_headers_for_req_cb) ? 1 : 0;

		if (scnt > 0) {
			done_ak_session_pair = true;
			rw_record_boot_hooks(RW_GRP_AK_REQ, scnt);
			rw_log("nezha_store27[%s]: AKAppleIDSession iCloud/GSA header pairing armed (%d)\n", g_proc, scnt);
		}
	}
	static bool done_ak_res_delegate_pair = false;
	if (!done_ak_res_delegate_pair && rw_proc_wants_icloud_net_pair_hooks(g_proc) &&
	    objc_getClass("AKAppleIDServerResourceLoadDelegate") != Nil) {
		int rcnt = 0;
		rcnt += rw_hook_method("AKAppleIDServerResourceLoadDelegate", "signRequest:", false,
		    (IMP)hook_ak_res_delegate_sign_req, (IMP *)&orig_ak_res_delegate_sign_req) ? 1 : 0;
		rcnt += rw_hook_method("AKAppleIDServerResourceLoadDelegate", "signRequest:withCompletionHandler:", false,
		    (IMP)hook_ak_res_delegate_sign_req_cb, (IMP *)&orig_ak_res_delegate_sign_req_cb) ? 1 : 0;
		if (rcnt > 0) {
			done_ak_res_delegate_pair = true;
			rw_record_boot_hooks(RW_GRP_AK_REQ, rcnt);
			rw_log("nezha_store27[%s]: AKAppleIDServerResourceLoadDelegate pairing armed (%d)\n", g_proc, rcnt);
		}
	}
	static bool done_nsurlsession_pair = false;
	if (!done_nsurlsession_pair && rw_proc_wants_icloud_net_pair_hooks(g_proc) &&
	    objc_getClass("NSURLSession") != Nil) {
		int ncnt = 0;
		ncnt += rw_hook_method("NSURLSession", "dataTaskWithRequest:", false,
		    (IMP)hook_nsurlsession_data_task_req, (IMP *)&orig_nsurlsession_data_task_req) ? 1 : 0;
		ncnt += rw_hook_method("NSURLSession", "dataTaskWithRequest:completionHandler:", false,
		    (IMP)hook_nsurlsession_data_task_req_cb, (IMP *)&orig_nsurlsession_data_task_req_cb) ? 1 : 0;
		ncnt += rw_hook_method("NSURLSession", "uploadTaskWithRequest:fromData:", false,
		    (IMP)hook_nsurlsession_upload_task_req_data, (IMP *)&orig_nsurlsession_upload_task_req_data) ? 1 : 0;
		ncnt += rw_hook_method("NSURLSession", "uploadTaskWithRequest:fromData:completionHandler:", false,
		    (IMP)hook_nsurlsession_upload_task_req_data_cb, (IMP *)&orig_nsurlsession_upload_task_req_data_cb) ? 1 : 0;
		if (objc_getClass("NSURLConnection") != Nil) {
			ncnt += rw_hook_method("NSURLConnection", "initWithRequest:delegate:", false,
			    (IMP)hook_nsurlconn_init_req_del, (IMP *)&orig_nsurlconn_init_req_del) ? 1 : 0;
			ncnt += rw_hook_method("NSURLConnection", "initWithRequest:delegate:startImmediately:", false,
			    (IMP)hook_nsurlconn_init_req_del_start, (IMP *)&orig_nsurlconn_init_req_del_start) ? 1 : 0;
		}
		if (ncnt > 0) {
			done_nsurlsession_pair = true;
			rw_record_boot_hooks(RW_GRP_AA, ncnt);
			rw_log("nezha_store27[%s]: NSURLSession/NSURLConnection iCloud/GSA outgoing pairing armed (%d)\n", g_proc, ncnt);
		}
	}
	static bool done_about_ui = false;
	if (g_is_preferences && !done_about_ui && objc_getClass("PSGAboutDataSource") != Nil) {
		int acnt = 0;
		acnt += rw_hook_method("PSGAboutDataSource", "_modelRegionString", false,
		    (IMP)hook_about_model_region_str, (IMP *)&orig_about_model_region_str) ? 1 : 0;
		acnt += rw_hook_method("PSGAboutDataSource", "_regulatoryModelNumberString", false,
		    (IMP)hook_about_reg_model_str, (IMP *)&orig_about_reg_model_str) ? 1 : 0;
		acnt += rw_hook_method("PSGAboutDataSource", "_addKey:localizedString:value:isCopyable:", false,
		    (IMP)hook_about_add_key_val, (IMP *)&orig_about_add_key_val) ? 1 : 0;
		acnt += rw_hook_method("PSGAboutDataSource", "_setValue:forSpecifierWithKey:", false,
		    (IMP)hook_about_set_val_for_key, (IMP *)&orig_about_set_val_for_key) ? 1 : 0;
		acnt += rw_hook_method("PSGAboutDataSource", "valueForSpecifier:", false,
		    (IMP)hook_about_val_for_spec, (IMP *)&orig_about_val_for_spec) ? 1 : 0;
		if (acnt > 0) {
			done_about_ui = true;
			__atomic_store_n(&g_pref_about_done, 1, __ATOMIC_RELEASE);
			rw_log("nezha_store27[Preferences]: PSGAboutDataSource ModelNumber/SerialNumber display armed (%d)\n", acnt);
		}
	}
	static bool done_rui_diag = false;
	if (g_is_preferences && !done_rui_diag && objc_getClass("RUIXMLSanitizer") != Nil) {
		if (rw_hook_method("RUIXMLSanitizer", "sanitizedXMLElementWithData:error:", false,
		        (IMP)hook_rui_sanitize_data, (IMP *)&orig_rui_sanitize_data)) {
			done_rui_diag = true;
			rw_log("nezha_store27[Preferences]: RUIXMLSanitizer non-PII error diag armed\n");
		}
	}
	static bool done_nsxml_diag = false;
	if (g_is_preferences && !done_nsxml_diag && objc_getClass("NSXMLParser") != Nil) {
		if (rw_hook_method("NSXMLParser", "initWithData:", false,
		        (IMP)hook_nsxml_init_data, (IMP *)&orig_nsxml_init_data)) {
			done_nsxml_diag = true;
			rw_log("nezha_store27[Preferences]: NSXMLParser big-doc non-PII diag armed\n");
		}
	}
	static bool done_ac_monitored = false;
	if (g_is_preferences && !done_ac_monitored && objc_getClass("ACMonitoredAccountStore") != Nil) {
		int mscnt = 0;
		Class monCls = objc_getClass("ACMonitoredAccountStore");
		Method mi1 = class_getInstanceMethod(monCls, sel_registerName("initWithAccountTypes:delegate:"));
		if (mi1 != NULL && method_getNumberOfArguments(mi1) == 4) {
			mscnt += rw_hook_method("ACMonitoredAccountStore", "initWithAccountTypes:delegate:", false,
			    (IMP)hook_acmon_init_td, (IMP *)&orig_acmon_init_td) ? 1 : 0;
		}
		Method mi2 = class_getInstanceMethod(monCls, sel_registerName("initWithAccountTypes:propertiesToPrefetch:delegate:"));
		if (mi2 != NULL && method_getNumberOfArguments(mi2) == 5) {
			mscnt += rw_hook_method("ACMonitoredAccountStore", "initWithAccountTypes:propertiesToPrefetch:delegate:", false,
			    (IMP)hook_acmon_init_tpd, (IMP *)&orig_acmon_init_tpd) ? 1 : 0;
		}
		Method mi3 = class_getInstanceMethod(monCls, sel_registerName("initWithWithRemoteEndpoint:effectiveBundleID:accountTypes:propertiesToPrefetch:delegate:"));
		if (mi3 != NULL && method_getNumberOfArguments(mi3) == 7) {
			mscnt += rw_hook_method("ACMonitoredAccountStore", "initWithWithRemoteEndpoint:effectiveBundleID:accountTypes:propertiesToPrefetch:delegate:", false,
			    (IMP)hook_acmon_init_full, (IMP *)&orig_acmon_init_full) ? 1 : 0;
		}
		Method mad = class_getInstanceMethod(monCls, sel_registerName("addDelegate:"));
		if (mad != NULL && method_getNumberOfArguments(mad) == 3) {
			mscnt += rw_hook_method("ACMonitoredAccountStore", "addDelegate:", false,
			    (IMP)hook_acmon_add_del, (IMP *)&orig_acmon_add_del) ? 1 : 0;
		}
		Method m1 = class_getInstanceMethod(monCls, sel_registerName("registerWithCompletion:"));
		if (m1 != NULL && method_getNumberOfArguments(m1) == 3) {
			mscnt += rw_hook_method("ACMonitoredAccountStore", "registerWithCompletion:", false,
			    (IMP)hook_acmon_reg_comp, (IMP *)&orig_acmon_reg_comp) ? 1 : 0;
		}
		Method m2 = class_getInstanceMethod(monCls, sel_registerName("registerSynchronouslyWithError:"));
		if (m2 != NULL && method_getNumberOfArguments(m2) == 3) {
			mscnt += rw_hook_method("ACMonitoredAccountStore", "registerSynchronouslyWithError:", false,
			    (IMP)hook_acmon_reg_sync, (IMP *)&orig_acmon_reg_sync) ? 1 : 0;
		}
		Method m3 = class_getInstanceMethod(monCls, sel_registerName("monitoredAccounts"));
		if (m3 != NULL && method_getNumberOfArguments(m3) == 2) {
			mscnt += rw_hook_method("ACMonitoredAccountStore", "monitoredAccounts", false,
			    (IMP)hook_acmon_accounts, (IMP *)&orig_acmon_accounts) ? 1 : 0;
		}
		if (mscnt > 0) {
			done_ac_monitored = true;
			rw_log("nezha_store27[Preferences]: ACMonitoredAccountStore sidebar-refresh tracker armed (%d)\n", mscnt);
		}
	}
	static bool done_pref_adaptor = false;
	if (g_is_preferences && !done_pref_adaptor) {
		int acnt = 0;
		Class adCls = objc_getClass("_TtC11SettingsApp36MonitoredAccountStoreDelegateAdaptor");
		if (adCls != Nil) {
			Method ma0 = class_getInstanceMethod(adCls, sel_registerName("init"));
			if (ma0 != NULL && method_getNumberOfArguments(ma0) == 2) {
				acnt += rw_hook_method("_TtC11SettingsApp36MonitoredAccountStoreDelegateAdaptor", "init", false,
				    (IMP)hook_pref_adaptor_init, (IMP *)&orig_pref_adaptor_init) ? 1 : 0;
			}
			Method ma1 = class_getInstanceMethod(adCls, sel_registerName("accountWasAdded:"));
			if (ma1 != NULL && method_getNumberOfArguments(ma1) == 3) {
				acnt += rw_hook_method("_TtC11SettingsApp36MonitoredAccountStoreDelegateAdaptor", "accountWasAdded:", false,
				    (IMP)hook_pref_adaptor_added, (IMP *)&orig_pref_adaptor_added) ? 1 : 0;
			}
			Method ma2 = class_getInstanceMethod(adCls, sel_registerName("accountWasRemoved:"));
			if (ma2 != NULL && method_getNumberOfArguments(ma2) == 3) {
				acnt += rw_hook_method("_TtC11SettingsApp36MonitoredAccountStoreDelegateAdaptor", "accountWasRemoved:", false,
				    (IMP)hook_pref_adaptor_removed, (IMP *)&orig_pref_adaptor_removed) ? 1 : 0;
			}
			Method ma3 = class_getInstanceMethod(adCls, sel_registerName("accountWasModified:"));
			if (ma3 != NULL && method_getNumberOfArguments(ma3) == 3) {
				acnt += rw_hook_method("_TtC11SettingsApp36MonitoredAccountStoreDelegateAdaptor", "accountWasModified:", false,
				    (IMP)hook_pref_adaptor_modified, (IMP *)&orig_pref_adaptor_modified) ? 1 : 0;
			}
		}
		Class scCls = objc_getClass("_TtCV11SettingsApp23AppleAccountSignInSheet11Coordinator");
		if (scCls != Nil) {
			Method msc = class_getInstanceMethod(scCls, sel_registerName("signInController:didCompleteWithOperationsResults:"));
			if (msc != NULL && method_getNumberOfArguments(msc) == 4) {
				acnt += rw_hook_method("_TtCV11SettingsApp23AppleAccountSignInSheet11Coordinator",
				    "signInController:didCompleteWithOperationsResults:", false,
				    (IMP)hook_pref_signin_did_complete, (IMP *)&orig_pref_signin_did_complete) ? 1 : 0;
			}
		}
		if (acnt > 0) {
			done_pref_adaptor = true;
			rw_log("nezha_store27[Preferences]: SettingsApp sidebar adaptor + SignInSheet hook armed (%d)\n", acnt);
		}
	}
	static bool done_swift_deadline = false;
	if (g_is_preferences && !done_swift_deadline) {
		rw_swift_get_time_fn gt = (rw_swift_get_time_fn)dlsym(RTLD_DEFAULT, "swift_get_time");
		rw_swift_enqueue_global_fn eq = (rw_swift_enqueue_global_fn)dlsym(RTLD_DEFAULT, "swift_task_enqueueGlobal");
		rw_swift_deadline_hook_fn *slot = (rw_swift_deadline_hook_fn *)dlsym(RTLD_DEFAULT, "swift_task_enqueueGlobalWithDeadline_hook");
		if (gt != NULL && eq != NULL && slot != NULL) {
			g_swift_get_time = gt;
			g_swift_enqueue_global = eq;
			g_swift_deadline_prev_hook = *slot;
			*slot = rw_pref_swift_enqueue_with_deadline;
			done_swift_deadline = true;
			rw_log("nezha_store27[Preferences]: Swift ContinuousClock/SuspendingClock 19.2MHz deadline hook armed\n");
		}
	}
	static bool done_aaui_signin = false;
	if (g_is_preferences && !done_aaui_signin && objc_getClass("AAUISignInController") != Nil) {
		Class aauiCls = objc_getClass("AAUISignInController");
		Method mAaui = class_getInstanceMethod(aauiCls, sel_registerName("serviceSignInController:didCompleteWithOperationsResults:"));
		if (mAaui != NULL && method_getNumberOfArguments(mAaui) == 4) {
			if (rw_hook_method("AAUISignInController", "serviceSignInController:didCompleteWithOperationsResults:", false,
			    (IMP)hook_aaui_signin_did_complete, (IMP *)&orig_aaui_signin_did_complete)) {
				done_aaui_signin = true;
				rw_log("nezha_store27[Preferences]: AAUISignInController completion sync hook armed\n");
			}
		}
	}
	static bool done_pref_primary_comp = false;
	if (g_is_preferences && !done_pref_primary_comp && objc_getClass("ACAccountStore") != Nil) {
		Class acCls = objc_getClass("ACAccountStore");
		Method mPrim = class_getInstanceMethod(acCls, sel_registerName("aa_primaryAppleAccountWithCompletion:"));
		if (mPrim != NULL && method_getNumberOfArguments(mPrim) == 3) {
			if (rw_hook_method("ACAccountStore", "aa_primaryAppleAccountWithCompletion:", false,
			    (IMP)hook_pref_ac_primary_with_completion, (IMP *)&orig_ac_primary_with_comp)) {
				done_pref_primary_comp = true;
				rw_log("nezha_store27[Preferences]: aa_primaryAppleAccountWithCompletion diag armed\n");
			}
		}
	}
	static bool done_pref_acct_notif = false;
	if (g_is_preferences && !done_pref_acct_notif) {
		done_pref_acct_notif = true;
		[[NSNotificationCenter defaultCenter] addObserverForName:@"ACDAccountStoreDidChangeNotification"
		    object:nil queue:nil usingBlock:^(NSNotification *note) {
			(void)note;
			int64_t now = rw_monotonic_ms();
			int64_t prev = __atomic_load_n(&g_pref_notif_last_ms, __ATOMIC_RELAXED);
			if (now - prev >= 250LL && __atomic_compare_exchange_n(&g_pref_notif_last_ms, &prev, now, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
				dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
					rw_pref_run_sidebar_refresh_once(@"ac-store-did-change", NO);
				});
			}
		}];
		[[NSNotificationCenter defaultCenter] addObserverForName:@"ACAccountStoreDidChangeNotification"
		    object:nil queue:nil usingBlock:^(NSNotification *note) {
			(void)note;
			int64_t now = rw_monotonic_ms();
			int64_t prev = __atomic_load_n(&g_pref_notif_last_ms, __ATOMIC_RELAXED);
			if (now - prev >= 250LL && __atomic_compare_exchange_n(&g_pref_notif_last_ms, &prev, now, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
				dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
					rw_pref_run_sidebar_refresh_once(@"ac-store-did-change", NO);
				});
			}
		}];
		rw_log("nezha_store27[Preferences]: ACAccountStoreDidChangeNotification sidebar bridge armed\n");
	}
	static bool done_cdp_local_secret = false;
	if (rw_proc_wants_cdp_nosep_guard(g_proc) && !done_cdp_local_secret &&
	    (objc_getClass("CDPDLocalDeviceSecretProxyImpl") != Nil || objc_getClass("CDPLocalDevice") != Nil)) {
		int ccnt = 0;
		Class pCls = objc_getClass("CDPDLocalDeviceSecretProxyImpl");
		if (pCls != Nil) {
			Method pm = class_getInstanceMethod(pCls, sel_registerName("hasLocalSecret"));
			if (pm != NULL && method_getNumberOfArguments(pm) == 2) {
				ccnt += rw_hook_method("CDPDLocalDeviceSecretProxyImpl", "hasLocalSecret", false,
				    (IMP)hook_cdp_proxy_has_local_secret, (IMP *)&orig_cdp_proxy_has_local_secret) ? 1 : 0;
			}
		}
		Class dCls = objc_getClass("CDPLocalDevice");
		if (dCls != Nil) {
			Method dm = class_getInstanceMethod(dCls, sel_registerName("hasLocalSecret"));
			if (dm != NULL && method_getNumberOfArguments(dm) == 2) {
				ccnt += rw_hook_method("CDPLocalDevice", "hasLocalSecret", false,
				    (IMP)hook_cdp_dev_has_local_secret, (IMP *)&orig_cdp_dev_has_local_secret) ? 1 : 0;
			}
		}
		if (ccnt > 0) {
			done_cdp_local_secret = true;
			rw_log("nezha_store27[%s]: CoreCDP hasLocalSecret no-SEP guard armed (%d)\n", g_proc, ccnt);
		}
	}
	static bool done_cdp_laui = false;
	if (g_is_preferences && !done_cdp_laui &&
	    (objc_getClass("CDPLAUIService") != Nil || objc_getClass("CDPUIController") != Nil)) {
		int lcnt = 0;
		Class laCls = objc_getClass("CDPLAUIService");
		if (laCls != Nil) {
			Method lm = class_getClassMethod(laCls, sel_registerName("isLAUIAvailableForCurrentProcess"));
			if (lm != NULL && method_getNumberOfArguments(lm) == 2) {
				lcnt += rw_hook_method("CDPLAUIService", "isLAUIAvailableForCurrentProcess", true,
				    (IMP)hook_cdp_laui_avail, (IMP *)&orig_cdp_laui_avail) ? 1 : 0;
			}
		}
		Class uiCls = objc_getClass("CDPUIController");
		if (uiCls != Nil) {
			Method um1 = class_getInstanceMethod(uiCls, sel_registerName("cdpContext:promptForLocalSecretWithCompletion:"));
			if (um1 != NULL && method_getNumberOfArguments(um1) == 4) {
				lcnt += rw_hook_method("CDPUIController", "cdpContext:promptForLocalSecretWithCompletion:", false,
				    (IMP)hook_cdp_ui_prompt_local, (IMP *)&orig_cdp_ui_prompt_local) ? 1 : 0;
			}
			Method um2 = class_getInstanceMethod(uiCls, sel_registerName("cdpContext:createLocalSecretWithCompletion:"));
			if (um2 != NULL && method_getNumberOfArguments(um2) == 4) {
				lcnt += rw_hook_method("CDPUIController", "cdpContext:createLocalSecretWithCompletion:", false,
				    (IMP)hook_cdp_ui_create_local, (IMP *)&orig_cdp_ui_create_local) ? 1 : 0;
			}
		}
		if (lcnt > 0) {
			done_cdp_laui = true;
			__atomic_store_n(&g_pref_cdp_done, 1, __ATOMIC_RELEASE);
			rw_log("nezha_store27[Preferences]: CoreCDPUI LAUI/local-secret no-SEP crash guard armed (%d)\n", lcnt);
		}
	}
	static bool done_aida_mgr = false;
	if (g_is_preferences && !done_aida_mgr && objc_getClass("AIDAServiceOwnersManager") != Nil) {
		int aidacnt = 0;
		aidacnt += rw_hook_method("AIDAServiceOwnersManager", "accountForService:", false,
		    (IMP)hook_aida_account_for_service, (IMP *)&orig_aida_account_for_service) ? 1 : 0;
		aidacnt += rw_hook_method("AIDAServiceOwnersManager", "signInService:withContext:completion:", false,
		    (IMP)hook_aida_signin_service, (IMP *)&orig_aida_signin_service) ? 1 : 0;
		aidacnt += rw_hook_method("AIDAServiceOwnersManager", "signOutService:withContext:completion:", false,
		    (IMP)hook_aida_signout_service, (IMP *)&orig_aida_signout_service) ? 1 : 0;
		aidacnt += rw_hook_method("AIDAServiceOwnersManager", "signInToServices:usingContext:completion:", false,
		    (IMP)hook_aida_signin_services, (IMP *)&orig_aida_signin_services) ? 1 : 0;
		aidacnt += rw_hook_method("AIDAServiceOwnersManager", "signOutOfServices:usingContext:completion:", false,
		    (IMP)hook_aida_signout_services, (IMP *)&orig_aida_signout_services) ? 1 : 0;
		aidacnt += rw_hook_method("AIDAServiceOwnersManager", "signOutOfAllServicesUsingContext:completion:", false,
		    (IMP)hook_aida_signout_all, (IMP *)&orig_aida_signout_all) ? 1 : 0;
		if (aidacnt > 0) {
			done_aida_mgr = true;
			rw_log("nezha_store27[Preferences]: AIDAServiceOwnersManager secondary-service watchdog+trace armed (%d)\n", aidacnt);
		}
	}
	static bool done_mb_prebuddy = false;
	if ((g_is_accountsd || g_is_preferences) && !done_mb_prebuddy &&
	    objc_getClass("MBPrebuddyAccountNotificationPlugin") != Nil) {
		int mcnt = 0;
		mcnt += rw_hook_method("MBPrebuddyAccountNotificationPlugin", "account:willChangeWithType:inStore:oldAccount:", false,
		    (IMP)hook_mb_prebuddy_will_change, (IMP *)&orig_mb_prebuddy_will_change) ? 1 : 0;
		mcnt += rw_hook_method("MBPrebuddyAccountNotificationPlugin", "account:didPerformActionsForDataclasses:", false,
		    (IMP)hook_mb_prebuddy_did_perform, (IMP *)&orig_mb_prebuddy_did_perform) ? 1 : 0;
		mcnt += rw_hook_method("MBPrebuddyAccountNotificationPlugin", "_shouldUpdateFollowUpForDataclasses:", false,
		    (IMP)hook_mb_prebuddy_should_update, (IMP *)&orig_mb_prebuddy_should_update) ? 1 : 0;
		mcnt += rw_hook_method("MBPrebuddyAccountNotificationPlugin", "_updateFollowUp", false,
		    (IMP)hook_mb_prebuddy_update_fu, (IMP *)&orig_mb_prebuddy_update_fu) ? 1 : 0;
		if (mcnt > 0) {
			done_mb_prebuddy = true;
			__atomic_store_n(&g_acd_mb_done, 1, __ATOMIC_RELEASE);
			rw_log("nezha_store27[%s]: MBPrebuddyAccountNotificationPlugin 0ms backupd guard armed (%d)\n", g_proc, mcnt);
		}
	}
	static bool done_mb_prebuddy_mgr = false;
	if ((g_is_accountsd || g_is_preferences) && !done_mb_prebuddy_mgr &&
	    objc_getClass("MBPrebuddyManager") != Nil) {
		int pmcnt = 0;
		pmcnt += rw_hook_method("MBPrebuddyManager", "cancelPrebuddyOnAccountSignOut", false,
		    (IMP)hook_mb_prebuddy_mgr_cancel, (IMP *)&orig_mb_prebuddy_mgr_cancel) ? 1 : 0;
		pmcnt += rw_hook_method("MBPrebuddyManager", "updateFollowUp", false,
		    (IMP)hook_mb_prebuddy_mgr_update, (IMP *)&orig_mb_prebuddy_mgr_update) ? 1 : 0;
		if (pmcnt > 0) {
			done_mb_prebuddy_mgr = true;
			rw_log("nezha_store27[%s]: MBPrebuddyManager 0ms backupd guard armed (%d)\n", g_proc, pmcnt);
		}
	}
	static bool done_mb_mgr = false;
	if (rw_proc_wants_aa_hooks(g_proc) && !done_mb_mgr &&
	    (objc_getClass("MBXPCClient") != Nil || objc_getClass("MBManagerClient") != Nil || objc_getClass("MBManager") != Nil)) {
		const char *mbMgrClasses[3] = { "MBXPCClient", "MBManagerClient", "MBManager" };
		struct {
			const char *sel;
			unsigned int nargs;
			IMP hook;
			IMP *orig;
		} mbSpecs[] = {
			{ "restoreState", 2u, (IMP)hook_mb_mgr_restore_state, (IMP *)&orig_mb_mgr_restore_state },
			{ "restoreStateWithError:", 3u, (IMP)hook_mb_mgr_restore_state_err, (IMP *)&orig_mb_mgr_restore_state_err },
			{ "backupState", 2u, (IMP)hook_mb_mgr_backup_state, (IMP *)&orig_mb_mgr_backup_state },
			{ "backupStateWithError:", 3u, (IMP)hook_mb_mgr_backup_state_err, (IMP *)&orig_mb_mgr_backup_state_err },
			{ "isBackupEnabled", 2u, (IMP)hook_mb_mgr_is_backup_enabled, (IMP *)&orig_mb_mgr_is_backup_enabled },
			{ "dateOfLastBackup", 2u, (IMP)hook_mb_mgr_date_last_backup, (IMP *)&orig_mb_mgr_date_last_backup },
			{ "dateOfLastBackupWithError:", 3u, (IMP)hook_mb_mgr_date_last_backup_err, (IMP *)&orig_mb_mgr_date_last_backup_err },
			{ "fetchiCloudRestoreIsCompleteWithCompletion:", 3u, (IMP)hook_mb_mgr_fetch_restore_complete, (IMP *)&orig_mb_mgr_fetch_restore_complete },
		};
		int mgrArmed = 0;
		for (size_t ci = 0u; ci < 3u; ci++) {
			Class cls = objc_getClass(mbMgrClasses[ci]);
			if (cls == Nil) continue;
			for (size_t si = 0u; si < sizeof(mbSpecs) / sizeof(mbSpecs[0]); si++) {
				Method m = class_getInstanceMethod(cls, sel_registerName(mbSpecs[si].sel));
				if (m != NULL && method_getNumberOfArguments(m) == mbSpecs[si].nargs &&
				    method_getImplementation(m) != mbSpecs[si].hook) {
					if (rw_hook_method(mbMgrClasses[ci], mbSpecs[si].sel, false,
					        mbSpecs[si].hook, mbSpecs[si].orig)) {
						mgrArmed++;
					}
				}
			}
		}
		if (mgrArmed > 0) {
			done_mb_mgr = true;
			rw_log("nezha_store27[%s]: MBManager idle-state guard armed (%d)\n", g_proc, mgrArmed);
		}
	}
	static bool done_mb_conn = false;
	if (rw_proc_wants_aa_hooks(g_proc) && !done_mb_conn && objc_getClass("MBConnection") != Nil) {
		Class mbCls = objc_getClass("MBConnection");
		Method mbM = class_getInstanceMethod(mbCls, sel_registerName("sendMessageWithReplyAndSync:error:"));
		if (mbM != NULL && method_getNumberOfArguments(mbM) == 4) {
			if (rw_hook_method("MBConnection", "sendMessageWithReplyAndSync:error:", false,
			        (IMP)hook_mb_conn_send_sync, (IMP *)&orig_mb_conn_send_sync)) {
				done_mb_conn = true;
				rw_log("nezha_store27[%s]: MBConnection sendMessageWithReplyAndSync 0ms fast-fail armed\n", g_proc);
			}
		}
	}

	if (rw_proc_wants_aa_hooks(g_proc) && !done_aa_nac &&
	    objc_getClass("AAAbsintheSigner") != Nil) {
		if (rw_hook_method("AAAbsintheSigner", "signatureForData:completion:", false,
		        (IMP)hook_aa_absinthe_signer_sig, (IMP *)&orig_aa_absinthe_signer_sig)) {
			done_aa_nac = true;
			rw_record_boot_hooks(RW_GRP_AA, 1);
			rw_log("nezha_store27[%s]: AAAbsintheSigner %s armed\n", g_proc,
			    rw_proc_wants_nac_signer_hooks(g_proc) ? "native bridge" : "0ms fast-nil guard");
		}
	}

	static bool done_aa_so_ctrl = false;
	static bool done_aaui_so_del = false;
	static bool done_aaui_conv_del = false;
	static bool done_aaui_dls = false;
	static bool done_aa_ff = false;
	static bool done_aaui_ff = false;
	static bool done_aaui_so_ui = false;
	static bool done_ids_signin = false;
	static bool done_acd_can_rm = false;

	if (rw_proc_wants_signout_hooks(g_proc)) {
		if (!done_aa_so_ctrl && objc_getClass("AASignOutFlowController") != Nil) {
			done_aa_so_ctrl = true;
			if (rw_hook_method("AASignOutFlowController", "signOutAppleAccount:completion:",
			        false, (IMP)hook_aa_so_start, (IMP *)&orig_aa_so_start)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
				rw_log("nezha_store27[%s]: AASignOutFlowController hook armed\n", g_proc);
			}
		}
		if (!done_aaui_so_del && objc_getClass("AAUISignOutFlowControllerDelegate") != Nil) {
			done_aaui_so_del = true;
			if (rw_hook_method("AAUISignOutFlowControllerDelegate", "_completedRestoreFromiCloud:",
			        false, (IMP)hook_aaui_completed_restore, (IMP *)&orig_aaui_completed_restore)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aaui_conv_del && objc_getClass("AAUIAccountConversionSignOutFlowControllerDelegate") != Nil) {
			done_aaui_conv_del = true;
			if (rw_hook_method("AAUIAccountConversionSignOutFlowControllerDelegate", "_completedRestoreFromiCloud:",
			        false, (IMP)hook_aaui_conv_completed_restore, (IMP *)&orig_aaui_conv_completed_restore)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aaui_dls && objc_getClass("AAUIDeviceLocatorService") != Nil) {
			done_aaui_dls = true;
			int dcnt = 0;
			dcnt += rw_hook_method("AAUIDeviceLocatorService", "isStateKnown",
			    false, (IMP)hook_aaui_dls_state_known, (IMP *)&orig_aaui_dls_state_known) ? 1 : 0;
			dcnt += rw_hook_method("AAUIDeviceLocatorService", "isEnabled",
			    false, (IMP)hook_aaui_dls_enabled, (IMP *)&orig_aaui_dls_enabled) ? 1 : 0;
			if (dcnt > 0) {
				rw_record_boot_hooks(RW_GRP_AA, dcnt);
				rw_log("nezha_store27[%s]: AAUIDeviceLocatorService no-FMIP guard armed (%d)\n", g_proc, dcnt);
			}
		}
		if (!done_aa_ff && objc_getClass("AAFeatureFlags") != Nil) {
			done_aa_ff = true;
			if (rw_hook_method("AAFeatureFlags", "isBetterSignOutEnabled",
			        true, (IMP)hook_aa_better_signout, (IMP *)&orig_aa_better_signout)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aaui_ff && objc_getClass("AAUIFeatureFlags") != Nil) {
			done_aaui_ff = true;
			if (rw_hook_method("AAUIFeatureFlags", "isSignOutRedesignEnabled",
			        true, (IMP)hook_aaui_signout_redesign, (IMP *)&orig_aaui_signout_redesign)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (!done_aaui_so_ui && objc_getClass("AAUISignOutController") != Nil) {
			done_aaui_so_ui = true;
			if (rw_hook_method("AAUISignOutController", "_dataclassOptions",
			        false, (IMP)hook_aaui_so_dataclass_opts, (IMP *)&orig_aaui_so_dataclass_opts)) {
				rw_record_boot_hooks(RW_GRP_AA, 1);
			}
		}
		if (g_is_preferences && !done_ids_signin && objc_getClass("IDSSignInController") != Nil) {
			done_ids_signin = true;
			int icnt = 0;
			icnt += rw_hook_method("IDSSignInController", "signInTimeout",
			    false, (IMP)hook_ids_signin_timeout, (IMP *)&orig_ids_signin_timeout) ? 1 : 0;
			icnt += rw_hook_method("IDSSignInController",
			    "signInUsername:withProvidedCredential:onService:waitUntilRegistered:completion:",
			    false, (IMP)hook_ids_signin_cred, (IMP *)&orig_ids_signin_cred) ? 1 : 0;
			icnt += rw_hook_method("IDSSignInController",
			    "signInUsername:onService:waitUntilRegistered:withCompletion:",
			    false, (IMP)hook_ids_signin_user, (IMP *)&orig_ids_signin_user) ? 1 : 0;
			if (icnt > 0) {
				rw_record_boot_hooks(RW_GRP_AA, icnt);
				rw_log("nezha_store27[%s]: IDSSignInController fast-signin guard armed (%d)\n", g_proc, icnt);
			}
		}
	}
	if (g_is_accountsd && !done_acd_can_rm && objc_getClass("ACDAccountNotifier") != Nil) {
		done_acd_can_rm = true;
		if (rw_hook_method("ACDAccountNotifier", "canRemoveAccount:inStore:error:",
		        false, (IMP)hook_acd_can_remove, (IMP *)&orig_acd_can_remove)) {
			rw_record_boot_hooks(RW_GRP_AA, 1);
			rw_log("nezha_store27[%s]: ACDAccountNotifier canRemoveAccount override armed\n", g_proc);
		}
	}

	if (!done_nat && objc_getClass("AKNativeAnisetteService") != Nil) {
		done_nat = true;
		int cnt = 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:",
		    false, (IMP)hook_nat_fetch, (IMP *)&orig_nat_fetch) ? 1 : 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "provisionAnisetteWithCompletion:",
		    false, (IMP)hook_nat_prov, (IMP *)&orig_nat_prov) ? 1 : 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "syncAnisetteWithSIMData:completion:",
		    false, (IMP)hook_nat_sync, (IMP *)&orig_nat_sync) ? 1 : 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "legacyAnisetteDataForDSID:withCompletion:",
		    false, (IMP)hook_nat_legacy, (IMP *)&orig_nat_legacy) ? 1 : 0;
		cnt += rw_hook_method("AKNativeAnisetteService", "fetchAttestationDataForRequestData:completion:",
		    false, (IMP)hook_nat_att_req, (IMP *)&orig_nat_att_req) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_AK_NAT, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[%s]: AKNativeAnisetteService opt-in relay armed (%d)\n", g_proc, cnt);
		}
	}
	if (!done_svc && objc_getClass("AKAnisetteProvisioningService") != Nil) {
		done_svc = true;
		int cnt = 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "fetchAnisetteDataForContext:provisionIfNecessary:withCompletion:",
		    false, (IMP)hook_svc_fetch, (IMP *)&orig_svc_fetch) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "provisionAnisetteForContext:withCompletion:",
		    false, (IMP)hook_svc_prov, (IMP *)&orig_svc_prov) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "syncAnisetteForContext:withSIMData:completion:",
		    false, (IMP)hook_svc_sync, (IMP *)&orig_svc_sync) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "fetchAnisetteDataAndProvisionIfNecessary:device:completion:",
		    false, (IMP)hook_svc_fetch_dev, (IMP *)&orig_svc_fetch_dev) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "provisionAnisetteForDevice:completion:",
		    false, (IMP)hook_svc_prov_dev, (IMP *)&orig_svc_prov_dev) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "syncAnisetteWithSIMData:device:completion:",
		    false, (IMP)hook_svc_sync_dev, (IMP *)&orig_svc_sync_dev) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "legacyAnisetteDataForDSID:device:completion:",
		    false, (IMP)hook_svc_legacy_dev, (IMP *)&orig_svc_legacy_dev) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "legacyAnisetteDataForContext:DSID:withCompletion:",
		    false, (IMP)hook_svc_legacy_ctx, (IMP *)&orig_svc_legacy_ctx) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "attestationDataForRequestData:completion:",
		    false, (IMP)hook_svc_att_req, (IMP *)&orig_svc_att_req) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningService", "attestationDataForDevice:withRequest:completion:",
		    false, (IMP)hook_svc_att_dev, (IMP *)&orig_svc_att_dev) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_AK_SVC, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[%s]: AKAnisetteProvisioningService XPC relay armed (%d)\n", g_proc, cnt);
		}
	}
	if (!done_apc && objc_getClass("AKAnisetteProvisioningController") != Nil) {
		done_apc = true;
		int cnt = 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "anisetteDataWithError:",
		    false, (IMP)hook_apc_data_err, (IMP *)&orig_apc_data_err) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "anisetteDataWithCompletion:",
		    false, (IMP)hook_apc_data_comp, (IMP *)&orig_apc_data_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "anisetteDataForURLRequest:error:",
		    false, (IMP)hook_apc_req_err, (IMP *)&orig_apc_req_err) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "anisetteDataForURLRequest:completion:",
		    false, (IMP)hook_apc_req_comp, (IMP *)&orig_apc_req_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "fetchAnisetteDataAndProvisionIfNecessary:error:",
		    false, (IMP)hook_apc_fetch_err, (IMP *)&orig_apc_fetch_err) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "fetchAnisetteDataAndProvisionIfNecessary:withCompletion:",
		    false, (IMP)hook_apc_fetch_comp, (IMP *)&orig_apc_fetch_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "_fetchAnisetteDataAndProvisionIfNecessary:error:",
		    false, (IMP)hook_apc_ifetch_err, (IMP *)&orig_apc_ifetch_err) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "_fetchAnisetteDataAndProvisionIfNecessary:withCompletion:",
		    false, (IMP)hook_apc_ifetch_comp, (IMP *)&orig_apc_ifetch_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "legacyAnisetteDataForDSID:withCompletion:",
		    false, (IMP)hook_apc_legacy_comp, (IMP *)&orig_apc_legacy_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "syncWithSIMData:completion:",
		    false, (IMP)hook_apc_sync_comp, (IMP *)&orig_apc_sync_comp) ? 1 : 0;
		cnt += rw_hook_method("AKAnisetteProvisioningController", "provisionWithCompletion:",
		    false, (IMP)hook_apc_prov_comp, (IMP *)&orig_apc_prov_comp) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_AK_APC, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[%s]: AKAnisetteProvisioningController opt-in relay armed (%d)\n", g_proc, cnt);
		}
	}
	if (!done_req_ani && objc_getClass("AKAnisetteData") != Nil) {
		if (rw_hook_method("NSMutableURLRequest", "ak_addAnisetteHeaders",
		        false, (IMP)hook_ak_add_anisette_hdrs, (IMP *)&orig_ak_add_anisette_hdrs)) {
			done_req_ani = true;
			rw_record_boot_hooks(RW_GRP_AK_REQ, 1);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: NSMutableURLRequest ak_addAnisetteHeaders paired relay armed\n", g_proc);
			}
		}
	}
	if (!done_req_gsa_hdrs && objc_getClass("AKAnisetteData") != Nil) {
		int gcnt = 0;
		gcnt += rw_hook_method("NSMutableURLRequest", "ak_addClientInfoHeader",
		    false, (IMP)hook_ak_add_client_info_hdr, (IMP *)&orig_ak_add_client_info_hdr) ? 1 : 0;
		gcnt += rw_hook_method("NSMutableURLRequest", "ak_addDeviceUDIDHeader",
		    false, (IMP)hook_ak_add_device_udid_hdr, (IMP *)&orig_ak_add_device_udid_hdr) ? 1 : 0;
		if (gcnt > 0) {
			done_req_gsa_hdrs = true;
			rw_record_boot_hooks(RW_GRP_AK_REQ, gcnt);
			if (g_is_akd || g_store_verbose) {
				rw_log("nezha_store27[%s]: NSMutableURLRequest GSA client-info/udid pairing armed (%d)\n", g_proc, gcnt);
			}
		}
	}
	if (!done_ams_ani && !g_is_preferences && objc_getClass("AMSAnisette") != Nil) {
		int cnt = 0;
		/* Do NOT short-circuit +headersForRequest:account:type:bag: so stock AMS merges both V1 MD & V1.5 AMD */
		cnt += rw_hook_method("AMSAnisette", "_headersForRequest:account:type:",
		    true, (IMP)hook_ams_anisette_ihdrs, (IMP *)&orig_ams_anisette_ihdrs) ? 1 : 0;
		cnt += rw_hook_method("AMSAnisette", "_handleActionName:actionData:account:type:bag:",
		    true, (IMP)hook_ams_ani_handle_action, (IMP *)&orig_ams_ani_handle_action) ? 1 : 0;
		cnt += rw_hook_method("AMSAnisette", "_eraseProvisioningForType:account:",
		    true, (IMP)hook_ams_ani_erase, (IMP *)&orig_ams_ani_erase) ? 1 : 0;
		cnt += rw_hook_method("AMSAnisette", "_syncMachineWithActionData:type:account:bag:",
		    true, (IMP)hook_ams_ani_sync, (IMP *)&orig_ams_ani_sync) ? 1 : 0;
		if (objc_getClass("AMSAnisetteProvisionTask") != Nil) {
			cnt += rw_hook_method("AMSAnisetteProvisionTask", "_startProvisioningWithOutputSessionID:error:",
			    false, (IMP)hook_ams_prov_start, (IMP *)&orig_ams_prov_start) ? 1 : 0;
			cnt += rw_hook_method("AMSAnisetteProvisionTask", "_processFinishProvisioningResult:sessionID:error:",
			    false, (IMP)hook_ams_prov_finish, (IMP *)&orig_ams_prov_finish) ? 1 : 0;
		}
		if (cnt > 0) {
			done_ams_ani = true;
			rw_record_boot_hooks(RW_GRP_AMS_ANI, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: AMSAnisette V1+V1.5 & ProvisionTask opt-in relay armed (%d)\n", g_proc, cnt);
			}
		}
	}
	if (!done_ams_kb && g_is_store_proc && objc_getClass("AMSKeybag") != Nil) {
		int cnt = 0;
		cnt += rw_hook_method("AMSKeybag", "keybagSyncDataWithAccountID:transactionType:error:",
		    false, (IMP)hook_kb_sync_acct, (IMP *)&orig_kb_sync_acct) ? 1 : 0;
		cnt += rw_hook_method("AMSKeybag", "keybagSyncData:transactionType:outError:",
		    false, (IMP)hook_kb_sync_legacy, (IMP *)&orig_kb_sync_legacy) ? 1 : 0;
		cnt += rw_hook_method("AMSKeybag", "keybagSyncDataWithAccountID:transactionType:errorForSwift:",
		    false, (IMP)hook_kb_sync_swift, (IMP *)&orig_kb_sync_swift) ? 1 : 0;
		cnt += rw_hook_method("AMSKeybag", "importKeybagWithData:error:",
		    false, (IMP)hook_kb_import, (IMP *)&orig_kb_import) ? 1 : 0;
		cnt += rw_hook_method("AMSKeybag", "importKeybagData:outError:",
		    false, (IMP)hook_kb_import_legacy, (IMP *)&orig_kb_import_legacy) ? 1 : 0;
		if (cnt > 0) {
			done_ams_kb = true;
			rw_record_boot_hooks(RW_GRP_AMS_KB, cnt);
			if (g_store_verbose) {
				rw_log("redwood_store[%s]: AMSKeybag opt-in kbsync fallback armed (%d)\n", g_proc, cnt);
			}
		}
	}
	if (g_is_preferences && done_aa_prov && done_aa_abs && done_aa_pair && done_ak_session_pair && done_nsurlsession_pair && done_about_ui && done_ac_monitored && done_swift_deadline && done_aaui_signin && done_aaui_dls && done_aaui_so_del && done_aaui_so_ui && done_ids_signin && done_cdp_laui && done_aida_mgr && done_mb_mgr && done_apc && done_req_ani && done_req_gsa_hdrs) {
		__atomic_store_n(&g_pref_all_done, 1, __ATOMIC_RELEASE);
	}
	if (g_is_akd && done_akd_aps && done_akd_srp_parameters && done_akd_srp_error_metadata && done_akd_aias && done_baa_headers && done_nat && done_svc && done_apc && done_req_ani && done_req_gsa_hdrs) {
		__atomic_store_n(&g_akd_all_done, 1, __ATOMIC_RELEASE);
	}
}

/* ============================================================================
 * PART 4C: appstored Plaintext .ipa DownloadDispatch Compat (Path B, Wave 9+11)
 * Strictly scoped to g_is_appstored + active loopback redwood_anisetted.
 * When iOS buyProduct returns FairPlay dp_info ("hi32"), transparently fetches
 * a non-dpInfo plaintext universal .ipa using session-bound GUID (matching
 * appstored's winning buyProduct / AMSDevice.deviceGUID), full allowlisted
 * winning auth headers (X-Token, X-Dsid, iCloud-DSID, X-Apple-ADSID,
 * X-Apple-GS-Token*, Store AMD, general ADI X-Apple-I-MD*), and unpolluted
 * winning buyProduct Cookie header across a 6-stage upstream waterfall:
 *   1. DownloadDispatch ent/download (Configurator/2.21 + paired kbsync/tail4 serial)
 *   2. volumeStoreDownloadProduct on account's exact pod (pXX-buy.itunes.apple.com)
 *   3. DownloadDispatch /r/redownload (appExtVrsId)
 *   4. DownloadDispatch /up/updateProduct (appExtVrsId, when evid > 0)
 *   5. ConfiguratorBuy MZFinance.woa/wa/buyProduct (STDRDL + sapd ActionSignature)
 *   6. ClonedAppStoreBuy (appstored's exact winning buyProduct URL/UA/auth/cookie + needDiv=0)
 * Updates AppPackage->_propertyValues so stock appstored skips DecryptDataConsumer
 * and StreamingUnzipService extracts natively via non-streamable ZIP passthrough.
 * ============================================================================ */

#define RW_DD_CONFIGURATOR_UA \
	"Configurator/2.21 (Macintosh; OS X 27.0.1; 26A434) AppleWebKit/0625.2.5.11.6"
#define RW_DD_DOWNLOAD_DISPATCH_URL \
	"https://downloaddispatch.itunes.apple.com/WebObjects/DownloadDispatch.woa/wa/ent/download"
#define RW_DD_VOLUME_STORE_PATH \
	"/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct"
#define RW_DD_REDOWNLOAD_URL \
	"https://downloaddispatch.itunes.apple.com/r/redownload"
#define RW_DD_UPDATE_PRODUCT_URL \
	"https://downloaddispatch.itunes.apple.com/up/updateProduct"
#define RW_DD_FINANCE_BUY_PRODUCT_PATH \
	"/WebObjects/MZFinance.woa/wa/buyProduct"
#define RW_DD_BUY_PRODUCT_PATH \
	"/WebObjects/MZBuy.woa/wa/buyProduct"
#define RW_DD_DEFAULT_BUY_HOST "p25-buy.itunes.apple.com"

@interface RWDDNoRedirectDelegate : NSObject <NSURLSessionTaskDelegate>
@end

@implementation RWDDNoRedirectDelegate
- (void)URLSession:(NSURLSession *)session
              task:(NSURLSessionTask *)task
willPerformHTTPRedirection:(NSHTTPURLResponse *)response
        newRequest:(NSURLRequest *)request
 completionHandler:(void (^)(NSURLRequest * _Nullable))completionHandler
{
	(void)session;
	(void)task;
	(void)response;
	(void)request;
	if (completionHandler != nil) {
		completionHandler(nil);
	}
}
@end

static pthread_mutex_t g_dd_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSString *, NSString *> *g_dd_cookies = nil;
static NSMutableDictionary<NSString *, NSString *> *g_dd_buy_cookies = nil;
static NSString *g_dd_xtoken = nil;
static NSString *g_dd_buy_xtoken = nil;
static NSString *g_dd_adsid = nil;
static NSString *g_dd_storefront = nil;
static uint64_t g_dd_dsid = 0ULL;
static NSString *g_dd_buy_host = nil;
static NSMutableDictionary<NSString *, NSString *> *g_dd_win_buy_hdrs = nil;
static NSMutableDictionary<NSString *, NSString *> *g_dd_win_buy_all_hdrs = nil;
static NSDictionary *g_dd_win_buy_body = nil;
static id g_dd_win_buy_bag = nil;
static NSString *g_dd_win_buy_cookie_raw = nil;
static NSString *g_dd_win_buy_ua = nil;
static NSString *g_dd_win_buy_url = nil;
static NSString *g_dd_win_buy_guid = nil;
static NSString *g_dd_win_buy_guid_raw = nil;
static NSString *g_dd_win_buy_hdr_names = nil;
static NSString *g_dd_win_buy_body_keys = nil;
static NSString *g_dd_win_buy_thin_hdrs = nil;
static NSString *g_dd_win_buy_resp_summary = nil;
static _Thread_local int t_in_dd_fetch = 0;

static void
rw_dd_capture_purchase_bag(id bag)
{
	if (!g_is_appstored || bag == nil) {
		return;
	}
	pthread_mutex_lock(&g_dd_cache_mu);
	g_dd_win_buy_bag = bag;
	pthread_mutex_unlock(&g_dd_cache_mu);
}

static bool
rw_dd_cookie_name_valid(const char *s)
{
	if (!rw_dd_header_value_safe(s, 256u)) {
		return false;
	}
	for (size_t i = 0u; s[i] != '\0'; i++) {
		char c = s[i];
		if (c == '=' || c == ';' || c == ',' || c == ' ' || c == '\t') {
			return false;
		}
	}
	return true;
}

static bool
rw_dd_cookie_val_valid(const char *s)
{
	if (s == NULL) {
		return false;
	}
	size_t len = 0u;
	for (; s[len] != '\0'; len++) {
		unsigned char c = (unsigned char)s[len];
		if (len >= 8192u || c < 0x20u || c == 0x7fu || c == ';') {
			return false;
		}
	}
	return true;
}

static void
rw_dd_store_cookie_pair(NSMutableDictionary<NSString *, NSString *> *dst, NSString *name, NSString *val)
{
	if (dst == nil || name == nil || val == nil) {
		return;
	}
	if (dst.count >= 128 && dst[name] == nil) {
		return;
	}
	const char *ns = name.UTF8String;
	const char *vs = val.UTF8String;
	if (!rw_dd_cookie_name_valid(ns) || !rw_dd_cookie_val_valid(vs)) {
		return;
	}
	dst[name] = val;
}

static void
rw_dd_merge_cookie_header(NSMutableDictionary<NSString *, NSString *> *dst, NSString *hdr)
{
	if (dst == nil || ![hdr isKindOfClass:[NSString class]] || hdr.length == 0 || hdr.length > 65536) {
		return;
	}
	NSCharacterSet *ws = [NSCharacterSet whitespaceAndNewlineCharacterSet];
	NSArray<NSString *> *parts = [hdr componentsSeparatedByString:@";"];
	for (NSString *part in parts) {
		NSString *trimmed = [part stringByTrimmingCharactersInSet:ws];
		NSRange eq = [trimmed rangeOfString:@"="];
		if (eq.location == NSNotFound || eq.location == 0) {
			continue;
		}
		NSString *k = [[trimmed substringToIndex:eq.location] stringByTrimmingCharactersInSet:ws];
		NSString *v = [[trimmed substringFromIndex:eq.location + 1] stringByTrimmingCharactersInSet:ws];
		rw_dd_store_cookie_pair(dst, k, v);
	}
}

static bool
rw_dd_cookie_not_expired(NSHTTPCookie *c, NSDate *now)
{
	if (c == nil) {
		return false;
	}
	NSDate *exp = c.expiresDate;
	if (exp != nil && [exp compare:now] != NSOrderedDescending) {
		return false;
	}
	return true;
}

static void
rw_dd_merge_cookie_collection(NSMutableDictionary<NSString *, NSString *> *dst, id obj,
    const char *filterTargetHost)
{
	if (dst == nil || obj == nil) {
		return;
	}
	NSDate *now = [NSDate date];
	if ([obj isKindOfClass:[NSArray class]]) {
		for (id elem in (NSArray *)obj) {
			if ([elem isKindOfClass:[NSHTTPCookie class]]) {
				NSHTTPCookie *c = (NSHTTPCookie *)elem;
				if (!rw_dd_cookie_not_expired(c, now)) {
					continue;
				}
				if (filterTargetHost != NULL &&
				    !rw_dd_cookie_domain_matches_host(c.domain.UTF8String, filterTargetHost)) {
					continue;
				}
				rw_dd_store_cookie_pair(dst, c.name, c.value);
			}
		}
	} else if ([obj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *d = (NSDictionary *)obj;
		for (id k in d) {
			id v = d[k];
			if ([v isKindOfClass:[NSHTTPCookie class]]) {
				NSHTTPCookie *c = (NSHTTPCookie *)v;
				if (!rw_dd_cookie_not_expired(c, now)) {
					continue;
				}
				if (filterTargetHost != NULL &&
				    !rw_dd_cookie_domain_matches_host(c.domain.UTF8String, filterTargetHost)) {
					continue;
				}
				rw_dd_store_cookie_pair(dst, c.name, c.value);
			} else if ([k isKindOfClass:[NSString class]] && [v isKindOfClass:[NSString class]]) {
				rw_dd_store_cookie_pair(dst, (NSString *)k, (NSString *)v);
			}
		}
	}
}

static void
rw_dd_set_header_ci(NSMutableDictionary<NSString *, NSString *> *dict, NSString *key, NSString *val)
{
	if (dict == nil || key == nil) {
		return;
	}
	NSMutableArray<NSString *> *dups = nil;
	for (NSString *ek in dict) {
		if ([ek caseInsensitiveCompare:key] == NSOrderedSame && ![ek isEqualToString:key]) {
			if (dups == nil) {
				dups = [NSMutableArray arrayWithCapacity:2];
			}
			[dups addObject:ek];
		}
	}
	for (NSString *dk in dups) {
		[dict removeObjectForKey:dk];
	}
	if (val != nil && val.length > 0) {
		dict[key] = val;
	} else {
		[dict removeObjectForKey:key];
	}
}

static NSString *
rw_dd_collect_safe_key_csv(NSArray *keys, bool (*filter_fn)(const char *))
{
	if (keys.count == 0) {
		return nil;
	}
	NSArray *sorted = [keys sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
		NSString *sa = [a isKindOfClass:[NSString class]] ? (NSString *)a : @"";
		NSString *sb = [b isKindOfClass:[NSString class]] ? (NSString *)b : @"";
		return [sa caseInsensitiveCompare:sb];
	}];
	char buf[320] = "";
	size_t pos = 0u;
	size_t skipped = 0u;
	for (id k in sorted) {
		if (![k isKindOfClass:[NSString class]]) {
			skipped++;
			continue;
		}
		const char *ks = [(NSString *)k UTF8String];
		char clean[64];
		if (ks == NULL || !rw_dd_sanitize_key_name(ks, clean, sizeof(clean))) {
			skipped++;
			continue;
		}
		if (filter_fn != NULL && !filter_fn(clean)) {
			continue;
		}
		size_t kl = strlen(clean);
		if (pos + kl + 2u < sizeof(buf) - 12u) {
			if (pos > 0u) {
				buf[pos++] = ',';
			}
			memcpy(buf + pos, clean, kl);
			pos += kl;
			buf[pos] = '\0';
		} else {
			skipped++;
		}
	}
	if (skipped > 0u && pos < sizeof(buf) - 10u) {
		snprintf(buf + pos, sizeof(buf) - pos, "%s+%zu", pos > 0u ? "," : "", skipped);
	}
	return (buf[0] != '\0') ? [NSString stringWithUTF8String:buf] : nil;
}

static void rw_dd_capture_buy_resp_diag(NSData *data, long httpStatus);
static void rw_fp_maybe_trigger_auto_enroll(uint64_t dsid, NSString *xToken, NSString *buyHost, NSString *storefront);

static void
rw_dd_capture_request_headers(id req)
{
	if (!g_is_appstored || t_in_dd_fetch > 0 || req == nil || ![req isKindOfClass:[NSURLRequest class]]) {
		return;
	}
	NSURLRequest *urlReq = (NSURLRequest *)req;
	NSURL *reqURL = urlReq.URL;
	NSString *host = reqURL.host;
	if (host == nil || !rw_dd_cookie_host_allowed(host.UTF8String)) {
		return;
	}
	bool isBuyHost = rw_dd_is_buy_host(host.UTF8String);
	NSString *path = reqURL.path;
	bool isBuyProduct = isBuyHost && path != nil && rw_dd_is_buy_product_path(path.UTF8String);
	bool isUpdateProduct = path != nil && rw_dd_is_update_product_request(host.UTF8String, path.UTF8String);
	bool isPurchaseCapture = isBuyProduct || isUpdateProduct;
	NSDictionary<NSString *, NSString *> *hdrs = urlReq.allHTTPHeaderFields;

	NSString *parsedWinURL = nil;
	NSString *parsedWinGuid = nil;
	NSString *parsedWinGuidRaw = nil;
	NSString *parsedWinHdrNames = nil;
	NSString *parsedWinThinNames = nil;
	NSString *parsedWinBodyKeys = nil;
	NSDictionary *parsedWinBody = nil;
	if (isPurchaseCapture) {
		if (isBuyProduct) {
			NSString *candURL = [NSString stringWithFormat:@"https://%@%@", [host lowercaseString], path];
			if (rw_dd_redirect_url_allowed(candURL.UTF8String, NULL, 0u)) {
				parsedWinURL = candURL;
			}
		}
		NSURLComponents *comps = [NSURLComponents componentsWithURL:reqURL resolvingAgainstBaseURL:NO];
		for (NSURLQueryItem *qi in comps.queryItems) {
			if ([qi.name isKindOfClass:[NSString class]] &&
			    [qi.name caseInsensitiveCompare:@"guid"] == NSOrderedSame &&
			    [qi.value isKindOfClass:[NSString class]]) {
				if (rw_dd_header_value_safe(qi.value.UTF8String, 64u)) {
					parsedWinGuidRaw = [qi.value copy];
				}
				char cleanG[41] = "";
				if (rw_dd_parse_hw_tail4_hex(qi.value.UTF8String, NULL, cleanG, NULL)) {
					parsedWinGuid = [NSString stringWithUTF8String:cleanG];
				}
				break;
			}
		}
		if (hdrs.count > 0) {
			parsedWinHdrNames = rw_dd_collect_safe_key_csv([hdrs allKeys], NULL);
			parsedWinThinNames = rw_dd_collect_safe_key_csv([hdrs allKeys], rw_dd_is_thinning_header);
		}
		NSData *body = urlReq.HTTPBody;
		if (body.length > 0 && body.length <= 262144) {
			id pl = [NSPropertyListSerialization propertyListWithData:body
			                                                  options:NSPropertyListImmutable
			                                                   format:NULL
			                                                    error:nil];
			if (pl == nil) {
				pl = [NSJSONSerialization JSONObjectWithData:body options:0 error:nil];
			}
			if ([pl isKindOfClass:[NSDictionary class]]) {
				NSDictionary *bd = (NSDictionary *)pl;
				if (bd.count <= 64) {
					parsedWinBody = [bd copy];
				}
				parsedWinBodyKeys = rw_dd_collect_safe_key_csv([bd allKeys], NULL);
				if ([bd[@"guid"] isKindOfClass:[NSString class]]) {
					NSString *bg = (NSString *)bd[@"guid"];
					if (parsedWinGuidRaw == nil && rw_dd_header_value_safe(bg.UTF8String, 64u)) {
						parsedWinGuidRaw = [bg copy];
					}
					if (parsedWinGuid == nil) {
						char cleanG[41] = "";
						if (rw_dd_parse_hw_tail4_hex(bg.UTF8String, NULL, cleanG, NULL)) {
							parsedWinGuid = [NSString stringWithUTF8String:cleanG];
						}
					}
				}
			}
		}
	}

	pthread_mutex_lock(&g_dd_cache_mu);
	if (g_dd_cookies == nil) {
		g_dd_cookies = [NSMutableDictionary dictionaryWithCapacity:24];
	}
	if (g_dd_buy_cookies == nil) {
		g_dd_buy_cookies = [NSMutableDictionary dictionaryWithCapacity:24];
	}
	if (g_dd_win_buy_hdrs == nil) {
		g_dd_win_buy_hdrs = [NSMutableDictionary dictionaryWithCapacity:16];
	}
	if (g_dd_win_buy_all_hdrs == nil) {
		g_dd_win_buy_all_hdrs = [NSMutableDictionary dictionaryWithCapacity:24];
	}
	if (isBuyHost) {
		g_dd_buy_host = [host lowercaseString];
	}
	if (isPurchaseCapture) {
		if (isBuyProduct && parsedWinURL.length > 0) {
			g_dd_win_buy_url = parsedWinURL;
		}
		if (parsedWinGuid.length > 0) {
			g_dd_win_buy_guid = parsedWinGuid;
		}
		if (parsedWinGuidRaw.length > 0) {
			g_dd_win_buy_guid_raw = parsedWinGuidRaw;
		}
		if (parsedWinHdrNames.length > 0 &&
		    (g_dd_win_buy_hdr_names == nil || parsedWinHdrNames.length >= g_dd_win_buy_hdr_names.length)) {
			g_dd_win_buy_hdr_names = parsedWinHdrNames;
		}
		if (parsedWinThinNames.length > 0) {
			g_dd_win_buy_thin_hdrs = parsedWinThinNames;
		}
		if (parsedWinBodyKeys.length > 0) {
			g_dd_win_buy_body_keys = parsedWinBodyKeys;
		}
		if (parsedWinBody.count > 0) {
			g_dd_win_buy_body = parsedWinBody;
		}
	}
	for (NSString *k in hdrs) {
		id vo = hdrs[k];
		if (![k isKindOfClass:[NSString class]] || ![vo isKindOfClass:[NSString class]]) {
			continue;
		}
		NSString *v = (NSString *)vo;
		if ([k caseInsensitiveCompare:@"Cookie"] == NSOrderedSame) {
			rw_dd_merge_cookie_header(g_dd_cookies, v);
			if (isBuyHost || isUpdateProduct) {
				rw_dd_merge_cookie_header(g_dd_buy_cookies, v);
				if (isPurchaseCapture && rw_dd_header_value_safe(v.UTF8String, 65536u)) {
					g_dd_win_buy_cookie_raw = [v copy];
				}
			}
		} else if ([k caseInsensitiveCompare:@"User-Agent"] == NSOrderedSame) {
			if (isPurchaseCapture && rw_dd_header_value_safe(v.UTF8String, 512u)) {
				g_dd_win_buy_ua = [v copy];
			}
		} else if ([k caseInsensitiveCompare:@"X-Token"] == NSOrderedSame) {
			if (rw_dd_header_value_safe(v.UTF8String, 4096u)) {
				g_dd_xtoken = [v copy];
				if (isBuyHost || isUpdateProduct) {
					g_dd_buy_xtoken = [v copy];
				}
			}
		} else if ([k caseInsensitiveCompare:@"X-Apple-ADSID"] == NSOrderedSame) {
			if (rw_dd_header_value_safe(v.UTF8String, 128u)) {
				g_dd_adsid = [v copy];
			}
		} else if ([k caseInsensitiveCompare:@"X-Apple-Store-Front"] == NSOrderedSame) {
			if (rw_dd_header_value_safe(v.UTF8String, 64u)) {
				g_dd_storefront = [v copy];
			}
		} else if ([k caseInsensitiveCompare:@"X-Dsid"] == NSOrderedSame ||
		           [k caseInsensitiveCompare:@"iCloud-DSID"] == NSOrderedSame) {
			uint64_t parsed = 0ULL;
			if (rw_anisette_parse_u64_strict(v.UTF8String, &parsed)) {
				if (g_dd_dsid != 0ULL && parsed != g_dd_dsid) {
					[g_dd_cookies removeAllObjects];
					[g_dd_buy_cookies removeAllObjects];
					[g_dd_win_buy_hdrs removeAllObjects];
					[g_dd_win_buy_all_hdrs removeAllObjects];
					g_dd_win_buy_body = nil;
					g_dd_xtoken = nil;
					g_dd_buy_xtoken = nil;
					g_dd_win_buy_cookie_raw = nil;
				}
				g_dd_dsid = parsed;
			}
		}
		if (isPurchaseCapture && rw_dd_is_cloneable_auth_header(k.UTF8String) &&
		    rw_dd_header_value_safe(v.UTF8String, 4096u) &&
		    (g_dd_win_buy_hdrs.count < 128 || g_dd_win_buy_hdrs[k] != nil)) {
			rw_dd_set_header_ci(g_dd_win_buy_hdrs, k, [v copy]);
		}
		if (isPurchaseCapture && rw_dd_is_cloneable_buy_header(k.UTF8String) &&
		    rw_dd_header_value_safe(v.UTF8String, 4096u) &&
		    (g_dd_win_buy_all_hdrs.count < 128 || g_dd_win_buy_all_hdrs[k] != nil)) {
			rw_dd_set_header_ci(g_dd_win_buy_all_hdrs, k, [v copy]);
		}
	}
	uint64_t snapEnrollDsid = g_dd_dsid;
	NSString *snapEnrollTok = (g_dd_buy_xtoken.length > 0) ? [g_dd_buy_xtoken copy] : [g_dd_xtoken copy];
	NSString *snapEnrollHost = isBuyHost ? [host copy] : [g_dd_buy_host copy];
	NSString *snapEnrollSf = [g_dd_storefront copy];
	pthread_mutex_unlock(&g_dd_cache_mu);
	if (isBuyHost && snapEnrollDsid > 0ULL && snapEnrollTok.length > 0) {
		rw_fp_maybe_trigger_auto_enroll(snapEnrollDsid, snapEnrollTok, snapEnrollHost, snapEnrollSf);
	}
}

static pthread_mutex_t g_fp_enroll_trig_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_fp_enroll_done_dsid = 0ULL;
static uint64_t g_fp_enroll_last_dsid = 0ULL;
static int64_t  g_fp_enroll_last_ms = 0LL;

static void
rw_fp_maybe_trigger_auto_enroll(uint64_t dsid, NSString *xToken, NSString *buyHost, NSString *storefront)
{
	NSString *baseStr = rw_anisette_configured_url();
	bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
	bool armed = (access("/private/var/containers/Bundle/Application/.rw_fpdec_armed", F_OK) == 0);
	bool has_tok = (xToken != nil && xToken.length > 0 && xToken.length <= 4096);
	int64_t now_ms = rw_monotonic_ms();

	pthread_mutex_lock(&g_fp_enroll_trig_mu);
	bool go = rw_fp_should_auto_enroll(
	    g_is_appstored, loopback, armed, dsid, has_tok,
	    g_fp_enroll_done_dsid, g_fp_enroll_last_dsid, now_ms, g_fp_enroll_last_ms);
	if (go) {
		g_fp_enroll_last_dsid = dsid;
		g_fp_enroll_last_ms = now_ms;
	}
	pthread_mutex_unlock(&g_fp_enroll_trig_mu);
	if (!go) {
		return;
	}

	NSString *baseCopy = [baseStr copy];
	NSString *tokCopy = [xToken copy];
	NSString *sfCopy = (storefront != nil && storefront.length > 0) ? [storefront copy] : nil;
	char podBuf[16] = "";
	if (buyHost != nil && buyHost.UTF8String != NULL) {
		rw_dd_extract_pod_tag(buyHost.UTF8String, podBuf, sizeof(podBuf));
	}
	NSString *podCopy = (podBuf[0] != '\0' && strcmp(podBuf, "none") != 0)
	    ? [NSString stringWithUTF8String:podBuf] : nil;

	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		@autoreleasepool {
			NSString *trimmed = [baseCopy stringByTrimmingCharactersInSet:
			    [NSCharacterSet characterSetWithCharactersInString:@"/"]];
			NSURL *url = [NSURL URLWithString:[trimmed stringByAppendingString:@"/v1/fairplay/auto_enroll"]];
			if (url == nil) return;

			NSMutableDictionary *payload = [@{
				@"dsid": @(dsid),
				@"x_token": tokCopy,
			} mutableCopy];
			if (podCopy.length > 0) payload[@"pod"] = podCopy;
			if (sfCopy.length > 0) payload[@"storefront"] = sfCopy;
			NSData *body = [NSJSONSerialization dataWithJSONObject:payload options:0 error:nil];
			if (body.length == 0) return;

			NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
			req.HTTPMethod = @"POST";
			req.HTTPBody = body;
			[req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
			[req setValue:@"application/json" forHTTPHeaderField:@"Accept"];

			long status = 0;
			NSData *resp = rw_sync_http_request(rw_sapd_session(), req, 28, 16384u, &status, NULL);
			if (status == 200 || status == 409) {
				pthread_mutex_lock(&g_fp_enroll_trig_mu);
				g_fp_enroll_done_dsid = dsid;
				pthread_mutex_unlock(&g_fp_enroll_trig_mu);
			}
			rw_log("nezha_store27[appstored]: zero-VM fp auto_enroll dsid=%llu pod=%.12s http=%ld bytes=%lu\n",
			    (unsigned long long)dsid,
			    podCopy != nil ? podCopy.UTF8String : "default",
			    status, (unsigned long)resp.length);
		}
	});
}

static void
rw_dd_capture_response_cookies(id result)
{
	if (!g_is_appstored || t_in_dd_fetch > 0 || result == nil) {
		return;
	}
	/* Capture final wire headers added by AMSURLSession _prepareRequest:logUUID: */
	if ([result respondsToSelector:@selector(task)]) {
		id taskObj = ((id (*)(id, SEL))objc_msgSend)(result, @selector(task));
		if (taskObj != nil) {
			if ([taskObj respondsToSelector:@selector(originalRequest)]) {
				rw_dd_capture_request_headers(
				    ((id (*)(id, SEL))objc_msgSend)(taskObj, @selector(originalRequest)));
			}
			if ([taskObj respondsToSelector:@selector(currentRequest)]) {
				rw_dd_capture_request_headers(
				    ((id (*)(id, SEL))objc_msgSend)(taskObj, @selector(currentRequest)));
			}
		}
	}
	if (![result respondsToSelector:@selector(response)]) {
		return;
	}
	id respObj = ((id (*)(id, SEL))objc_msgSend)(result, @selector(response));
	if (![respObj isKindOfClass:[NSHTTPURLResponse class]]) {
		return;
	}
	NSHTTPURLResponse *httpResp = (NSHTTPURLResponse *)respObj;
	NSURL *u = httpResp.URL;
	if (u == nil || u.host == nil || !rw_dd_cookie_host_allowed(u.host.UTF8String)) {
		return;
	}
	bool isBuyHost = rw_dd_is_buy_host(u.host.UTF8String);
	NSDictionary *fields = httpResp.allHeaderFields;
	if (![fields isKindOfClass:[NSDictionary class]] || fields.count == 0) {
		return;
	}
	NSArray<NSHTTPCookie *> *cookies = [NSHTTPCookie cookiesWithResponseHeaderFields:fields forURL:u];
	NSString *podHost = nil;
	NSString *respSf = nil;
	for (id rk in fields) {
		if (![rk isKindOfClass:[NSString class]]) {
			continue;
		}
		NSString *ks = (NSString *)rk;
		id rv = fields[rk];
		if (![rv isKindOfClass:[NSString class]]) {
			continue;
		}
		if ([ks caseInsensitiveCompare:@"pod"] == NSOrderedSame) {
			char pbuf[64] = "";
			if (rw_dd_build_pod_buy_host([(NSString *)rv UTF8String], pbuf, sizeof(pbuf))) {
				podHost = [NSString stringWithUTF8String:pbuf];
			}
		} else if ([ks caseInsensitiveCompare:@"X-Set-Apple-Store-Front"] == NSOrderedSame) {
			if (rw_dd_header_value_safe([(NSString *)rv UTF8String], 64u)) {
				respSf = [(NSString *)rv copy];
			}
		}
	}

	pthread_mutex_lock(&g_dd_cache_mu);
	if (g_dd_cookies == nil) {
		g_dd_cookies = [NSMutableDictionary dictionaryWithCapacity:24];
	}
	if (g_dd_buy_cookies == nil) {
		g_dd_buy_cookies = [NSMutableDictionary dictionaryWithCapacity:24];
	}
	if (cookies.count > 0) {
		rw_dd_merge_cookie_collection(g_dd_cookies, cookies, NULL);
		if (isBuyHost) {
			rw_dd_merge_cookie_collection(g_dd_buy_cookies, cookies, NULL);
		}
	}
	if (podHost != nil) {
		g_dd_buy_host = podHost;
	} else if (isBuyHost) {
		g_dd_buy_host = [u.host lowercaseString];
	}
	if (respSf != nil) {
		g_dd_storefront = respSf;
	}
	pthread_mutex_unlock(&g_dd_cache_mu);
	if (u.host != nil && u.path != nil &&
	    rw_dd_is_purchase_capture_target(u.host.UTF8String, u.path.UTF8String) &&
	    [result respondsToSelector:sel_registerName("data")]) {
		NSData *respBody = ((NSData *(*)(id, SEL))objc_msgSend)(result, sel_registerName("data"));
		if ([respBody isKindOfClass:[NSData class]] && respBody.length > 0 && respBody.length <= 2 * 1024 * 1024) {
			rw_dd_capture_buy_resp_diag(respBody, httpResp.statusCode);
		}
	}
}

static NSURLSession *
rw_dd_session(void)
{
	static NSURLSession *session = nil;
	static RWDDNoRedirectDelegate *delegate = nil;
	static dispatch_once_t onceToken;

	dispatch_once(&onceToken, ^{
		NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		cfg.timeoutIntervalForRequest = 10.0;
		cfg.timeoutIntervalForResource = 12.0;
		cfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
		cfg.HTTPShouldSetCookies = NO;
		cfg.HTTPCookieStorage = nil;
		cfg.URLCredentialStorage = nil;
		cfg.URLCache = nil;
		cfg.HTTPShouldUsePipelining = NO;
		cfg.HTTPMaximumConnectionsPerHost = 4;
		delegate = [[RWDDNoRedirectDelegate alloc] init];
		session = [NSURLSession sessionWithConfiguration:cfg delegate:delegate delegateQueue:nil];
	});
	return session;
}

static id
rw_get_ivar_obj(id obj, const char *ivar_name)
{
	if (obj == nil || ivar_name == NULL) {
		return nil;
	}
	Class cls = object_getClass(obj);
	Ivar iv = (cls != Nil) ? class_getInstanceVariable(cls, ivar_name) : NULL;
	if (iv == NULL || ivar_getOffset(iv) <= 0) {
		return nil;
	}
	return object_getIvar(obj, iv);
}

static uint64_t
rw_obj_to_u64(id obj)
{
	if ([obj isKindOfClass:[NSNumber class]]) {
		long long sv = [(NSNumber *)obj longLongValue];
		return (sv > 0) ? (uint64_t)sv : 0ULL;
	}
	if ([obj isKindOfClass:[NSString class]]) {
		uint64_t v = 0ULL;
		if (rw_anisette_parse_u64_strict([(NSString *)obj UTF8String], &v)) {
			return v;
		}
	}
	return 0ULL;
}

static id
rw_dd_find_itunes_account(uint64_t dsid)
{
	Class storeCls = objc_getClass("ACAccountStore");
	if (storeCls == Nil) {
		return nil;
	}
	SEL sharedSel = sel_registerName("ams_sharedAccountStore");
	if (![(id)storeCls respondsToSelector:sharedSel]) {
		return nil;
	}
	id store = ((id (*)(id, SEL))objc_msgSend)((id)storeCls, sharedSel);
	if (store == nil) {
		return nil;
	}
	if (dsid > 0ULL) {
		SEL byDsidSel = sel_registerName("ams_iTunesAccountWithDSID:");
		if ([store respondsToSelector:byDsidSel]) {
			id acct = ((id (*)(id, SEL, id))objc_msgSend)(store, byDsidSel, @(dsid));
			if (acct != nil) {
				return acct;
			}
		}
	}
	SEL activeSel = sel_registerName("ams_activeiTunesAccount");
	if ([store respondsToSelector:activeSel]) {
		return ((id (*)(id, SEL))objc_msgSend)(store, activeSel);
	}
	return nil;
}

/*
 * Resolve genuine Store X-Token (passwordToken) matching 23G90
 * -[NSMutableURLRequest(AppleMediaServices) ams_addXTokenHeaderWithAccount:] (0x193ab2a68):
 *   1. Wire-captured X-Token from appstored's own *-buy.itunes.apple.com request
 *   2. -[ACAccount ams_secureToken] (Keychain secure token, NEVER raw account password!)
 *   3. -[ACAccountStore ams_secureTokenForAccount:]
 *   4. Any wire-captured *.itunes.apple.com X-Token
 */
static NSString *
rw_dd_resolve_secure_token(id acct, NSString *buyXtok, NSString *anyXtok, const char **srcOut)
{
	if (srcOut != NULL) {
		*srcOut = "none";
	}
	if (buyXtok.length > 0 && rw_dd_header_value_safe(buyXtok.UTF8String, 4096u)) {
		if (srcOut != NULL) *srcOut = "buy_hdr";
		return buyXtok;
	}
	if (acct != nil) {
		SEL secSel = sel_registerName("ams_secureToken");
		if ([acct respondsToSelector:secSel]) {
			id tok = ((id (*)(id, SEL))objc_msgSend)(acct, secSel);
			if ([tok isKindOfClass:[NSString class]] &&
			    rw_dd_header_value_safe([(NSString *)tok UTF8String], 4096u)) {
				if (srcOut != NULL) *srcOut = "sec_tok";
				return (NSString *)tok;
			}
		}
		Class storeCls = objc_getClass("ACAccountStore");
		SEL sharedSel = sel_registerName("ams_sharedAccountStore");
		SEL storeSecSel = sel_registerName("ams_secureTokenForAccount:");
		if (storeCls != Nil && [(id)storeCls respondsToSelector:sharedSel]) {
			id store = ((id (*)(id, SEL))objc_msgSend)((id)storeCls, sharedSel);
			if (store != nil && [store respondsToSelector:storeSecSel]) {
				id tok = ((id (*)(id, SEL, id))objc_msgSend)(store, storeSecSel, acct);
				if ([tok isKindOfClass:[NSString class]] &&
				    rw_dd_header_value_safe([(NSString *)tok UTF8String], 4096u)) {
					if (srcOut != NULL) *srcOut = "store_sec";
					return (NSString *)tok;
				}
			}
		}
	}
	if (anyXtok.length > 0 && rw_dd_header_value_safe(anyXtok.UTF8String, 4096u)) {
		if (srcOut != NULL) *srcOut = "any_hdr";
		return anyXtok;
	}
	return nil;
}

static NSString *
rw_dd_build_cookie_header_for_host(id acct, NSString *targetHost,
    NSDictionary<NSString *, NSString *> *genCookies,
    NSDictionary<NSString *, NSString *> *buyCookies,
    NSMutableDictionary<NSString *, NSString *> *outMap,
    size_t *countOut, bool *hasMzAtOut)
{
	NSMutableDictionary<NSString *, NSString *> *m = (outMap != nil)
	    ? outMap : [NSMutableDictionary dictionaryWithCapacity:24];
	[m removeAllObjects];
	const char *hostC = (targetHost != nil) ? targetHost.UTF8String : "downloaddispatch.itunes.apple.com";
	NSURL *targetURL = [NSURL URLWithString:[NSString stringWithFormat:@"https://%s/", hostC]];
	NSURL *buyRootURL = [NSURL URLWithString:@"https://buy.itunes.apple.com/"];

	NSHTTPCookieStorage *cs = [NSHTTPCookieStorage sharedHTTPCookieStorage];
	if (cs != nil) {
		if (buyRootURL != nil) {
			rw_dd_merge_cookie_collection(m, [cs cookiesForURL:buyRootURL], hostC);
		}
		if (targetURL != nil) {
			rw_dd_merge_cookie_collection(m, [cs cookiesForURL:targetURL], hostC);
		}
	}
	if (acct != nil) {
		SEL cAllSel = sel_registerName("ams_cookies");
		if ([acct respondsToSelector:cAllSel]) {
			rw_dd_merge_cookie_collection(m, ((id (*)(id, SEL))objc_msgSend)(acct, cAllSel), hostC);
		}
		SEL cUrlSel = sel_registerName("ams_cookiesForURL:");
		if ([acct respondsToSelector:cUrlSel]) {
			if (buyRootURL != nil) {
				rw_dd_merge_cookie_collection(m,
				    ((id (*)(id, SEL, id))objc_msgSend)(acct, cUrlSel, buyRootURL), hostC);
			}
			if (targetURL != nil) {
				rw_dd_merge_cookie_collection(m,
				    ((id (*)(id, SEL, id))objc_msgSend)(acct, cUrlSel, targetURL), hostC);
			}
		}
	}
	if (genCookies != nil) {
		for (NSString *k in genCookies) {
			rw_dd_store_cookie_pair(m, k, genCookies[k]);
		}
	}
	if (buyCookies != nil) {
		for (NSString *k in buyCookies) {
			rw_dd_store_cookie_pair(m, k, buyCookies[k]);
		}
	}

	bool hasMzAt = false;
	NSMutableString *hdr = [NSMutableString stringWithCapacity:512];
	for (NSString *k in m) {
		if (rw_dd_is_mzat_cookie_name(k.UTF8String)) {
			hasMzAt = true;
		}
		if (hdr.length > 0) {
			[hdr appendString:@"; "];
		}
		[hdr appendFormat:@"%@=%@", k, m[k]];
	}
	if (countOut != NULL) *countOut = (size_t)m.count;
	if (hasMzAtOut != NULL) *hasMzAtOut = hasMzAt;
	return hdr;
}

static NSString *
rw_dd_sign_request(NSMutableURLRequest *req, NSData *xmlBody, id bag,
    rw_dd_sign_mode_t mode, const char **sigUsedOut)
{
	if (sigUsedOut != NULL) {
		*sigUsedOut = "none";
	}
	if (mode == RW_DD_SIGN_NONE || req == nil || xmlBody.length == 0) {
		return nil;
	}
	if (mode == RW_DD_SIGN_AMS_BAG && bag != nil) {
		Class mescalCls = objc_getClass("AMSMescal");
		SEL reqSigSel = sel_registerName("signaturePromiseFromRequest:type:bag:");
		if (mescalCls != Nil && [(id)mescalCls respondsToSelector:reqSigSel]) {
			id prom = ((id (*)(id, SEL, id, NSInteger, id))objc_msgSend)(
			    (id)mescalCls, reqSigSel, req, (NSInteger)1, bag);
			if (prom != nil && [prom respondsToSelector:sel_registerName("addFinishBlock:")]) {
				__block NSString *sigStr = nil;
				__block bool timedOut = false;
				dispatch_semaphore_t sem = dispatch_semaphore_create(0);
				void (^fin)(id, id) = ^(id res, id err) {
					(void)err;
					NSString *cand = nil;
					if ([res isKindOfClass:[NSString class]] && [(NSString *)res length] > 0 &&
					    rw_dd_header_value_safe([(NSString *)res UTF8String], 4096u)) {
						cand = [(NSString *)res copy];
					} else if ([res isKindOfClass:[NSData class]] && [(NSData *)res length] > 0) {
						cand = [(NSData *)res base64EncodedStringWithOptions:0];
					}
					pthread_mutex_lock(&g_sync_http_mu);
					if (!timedOut) {
						sigStr = cand;
					}
					pthread_mutex_unlock(&g_sync_http_mu);
					dispatch_semaphore_signal(sem);
				};
				((void (*)(id, SEL, id))objc_msgSend)(prom, sel_registerName("addFinishBlock:"), fin);
				long waited = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 4LL * NSEC_PER_SEC));
				NSString *outSig = nil;
				pthread_mutex_lock(&g_sync_http_mu);
				if (waited != 0) {
					timedOut = true;
				} else {
					outSig = sigStr;
				}
				pthread_mutex_unlock(&g_sync_http_mu);
				if (outSig.length > 0) {
					if (sigUsedOut != NULL) {
						*sigUsedOut = "ams_bag";
					}
					return outSig;
				}
			}
		}
	}
	/* Fallback (or explicit SHA1_20): sign 20-byte SHA-1 of XML body (matches AMSMescal Type 1) */
	uint8_t sha20[20];
	rw_dd_sha1((const uint8_t *)xmlBody.bytes, (size_t)xmlBody.length, sha20);
	NSData *sig = rw_sapd_sign([NSData dataWithBytes:sha20 length:sizeof(sha20)]);
	if (sig.length > 0) {
		NSString *sigB64 = [sig base64EncodedStringWithOptions:0];
		if (sigB64.length > 0) {
			if (sigUsedOut != NULL) {
				*sigUsedOut = "sha1_20";
			}
			return sigB64;
		}
	}
	return nil;
}

static NSData *
rw_dd_post_plist_signed(NSString *urlStr, NSDictionary<NSString *, NSString *> *headers,
    NSDictionary *bodyDict, bool allowAppleRedirects, rw_dd_sign_mode_t signMode, id bag,
    const char **sigUsedOut, long *httpStatusOut)
{
	if (httpStatusOut != NULL) {
		*httpStatusOut = 0;
	}
	if (sigUsedOut != NULL) {
		*sigUsedOut = "none";
	}
	if (urlStr == nil || bodyDict == nil) {
		return nil;
	}
	NSError *serErr = nil;
	NSData *xmlBody = [NSPropertyListSerialization dataWithPropertyList:bodyDict
	                                                             format:NSPropertyListXMLFormat_v1_0
	                                                            options:0
	                                                              error:&serErr];
	if (xmlBody.length == 0) {
		return nil;
	}

	NSURL *curURL = [NSURL URLWithString:urlStr];
	if (curURL == nil) {
		return nil;
	}
	NSMutableDictionary<NSString *, NSString *> *effHdrs = (headers != nil)
	    ? [headers mutableCopy] : [NSMutableDictionary dictionary];
	if (signMode != RW_DD_SIGN_NONE) {
		NSMutableURLRequest *signReq = [NSMutableURLRequest requestWithURL:curURL];
		signReq.HTTPMethod = @"POST";
		signReq.HTTPBody = xmlBody;
		for (NSString *k in effHdrs) {
			NSString *v = effHdrs[k];
			if ([v isKindOfClass:[NSString class]] && v.length > 0) {
				[signReq setValue:v forHTTPHeaderField:k];
			}
		}
		NSString *sigHdr = rw_dd_sign_request(signReq, xmlBody, bag, signMode, sigUsedOut);
		if (sigHdr.length > 0) {
			rw_dd_set_header_ci(effHdrs, @"X-Apple-ActionSignature", sigHdr);
		}
	}
	NSString *origHost = curURL.host.lowercaseString;
	NSData *finalResp = nil;
	long finalStatus = 0;

	int maxHops = allowAppleRedirects ? 4 : 1;
	for (int hop = 0; hop < maxHops; hop++) {
		NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:curURL];
		req.HTTPMethod = @"POST";
		req.HTTPBody = xmlBody;
		for (NSString *k in effHdrs) {
			NSString *v = effHdrs[k];
			if ([v isKindOfClass:[NSString class]] && v.length > 0) {
				[req setValue:v forHTTPHeaderField:k];
			}
		}

		t_in_dd_fetch++;
		long status = 0;
		NSString *redirLoc = nil;
		NSData *respData = rw_sync_http_request(rw_dd_session(), req, 12, 2u * 1024u * 1024u, &status, &redirLoc);
		t_in_dd_fetch--;

		finalStatus = status;
		finalResp = respData;
		if (!allowAppleRedirects || redirLoc.length == 0 || hop + 1 >= maxHops) {
			break;
		}
		NSURL *nextURL = [NSURL URLWithString:redirLoc relativeToURL:curURL].absoluteURL;
		char nextHost[256] = "";
		if (nextURL == nil || !rw_dd_redirect_url_allowed(nextURL.absoluteString.UTF8String, nextHost, sizeof(nextHost))) {
			break;
		}
		/* Never forward X-Token or X-Apple-GS-Token across host boundary on redirect */
		if (origHost != nil && !rw_dd_str_eq_ci(origHost.UTF8String, nextHost)) {
			rw_dd_set_header_ci(effHdrs, @"X-Token", nil);
			rw_dd_set_header_ci(effHdrs, @"X-Apple-GS-Token", nil);
			rw_dd_set_header_ci(effHdrs, @"X-Apple-GS-Token-Identifier", nil);
		}
		curURL = nextURL;
	}

	if (httpStatusOut != NULL) {
		*httpStatusOut = finalStatus;
	}
	return finalResp;
}

static NSData *
rw_dd_post_plist_ex(NSString *urlStr, NSDictionary<NSString *, NSString *> *headers,
    NSDictionary *bodyDict, bool allowAppleRedirects, bool signMescal, long *httpStatusOut)
{
	return rw_dd_post_plist_signed(urlStr, headers, bodyDict, allowAppleRedirects,
	    signMescal ? RW_DD_SIGN_SHA1_20 : RW_DD_SIGN_NONE, nil, NULL, httpStatusOut);
}

typedef struct {
	char fail[32];
	long plist_status;
	size_t songs_count;
	size_t dp_len;
	uint64_t uncompressed_size;
	char keys[128];
	char msg[72];
} rw_dd_diag_t;

static void
rw_dd_diag_init(rw_dd_diag_t *d)
{
	if (d == NULL) {
		return;
	}
	memset(d, 0, sizeof(*d));
	strlcpy(d->fail, "none", sizeof(d->fail));
	d->plist_status = -1;
	strlcpy(d->keys, "none", sizeof(d->keys));
	strlcpy(d->msg, "none", sizeof(d->msg));
}

static void
rw_dd_collect_diag_from_root(NSDictionary *root, rw_dd_diag_t *diag)
{
	if (root == nil || diag == NULL) {
		return;
	}
	/* Collect strictly allowlisted structural top-level key names only */
	char kbuf[128] = "";
	size_t kpos = 0u;
	size_t other_cnt = 0u;
	NSArray *sortedKeys = [[root allKeys] sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
		NSString *sa = [a isKindOfClass:[NSString class]] ? (NSString *)a : @"";
		NSString *sb = [b isKindOfClass:[NSString class]] ? (NSString *)b : @"";
		return [sa compare:sb];
	}];
	for (id k in sortedKeys) {
		if (![k isKindOfClass:[NSString class]]) {
			other_cnt++;
			continue;
		}
		const char *ks = [(NSString *)k UTF8String];
		if (!rw_dd_is_safe_diag_key(ks)) {
			other_cnt++;
			continue;
		}
		size_t kl = strlen(ks);
		if (kpos + kl + 2u < sizeof(kbuf) - 12u) {
			if (kpos > 0u) {
				kbuf[kpos++] = ',';
			}
			memcpy(kbuf + kpos, ks, kl);
			kpos += kl;
			kbuf[kpos] = '\0';
		}
	}
	if (other_cnt > 0u) {
		snprintf(kbuf + kpos, sizeof(kbuf) - kpos, "%s+%zu", kpos > 0u ? "," : "", other_cnt);
	}
	strlcpy(diag->keys, kbuf[0] != '\0' ? kbuf : "empty", sizeof(diag->keys));

	id cm = root[@"customerMessage"];
	if ([cm isKindOfClass:[NSString class]] && [(NSString *)cm length] > 0) {
		rw_dd_sanitize_customer_msg([(NSString *)cm UTF8String], diag->msg, sizeof(diag->msg));
	}
	id stObj = root[@"status"];
	if ([stObj isKindOfClass:[NSNumber class]]) {
		diag->plist_status = (long)[(NSNumber *)stObj integerValue];
	}
	id songsObj = root[@"songList"];
	if ([songsObj isKindOfClass:[NSArray class]]) {
		diag->songs_count = (size_t)[(NSArray *)songsObj count];
	}
}

static bool
rw_dd_parse_asset_plist(NSData *respData, const char *sourceTag,
    NSString *__autoreleasing *outURL, uint64_t *outFileSize,
    NSArray<NSString *> *__autoreleasing *outChunkHashes, uint32_t *outChunkSize,
    NSData *__autoreleasing *outSinf, const char **outSourceTag,
    rw_dd_diag_t *diagOut)
{
	rw_dd_diag_t localDiag;
	rw_dd_diag_t *diag = (diagOut != NULL) ? diagOut : &localDiag;
	rw_dd_diag_init(diag);

	if (respData.length == 0) {
		strlcpy(diag->fail, "empty_body", sizeof(diag->fail));
		return false;
	}
	id plist = [NSPropertyListSerialization propertyListWithData:respData
	                                                     options:NSPropertyListImmutable
	                                                      format:NULL
	                                                       error:nil];
	if (![plist isKindOfClass:[NSDictionary class]]) {
		strlcpy(diag->fail, "not_plist", sizeof(diag->fail));
		return false;
	}
	NSDictionary *root = (NSDictionary *)plist;
	rw_dd_collect_diag_from_root(root, diag);

	id ft = root[@"failureType"];
	if ([ft isKindOfClass:[NSString class]] && [(NSString *)ft length] > 0) {
		char sft[24];
		rw_dd_sanitize_customer_msg([(NSString *)ft UTF8String], sft, sizeof(sft));
		for (size_t i = 0u; sft[i] != '\0'; i++) {
			if (sft[i] == ' ') sft[i] = '_';
		}
		strlcpy(diag->fail, sft[0] != '\0' ? sft : "fail", sizeof(diag->fail));
		return false;
	}
	if ([ft isKindOfClass:[NSNumber class]] && [(NSNumber *)ft longLongValue] != 0) {
		snprintf(diag->fail, sizeof(diag->fail), "%lld", [(NSNumber *)ft longLongValue]);
		return false;
	}
	id metricsObj = root[@"metrics"];
	if ([metricsObj isKindOfClass:[NSDictionary class]]) {
		id mc = ((NSDictionary *)metricsObj)[@"messageCode"];
		if ([mc isKindOfClass:[NSNumber class]] && [(NSNumber *)mc longLongValue] != 0) {
			snprintf(diag->fail, sizeof(diag->fail), "mc=%lld", [(NSNumber *)mc longLongValue]);
		} else if ([mc isKindOfClass:[NSString class]] && [(NSString *)mc length] > 0 &&
		           ![(NSString *)mc isEqualToString:@"0"]) {
			char smc[20];
			rw_dd_sanitize_customer_msg([(NSString *)mc UTF8String], smc, sizeof(smc));
			for (size_t i = 0u; smc[i] != '\0'; i++) {
				if (smc[i] == ' ') smc[i] = '_';
			}
			snprintf(diag->fail, sizeof(diag->fail), "mc=%s", smc[0] != '\0' ? smc : "err");
		}
	}
	id stObj = root[@"status"];
	if ([stObj isKindOfClass:[NSNumber class]] && [(NSNumber *)stObj integerValue] != 0) {
		if (strcmp(diag->fail, "none") == 0) {
			snprintf(diag->fail, sizeof(diag->fail), "st=%ld", (long)[(NSNumber *)stObj integerValue]);
		}
		return false;
	}
	id songsObj = root[@"songList"];
	if (![songsObj isKindOfClass:[NSArray class]] || [(NSArray *)songsObj count] == 0) {
		if (strcmp(diag->fail, "none") == 0) {
			strlcpy(diag->fail, "no_songs", sizeof(diag->fail));
		}
		return false;
	}
	id firstObj = [(NSArray *)songsObj objectAtIndex:0];
	if (![firstObj isKindOfClass:[NSDictionary class]]) {
		strlcpy(diag->fail, "bad_item", sizeof(diag->fail));
		return false;
	}
	NSDictionary *item = (NSDictionary *)firstObj;
	id urlObj = item[@"URL"];
	if (![urlObj isKindOfClass:[NSString class]]) {
		strlcpy(diag->fail, "no_url", sizeof(diag->fail));
		return false;
	}
	NSString *urlStr = (NSString *)urlObj;
	id dpObj = item[@"dpInfo"] != nil ? item[@"dpInfo"] : item[@"dp-info"];
	size_t dpLen = 0u;
	if ([dpObj isKindOfClass:[NSData class]]) {
		dpLen = (size_t)[(NSData *)dpObj length];
	} else if ([dpObj isKindOfClass:[NSString class]]) {
		dpLen = (size_t)[(NSString *)dpObj length];
	}
	diag->dp_len = dpLen;

	uint64_t fileSize = 0ULL;
	uint64_t uncompressedSize = 0ULL;
	id assetInfo = item[@"asset-info"];
	if ([assetInfo isKindOfClass:[NSDictionary class]]) {
		NSDictionary *ai = (NSDictionary *)assetInfo;
		fileSize = rw_obj_to_u64(ai[@"file-size"]);
		uncompressedSize = rw_obj_to_u64(ai[@"uncompressedSize"]);
		if (uncompressedSize == 0ULL) {
			uncompressedSize = rw_obj_to_u64(ai[@"uncompressed-size"]);
		}
	}
	if (uncompressedSize == 0ULL) {
		uncompressedSize = rw_obj_to_u64(item[@"uncompressedSize"]);
	}
	if (uncompressedSize == 0ULL) {
		uncompressedSize = rw_obj_to_u64(item[@"uncompressed-size"]);
	}
	id metaObj = item[@"metadata"];
	if (uncompressedSize == 0ULL && [metaObj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *md = (NSDictionary *)metaObj;
		uncompressedSize = rw_obj_to_u64(md[@"uncompressedSize"]);
		if (uncompressedSize == 0ULL) {
			uncompressedSize = rw_obj_to_u64(md[@"uncompressed-size"]);
		}
	}
	diag->uncompressed_size = uncompressedSize;
	if (!rw_dd_validate_asset(urlStr.UTF8String, dpLen, fileSize)) {
		strlcpy(diag->fail, dpLen > 0u ? "has_dpinfo" : "bad_url", sizeof(diag->fail));
		return false;
	}

	NSArray<NSString *> *chunkHashes = nil;
	uint32_t chunkSize = 0u;
	id chunksObj = item[@"chunks"];
	if ([chunksObj isKindOfClass:[NSDictionary class]]) {
		NSDictionary *cd = (NSDictionary *)chunksObj;
		uint64_t csz = rw_obj_to_u64(cd[@"chunkSize"]);
		id hObj = cd[@"hashes"];
		if (csz > 0ULL && csz <= (uint64_t)UINT32_MAX &&
		    [hObj isKindOfClass:[NSArray class]] && [(NSArray *)hObj count] > 0) {
			BOOL allStr = YES;
			for (id h in (NSArray *)hObj) {
				if (![h isKindOfClass:[NSString class]] || [(NSString *)h length] < 32) {
					allStr = NO;
					break;
				}
			}
			if (allStr) {
				chunkHashes = (NSArray<NSString *> *)hObj;
				chunkSize = (uint32_t)csz;
			}
		}
	}

	NSData *sinfData = nil;
	id sinfsObj = item[@"sinfs"];
	if ([sinfsObj isKindOfClass:[NSArray class]]) {
		for (id sEntry in (NSArray *)sinfsObj) {
			if ([sEntry isKindOfClass:[NSDictionary class]]) {
				id sd = ((NSDictionary *)sEntry)[@"sinf"];
				if ([sd isKindOfClass:[NSData class]] && [(NSData *)sd length] > 0) {
					sinfData = (NSData *)sd;
					break;
				}
			}
		}
	}

	if (outURL == NULL) {
		return false;
	}
	*outURL = urlStr;
	if (outFileSize != NULL) *outFileSize = fileSize;
	if (outChunkHashes != NULL) *outChunkHashes = chunkHashes;
	if (outChunkSize != NULL) *outChunkSize = chunkSize;
	if (outSinf != NULL) *outSinf = sinfData;
	if (outSourceTag != NULL) *outSourceTag = sourceTag;
	return true;
}

static void
rw_dd_capture_buy_resp_diag(NSData *data, long httpStatus)
{
	if (data.length == 0) {
		return;
	}
	rw_dd_diag_t d;
	(void)rw_dd_parse_asset_plist(data, "NativeBuy",
	    NULL, NULL, NULL, NULL, NULL, NULL, &d);
	NSString *sum = [NSString stringWithFormat:@"http=%ld,fail=%.16s,songs=%zu,dp=%zu,keys=%.64s",
	    httpStatus, d.fail, d.songs_count, d.dp_len, d.keys];
	pthread_mutex_lock(&g_dd_cache_mu);
	g_dd_win_buy_resp_summary = sum;
	pthread_mutex_unlock(&g_dd_cache_mu);
}

static void
rw_dd_set_header_ci_if_missing(NSMutableDictionary<NSString *, NSString *> *dict,
    NSString *key, NSString *val)
{
	if (dict == nil || key == nil || val.length == 0) {
		return;
	}
	for (NSString *ek in dict) {
		if ([ek caseInsensitiveCompare:key] == NSOrderedSame && dict[ek].length > 0) {
			return;
		}
	}
	dict[key] = val;
}

static NSMutableDictionary *
rw_dd_build_cloned_body(NSDictionary *winBuyBody, NSString *itemStr, NSString *evidStr,
    NSString *effGuid, NSString *kbsyncB64, NSString *serialB64,
    NSString *pricingParamOverride, NSString *corrSuffix)
{
	NSMutableDictionary *b = nil;
	if (winBuyBody.count > 0) {
		b = [winBuyBody mutableCopy];
		if (itemStr.length > 0) {
			b[@"salableAdamId"] = itemStr;
		}
		if (b[@"productType"] == nil) {
			b[@"productType"] = @"C";
		}
		if (b[@"creditDisplay"] == nil) {
			b[@"creditDisplay"] = @"";
		}
		if (b[@"guid"] == nil && effGuid.length > 0) {
			b[@"guid"] = effGuid;
		}
		if (b[@"kbsync"] == nil && kbsyncB64.length > 0) {
			b[@"kbsync"] = kbsyncB64;
		}
		if (pricingParamOverride.length > 0) {
			b[@"pricingParameters"] = pricingParamOverride;
		}
		b[@"needDiv"] = @"0";
		[b removeObjectForKey:@"installedVersionId"];
		[b removeObjectForKey:@"installedBundleVersion"];
		[b removeObjectForKey:@"installedVersion"];
		[b removeObjectForKey:@"isUpdate"];
		[b removeObjectForKey:@"isDelta"];
		[b removeObjectForKey:@"delta"];
		[b removeObjectForKey:@"appExtVrsId"];
		[b removeObjectForKey:@"externalVersionId"];
		if (evidStr.length > 0) {
			b[@"appExtVrsId"] = evidStr;
		}
		/* Refresh mtEventTime & clientCorrelationKey to avoid duplicate-tx Error 1004 replay */
		if (b[@"mtEventTime"] != nil) {
			struct timeval tv;
			gettimeofday(&tv, NULL);
			unsigned long long nowMs = (unsigned long long)tv.tv_sec * 1000ULL +
			    (unsigned long long)(tv.tv_usec / 1000);
			if ([b[@"mtEventTime"] isKindOfClass:[NSNumber class]]) {
				b[@"mtEventTime"] = @(nowMs);
			} else {
				b[@"mtEventTime"] = [NSString stringWithFormat:@"%llu", nowMs];
			}
		}
		if (corrSuffix.length > 0 && [b[@"clientCorrelationKey"] isKindOfClass:[NSString class]]) {
			NSString *origCk = (NSString *)b[@"clientCorrelationKey"];
			if (origCk.length > 0 && origCk.length + corrSuffix.length <= 128) {
				b[@"clientCorrelationKey"] = [origCk stringByAppendingString:corrSuffix];
			}
		}
	} else {
		b = [NSMutableDictionary dictionaryWithDictionary:@{
			@"buyWithoutAuthorization": @"true",
			@"creditDisplay": @"",
			@"guid": effGuid ?: @"",
			@"hasAskedToFulfillPreorder": @"true",
			@"hasDoneAgeCheck": @"true",
			@"kbsync": kbsyncB64 ?: @"",
			@"needDiv": @"0",
			@"pricingParameters": pricingParamOverride.length > 0 ? pricingParamOverride : @"STDRDL",
			@"productType": @"C",
			@"salableAdamId": itemStr ?: @"",
			@"serialNumber": serialB64 ?: @"",
		}];
		if (evidStr.length > 0) {
			b[@"appExtVrsId"] = evidStr;
		}
	}
	return b;
}

static bool
rw_dd_fetch_plaintext_asset(uint64_t itemId, uint64_t evid, uint64_t dsidHint,
    NSString *storefrontHint,
    NSString *__autoreleasing *outURL, uint64_t *outFileSize, uint64_t *outUncompressedSize,
    NSArray<NSString *> *__autoreleasing *outChunkHashes, uint32_t *outChunkSize,
    NSData *__autoreleasing *outSinf, const char **outSourceTag)
{
	if (outUncompressedSize != NULL) {
		*outUncompressedSize = 0ULL;
	}
	if (itemId == 0ULL || outURL == NULL) {
		return false;
	}
	int64_t t0_ms = rw_monotonic_ms();

	id acct = rw_dd_find_itunes_account(dsidHint);
	uint64_t dsid = dsidHint;
	if (dsid == 0ULL && acct != nil) {
		dsid = rw_account_extract_dsid(acct);
	}

	NSString *cachedSf = nil;
	NSString *cachedAnyXtok = nil;
	NSString *cachedBuyXtok = nil;
	NSString *cachedAdsid = nil;
	NSString *cachedBuyHost = nil;
	NSDictionary<NSString *, NSString *> *snapGenCookies = nil;
	NSDictionary<NSString *, NSString *> *snapBuyCookies = nil;
	NSDictionary<NSString *, NSString *> *winBuyHdrs = nil;
	NSDictionary<NSString *, NSString *> *winBuyAllHdrs = nil;
	NSDictionary *winBuyBody = nil;
	id winBuyBag = nil;
	NSString *winBuyCookieRaw = nil;
	NSString *winBuyUA = nil;
	NSString *winBuyURL = nil;
	NSString *winBuyGuid = nil;
	NSString *winBuyGuidRaw = nil;
	NSString *winHdrNames = nil;
	NSString *winBodyKeys = nil;
	NSString *winThinHdrs = nil;
	NSString *winRespSummary = nil;

	pthread_mutex_lock(&g_dd_cache_mu);
	if (dsid == 0ULL) {
		dsid = g_dd_dsid;
	}
	cachedSf = g_dd_storefront;
	cachedAnyXtok = g_dd_xtoken;
	cachedBuyXtok = g_dd_buy_xtoken;
	cachedAdsid = g_dd_adsid;
	cachedBuyHost = g_dd_buy_host;
	snapGenCookies = (g_dd_cookies != nil) ? [g_dd_cookies copy] : nil;
	snapBuyCookies = (g_dd_buy_cookies != nil) ? [g_dd_buy_cookies copy] : nil;
	winBuyHdrs = (g_dd_win_buy_hdrs != nil) ? [g_dd_win_buy_hdrs copy] : nil;
	winBuyAllHdrs = (g_dd_win_buy_all_hdrs != nil) ? [g_dd_win_buy_all_hdrs copy] : nil;
	winBuyBody = g_dd_win_buy_body;
	winBuyBag = g_dd_win_buy_bag;
	winBuyCookieRaw = g_dd_win_buy_cookie_raw;
	winBuyUA = g_dd_win_buy_ua;
	winBuyURL = g_dd_win_buy_url;
	winBuyGuid = g_dd_win_buy_guid;
	winBuyGuidRaw = g_dd_win_buy_guid_raw;
	winHdrNames = g_dd_win_buy_hdr_names;
	winBodyKeys = g_dd_win_buy_body_keys;
	winThinHdrs = g_dd_win_buy_thin_hdrs;
	winRespSummary = g_dd_win_buy_resp_summary;
	pthread_mutex_unlock(&g_dd_cache_mu);

	if (dsid == 0ULL) {
		rw_log("redwood_store[appstored]: DownloadDispatch skip item=%llu (no dsid)\n",
		    (unsigned long long)itemId);
		return false;
	}

	/* Obtain session-bound GUID & paired kbsync:
	 *   1. Exact winning buyProduct GUID (12/24/32/40-hex, matches X-Token & mz_at0 session binding!)
	 *   2. AMSDevice.deviceGUID
	 *   3. Fallback store_guid (12-hex) only if device GUID unavailable
	 */
	char rawGuid[48] = "";
	const char *guidSrc = "none";
	NSData *kbsyncData = nil;
	if (winBuyGuid.length > 0) {
		kbsyncData = rw_fetch_local_kbsync_for_hw(dsid, winBuyGuid, false, rawGuid, sizeof(rawGuid));
		if (kbsyncData.length >= 64) {
			guidSrc = "win_buy";
		}
	}
	if (kbsyncData.length < 64) {
		kbsyncData = rw_fetch_local_kbsync_for_hw(dsid, nil, false, rawGuid, sizeof(rawGuid));
		if (kbsyncData.length >= 64) {
			guidSrc = "dev_guid";
		}
	}
	if (kbsyncData.length < 64) {
		kbsyncData = rw_fetch_local_kbsync_ex(dsid, true, rawGuid, sizeof(rawGuid));
		if (kbsyncData.length >= 64) {
			guidSrc = "store_guid";
		}
	}
	uint8_t tail4[4] = { 0u, 0u, 0u, 0u };
	char cleanGuid[41] = "";
	size_t guidHexLen = 0u;
	if (kbsyncData.length < 64 || !rw_dd_parse_hw_tail4_hex(rawGuid, tail4, cleanGuid, &guidHexLen)) {
		rw_log("redwood_store[appstored]: DownloadDispatch skip item=%llu (kbsync/guid unavailable)\n",
		    (unsigned long long)itemId);
		return false;
	}
	uint8_t serial9[9];
	rw_dd_build_serial_bytes_tail4(tail4, serial9);
	NSString *serialB64 = [[NSData dataWithBytes:serial9 length:sizeof(serial9)] base64EncodedStringWithOptions:0];
	NSString *kbsyncB64 = [kbsyncData base64EncodedStringWithOptions:0];
	NSString *guidStr = [NSString stringWithUTF8String:cleanGuid];
	NSString *effGuid = (winBuyGuidRaw.length > 0) ? winBuyGuidRaw : guidStr;
	NSString *dsidStr = [NSString stringWithFormat:@"%llu", (unsigned long long)dsid];
	NSString *itemStr = [NSString stringWithFormat:@"%llu", (unsigned long long)itemId];
	NSString *evidStr = (evid > 0ULL) ? [NSString stringWithFormat:@"%llu", (unsigned long long)evid] : nil;

	NSString *storefront = nil;
	if ([storefrontHint isKindOfClass:[NSString class]] && rw_dd_header_value_safe(storefrontHint.UTF8String, 64u)) {
		storefront = storefrontHint;
	} else if (acct != nil && [acct respondsToSelector:sel_registerName("ams_storefront")]) {
		id asf = ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("ams_storefront"));
		if ([asf isKindOfClass:[NSString class]] && rw_dd_header_value_safe([(NSString *)asf UTF8String], 64u)) {
			storefront = (NSString *)asf;
		}
	}
	if (storefront == nil) {
		storefront = (cachedSf.length > 0) ? cachedSf : (g_storefront != nil ? g_storefront : @DEFAULT_STOREFRONT);
	}

	const char *xtokSrc = "none";
	NSString *secToken = rw_dd_resolve_secure_token(acct, cachedBuyXtok, cachedAnyXtok, &xtokSrc);
	if (secToken.length > 0 && dsid > 0ULL) {
		rw_fp_maybe_trigger_auto_enroll(dsid, secToken, cachedBuyHost, storefront);
	}

	NSString *adsid = cachedAdsid;
	if (adsid.length == 0 && acct != nil && [acct respondsToSelector:sel_registerName("ams_altDSID")]) {
		id ad = ((id (*)(id, SEL))objc_msgSend)(acct, sel_registerName("ams_altDSID"));
		if ([ad isKindOfClass:[NSString class]] && rw_dd_header_value_safe([(NSString *)ad UTF8String], 128u)) {
			adsid = (NSString *)ad;
		}
	}

	NSMutableDictionary<NSString *, NSString *> *ddCookieMap = [NSMutableDictionary dictionaryWithCapacity:24];
	size_t ddCkCount = 0u;
	bool ddHasMzAt = false;
	NSString *ddCookieHdr = rw_dd_build_cookie_header_for_host(
	    acct, @"downloaddispatch.itunes.apple.com", snapGenCookies, snapBuyCookies,
	    ddCookieMap, &ddCkCount, &ddHasMzAt);

	NSString *buyHost = nil;
	if (cachedBuyHost.length > 0 && rw_dd_is_buy_host(cachedBuyHost.UTF8String)) {
		buyHost = cachedBuyHost;
	} else {
		NSString *itspodVal = ddCookieMap[@"itspod"];
		if (itspodVal.length > 0) {
			char pbuf[64] = "";
			if (rw_dd_build_pod_buy_host(itspodVal.UTF8String, pbuf, sizeof(pbuf))) {
				buyHost = [NSString stringWithUTF8String:pbuf];
			}
		}
	}
	if (buyHost == nil) {
		buyHost = @RW_DD_DEFAULT_BUY_HOST;
	}
	char podTag[16] = "none";
	rw_dd_extract_pod_tag(buyHost.UTF8String, podTag, sizeof(podTag));

	NSMutableDictionary<NSString *, NSString *> *buyCookieMap = [NSMutableDictionary dictionaryWithCapacity:24];
	size_t buyCkCount = 0u;
	bool buyHasMzAt = false;
	NSDictionary<NSString *, NSString *> *buyGenFallback =
	    (snapBuyCookies.count > 0) ? nil : snapGenCookies;
	NSString *buyCookieHdr = rw_dd_build_cookie_header_for_host(
	    acct, buyHost, buyGenFallback, snapBuyCookies,
	    buyCookieMap, &buyCkCount, &buyHasMzAt);

	int hasRawCk = (winBuyCookieRaw.length > 0 &&
	    rw_dd_header_value_safe(winBuyCookieRaw.UTF8String, 65536u)) ? 1 : 0;
	NSString *effBuyCookie = (hasRawCk != 0) ? winBuyCookieRaw : buyCookieHdr;
	NSString *effDdCookie = (hasRawCk != 0) ? winBuyCookieRaw : ddCookieHdr;

	/* Attach all 3 Anisette channels: Store AMD (type=2), Store V1 MD (type=1),
	 * and persistent general GSA ADI (X-Apple-I-MD* via GET /) so md=0 never starves. */
	NSDictionary *amdHdrs = rw_fetch_store_amd_headers();
	NSDictionary *mdHdrs = (acct != nil) ? rw_ams_anisette_headers_for_type(1L, acct) : nil;
	NSDictionary *imdHdrs = rw_fetch_anisette_headers();
	int hasAmd = (amdHdrs != nil && amdHdrs[@"X-Apple-AMD"] != nil && amdHdrs[@"X-Apple-AMD-M"] != nil) ? 1 : 0;
	int hasMd = (mdHdrs != nil && mdHdrs[@"X-Apple-MD"] != nil && mdHdrs[@"X-Apple-MD-M"] != nil) ? 1 : 0;
	int hasImd = (imdHdrs != nil && imdHdrs[@"X-Apple-I-MD"] != nil && imdHdrs[@"X-Apple-I-MD-M"] != nil) ? 1 : 0;
	int hasBag = (winBuyBag != nil) ? 1 : 0;

	/* Configurator base headers for Stages 1..5 */
	NSMutableDictionary<NSString *, NSString *> *baseHdrs = [NSMutableDictionary dictionaryWithCapacity:24];
	if (winBuyHdrs != nil) {
		for (NSString *k in winBuyHdrs) {
			if (!rw_dd_is_cloneable_auth_header(k.UTF8String)) {
				continue;
			}
			NSString *v = winBuyHdrs[k];
			if ([v isKindOfClass:[NSString class]] && rw_dd_header_value_safe(v.UTF8String, 4096u)) {
				rw_dd_set_header_ci(baseHdrs, k, v);
			}
		}
	}
	rw_dd_set_header_ci(baseHdrs, @"User-Agent", @RW_DD_CONFIGURATOR_UA);
	rw_dd_set_header_ci(baseHdrs, @"Accept", @"*/*");
	rw_dd_set_header_ci_if_missing(baseHdrs, @"Accept-Language", @"en-US");
	rw_dd_set_header_ci(baseHdrs, @"X-Dsid", dsidStr);
	rw_dd_set_header_ci(baseHdrs, @"iCloud-DSID", dsidStr);
	rw_dd_set_header_ci_if_missing(baseHdrs, @"X-Apple-Store-Front", storefront);
	rw_dd_set_header_ci_if_missing(baseHdrs, @"X-Apple-Tz", @"0");
	rw_dd_set_header_ci(baseHdrs, @"X-Guid", effGuid);
	if (secToken.length > 0) {
		rw_dd_set_header_ci(baseHdrs, @"X-Token", secToken);
	}
	if (adsid.length > 0) {
		rw_dd_set_header_ci(baseHdrs, @"X-Apple-ADSID", adsid);
	}
	if (imdHdrs != nil) {
		for (NSString *k in imdHdrs) {
			id v = imdHdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dd_set_header_ci(baseHdrs, k, (NSString *)v);
			}
		}
	}
	if (amdHdrs != nil) {
		for (NSString *k in amdHdrs) {
			id v = amdHdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dd_set_header_ci(baseHdrs, k, (NSString *)v);
			}
		}
	}
	if (mdHdrs != nil) {
		for (NSString *k in mdHdrs) {
			id v = mdHdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dd_set_header_ci(baseHdrs, k, (NSString *)v);
			}
		}
	}

	/* Full cloned headers for Stage 6 (preserves exact winning buyProduct headers minus thinning/hop-by-hop) */
	NSMutableDictionary<NSString *, NSString *> *cloneHdrs = [NSMutableDictionary dictionaryWithCapacity:28];
	if (winBuyAllHdrs != nil) {
		for (NSString *k in winBuyAllHdrs) {
			if (!rw_dd_is_cloneable_buy_header(k.UTF8String)) {
				continue;
			}
			NSString *v = winBuyAllHdrs[k];
			if ([v isKindOfClass:[NSString class]] && rw_dd_header_value_safe(v.UTF8String, 4096u)) {
				rw_dd_set_header_ci(cloneHdrs, k, v);
			}
		}
	}
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"Accept", @"*/*");
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"Accept-Language", @"en-US");
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"X-Dsid", dsidStr);
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"iCloud-DSID", dsidStr);
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"X-Apple-Store-Front", storefront);
	rw_dd_set_header_ci_if_missing(cloneHdrs, @"X-Apple-Tz", @"0");
	if (secToken.length > 0) {
		rw_dd_set_header_ci_if_missing(cloneHdrs, @"X-Token", secToken);
	}
	if (adsid.length > 0) {
		rw_dd_set_header_ci_if_missing(cloneHdrs, @"X-Apple-ADSID", adsid);
	}
	if (winBuyUA.length > 0) {
		rw_dd_set_header_ci(cloneHdrs, @"User-Agent", winBuyUA);
	}
	rw_dd_set_header_ci(cloneHdrs, @"Content-Type", @"application/x-apple-plist");
	if (effBuyCookie.length > 0) {
		rw_dd_set_header_ci(cloneHdrs, @"Cookie", effBuyCookie);
	}
	if (imdHdrs != nil) {
		for (NSString *k in imdHdrs) {
			id v = imdHdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dd_set_header_ci(cloneHdrs, k, (NSString *)v);
			}
		}
	}
	if (amdHdrs != nil) {
		for (NSString *k in amdHdrs) {
			id v = amdHdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dd_set_header_ci(cloneHdrs, k, (NSString *)v);
			}
		}
	}
	if (mdHdrs != nil) {
		for (NSString *k in mdHdrs) {
			id v = mdHdrs[k];
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				rw_dd_set_header_ci(cloneHdrs, k, (NSString *)v);
			}
		}
	}

	int hasGs = 0;
	for (NSString *k in cloneHdrs) {
		if ([k caseInsensitiveCompare:@"X-Apple-GS-Token"] == NSOrderedSame && cloneHdrs[k].length > 0) {
			hasGs = 1;
			break;
		}
	}

	const char *kbType = "none";
	if (winBuyBody[@"kbsync"] != nil) {
		kbType = [winBuyBody[@"kbsync"] isKindOfClass:[NSData class]] ? "data"
		    : ([winBuyBody[@"kbsync"] isKindOfClass:[NSString class]] ? "str" : "other");
	}
	const char *hdrNamesC = (winHdrNames.length > 0) ? winHdrNames.UTF8String : "none";
	const char *bodyKeysC = (winBodyKeys.length > 0) ? winBodyKeys.UTF8String : "none";
	const char *thinHdrsC = (winThinHdrs.length > 0) ? winThinHdrs.UTF8String : "none";
	const char *respSumC = (winRespSummary.length > 0) ? winRespSummary.UTF8String : "none";
	rw_log("redwood_store[appstored]: DownloadDispatch ctx item=%llu pod=%s guid_len=%zu guid_src=%s xtok=%s gs=%d amd=%d md=%d imd=%d raw_ck=%d win_hdrs=%.240s win_body=%.240s bag=%d guid_raw=%zu kb_t=%s win_thin=%.80s win_resp=%.120s\n",
	    (unsigned long long)itemId, podTag, guidHexLen, guidSrc, xtokSrc,
	    hasGs, hasAmd, hasMd, hasImd, hasRawCk, hdrNamesC, bodyKeysC,
	    hasBag, (size_t)winBuyGuidRaw.length, kbType, thinHdrsC, respSumC);

	rw_dd_diag_t diag;

	/* Stage 6 FIRST (v58-wave12): Deep-cloned winning buyProduct with exact plist types,
	 * preserved headers (zero thinning), refreshed correlation/timestamp, and real AMSMescal
	 * bag/SHA-1 signing — runs immediately while winning buyProduct tokens & OTPs are <1s fresh. */
	if (winBuyBody.count > 0 || winBuyUA.length > 0 || hasRawCk != 0) {
		NSString *baseBuyURL = (winBuyURL.length > 0)
		    ? winBuyURL
		    : [NSString stringWithFormat:@"https://%@%s", buyHost, RW_DD_BUY_PRODUCT_PATH];
		bool sawDpOnClone = false;

		/* Stage 6a: Deep-clone + STDRDL + needDiv=0 + AMSMescal bag sign (fallback SHA1_20) */
		if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
			NSMutableDictionary *b6a = rw_dd_build_cloned_body(
			    winBuyBody, itemStr, evidStr, effGuid, kbsyncB64, serialB64, @"STDRDL", @".r1");
			const char *sigUsed = "none";
			long st6a = 0;
			NSData *r6a = rw_dd_post_plist_signed(baseBuyURL, cloneHdrs, b6a, false,
			    rw_dd_select_sign_mode(hasBag != 0, 0), winBuyBag, &sigUsed, &st6a);
			if (st6a == 200 && rw_dd_parse_asset_plist(r6a, "ClonedAppStoreBuy",
			        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
				if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
				return true;
			}
			if (st6a != 200) {
				(void)rw_dd_parse_asset_plist(r6a, "ClonedAppStoreBuy",
				    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
			}
			if (diag.songs_count > 0 && diag.dp_len > 0) {
				sawDpOnClone = true;
			}
			rw_log("redwood_store[appstored]: DownloadDispatch stage6a(deep) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu sig=%s xtok=%s gs=%d amd=%d imd=%d raw_ck=%d keys=%.80s msg=\"%.48s\"\n",
			    (unsigned long long)itemId, podTag, st6a, diag.fail, diag.plist_status,
			    diag.songs_count, diag.dp_len, sigUsed, xtokSrc, hasGs, hasAmd, hasImd, hasRawCk, diag.keys, diag.msg);
		}

		/* Stage 6b: Deep-clone preserving original pricingParameters + needDiv=0 + alt sign mode */
		if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
			NSMutableDictionary *b6b = rw_dd_build_cloned_body(
			    winBuyBody, itemStr, evidStr, effGuid, kbsyncB64, serialB64, nil, @".r2");
			const char *sigUsed = "none";
			long st6b = 0;
			NSData *r6b = rw_dd_post_plist_signed(baseBuyURL, cloneHdrs, b6b, false,
			    rw_dd_select_sign_mode(hasBag != 0, 1), winBuyBag, &sigUsed, &st6b);
			if (st6b == 200 && rw_dd_parse_asset_plist(r6b, "ClonedAppStoreBuy",
			        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
				if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
				return true;
			}
			if (st6b != 200) {
				(void)rw_dd_parse_asset_plist(r6b, "ClonedAppStoreBuy",
				    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
			}
			if (diag.songs_count > 0 && diag.dp_len > 0) {
				sawDpOnClone = true;
			}
			rw_log("redwood_store[appstored]: DownloadDispatch stage6b(native) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu sig=%s xtok=%s gs=%d amd=%d imd=%d raw_ck=%d keys=%.80s msg=\"%.48s\"\n",
			    (unsigned long long)itemId, podTag, st6b, diag.fail, diag.plist_status,
			    diag.songs_count, diag.dp_len, sigUsed, xtokSrc, hasGs, hasAmd, hasImd, hasRawCk, diag.keys, diag.msg);
		}

		/* Stage 6c: Deep-clone on MZFinance.woa/wa/buyProduct (STDRDL + needDiv=0; if MZBuy returned dpInfo, switch UA to Configurator/2.21) */
		if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
			NSMutableDictionary<NSString *, NSString *> *h6c = [cloneHdrs mutableCopy];
			if (sawDpOnClone) {
				rw_dd_set_header_ci(h6c, @"User-Agent", @RW_DD_CONFIGURATOR_UA);
			}
			NSMutableDictionary *b6c = rw_dd_build_cloned_body(
			    winBuyBody, itemStr, evidStr, effGuid, kbsyncB64, serialB64, @"STDRDL", @".r3");
			NSString *u6c = [NSString stringWithFormat:@"https://%@%s", buyHost, RW_DD_FINANCE_BUY_PRODUCT_PATH];
			const char *sigUsed = "none";
			long st6c = 0;
			NSData *r6c = rw_dd_post_plist_signed(u6c, h6c, b6c, false,
			    rw_dd_select_sign_mode(hasBag != 0, 0), winBuyBag, &sigUsed, &st6c);
			if (st6c == 200 && rw_dd_parse_asset_plist(r6c, "ClonedAppStoreBuy",
			        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
				if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
				return true;
			}
			if (st6c != 200) {
				(void)rw_dd_parse_asset_plist(r6c, "ClonedAppStoreBuy",
				    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
			}
			rw_log("redwood_store[appstored]: DownloadDispatch stage6c(fin) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu sig=%s xtok=%s gs=%d amd=%d imd=%d raw_ck=%d keys=%.80s msg=\"%.48s\"\n",
			    (unsigned long long)itemId, podTag, st6c, diag.fail, diag.plist_status,
			    diag.songs_count, diag.dp_len, sigUsed, xtokSrc, hasGs, hasAmd, hasImd, hasRawCk, diag.keys, diag.msg);
		}
	}

	/* Stage 1: DownloadDispatch ent/download (Configurator/2.21 + session GUID + kbsync + AMD/ADI) */
	if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
		NSMutableDictionary<NSString *, NSString *> *h1 = [baseHdrs mutableCopy];
		h1[@"Content-Type"] = @"application/x-www-form-urlencoded; charset=utf-8";
		if (effDdCookie.length > 0) {
			h1[@"Cookie"] = effDdCookie;
		}
		NSMutableDictionary *b1 = [NSMutableDictionary dictionaryWithDictionary:@{
			@"creditDisplay": @"",
			@"guid": effGuid,
			@"salableAdamId": itemStr,
			@"serialNumber": serialB64,
			@"kbsync": kbsyncB64,
		}];
		if (evidStr != nil) {
			b1[@"externalVersionId"] = evidStr;
		}
		NSString *u1 = [NSString stringWithFormat:@"%s?guid=%@", RW_DD_DOWNLOAD_DISPATCH_URL, effGuid];
		long st1 = 0;
		NSData *r1 = rw_dd_post_plist_ex(u1, h1, b1, false, false, &st1);
		if (st1 == 200 && rw_dd_parse_asset_plist(r1, "DownloadDispatch",
		        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
			if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
			return true;
		}
		if (st1 != 200) {
			(void)rw_dd_parse_asset_plist(r1, "DownloadDispatch",
			    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
		}
		rw_log("redwood_store[appstored]: DownloadDispatch stage1 miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu xtok=%s amd=%d md=%d imd=%d gs=%d cookies=%zu mzat=%d evid=%d keys=%.80s msg=\"%.48s\"\n",
		    (unsigned long long)itemId, podTag, st1, diag.fail, diag.plist_status,
		    diag.songs_count, diag.dp_len, xtokSrc, hasAmd, hasMd, hasImd, hasGs,
		    ddCkCount, ddHasMzAt ? 1 : 0, evid > 0ULL ? 1 : 0, diag.keys, diag.msg);
	}

	/* Stage 2: volumeStoreDownloadProduct on account pod (canonical ipatool & Asspp primary) */
	if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
		NSMutableDictionary<NSString *, NSString *> *h2 = [baseHdrs mutableCopy];
		h2[@"Content-Type"] = @"application/x-apple-plist";
		if (effBuyCookie.length > 0) {
			h2[@"Cookie"] = effBuyCookie;
		}
		NSMutableDictionary *b2 = [NSMutableDictionary dictionaryWithDictionary:@{
			@"creditDisplay": @"",
			@"guid": effGuid,
			@"salableAdamId": @(itemId),
			@"serialNumber": @"0",
		}];
		if (evidStr != nil) {
			b2[@"externalVersionId"] = evidStr;
		}
		NSString *u2 = [NSString stringWithFormat:@"https://%@%s?guid=%@",
		    buyHost, RW_DD_VOLUME_STORE_PATH, effGuid];
		long st2 = 0;
		NSData *r2 = rw_dd_post_plist_ex(u2, h2, b2, true, false, &st2);
		if (st2 == 200 && rw_dd_parse_asset_plist(r2, "VolumeStore",
		        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
			if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
			return true;
		}
		if (st2 != 200) {
			(void)rw_dd_parse_asset_plist(r2, "VolumeStore",
			    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
		}
		rw_log("redwood_store[appstored]: DownloadDispatch stage2(vol) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu xtok=%s amd=%d md=%d imd=%d gs=%d cookies=%zu mzat=%d keys=%.80s msg=\"%.48s\"\n",
		    (unsigned long long)itemId, podTag, st2, diag.fail, diag.plist_status,
		    diag.songs_count, diag.dp_len, xtokSrc, hasAmd, hasMd, hasImd, hasGs,
		    buyCkCount, buyHasMzAt ? 1 : 0, diag.keys, diag.msg);
	}

	/* Stage 3: DownloadDispatch /r/redownload (canonical ipatool & Asspp fallback; appExtVrsId) */
	if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
		NSMutableDictionary<NSString *, NSString *> *h3 = [baseHdrs mutableCopy];
		h3[@"Content-Type"] = @"application/x-apple-plist";
		if (effDdCookie.length > 0) {
			h3[@"Cookie"] = effDdCookie;
		}
		NSMutableDictionary *b3 = [NSMutableDictionary dictionaryWithDictionary:@{
			@"creditDisplay": @"",
			@"guid": effGuid,
			@"salableAdamId": @(itemId),
			@"serialNumber": @"0",
		}];
		if (evidStr != nil) {
			b3[@"appExtVrsId"] = evidStr;
		}
		NSString *u3 = [NSString stringWithFormat:@"%s?guid=%@", RW_DD_REDOWNLOAD_URL, effGuid];
		long st3 = 0;
		NSData *r3 = rw_dd_post_plist_ex(u3, h3, b3, true, false, &st3);
		if (st3 == 200 && rw_dd_parse_asset_plist(r3, "Redownload",
		        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
			if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
			return true;
		}
		if (st3 != 200) {
			(void)rw_dd_parse_asset_plist(r3, "Redownload",
			    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
		}
		rw_log("redwood_store[appstored]: DownloadDispatch stage3(rdl) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu xtok=%s amd=%d imd=%d keys=%.80s msg=\"%.48s\"\n",
		    (unsigned long long)itemId, podTag, st3, diag.fail, diag.plist_status,
		    diag.songs_count, diag.dp_len, xtokSrc, hasAmd, hasImd, diag.keys, diag.msg);
	}

	/* Stage 4: DownloadDispatch /up/updateProduct (when evid is known) */
	if (evidStr != nil && (rw_monotonic_ms() - t0_ms) < 24000LL) {
		NSMutableDictionary<NSString *, NSString *> *h4 = [baseHdrs mutableCopy];
		h4[@"Content-Type"] = @"application/x-apple-plist";
		if (effDdCookie.length > 0) {
			h4[@"Cookie"] = effDdCookie;
		}
		NSDictionary *b4 = @{
			@"creditDisplay": @"",
			@"guid": effGuid,
			@"salableAdamId": @(itemId),
			@"serialNumber": @"0",
			@"appExtVrsId": evidStr,
		};
		NSString *u4 = [NSString stringWithFormat:@"%s?guid=%@", RW_DD_UPDATE_PRODUCT_URL, effGuid];
		long st4 = 0;
		NSData *r4 = rw_dd_post_plist_ex(u4, h4, b4, true, false, &st4);
		if (st4 == 200 && rw_dd_parse_asset_plist(r4, "UpdateProduct",
		        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
			if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
			return true;
		}
		if (st4 != 200) {
			(void)rw_dd_parse_asset_plist(r4, "UpdateProduct",
			    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
		}
		rw_log("redwood_store[appstored]: DownloadDispatch stage4(upd) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu keys=%.80s msg=\"%.48s\"\n",
		    (unsigned long long)itemId, podTag, st4, diag.fail, diag.plist_status,
		    diag.songs_count, diag.dp_len, diag.keys, diag.msg);
	}

	/* Stage 5: ConfiguratorBuy on MZFinance.woa/wa/buyProduct (STDRDL + SHA-1 Mescal signature) */
	if ((rw_monotonic_ms() - t0_ms) < 24000LL) {
		NSMutableDictionary<NSString *, NSString *> *h5 = [baseHdrs mutableCopy];
		h5[@"Content-Type"] = @"application/x-apple-plist";
		if (effBuyCookie.length > 0) {
			h5[@"Cookie"] = effBuyCookie;
		}
		NSMutableDictionary *b5 = [NSMutableDictionary dictionaryWithDictionary:@{
			@"buyWithoutAuthorization": @"true",
			@"creditDisplay": @"",
			@"guid": effGuid,
			@"hasAskedToFulfillPreorder": @"true",
			@"hasDoneAgeCheck": @"true",
			@"kbsync": kbsyncB64,
			@"needDiv": @"0",
			@"pricingParameters": @"STDRDL",
			@"productType": @"C",
			@"salableAdamId": @(itemId),
			@"serialNumber": serialB64,
		}];
		if (evidStr != nil) {
			b5[@"appExtVrsId"] = evidStr;
		}
		NSString *u5 = [NSString stringWithFormat:@"https://%@%s?guid=%@",
		    buyHost, RW_DD_FINANCE_BUY_PRODUCT_PATH, effGuid];
		long st5 = 0;
		NSData *r5 = rw_dd_post_plist_ex(u5, h5, b5, false, true, &st5);
		if (st5 == 200 && rw_dd_parse_asset_plist(r5, "ConfiguratorBuy",
		        outURL, outFileSize, outChunkHashes, outChunkSize, outSinf, outSourceTag, &diag)) {
			if (outUncompressedSize != NULL) *outUncompressedSize = diag.uncompressed_size;
			return true;
		}
		if (st5 != 200) {
			(void)rw_dd_parse_asset_plist(r5, "ConfiguratorBuy",
			    NULL, NULL, NULL, NULL, NULL, NULL, &diag);
		}
		rw_log("redwood_store[appstored]: DownloadDispatch stage5(buy) miss item=%llu pod=%s http=%ld fail=%.24s st=%ld songs=%zu dp=%zu xtok=%s amd=%d imd=%d gs=%d keys=%.80s msg=\"%.48s\"\n",
		    (unsigned long long)itemId, podTag, st5, diag.fail, diag.plist_status,
		    diag.songs_count, diag.dp_len, xtokSrc, hasAmd, hasImd, hasGs, diag.keys, diag.msg);
	}
	return false;
}

static pthread_mutex_t g_dd_sinf_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSNumber *, NSData *> *g_dd_sinf_by_item = nil;
static NSMutableArray<NSNumber *> *g_dd_sinf_item_lru = nil;
static NSMutableDictionary<NSString *, NSData *> *g_dd_sinf_by_bundle = nil;
static NSMutableArray<NSString *> *g_dd_sinf_bundle_lru = nil;
static volatile uint32_t g_dd_sinf_tmp_seq = 0u;

static bool
rw_dd_write_all_checked(int fd, const uint8_t *buf, size_t len)
{
	size_t off = 0u;
	while (off < len) {
		ssize_t nw = write(fd, buf + off, len - off);
		if (nw < 0 && errno == EINTR) {
			continue;
		}
		if (nw <= 0) {
			return false;
		}
		off += (size_t)nw;
	}
	return true;
}

static bool
rw_dd_sinf_persist_file(uint64_t itemId, NSData *sinfData)
{
	if (!g_is_appstored || itemId == 0ULL || sinfData == nil || !rw_dd_sinf_size_valid(sinfData.length)) {
		return false;
	}
	static const char *const k_dirs[2] = {
		RW_DD_SINF_DIR_PRIMARY,
		RW_DD_SINF_DIR_FALLBACK,
	};
	const uint8_t *bytes = (const uint8_t *)sinfData.bytes;
	size_t len = (size_t)sinfData.length;
	uint32_t seq = __atomic_fetch_add(&g_dd_sinf_tmp_seq, 1u, __ATOMIC_RELAXED);
	for (size_t i = 0u; i < 2u; i++) {
		char path[256];
		char tmp_path[300];
		if (!rw_dd_sinf_format_path(k_dirs[i], itemId, path, sizeof(path))) {
			continue;
		}
		int tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld.%u",
		    path, (long)getpid(), (unsigned)seq);
		if (tn <= 0 || (size_t)tn >= sizeof(tmp_path)) {
			continue;
		}
		int fd = rw_open_retry(tmp_path,
		    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
		if (fd < 0) {
			continue;
		}
		struct stat st;
		bool ok = (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
		    rw_dd_write_all_checked(fd, bytes, len));
		if (close(fd) != 0) {
			ok = false;
		}
		if (ok && rename(tmp_path, path) == 0) {
			return true;
		}
		(void)unlink(tmp_path);
	}
	return false;
}

static void
rw_dd_sinf_cache_store(uint64_t itemId, NSString *bundleId, NSData *sinfData)
{
	if (!g_is_appstored || sinfData == nil || !rw_dd_sinf_size_valid(sinfData.length)) {
		return;
	}
	NSData *copyData = [sinfData copy];
	if (copyData == nil) {
		return;
	}
	pthread_mutex_lock(&g_dd_sinf_cache_mu);
	if (itemId > 0ULL) {
		if (g_dd_sinf_by_item == nil) {
			g_dd_sinf_by_item = [[NSMutableDictionary alloc] initWithCapacity:8];
			g_dd_sinf_item_lru = [[NSMutableArray alloc] initWithCapacity:8];
		}
		NSNumber *k = @(itemId);
		g_dd_sinf_by_item[k] = copyData;
		[g_dd_sinf_item_lru removeObject:k];
		[g_dd_sinf_item_lru addObject:k];
		while (g_dd_sinf_item_lru.count > RW_DD_SINF_CACHE_MAX_ENTRIES) {
			NSNumber *evict = g_dd_sinf_item_lru.firstObject;
			[g_dd_sinf_item_lru removeObjectAtIndex:0];
			if (evict != nil) {
				[g_dd_sinf_by_item removeObjectForKey:evict];
			}
		}
	}
	if (bundleId != nil && bundleId.length > 0 && bundleId.length <= 256) {
		if (g_dd_sinf_by_bundle == nil) {
			g_dd_sinf_by_bundle = [[NSMutableDictionary alloc] initWithCapacity:8];
			g_dd_sinf_bundle_lru = [[NSMutableArray alloc] initWithCapacity:8];
		}
		NSString *bk = [bundleId copy];
		if (bk != nil) {
			g_dd_sinf_by_bundle[bk] = copyData;
			[g_dd_sinf_bundle_lru removeObject:bk];
			[g_dd_sinf_bundle_lru addObject:bk];
			while (g_dd_sinf_bundle_lru.count > RW_DD_SINF_CACHE_MAX_ENTRIES) {
				NSString *evict = g_dd_sinf_bundle_lru.firstObject;
				[g_dd_sinf_bundle_lru removeObjectAtIndex:0];
				if (evict != nil) {
					[g_dd_sinf_by_bundle removeObjectForKey:evict];
				}
			}
		}
	}
	pthread_mutex_unlock(&g_dd_sinf_cache_mu);
	(void)rw_dd_sinf_persist_file(itemId, copyData);
}

static NSData *
rw_dd_sinf_cache_load(uint64_t itemId, NSString *bundleId, const char **srcOut)
{
	if (srcOut != NULL) {
		*srcOut = "none";
	}
	if (!g_is_appstored) {
		return nil;
	}
	NSData *found = nil;
	pthread_mutex_lock(&g_dd_sinf_cache_mu);
	if (itemId > 0ULL && g_dd_sinf_by_item != nil) {
		found = g_dd_sinf_by_item[@(itemId)];
		if (found != nil && rw_dd_sinf_size_valid(found.length)) {
			if (srcOut != NULL) *srcOut = "mem_item";
			pthread_mutex_unlock(&g_dd_sinf_cache_mu);
			return found;
		}
		found = nil;
	}
	pthread_mutex_unlock(&g_dd_sinf_cache_mu);

	if (itemId > 0ULL) {
		static const char *const k_dirs[2] = {
			RW_DD_SINF_DIR_PRIMARY,
			RW_DD_SINF_DIR_FALLBACK,
		};
		int64_t now_sec = (int64_t)time(NULL);
		for (size_t i = 0u; i < 2u; i++) {
			char path[256];
			if (!rw_dd_sinf_format_path(k_dirs[i], itemId, path, sizeof(path))) {
				continue;
			}
			int fd = rw_open_retry(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
			if (fd < 0) {
				continue;
			}
			struct stat st;
			if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
			    rw_dd_sinf_size_valid((size_t)st.st_size) &&
			    rw_dd_sinf_file_fresh((int64_t)st.st_mtime, now_sec, RW_DD_SINF_FILE_MAX_AGE_SEC)) {
				size_t need = (size_t)st.st_size;
				uint8_t *buf = (uint8_t *)malloc(need);
				if (buf != NULL) {
					size_t got = 0u;
					while (got < need) {
						ssize_t nr = read(fd, buf + got, need - got);
						if (nr < 0 && errno == EINTR) continue;
						if (nr <= 0) break;
						got += (size_t)nr;
					}
					if (got == need) {
						found = [NSData dataWithBytes:buf length:got];
					}
					free(buf);
				}
			}
			close(fd);
			if (found != nil && rw_dd_sinf_size_valid(found.length)) {
				if (srcOut != NULL) *srcOut = (i == 0u) ? "disk_tmp" : "disk_cache";
				pthread_mutex_lock(&g_dd_sinf_cache_mu);
				if (g_dd_sinf_by_item == nil) {
					g_dd_sinf_by_item = [[NSMutableDictionary alloc] initWithCapacity:8];
					g_dd_sinf_item_lru = [[NSMutableArray alloc] initWithCapacity:8];
				}
				NSNumber *k = @(itemId);
				g_dd_sinf_by_item[k] = found;
				[g_dd_sinf_item_lru removeObject:k];
				[g_dd_sinf_item_lru addObject:k];
				while (g_dd_sinf_item_lru.count > RW_DD_SINF_CACHE_MAX_ENTRIES) {
					NSNumber *evict = g_dd_sinf_item_lru.firstObject;
					[g_dd_sinf_item_lru removeObjectAtIndex:0];
					if (evict != nil) {
						[g_dd_sinf_by_item removeObjectForKey:evict];
					}
				}
				pthread_mutex_unlock(&g_dd_sinf_cache_mu);
				return found;
			}
		}
	}

	if (bundleId != nil && bundleId.length > 0 && bundleId.length <= 256) {
		pthread_mutex_lock(&g_dd_sinf_cache_mu);
		if (g_dd_sinf_by_bundle != nil) {
			found = g_dd_sinf_by_bundle[bundleId];
			if (found != nil && rw_dd_sinf_size_valid(found.length)) {
				if (srcOut != NULL) *srcOut = "mem_bid";
				pthread_mutex_unlock(&g_dd_sinf_cache_mu);
				return found;
			}
		}
		pthread_mutex_unlock(&g_dd_sinf_cache_mu);
	}
	return nil;
}

static void (*orig_post_purchase_sheet_main)(id, SEL, void (^)(NSError *));
static void
hook_post_purchase_sheet_main(id self, SEL _cmd, void (^completionHandler)(NSError *))
{
	(void)self;
	(void)_cmd;
	rw_log("nezha_store27[appstored]: PostPurchaseInstallSheetTask bypassed (skip hung managedappdistributiond XPC)\n");
	if (completionHandler != nil) {
		completionHandler(nil);
	}
}

static void (*orig_app_install_dl_main)(id, SEL, id);
static _Thread_local int t_in_app_dl_hook = 0;
static void (*orig_app_install_inst_main)(id, SEL);
static _Thread_local int t_in_app_inst_hook = 0;

static void
hook_app_install_dl_main(id self, SEL _cmd, id handler)
{
	if (!g_is_appstored || t_in_app_dl_hook > 0 || self == nil) {
		if (orig_app_install_dl_main != NULL) {
			orig_app_install_dl_main(self, _cmd, handler);
		}
		return;
	}
	t_in_app_dl_hook++;
	@autoreleasepool {
		id pkg = rw_get_ivar_obj(self, "_package");
		id install = rw_get_ivar_obj(self, "_install");
		id pkgPropsObj = rw_get_ivar_obj(pkg, "_propertyValues");
		id instPropsObj = rw_get_ivar_obj(install, "_propertyValues");

		if ([pkgPropsObj isKindOfClass:[NSDictionary class]] &&
		    [instPropsObj isKindOfClass:[NSDictionary class]]) {
			NSDictionary *pkgProps = (NSDictionary *)pkgPropsObj;
			NSDictionary *instProps = (NSDictionary *)instPropsObj;
			id dpObj = pkgProps[@"dp_info"];
			size_t dpLen = [dpObj isKindOfClass:[NSData class]] ? (size_t)[(NSData *)dpObj length] : 0u;
			uint64_t itemId = rw_obj_to_u64(instProps[@"item_id"]);
			if (itemId == 0ULL) {
				itemId = rw_obj_to_u64(instProps[@"adam_id"]);
			}
			uint64_t pkgType = rw_obj_to_u64(pkgProps[@"package_type"]);
			bool isDelta = (pkgType == 1ULL) || (pkgProps[@"delta_algorithm"] != nil);
			NSString *baseStr = rw_anisette_configured_url();
			bool loopback = (baseStr != nil && rw_anisette_is_loopback_url(baseStr.UTF8String));
			bool willRewrite = rw_dd_should_rewrite_package_ex(g_is_appstored, loopback, dpLen, isDelta, itemId);
			rw_log("nezha_store27[appstored]: AppInstallDownloadTask enter item=%llu dp=%zu pkg_type=%llu delta=%d loopback=%d rewrite=%d pkg_keys=%lu\n",
			    (unsigned long long)itemId, dpLen, (unsigned long long)pkgType, isDelta ? 1 : 0,
			    loopback ? 1 : 0, willRewrite ? 1 : 0, (unsigned long)pkgProps.count);

			if (willRewrite) {
				uint64_t evid = rw_obj_to_u64(instProps[@"evid"]);
				if (evid == 0ULL) evid = rw_obj_to_u64(pkgProps[@"evid"]);
				if (evid == 0ULL) evid = rw_obj_to_u64(instProps[@"store_software_version_id"]);
				if (evid == 0ULL) evid = rw_obj_to_u64(instProps[@"external_version_id"]);
				if (evid == 0ULL && install != nil && [install respondsToSelector:sel_registerName("evid")]) {
					evid = rw_obj_to_u64(((id (*)(id, SEL))objc_msgSend)(install, sel_registerName("evid")));
				}
				uint64_t dsid = rw_obj_to_u64(instProps[@"account_id"]);
				if (dsid == 0ULL) {
					dsid = rw_obj_to_u64(instProps[@"dsid"]);
				}
				NSString *sf = [instProps[@"storefront"] isKindOfClass:[NSString class]]
				    ? (NSString *)instProps[@"storefront"] : nil;
				NSString *assetURL = nil;
				uint64_t fileSize = 0ULL;
				uint64_t uncompressedSize = 0ULL;
				NSArray<NSString *> *chunkHashes = nil;
				uint32_t chunkSize = 0u;
				NSData *sinfData = nil;
				const char *sourceTag = NULL;
				if (rw_dd_fetch_plaintext_asset(itemId, evid, dsid, sf,
				        &assetURL, &fileSize, &uncompressedSize, &chunkHashes, &chunkSize, &sinfData, &sourceTag)) {
					NSURL *newURL = [NSURL URLWithString:assetURL];
					if (newURL != nil) {
						NSMutableDictionary *mut = [pkgPropsObj isKindOfClass:[NSMutableDictionary class]]
						    ? (NSMutableDictionary *)pkgPropsObj
						    : [pkgProps mutableCopy];
						uint64_t oldDisk = rw_obj_to_u64(mut[@"disk_usage"]);
						uint64_t newDisk = (fileSize > 0ULL || uncompressedSize > 0ULL)
						    ? rw_dd_compute_disk_usage_ex(oldDisk, fileSize, uncompressedSize)
						    : oldDisk;

						mut[@"package_url"] = newURL;
						[mut removeObjectForKey:@"dp_info"];
						[mut removeObjectForKey:@"clear_hash_array"];
						[mut removeObjectForKey:@"data_promise_id"];
						[mut removeObjectForKey:@"variant_id"];
						[mut removeObjectForKey:@"bytes_offset"];
						[mut removeObjectForKey:@"bytes_remaining"];
						[mut removeObjectForKey:@"delta_algorithm"];
						mut[@"package_type"] = @0;
						mut[@"compression"] = @0;
						mut[@"streaming_zip"] = @0;
						if (fileSize > 0ULL) {
							mut[@"bytes_total"] = @(fileSize);
						} else {
							[mut removeObjectForKey:@"bytes_total"];
						}
						if (newDisk > 0ULL) {
							mut[@"disk_usage"] = @(newDisk);
						}
						if (chunkHashes.count > 0 && chunkSize > 0u) {
							mut[@"hash_array"] = chunkHashes;
							mut[@"hash_size"] = @(chunkSize);
							mut[@"hash_type"] = @1;
						} else {
							[mut removeObjectForKey:@"hash_array"];
							[mut removeObjectForKey:@"hash_size"];
							[mut removeObjectForKey:@"hash_type"];
						}
						if (sinfData.length > 0) {
							mut[@"sinf"] = sinfData;
							NSString *bundleId = [instProps[@"bundle_id"] isKindOfClass:[NSString class]]
							    ? (NSString *)instProps[@"bundle_id"] : nil;
							rw_dd_sinf_cache_store(itemId, bundleId, sinfData);
						}
						if (mut != pkgPropsObj) {
							Class pkgCls = object_getClass(pkg);
							Ivar pvIv = (pkgCls != Nil)
							    ? class_getInstanceVariable(pkgCls, "_propertyValues") : NULL;
							if (pvIv != NULL) {
								object_setIvar(pkg, pvIv, mut);
							}
						}
						rw_log("redwood_store[appstored]: plaintext IPA rewrite OK (src=%s item=%llu bytes=%llu disk=%llu chunks=%lu sinf=%lu) old_disk=%llu uncomp=%llu\n",
						    sourceTag != NULL ? sourceTag : "unknown",
						    (unsigned long long)itemId,
						    (unsigned long long)fileSize,
						    (unsigned long long)newDisk,
						    (unsigned long)chunkHashes.count,
						    (unsigned long)sinfData.length,
						    (unsigned long long)oldDisk,
						    (unsigned long long)uncompressedSize);
					}
				}
			}
		}
	}
	t_in_app_dl_hook--;
	void (*dl_main_orig)(id, SEL, id) = __atomic_load_n(&orig_app_install_dl_main, __ATOMIC_ACQUIRE);
	if (dl_main_orig != NULL) {
		dl_main_orig(self, _cmd, handler);
	}
}

static void
hook_app_install_inst_main(id self, SEL _cmd)
{
	if (!g_is_appstored || t_in_app_inst_hook > 0 || self == nil) {
		void (*inst_main_orig)(id, SEL) = __atomic_load_n(&orig_app_install_inst_main, __ATOMIC_ACQUIRE);
		if (inst_main_orig != NULL) {
			inst_main_orig(self, _cmd);
		}
		return;
	}
	t_in_app_inst_hook++;
	@autoreleasepool {
		id pkg = rw_get_ivar_obj(self, "_package");
		id install = rw_get_ivar_obj(self, "_install");
		id pkgPropsObj = rw_get_ivar_obj(pkg, "_propertyValues");
		id instPropsObj = rw_get_ivar_obj(install, "_propertyValues");
		if ([pkgPropsObj isKindOfClass:[NSDictionary class]] &&
		    [instPropsObj isKindOfClass:[NSDictionary class]]) {
			NSDictionary *pkgProps = (NSDictionary *)pkgPropsObj;
			NSDictionary *instProps = (NSDictionary *)instPropsObj;
			uint64_t itemId = rw_obj_to_u64(instProps[@"item_id"]);
			if (itemId == 0ULL) {
				itemId = rw_obj_to_u64(instProps[@"adam_id"]);
			}
			NSString *bundleId = [instProps[@"bundle_id"] isKindOfClass:[NSString class]]
			    ? (NSString *)instProps[@"bundle_id"] : nil;
			const char *cacheSrc = "none";
			NSData *cachedSinf = rw_dd_sinf_cache_load(itemId, bundleId, &cacheSrc);
			if (cachedSinf != nil && rw_dd_sinf_size_valid(cachedSinf.length)) {
				id oldSinfObj = pkgProps[@"sinf"];
				size_t oldSinfLen = [oldSinfObj isKindOfClass:[NSData class]]
				    ? (size_t)[(NSData *)oldSinfObj length] : 0u;
				bool sameBytes = ([oldSinfObj isKindOfClass:[NSData class]] &&
				    [(NSData *)oldSinfObj isEqualToData:cachedSinf]);
				NSMutableDictionary *mut = [pkgPropsObj isKindOfClass:[NSMutableDictionary class]]
				    ? (NSMutableDictionary *)pkgPropsObj
				    : [pkgProps mutableCopy];
				if (mut != nil) {
					mut[@"sinf"] = cachedSinf;
					[mut removeObjectForKey:@"dp_info"];
					[mut removeObjectForKey:@"delta_algorithm"];
					mut[@"package_type"] = @0;
					if (mut != pkgPropsObj) {
						Class pkgCls = object_getClass(pkg);
						Ivar pvIv = (pkgCls != Nil)
						    ? class_getInstanceVariable(pkgCls, "_propertyValues") : NULL;
						if (pvIv != NULL) {
							object_setIvar(pkg, pvIv, mut);
						}
					}
					rw_log("redwood_store[appstored]: AppInstallInstallTask injected rewritten SINF (item=%llu sinf=%lu old=%lu same=%d src=%s)\n",
					    (unsigned long long)itemId,
					    (unsigned long)cachedSinf.length,
					    (unsigned long)oldSinfLen,
					    sameBytes ? 1 : 0,
					    cacheSrc != NULL ? cacheSrc : "none");
				}
			}
		}
	}
	t_in_app_inst_hook--;
	void (*inst_main_orig)(id, SEL) = __atomic_load_n(&orig_app_install_inst_main, __ATOMIC_ACQUIRE);
	if (inst_main_orig != NULL) {
		inst_main_orig(self, _cmd);
	}
}

static BOOL (*orig_ls_rec_missing_sinf)(id, SEL);
static BOOL (*orig_ls_proxy_missing_sinf)(id, SEL);
static volatile uint32_t g_missing_sinf_override_cnt = 0u;

static BOOL
rw_ls_missing_sinf_common(id self, SEL _cmd, BOOL (*orig_fn)(id, SEL))
{
	BOOL orig = (orig_fn != NULL) ? orig_fn(self, _cmd) : NO;
	if (!g_is_appstored || !orig || self == nil) {
		return orig;
	}
	BOOL isPlaceholder = NO;
	if ([self respondsToSelector:sel_registerName("isPlaceholder")]) {
		isPlaceholder = ((BOOL (*)(id, SEL))objc_msgSend)(self, sel_registerName("isPlaceholder"));
	}
	uint64_t storeItemId = 0ULL;
	if ([self respondsToSelector:sel_registerName("iTunesMetadata")]) {
		id meta = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("iTunesMetadata"));
		if (meta != nil && [meta respondsToSelector:sel_registerName("storeItemIdentifier")]) {
			storeItemId = ((uint64_t (*)(id, SEL))objc_msgSend)(meta, sel_registerName("storeItemIdentifier"));
		}
	}
	if (storeItemId == 0ULL && [self respondsToSelector:sel_registerName("itemID")]) {
		id itemObj = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("itemID"));
		storeItemId = rw_obj_to_u64(itemObj);
	}
	if (rw_appstored_should_clear_missing_sinf(g_is_appstored, orig != NO, isPlaceholder != NO, storeItemId)) {
		uint32_t n = __atomic_fetch_add(&g_missing_sinf_override_cnt, 1u, __ATOMIC_RELAXED);
		if (n < 32u) {
			id bid = [self respondsToSelector:sel_registerName("bundleIdentifier")]
			    ? ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("bundleIdentifier"))
			    : nil;
			rw_log("nezha_store27[appstored]: cleared applicationMissingRequiredSINF for %s (item=%llu #%u)\n",
			    [bid isKindOfClass:[NSString class]] ? [(NSString *)bid UTF8String] : "?",
			    (unsigned long long)storeItemId, (unsigned)(n + 1u));
		}
		return NO;
	}
	return orig;
}

static BOOL
hook_ls_rec_missing_sinf(id self, SEL _cmd)
{
	return rw_ls_missing_sinf_common(self, _cmd, orig_ls_rec_missing_sinf);
}

static BOOL
hook_ls_proxy_missing_sinf(id self, SEL _cmd)
{
	return rw_ls_missing_sinf_common(self, _cmd, orig_ls_proxy_missing_sinf);
}

static void
install_appstored_download_hooks(void)
{
	static bool done_app_dl = false;
	static bool done_app_inst = false;
	static bool done_post_sheet = false;
	static bool done_ls_sinf = false;
	if (!g_is_appstored) {
		return;
	}
	if (!done_ls_sinf && (objc_getClass("LSApplicationRecord") != Nil || objc_getClass("LSApplicationProxy") != Nil)) {
		bool h_rec = rw_hook_method("LSApplicationRecord", "applicationMissingRequiredSINF", false,
		    (IMP)hook_ls_rec_missing_sinf, (IMP *)&orig_ls_rec_missing_sinf);
		bool h_proxy = rw_hook_method("LSApplicationProxy", "applicationMissingRequiredSINF", false,
		    (IMP)hook_ls_proxy_missing_sinf, (IMP *)&orig_ls_proxy_missing_sinf);
		if (h_rec || h_proxy) {
			done_ls_sinf = true;
			rw_record_boot_hooks(RW_GRP_IPA, (h_rec ? 1 : 0) + (h_proxy ? 1 : 0));
			rw_log("nezha_store27[appstored]: applicationMissingRequiredSINF guard armed (rec=%d proxy=%d)\n",
			    h_rec ? 1 : 0, h_proxy ? 1 : 0);
		}
	}
	if (!done_post_sheet && objc_getClass("_TtC9appstored28PostPurchaseInstallSheetTask") != Nil) {
		if (rw_hook_method("_TtC9appstored28PostPurchaseInstallSheetTask", "mainWithCompletionHandler:", false,
		        (IMP)hook_post_purchase_sheet_main, (IMP *)&orig_post_purchase_sheet_main)) {
			done_post_sheet = true;
			rw_record_boot_hooks(RW_GRP_IPA, 1);
			rw_log("nezha_store27[appstored]: PostPurchaseInstallSheetTask bypass armed\n");
		}
	}
	if (!done_app_dl && objc_getClass("AppInstallDownloadTask") != Nil) {
		if (rw_hook_method("AppInstallDownloadTask", "mainWithCompletionHandler:", false,
		        (IMP)hook_app_install_dl_main, (IMP *)&orig_app_install_dl_main)) {
			done_app_dl = true;
			rw_record_boot_hooks(RW_GRP_IPA, 1);
			rw_log("redwood_store[appstored]: AppInstallDownloadTask plaintext IPA fallback armed\n");
		}
	}
	if (!done_app_inst && objc_getClass("AppInstallInstallTask") != Nil) {
		if (rw_hook_method("AppInstallInstallTask", "main", false,
		        (IMP)hook_app_install_inst_main, (IMP *)&orig_app_install_inst_main)) {
			done_app_inst = true;
			rw_record_boot_hooks(RW_GRP_IPA, 1);
			rw_log("redwood_store[appstored]: AppInstallInstallTask SINF propagation armed\n");
		}
	}
}

/* ============================================================================
 * PART 5: passd FinanceKit SIGTRAP & CloudStore 4097 guard (strictly g_is_passd)
 * ============================================================================ */

static id
hook_passd_fk_make_tx_proc(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return nil;
}

/* ARC-safe init ABI: consumes +1 self from alloc and returns nil (+1 retained). */
__attribute__((ns_returns_retained))
static id
hook_passd_fk_tx_proc_init(__attribute__((ns_consumed)) id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return nil;
}

static void
hook_passd_void_noop(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
}

static void
hook_passd_void_noop1(id self, SEL _cmd, id a1)
{
	(void)self;
	(void)_cmd;
	(void)a1;
}

static void
hook_passd_void_noop2(id self, SEL _cmd, id a1, id a2)
{
	(void)self;
	(void)_cmd;
	(void)a1;
	(void)a2;
}

static id
hook_passd_nil2(id self, SEL _cmd, id a1, id a2)
{
	(void)self;
	(void)_cmd;
	(void)a1;
	(void)a2;
	return nil;
}

/* 23G90 FinanceDaemon 0x22c3ff314: processMessagesWithCompletionHandler: takes 0-arg void (^)(void). */
static void
hook_passd_fd_process_msgs(id self, SEL _cmd, id handler)
{
	(void)self;
	(void)_cmd;
	if (handler != nil) {
		void (^cb)(void) = (void (^)(void))handler;
		cb();
	}
}

static BOOL
hook_passd_bool_yes_err(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	(void)self;
	(void)_cmd;
	if (error != NULL) {
		*error = nil;
	}
	return YES;
}

static BOOL
hook_passd_bool_yes_arg_err(id self, SEL _cmd, id arg, NSError *__autoreleasing *error)
{
	(void)self;
	(void)_cmd;
	(void)arg;
	if (error != NULL) {
		*error = nil;
	}
	return YES;
}

static BOOL
hook_passd_bool_no(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

/*
 * Universal CoreData safety net inside passd (eliminates ALL FinanceKit/CoreDataProvider.swift:29
 * shared & :34 background try! SIGTRAP(5) crashes against disabled com.apple.financed without
 * linking CoreData.framework):
 * Redirects any NSXPCStore targeting com.apple.financed.* to Apple CoreData's in-memory SQLite
 * store (type="SQLite", URL="file:///dev/null") with XPC/remote-change/CloudKit options cleared.
 */
static void (*orig_passd_psc_add_desc)(id, SEL, id, id);
static void
hook_passd_psc_add_desc(id self, SEL _cmd, id desc, id completionHandler)
{
	if (g_is_passd && desc != nil) {
		SEL typeSel = sel_registerName("type");
		SEL optsSel = sel_registerName("options");
		id typeObj = [desc respondsToSelector:typeSel]
		    ? ((id (*)(id, SEL))objc_msgSend)(desc, typeSel) : nil;
		id optsObj = [desc respondsToSelector:optsSel]
		    ? ((id (*)(id, SEL))objc_msgSend)(desc, optsSel) : nil;
		NSString *typeStr = [typeObj isKindOfClass:[NSString class]] ? (NSString *)typeObj : nil;
		NSString *svcStr = nil;
		if ([optsObj isKindOfClass:[NSDictionary class]]) {
			id v = [(NSDictionary *)optsObj objectForKey:@"NSXPCStoreServiceName"];
			if ([v isKindOfClass:[NSString class]]) {
				svcStr = (NSString *)v;
			}
		}
		if (rw_passd_should_redirect_xpc_store(g_is_passd,
		        typeStr != nil ? typeStr.UTF8String : NULL,
		        svcStr != nil ? svcStr.UTF8String : NULL)) {
			id copyDesc = [desc copy];
			if (copyDesc != nil) {
				SEL setTypeSel = sel_registerName("setType:");
				SEL setURLSel = sel_registerName("setURL:");
				SEL setOptSel = sel_registerName("setOption:forKey:");
				SEL setCKSel = sel_registerName("setCloudKitContainerOptions:");
				if ([copyDesc respondsToSelector:setTypeSel]) {
					((void (*)(id, SEL, id))objc_msgSend)(copyDesc, setTypeSel, @"SQLite");
				}
				if ([copyDesc respondsToSelector:setURLSel]) {
					((void (*)(id, SEL, id))objc_msgSend)(copyDesc, setURLSel,
					    [NSURL fileURLWithPath:@"/dev/null"]);
				}
				if ([copyDesc respondsToSelector:setOptSel]) {
					((void (*)(id, SEL, id, id))objc_msgSend)(
					    copyDesc, setOptSel, nil, @"NSXPCStoreServiceName");
					((void (*)(id, SEL, id, id))objc_msgSend)(
					    copyDesc, setOptSel, nil, @"NSXPCStoreDaemonize");
					((void (*)(id, SEL, id, id))objc_msgSend)(
					    copyDesc, setOptSel, nil,
					    @"NSPersistentStoreRemoteChangeNotificationOptionKey");
				}
				if ([copyDesc respondsToSelector:setCKSel]) {
					((void (*)(id, SEL, id))objc_msgSend)(copyDesc, setCKSel, nil);
				}
				static int redirect_logged = 0;
				if (__atomic_fetch_add(&redirect_logged, 1, __ATOMIC_RELAXED) < 4) {
					rw_log("redwood_store[passd]: redirected CoreData NSXPCStore(%s) -> SQLite(/dev/null)\n",
					    svcStr.UTF8String);
				}
				void (*psc_desc_orig)(id, SEL, id, id) =
				    __atomic_load_n(&orig_passd_psc_add_desc, __ATOMIC_ACQUIRE);
				if (psc_desc_orig != NULL) {
					psc_desc_orig(self, _cmd, copyDesc, completionHandler);
				}
				return;
			}
		}
	}
	void (*psc_desc_orig)(id, SEL, id, id) =
	    __atomic_load_n(&orig_passd_psc_add_desc, __ATOMIC_ACQUIRE);
	if (psc_desc_orig != NULL) {
		psc_desc_orig(self, _cmd, desc, completionHandler);
	}
}

static id (*orig_passd_psc_add_type)(id, SEL, id, id, id, id, NSError *__autoreleasing *);
static id
hook_passd_psc_add_type(id self, SEL _cmd, id storeType, id configuration, id storeURL,
    id options, NSError *__autoreleasing *error)
{
	if (g_is_passd) {
		NSString *typeStr = [storeType isKindOfClass:[NSString class]] ? (NSString *)storeType : nil;
		NSString *svcStr = nil;
		if ([options isKindOfClass:[NSDictionary class]]) {
			id v = [(NSDictionary *)options objectForKey:@"NSXPCStoreServiceName"];
			if ([v isKindOfClass:[NSString class]]) {
				svcStr = (NSString *)v;
			}
		}
		if (rw_passd_should_redirect_xpc_store(g_is_passd,
		        typeStr != nil ? typeStr.UTF8String : NULL,
		        svcStr != nil ? svcStr.UTF8String : NULL)) {
			NSMutableDictionary *cleanOpts = [options isKindOfClass:[NSDictionary class]]
			    ? [(NSDictionary *)options mutableCopy]
			    : [NSMutableDictionary dictionary];
			[cleanOpts removeObjectForKey:@"NSXPCStoreServiceName"];
			[cleanOpts removeObjectForKey:@"NSXPCStoreDaemonize"];
			[cleanOpts removeObjectForKey:@"NSPersistentStoreRemoteChangeNotificationOptionKey"];
			static int type_redirect_logged = 0;
			if (__atomic_fetch_add(&type_redirect_logged, 1, __ATOMIC_RELAXED) < 4) {
				rw_log("redwood_store[passd]: redirected CoreData sync NSXPCStore(%s) -> SQLite(/dev/null)\n",
				    svcStr.UTF8String);
			}
			id (*psc_type_orig)(id, SEL, id, id, id, id, NSError *__autoreleasing *) =
			    __atomic_load_n(&orig_passd_psc_add_type, __ATOMIC_ACQUIRE);
			if (psc_type_orig != NULL) {
				return psc_type_orig(self, _cmd, @"SQLite", configuration,
				    [NSURL fileURLWithPath:@"/dev/null"], cleanOpts, error);
			}
			return nil;
		}
	}
	id (*psc_type_orig)(id, SEL, id, id, id, id, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_passd_psc_add_type, __ATOMIC_ACQUIRE);
	if (psc_type_orig != NULL) {
		return psc_type_orig(self, _cmd, storeType, configuration, storeURL, options, error);
	}
	return nil;
}

static void
install_passd_hooks(void)
{
	if (!g_is_passd) {
		return;
	}
	static bool done_cd = false;
	static bool done_fk = false;
	static bool done_mt = false;
	static bool done_pt = false;
	static bool done_fd = false;
	static bool done_fs = false;
	static bool done_cs = false;

	/* 0. Universal CoreData safety net: redirect any NSXPCStore(com.apple.financed.*) to in-memory
	 *    SQLite(/dev/null) so CoreDataProvider.swift:29 (shared) & :34 (background) NEVER try!-trap. */
	if (!done_cd && objc_getClass("NSPersistentStoreCoordinator") != Nil) {
		done_cd = true;
		int cnt = 0;
		cnt += rw_hook_method("NSPersistentStoreCoordinator",
		    "addPersistentStoreWithDescription:completionHandler:",
		    false, (IMP)hook_passd_psc_add_desc, (IMP *)&orig_passd_psc_add_desc) ? 1 : 0;
		cnt += rw_hook_method("NSPersistentStoreCoordinator",
		    "addPersistentStoreWithType:configuration:URL:options:error:",
		    false, (IMP)hook_passd_psc_add_type, (IMP *)&orig_passd_psc_add_type) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: CoreData financed NSXPCStore guard armed (%d)\n", cnt);
		}
	}
	/* 1. Primary boot SIGTRAP(5) fix: PDServer -> +[FKPaymentTransactionProcessor makeTransactionProcessor]
	 *    -> FinanceKit/CoreDataProvider.swift:34 try! against disabled com.apple.financed. */
	if (!done_fk && objc_getClass("FKPaymentTransactionProcessor") != Nil) {
		done_fk = true;
		int cnt = 0;
		cnt += rw_hook_method("FKPaymentTransactionProcessor", "makeTransactionProcessor",
		    true, (IMP)hook_passd_fk_make_tx_proc, NULL) ? 1 : 0;
		cnt += rw_hook_method("FKPaymentTransactionProcessor", "init",
		    false, (IMP)hook_passd_fk_tx_proc_init, NULL) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: FKPaymentTransactionProcessor guard armed (%d)\n", cnt);
		}
	}
	/* 2. Secondary CoreDataProvider.background traps: all 5 direct callers in passd live in
	 *    PDMerchantTokenMetadataCache (setup/refresh/delete/update/upcoming-payment notifications). */
	if (!done_mt && objc_getClass("PDMerchantTokenMetadataCache") != Nil) {
		done_mt = true;
		int cnt = 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache", "startRefreshingMetadata",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache", "enqueueResetRequestIfNecessary",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache",
		    "performScheduledActivityWithIdentifier:activityCriteria:",
		    false, (IMP)hook_passd_void_noop2, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache",
		    "updateMetadataInFinanceWithMerchantTokens:error:",
		    false, (IMP)hook_passd_bool_yes_arg_err, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache",
		    "deleteMetadataInFinanceForMerchantTokenWithIdentifier:error:",
		    false, (IMP)hook_passd_bool_yes_arg_err, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache",
		    "deleteAllMetadataInFinanceWithError:",
		    false, (IMP)hook_passd_bool_yes_err, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache",
		    "deleteUsageMetadataInFinanceWithError:",
		    false, (IMP)hook_passd_bool_yes_err, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDMerchantTokenMetadataCache",
		    "scheduleUpcomingPaymentNotificationsAtDate:error:",
		    false, (IMP)hook_passd_bool_yes_arg_err, NULL) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: PDMerchantTokenMetadataCache guard armed (%d)\n", cnt);
		}
	}
	/* 2b. Suppress PDPredictedTransactionNotificationCoordinator background FinanceStore queries. */
	if (!done_pt && objc_getClass("PDPredictedTransactionNotificationCoordinator") != Nil) {
		done_pt = true;
		int cnt = 0;
		cnt += rw_hook_method("PDPredictedTransactionNotificationCoordinator", "scheduleActivity",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDPredictedTransactionNotificationCoordinator",
		    "performScheduledActivityWithIdentifier:activityCriteria:",
		    false, (IMP)hook_passd_void_noop2, NULL) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: PDPredictedTransactionNotificationCoordinator guard armed (%d)\n", cnt);
		}
	}
	/* 2c. Suppress FinanceDaemon WalletMessagingProvider & AccountNotificationHandler entry points. */
	if (!done_fd &&
	    (objc_getClass("FDWalletMessagingProvider") != Nil ||
	     objc_getClass("FDAccountNotificationHandler") != Nil)) {
		done_fd = true;
		int cnt = 0;
		cnt += rw_hook_method("FDWalletMessagingProvider", "processMessagesWithCompletionHandler:",
		    false, (IMP)hook_passd_fd_process_msgs, NULL) ? 1 : 0;
		cnt += rw_hook_method("FDWalletMessagingProvider", "connectApplicationMessageSink:",
		    false, (IMP)hook_passd_void_noop1, NULL) ? 1 : 0;
		cnt += rw_hook_method("FDWalletMessagingProvider",
		    "applicationMessageSink:createContentForMessageWithRegistration:",
		    false, (IMP)hook_passd_nil2, NULL) ? 1 : 0;
		cnt += rw_hook_method("FDWalletMessagingProvider",
		    "applicationMessageSink:removedMessageWithRegistration:",
		    false, (IMP)hook_passd_void_noop2, NULL) ? 1 : 0;
		cnt += rw_hook_method("FDWalletMessagingProvider",
		    "applicationMessageSink:tappedMessageWithRegistration:",
		    false, (IMP)hook_passd_void_noop2, NULL) ? 1 : 0;
		cnt += rw_hook_method("FDAccountNotificationHandler", "primaryAppleAccountWasAdded",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		cnt += rw_hook_method("FDAccountNotificationHandler", "primaryAppleAccountWasDeleted",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: FinanceDaemon guard armed (%d)\n", cnt);
		}
	}
	/* 3. Suppress PDFinanceSyncManager 8x XPC retry & retryTimer spin against disabled financed. */
	if (!done_fs && objc_getClass("PDFinanceSyncManager") != Nil) {
		done_fs = true;
		int cnt = 0;
		cnt += rw_hook_method("PDFinanceSyncManager", "setNeedsSync",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDFinanceSyncManager", "syncIfNeeded",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDFinanceSyncManager", "sync",
		    false, (IMP)hook_passd_void_noop, NULL) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: PDFinanceSyncManager guard armed (%d)\n", cnt);
		}
	}
	/* 4. Suppress CKError 4097 CloudKit init storms across all 4 PDCloudStoreContainer classes
	 *    (including PDPassSyncCloudStoreContainer / SyncSecure override at 0x1000a6ee4). */
	if (!done_cs && objc_getClass("PDCloudStoreContainer") != Nil) {
		done_cs = true;
		int cnt = 0;
		cnt += rw_hook_method("PDCloudStoreContainer", "_queue_canInitializeContainer",
		    false, (IMP)hook_passd_bool_no, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDPassCloudStoreContainer", "_queue_canInitializeContainer",
		    false, (IMP)hook_passd_bool_no, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDPassSyncCloudStoreContainer", "_queue_canInitializeContainer",
		    false, (IMP)hook_passd_bool_no, NULL) ? 1 : 0;
		cnt += rw_hook_method("PDApplePayCloudStoreContainer", "_queue_canInitializeContainer",
		    false, (IMP)hook_passd_bool_no, NULL) ? 1 : 0;
		rw_record_boot_hooks(RW_GRP_PASSD, cnt);
		if (g_store_verbose) {
			rw_log("redwood_store[passd]: PDCloudStoreContainer guard armed (%d)\n", cnt);
		}
	}
	if (done_cd && done_fk && done_mt && done_pt && done_fd && done_fs && done_cs) {
		__atomic_store_n(&g_passd_all_done, 1, __ATOMIC_RELEASE);
	}
}

/* ============================================================================
 * dyld image callback & constructor
 * ============================================================================ */

static pthread_mutex_t g_store_hook_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t g_late_image_epoch = 0;
static volatile int g_late_retry_armed = 0;
static _Thread_local int t_in_bundle_rehook = 0;

/*
 * MobileSMS (Messages) LinkServices guard (auth031):
 * On 24A446 without a full LinkDaemon/AppIntents index for Messages,
 * ChatKit -> AppIntents -> -[LNActionDefaultValueProvider loadStaticDefaultValueForBundleIdentifier:error:]
 * -> +[LNConnectionPolicy policyWithActionMetadata:signals:schemaVersion:] -> LNConnectionPolicy.resolve
 * hits Swift precondition(!effectiveBundleIdentifiers.isEmpty) (brk #0x1 / SIGTRAP at LinkServices+0xde8ec).
 * Guard BOTH -[LNActionMetadata effectiveBundleIdentifiers] (synthesize com.apple.MobileSMS preserving exact
 * collection class) AND -[LNActionDefaultValueProvider loadStaticDefaultValueForBundleIdentifier:error:]
 * (safe NSError fallback if metadata still reports empty).
 */
static id (*orig_ln_action_metadata_effective_bundle_ids)(id, SEL) = NULL;
static id (*orig_ln_default_value_load_static)(id, SEL, id, NSError *__autoreleasing *) = NULL;
static volatile uint32_t g_mobilesms_ebid_fix_cnt = 0u;
static volatile uint32_t g_mobilesms_dvp_guard_cnt = 0u;

static id
rw_mobilesms_make_fallback_ebid(NSString *preferred_bid)
{
	Class ebidCls = objc_getClass("LNEffectiveBundleIdentifier");
	if (ebidCls == Nil) return nil;
	NSString *bid = (preferred_bid != nil && preferred_bid.length > 0u) ? preferred_bid : nil;
	if (bid == nil) {
		bid = [[NSBundle mainBundle] bundleIdentifier];
	}
	if (bid == nil || bid.length == 0u) {
		bid = @"com.apple.MobileSMS";
	}
	SEL initSel = sel_registerName("initWithType:bundleIdentifier:url:");
	if ([ebidCls instancesRespondToSelector:initSel]) {
		id obj = [ebidCls alloc];
		if (obj != nil) {
			return ((id (*)(id, SEL, NSInteger, id, id))objc_msgSend)(obj, initSel, (NSInteger)0, bid, nil);
		}
	}
	return nil;
}

static id
hook_ln_action_metadata_effective_bundle_ids(id self, SEL _cmd)
{
	id (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ln_action_metadata_effective_bundle_ids, __ATOMIC_ACQUIRE);
	id res = orig_fn ? orig_fn(self, _cmd) : nil;
	if (res != nil && [res respondsToSelector:@selector(count)] &&
	    ((NSUInteger (*)(id, SEL))objc_msgSend)(res, @selector(count)) > 0u) {
		return res;
	}
	id fb = rw_mobilesms_make_fallback_ebid(nil);
	objc_property_t prop = class_getProperty(object_getClass(self), "effectiveBundleIdentifiers");
	const char *attrs = prop != NULL ? property_getAttributes(prop) : NULL;
	id fixed = rw_mobilesms_ebid_guard_container(res, fb, attrs);
	uint32_t n = __atomic_fetch_add(&g_mobilesms_ebid_fix_cnt, 1u, __ATOMIC_RELAXED);
	if (n < 16u) {
		os_log(OS_LOG_DEFAULT, "nezha_store27[MobileSMS]: LNActionMetadata effectiveBundleIdentifiers empty -> synthesized %{public}s (#%{public}u)", fixed != nil ? class_getName(object_getClass(fixed)) : "nil", n + 1u);
		rw_log("nezha_store27[MobileSMS]: LNActionMetadata effectiveBundleIdentifiers empty -> synthesized %s (orig=%s fb=%d) (#%u)\n",
		    fixed != nil ? class_getName(object_getClass(fixed)) : "nil",
		    res != nil ? class_getName(object_getClass(res)) : "nil",
		    fb != nil ? 1 : 0, n + 1u);
	}
	return fixed;
}

static id
hook_ln_default_value_load_static(id self, SEL _cmd, id bundleId, NSError *__autoreleasing *error)
{
	id (*orig_fn)(id, SEL, id, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_ln_default_value_load_static, __ATOMIC_ACQUIRE);
	SEL metaSel = sel_registerName("actionMetadata");
	if (self != nil && [self respondsToSelector:metaSel]) {
		id meta = ((id (*)(id, SEL))objc_msgSend)(self, metaSel);
		SEL ebidsSel = sel_registerName("effectiveBundleIdentifiers");
		if (meta != nil && [meta respondsToSelector:ebidsSel]) {
			id ebids = ((id (*)(id, SEL))objc_msgSend)(meta, ebidsSel);
			NSUInteger cnt = (ebids != nil && [ebids respondsToSelector:@selector(count)])
			    ? ((NSUInteger (*)(id, SEL))objc_msgSend)(ebids, @selector(count)) : 0u;
			if (cnt == 0u) {
				uint32_t n = __atomic_fetch_add(&g_mobilesms_dvp_guard_cnt, 1u, __ATOMIC_RELAXED);
				if (n < 16u) {
					const char *bid_c = [bundleId isKindOfClass:[NSString class]] ? ((NSString *)bundleId).UTF8String : "nil";
					rw_log("nezha_store27[MobileSMS]: LNActionDefaultValueProvider empty effectiveBundleIdentifiers -> NSError fallback (bid=%s) (#%u)\n",
					    bid_c ? bid_c : "nil", n + 1u);
				}
				if (error != NULL) {
					*error = [NSError errorWithDomain:@"LNConnectionPolicyErrorDomain"
					    code:1
					    userInfo:@{NSLocalizedDescriptionKey: @"Empty effectiveBundleIdentifiers guarded"}];
				}
				return nil;
			}
		}
	}
	return orig_fn ? orig_fn(self, _cmd, bundleId, error) : nil;
}

/*
 * MobileSMS (Messages) IDSDaemonController deadlock guard (auth032):
 * On 24A446 without Apple hardware IDS activation, identityservicesd never replies to
 * IDSDaemonController's xpc_connection_send_message_with_reply_sync on
 * com.apple.IDSDaemonControllerConnectingQueue. When ChatKit calls
 * -[CKFocusStatusAuthorizationManager presentFocusStatusAuthorizationAlertIfNecessaryFromViewController:]
 * -> IMCore -> IMSharedUtilities -> -[IDSDaemonController blockUntilConnected] on the main thread,
 * dispatch_sync(connectingQueue, ^{}) deadlocks for 10-20s until FrontBoard kills MobileSMS (0x8BADF00D).
 * Skip synchronous blocking when ![self isConnected] so Messages proceeds in local SMS/imagent mode.
 */
static void (*orig_ids_daemon_block_until_connected)(id, SEL) = NULL;
static void (*orig_ids_daemon_block_send_queue)(id, SEL) = NULL;
static volatile uint32_t g_mobilesms_ids_skip_cnt = 0u;

static bool
rw_ids_controller_is_connected(id self)
{
	if (self == nil) return false;
	SEL sel = sel_registerName("isConnected");
	if (![self respondsToSelector:sel]) return false;
	return ((BOOL (*)(id, SEL))objc_msgSend)(self, sel) ? true : false;
}

static void
hook_ids_daemon_block_until_connected(id self, SEL _cmd)
{
	bool connected = rw_ids_controller_is_connected(self);
	if (rw_mobilesms_should_skip_ids_block(g_is_mobilesms || g_is_incallservice, connected)) {
		uint32_t n = __atomic_fetch_add(&g_mobilesms_ids_skip_cnt, 1u, __ATOMIC_RELAXED);
		if (n < 16u) {
			os_log(OS_LOG_DEFAULT, "nezha_store27[MobileSMS]: skipped IDSDaemonController blockUntilConnected (not connected) (#%{public}u)", n + 1u);
			rw_log("nezha_store27[MobileSMS]: skipped IDSDaemonController blockUntilConnected (not connected) (#%u)\n", n + 1u);
		}
		return;
	}
	void (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ids_daemon_block_until_connected, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd);
	}
}

static void
hook_ids_daemon_block_send_queue(id self, SEL _cmd)
{
	bool connected = rw_ids_controller_is_connected(self);
	if (rw_mobilesms_should_skip_ids_block(g_is_mobilesms || g_is_incallservice, connected)) {
		uint32_t n = __atomic_fetch_add(&g_mobilesms_ids_skip_cnt, 1u, __ATOMIC_RELAXED);
		if (n < 16u) {
			os_log(OS_LOG_DEFAULT, "nezha_store27[MobileSMS]: skipped IDSDaemonController _blockUntilSendQueueIsEmpty (not connected) (#%{public}u)", n + 1u);
			rw_log("nezha_store27[MobileSMS]: skipped IDSDaemonController _blockUntilSendQueueIsEmpty (not connected) (#%u)\n", n + 1u);
		}
		return;
	}
	void (*orig_fn)(id, SEL) = __atomic_load_n(&orig_ids_daemon_block_send_queue, __ATOMIC_ACQUIRE);
	if (orig_fn != NULL) {
		orig_fn(self, _cmd);
	}
}

static void
install_mobilesms_linkservices_hooks(void)
{
	static int done_meta = 0;
	static int done_prov = 0;
	static int done_ids_blk = 0;
	static int done_ids_sq = 0;
	if (!done_meta && objc_getClass("LNActionMetadata") != Nil) {
		if (rw_hook_method("LNActionMetadata", "effectiveBundleIdentifiers", false,
		    (IMP)hook_ln_action_metadata_effective_bundle_ids,
		    (IMP *)&orig_ln_action_metadata_effective_bundle_ids)) {
			done_meta = 1;
		}
	}
	if (!done_prov && objc_getClass("LNActionDefaultValueProvider") != Nil) {
		if (rw_hook_method("LNActionDefaultValueProvider", "loadStaticDefaultValueForBundleIdentifier:error:", false,
		    (IMP)hook_ln_default_value_load_static,
		    (IMP *)&orig_ln_default_value_load_static)) {
			done_prov = 1;
		}
	}
	if (!done_ids_blk && objc_getClass("IDSDaemonController") != Nil) {
		if (rw_hook_method("IDSDaemonController", "blockUntilConnected", false,
		    (IMP)hook_ids_daemon_block_until_connected,
		    (IMP *)&orig_ids_daemon_block_until_connected)) {
			done_ids_blk = 1;
		}
	}
	if (!done_ids_sq && objc_getClass("IDSDaemonController") != Nil) {
		if (rw_hook_method("IDSDaemonController", "_blockUntilSendQueueIsEmpty", false,
		    (IMP)hook_ids_daemon_block_send_queue,
		    (IMP *)&orig_ids_daemon_block_send_queue)) {
			done_ids_sq = 1;
		}
	}
	if (done_meta && done_prov && done_ids_blk && done_ids_sq &&
	    __atomic_exchange_n(&g_mobilesms_all_done, 1, __ATOMIC_ACQ_REL) == 0) {
		os_log(OS_LOG_DEFAULT, "nezha_store27[MobileSMS]: hooks armed (meta=%{public}d prov=%{public}d ids_blk=%{public}d ids_sq=%{public}d)",
		    done_meta, done_prov, done_ids_blk, done_ids_sq);
		rw_log("nezha_store27[MobileSMS]: hooks armed (meta=%d prov=%d ids_blk=%d ids_sq=%d)\n",
		    done_meta, done_prov, done_ids_blk, done_ids_sq);
	}
}

static void
install_incallservice_ids_hooks(void)
{
	static int done_ids_blk = 0;
	static int done_ids_sq = 0;
	if (!done_ids_blk && objc_getClass("IDSDaemonController") != Nil) {
		if (rw_hook_method("IDSDaemonController", "blockUntilConnected", false,
		    (IMP)hook_ids_daemon_block_until_connected,
		    (IMP *)&orig_ids_daemon_block_until_connected)) {
			done_ids_blk = 1;
		}
	}
	if (!done_ids_sq && objc_getClass("IDSDaemonController") != Nil) {
		if (rw_hook_method("IDSDaemonController", "_blockUntilSendQueueIsEmpty", false,
		    (IMP)hook_ids_daemon_block_send_queue,
		    (IMP *)&orig_ids_daemon_block_send_queue)) {
			done_ids_sq = 1;
		}
	}
	if (done_ids_blk && done_ids_sq &&
	    __atomic_exchange_n(&g_incallservice_all_done, 1, __ATOMIC_ACQ_REL) == 0) {
		os_log(OS_LOG_DEFAULT, "nezha_store27[InCallService]: IDS hooks armed (ids_blk=%{public}d ids_sq=%{public}d)",
		    done_ids_blk, done_ids_sq);
	}
}

static void
rw_install_all_objc_hooks(void)
{
	pthread_mutex_lock(&g_store_hook_lock);
	if (g_is_incallservice) {
		install_incallservice_ids_hooks();
		pthread_mutex_unlock(&g_store_hook_lock);
		return;
	}
	if (g_is_mobilesms) {
		install_mobilesms_linkservices_hooks();
		pthread_mutex_unlock(&g_store_hook_lock);
		return;
	}
	if (g_is_passd) {
		install_passd_hooks();
		install_fp_guard_hooks();
		pthread_mutex_unlock(&g_store_hook_lock);
		return;
	}
	if (g_is_fp_guard_only) {
		install_fp_guard_hooks();
		pthread_mutex_unlock(&g_store_hook_lock);
		return;
	}
	if (g_is_weather_mescal) {
		install_mescal_hooks();
		pthread_mutex_unlock(&g_store_hook_lock);
		return;
	}
	if (g_is_preferences || g_is_icloud_daemon) {
		install_anisette_hooks();
		pthread_mutex_unlock(&g_store_hook_lock);
		return;
	}
	try_hook_pat();
	install_mescal_hooks();
	install_store_hooks();
	install_anisette_hooks();
	install_appstored_download_hooks();
	pthread_mutex_unlock(&g_store_hook_lock);
}

static BOOL (*orig_bundle_load)(id, SEL);
static BOOL
hook_bundle_load(id self, SEL _cmd)
{
	BOOL (*orig_fn)(id, SEL) = __atomic_load_n(&orig_bundle_load, __ATOMIC_ACQUIRE);
	if (orig_fn == NULL) {
		return NO;
	}
	uint32_t before = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	BOOL ok = orig_fn(self, _cmd);
	uint32_t after = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	BOOL need_late = (g_is_preferences && __atomic_load_n(&g_pref_about_done, __ATOMIC_ACQUIRE) == 0 &&
	    objc_getClass("PSGAboutDataSource") != Nil) ||
	    (g_is_preferences && __atomic_load_n(&g_pref_cdp_done, __ATOMIC_ACQUIRE) == 0 &&
	    (objc_getClass("CDPUIController") != Nil || objc_getClass("CDPLAUIService") != Nil)) ||
	    (g_is_accountsd && __atomic_load_n(&g_acd_mb_done, __ATOMIC_ACQUIRE) == 0 &&
	    (objc_getClass("MBPrebuddyAccountNotificationPlugin") != Nil || objc_getClass("MBConnection") != Nil));
	if ((rw_bundle_load_needs_rehook(ok, before, after) || need_late) && t_in_bundle_rehook == 0) {
		t_in_bundle_rehook++;
		rw_install_all_objc_hooks();
		t_in_bundle_rehook--;
	}
	return ok;
}

static BOOL (*orig_bundle_load_err)(id, SEL, NSError *__autoreleasing *);
static BOOL
hook_bundle_load_err(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	BOOL (*orig_fn)(id, SEL, NSError *__autoreleasing *) =
	    __atomic_load_n(&orig_bundle_load_err, __ATOMIC_ACQUIRE);
	if (orig_fn == NULL) {
		return NO;
	}
	uint32_t before = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	BOOL ok = orig_fn(self, _cmd, error);
	uint32_t after = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	BOOL need_late = (g_is_preferences && __atomic_load_n(&g_pref_about_done, __ATOMIC_ACQUIRE) == 0 &&
	    objc_getClass("PSGAboutDataSource") != Nil) ||
	    (g_is_preferences && __atomic_load_n(&g_pref_cdp_done, __ATOMIC_ACQUIRE) == 0 &&
	    (objc_getClass("CDPUIController") != Nil || objc_getClass("CDPLAUIService") != Nil)) ||
	    (g_is_accountsd && __atomic_load_n(&g_acd_mb_done, __ATOMIC_ACQUIRE) == 0 &&
	    (objc_getClass("MBPrebuddyAccountNotificationPlugin") != Nil || objc_getClass("MBConnection") != Nil));
	if ((rw_bundle_load_needs_rehook(ok, before, after) || need_late) && t_in_bundle_rehook == 0) {
		t_in_bundle_rehook++;
		rw_install_all_objc_hooks();
		t_in_bundle_rehook--;
	}
	return ok;
}

static Class (*orig_bundle_principal_class)(id, SEL);
static Class
hook_bundle_principal_class(id self, SEL _cmd)
{
	Class (*orig_fn)(id, SEL) = __atomic_load_n(&orig_bundle_principal_class, __ATOMIC_ACQUIRE);
	if (orig_fn == NULL) {
		return Nil;
	}
	uint32_t before = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	Class cls = orig_fn(self, _cmd);
	uint32_t after = __atomic_load_n(&g_late_image_epoch, __ATOMIC_ACQUIRE);
	BOOL need_late = (g_is_preferences && __atomic_load_n(&g_pref_about_done, __ATOMIC_ACQUIRE) == 0 &&
	    objc_getClass("PSGAboutDataSource") != Nil) ||
	    (g_is_preferences && __atomic_load_n(&g_pref_cdp_done, __ATOMIC_ACQUIRE) == 0 &&
	    (objc_getClass("CDPUIController") != Nil || objc_getClass("CDPLAUIService") != Nil)) ||
	    (g_is_accountsd && __atomic_load_n(&g_acd_mb_done, __ATOMIC_ACQUIRE) == 0 &&
	    (objc_getClass("MBPrebuddyAccountNotificationPlugin") != Nil || objc_getClass("MBConnection") != Nil));
	if ((rw_bundle_load_needs_rehook(cls != Nil, before, after) || need_late) && t_in_bundle_rehook == 0) {
		t_in_bundle_rehook++;
		rw_install_all_objc_hooks();
		t_in_bundle_rehook--;
	}
	return cls;
}

static void
install_bundle_rehook(void)
{
	static bool done_bundle = false;
	if (done_bundle || objc_getClass("NSBundle") == Nil) {
		return;
	}
	int cnt = 0;
	cnt += rw_hook_method("NSBundle", "load", false,
	    (IMP)hook_bundle_load, (IMP *)&orig_bundle_load) ? 1 : 0;
	cnt += rw_hook_method("NSBundle", "loadAndReturnError:", false,
	    (IMP)hook_bundle_load_err, (IMP *)&orig_bundle_load_err) ? 1 : 0;
	cnt += rw_hook_method("NSBundle", "principalClass", false,
	    (IMP)hook_bundle_principal_class, (IMP *)&orig_bundle_principal_class) ? 1 : 0;
	if (cnt > 0) {
		done_bundle = true;
	}
}

_Static_assert(RW_STORE_MH_MAGIC_64 == MH_MAGIC_64 &&
    RW_STORE_MIN_DYLIB_NAME_OFF == sizeof(struct dylib_command),
    "Mach-O 64/dylib_command constants mismatch");

static bool
rw_store_hooks_complete_for_proc(void)
{
	if (g_is_mobilesms) {
		return __atomic_load_n(&g_mobilesms_all_done, __ATOMIC_ACQUIRE) != 0;
	}
	if (g_is_incallservice) {
		return __atomic_load_n(&g_incallservice_all_done, __ATOMIC_ACQUIRE) != 0;
	}
	if (g_is_weather_mescal) {
		return __atomic_load_n(&g_weather_mescal_all_done, __ATOMIC_ACQUIRE) != 0;
	}
	return !rw_store_should_register_late_hooks_w22(
	    g_is_passd, g_is_preferences, g_is_akd, g_is_fp_guard_only,
	    __atomic_load_n(&g_passd_all_done, __ATOMIC_ACQUIRE) != 0,
	    __atomic_load_n(&g_pref_all_done, __ATOMIC_ACQUIRE) != 0,
	    __atomic_load_n(&g_akd_all_done, __ATOMIC_ACQUIRE) != 0,
	    __atomic_load_n(&g_fp_guard_only_all_done, __ATOMIC_ACQUIRE) != 0);
}

static volatile int g_in_add_image_register = 0;

static void
rw_image_added(const struct mach_header *hdr, intptr_t slide)
{
	if (__atomic_load_n(&g_in_add_image_register, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	if (hdr == NULL || hdr->magic != MH_MAGIC_64) {
		return;
	}
	const struct mach_header_64 *hdr64 = (const struct mach_header_64 *)hdr;
	if (!rw_store_macho_header_valid(hdr64->magic, hdr64->ncmds, hdr64->sizeofcmds)) {
		return;
	}
	const uint8_t *cmds_base = (const uint8_t *)(hdr64 + 1);
	uint32_t cmds_size = hdr64->sizeofcmds;
	uint32_t off = 0u;
	const char *name = NULL;
	for (uint32_t i = 0; i < hdr64->ncmds && off <= cmds_size; i++) {
		if (cmds_size - off < sizeof(struct load_command)) {
			break;
		}
		const struct load_command *cmd = (const struct load_command *)(cmds_base + off);
		if (cmd->cmdsize < sizeof(struct load_command) || cmd->cmdsize > cmds_size - off) {
			break;
		}
		if (cmd->cmd == LC_ID_DYLIB && cmd->cmdsize >= sizeof(struct dylib_command)) {
			uint32_t noff = ((const struct dylib_command *)cmd)->dylib.name.offset;
			if (rw_store_dylib_name_offset_valid(noff, cmd->cmdsize)) {
				const char *cand = (const char *)cmd + noff;
				size_t avail = (size_t)(cmd->cmdsize - noff);
				if (memchr(cand, '\0', avail) != NULL) {
					name = cand;
				}
			}
			break;
		}
		off += cmd->cmdsize;
	}
	const char *base = NULL;
	if (name != NULL) {
		base = strrchr(name, '/');
		base = base != NULL ? base + 1 : name;
	}
	if ((g_is_preferences || g_is_mobilesms) && base != NULL && strcmp(base, "libswift_Concurrency.dylib") == 0) {
		rw_record_swift_conc_range_from_hdr(hdr64, slide);
	}
	bool complete = rw_store_hooks_complete_for_proc();
	uint32_t act = rw_store_add_image_decide_v20(
	    false, g_is_passd, g_is_preferences, g_wants_vfx,
	    __atomic_load_n(&g_metal_vfx_hooked, __ATOMIC_ACQUIRE) != 0,
	    complete, hdr64->filetype, base != NULL, base);
	if (!complete && (act & RW_STORE_IMG_ACT_REHOOK) == 0u && base != NULL &&
	    rw_store_image_wants_rehook_w22(g_is_passd, g_is_preferences, g_is_fp_guard_only, base)) {
		act |= RW_STORE_IMG_ACT_REHOOK;
	}
	if (!complete && g_is_preferences && base != NULL &&
	    (strcmp(base, "CoreCDPUI") == 0 || strcmp(base, "CoreCDP") == 0 ||
	     strcmp(base, "AppleAccountUI") == 0 || strcmp(base, "AppleAccount") == 0 ||
	     strcmp(base, "IDS") == 0 || strcmp(base, "CommunicationsSetupUI") == 0)) {
		act |= RW_STORE_IMG_ACT_REHOOK;
	}
	if (!complete && g_is_accountsd && base != NULL &&
	    (strcmp(base, "AppleAccount") == 0 || strcmp(base, "AccountsDaemon") == 0)) {
		act |= RW_STORE_IMG_ACT_REHOOK;
	}
	if (!complete && g_is_incallservice && base != NULL && strcmp(base, "IDS") == 0) {
		act |= RW_STORE_IMG_ACT_REHOOK;
	}
	if (!complete && rw_weather_mescal_image_wants_rehook(g_is_weather_mescal, base)) {
		act |= RW_STORE_IMG_ACT_REHOOK;
	}
	if (!complete && g_is_mobilesms && base != NULL &&
	    (strcmp(base, "LinkMetadata") == 0 || strcmp(base, "LinkServices") == 0 ||
	     strcmp(base, "AppIntents") == 0 || strcmp(base, "ChatKit") == 0 ||
	     strcmp(base, "IDS") == 0 || strcmp(base, "IMCore") == 0)) {
		act |= RW_STORE_IMG_ACT_REHOOK;
	}
	if (!complete && (g_is_preferences || g_is_accountsd) && hdr64->filetype == RW_STORE_MH_BUNDLE) {
		/* PreferenceBundles (AboutSettings) and Account Notification bundles (MBPrebuddy) are MH_BUNDLE without LC_ID_DYLIB */
		act |= RW_STORE_IMG_ACT_REHOOK;
	}
	if ((act & RW_STORE_IMG_ACT_PROBE_VFX) != 0u) {
		/* RedwoodMetal.bundle is MH_BUNDLE (no LC_ID_DYLIB); only UI/VFX processes probe it */
		try_hook_metal_vfx();
	}
	if ((act & RW_STORE_IMG_ACT_REHOOK) != 0u) {
		__atomic_fetch_add(&g_late_image_epoch, 1u, __ATOMIC_ACQ_REL);
		rw_install_all_objc_hooks();
		/* Coalesced delayed fallback for raw dlopen() callers that bypass NSBundle:
		 * dyld4 invokes add_image before libobjc map_images registers newly mapped classes.
		 * Skip scheduling any GCD timer if this daemon's hooks are already 100% complete. */
		if (!rw_store_hooks_complete_for_proc() &&
		    __atomic_exchange_n(&g_late_retry_armed, 1, __ATOMIC_ACQ_REL) == 0) {
			dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30LL * NSEC_PER_MSEC), q, ^{
				if (!rw_store_hooks_complete_for_proc()) {
					rw_install_all_objc_hooks();
				}
			});
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150LL * NSEC_PER_MSEC), q, ^{
				__atomic_store_n(&g_late_retry_armed, 0, __ATOMIC_RELEASE);
				if (!rw_store_hooks_complete_for_proc()) {
					rw_install_all_objc_hooks();
				}
			});
		}
	}
}

static void
rw_register_add_image_cb(void)
{
	/*
	 * _dyld_register_func_for_add_image replays every already-loaded image synchronously
	 * before returning. Suppress that 400-600x replay storm since redwood_store26_init()
	 * just completed the full initial hook pass (eliminating redundant mutex/ObjC lookups
	 * and spurious +30ms/+150ms boot GCD worker wakeups across all 16 daemons).
	 */
	__atomic_store_n(&g_in_add_image_register, 1, __ATOMIC_RELEASE);
	_dyld_register_func_for_add_image(rw_image_added);
	__atomic_store_n(&g_in_add_image_register, 0, __ATOMIC_RELEASE);
	if (!rw_store_hooks_complete_for_proc()) {
		rw_install_all_objc_hooks();
	}
}

static void
rw_load_storefront(void)
{
	char buf[64] = "";
	int fd = rw_open_retry("/private/var/nezha_store/storefront.txt", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
			ssize_t n;
			do {
				n = read(fd, buf, sizeof(buf) - 1u);
			} while (n < 0 && errno == EINTR);
			if (n > 0) {
				buf[n] = '\0';
				buf[strcspn(buf, "\r\n \t")] = '\0';
			}
		}
		close(fd);
	}
	NSString *parsed = buf[0] != '\0' ? [NSString stringWithUTF8String:buf] : nil;
	g_storefront = (parsed != nil && parsed.length > 0) ? parsed : @DEFAULT_STOREFRONT;
}


/* ============================================================================
 * PART 3C: nezha iOS 27 Stage 1 installd SINF bypass (strictly scoped to installd)
 * Directly short-circuits -[MIExecutableBundle validateSinfWithError:] without
 * calling into unavailable fairplayd IPC (which otherwise hangs ~18s per binary
 * and fails with -42184 across app + embedded frameworks/appex). Zero network I/O.
 * ============================================================================ */
static BOOL (*orig_mi_validate_sinf)(id, SEL, NSError *__autoreleasing *);
static volatile int g_installd_sinf_hooked = 0;
static volatile uint32_t g_installd_sinf_log_cnt = 0u;

static BOOL
hook_mi_validate_sinf(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	if (__atomic_fetch_add(&g_installd_sinf_log_cnt, 1u, __ATOMIC_RELAXED) < 8u) {
		const char *bid = "?";
		if ([self respondsToSelector:@selector(identifier)]) {
			id v = ((id (*)(id, SEL))objc_msgSend)(self, @selector(identifier));
			if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
				bid = [(NSString *)v UTF8String];
			}
		}
		rw_log("nezha_store27[installd]: direct SINF validation bypass id=%.96s\n", bid);
	}
	if (error) *error = nil;
	return YES;
}

static BOOL (*orig_mi_finalize_installation)(id, SEL, NSError *__autoreleasing *);
static volatile uint32_t g_installd_fin_seq = 0u;
static volatile uint32_t g_installd_placeholder_log_cnt = 0u;

/* NEZHA_INSTALL_PREPARE_V3: native placeholders have no executable.
 * Real app installations require a complete bundle and a successful receipt. */
static BOOL
nezha_installd_is_placeholder(id self)
{
	SEL placeholder_sel = sel_registerName("isPlaceholderInstall");
	if ([self respondsToSelector:placeholder_sel] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(self, placeholder_sel)) {
		return YES;
	}
	SEL bundle_sel = sel_registerName("bundle");
	id bundle = [self respondsToSelector:bundle_sel] ?
	    ((id (*)(id, SEL))objc_msgSend)(self, bundle_sel) : nil;
	placeholder_sel = sel_registerName("isPlaceholder");
	return [bundle respondsToSelector:placeholder_sel] &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(bundle, placeholder_sel);
}

static BOOL
nezha_installd_bundle_has_program(NSString *path)
{
	if (![path isKindOfClass:[NSString class]] || ![path hasSuffix:@".app"]) {
		return NO;
	}
	BOOL is_directory = NO;
	if (![[NSFileManager defaultManager] fileExistsAtPath:path isDirectory:&is_directory] ||
	    !is_directory) {
		return NO;
	}
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:
	    [path stringByAppendingPathComponent:@"Info.plist"]];
	id executable = info[@"CFBundleExecutable"];
	if (![executable isKindOfClass:[NSString class]] || [(NSString *)executable length] == 0 ||
	    ![[(NSString *)executable lastPathComponent] isEqual:executable]) {
		return NO;
	}
	NSString *program = [path stringByAppendingPathComponent:(NSString *)executable];
	int fd = open(program.fileSystemRepresentation, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		return NO;
	}
	struct stat st;
	uint32_t magic = 0u;
	ssize_t count = -1;
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= (off_t)sizeof(magic)) {
		do {
			count = read(fd, &magic, sizeof(magic));
		} while (count < 0 && errno == EINTR);
	}
	close(fd);
	return count == (ssize_t)sizeof(magic) &&
	    (magic == 0xfeedfaceu || magic == 0xfeedfacfu ||
	     magic == 0xcefaedfeu || magic == 0xcffaedfeu ||
	     magic == 0xcafebabeu || magic == 0xbebafecau ||
	     magic == 0xcafebabfu || magic == 0xbfbafecau);
}

static NSString *
nezha_installd_ready_path_for_bundle(id bundle)
{
	SEL url_sel = sel_registerName("bundleURL");
	id url = [bundle respondsToSelector:url_sel] ?
	    ((id (*)(id, SEL))objc_msgSend)(bundle, url_sel) : nil;
	if (![url isKindOfClass:[NSURL class]]) {
		return nil;
	}
	NSString *path = [(NSURL *)url path];
	BOOL allowed_root =
	    [path hasPrefix:@"/private/var/containers/Bundle/Application/"] ||
	    [path hasPrefix:@"/var/containers/Bundle/Application/"];
	return allowed_root && nezha_installd_bundle_has_program(path) ? path : nil;
}

static NSString *
nezha_installd_extract_bundle_path(id self, const char **path_type)
{
	if (path_type) *path_type = "none";
	SEL sels[] = { sel_registerName("bundle"), sel_registerName("bundleContainer") };
	for (size_t i = 0; i < sizeof(sels) / sizeof(sels[0]); i++) {
		if (![self respondsToSelector:sels[i]]) continue;
		id object = ((id (*)(id, SEL))objc_msgSend)(self, sels[i]);
		NSString *path = nezha_installd_ready_path_for_bundle(object);
		if (path == nil && [object respondsToSelector:sel_registerName("bundle")]) {
			id bundle = ((id (*)(id, SEL))objc_msgSend)(object, sel_registerName("bundle"));
			path = nezha_installd_ready_path_for_bundle(bundle);
		}
		if (path != nil) {
			if (path_type) *path_type = i == 0u ? "bundle" : "bundle_container";
			return path;
		}
	}
	return nil;
}

static bool
nezha_installd_dropbox_decrypt_sync(const char *bundle_path)
{
	uint32_t seq = __atomic_fetch_add(&g_installd_fin_seq, 1u, __ATOMIC_RELAXED);
	char req_path[256], pending_path[256], done_path[256];
	snprintf(req_path, sizeof(req_path), "/private/var/containers/Bundle/Application/.rw_fpdec_req_%d_%u",
	    (int)getpid(), seq);
	snprintf(pending_path, sizeof(pending_path), "/private/var/containers/Bundle/Application/.rw_fpdec_pending_%d_%u",
	    (int)getpid(), seq);
	snprintf(done_path, sizeof(done_path), "/private/var/containers/Bundle/Application/.rw_fpdec_done_%d_%u",
	    (int)getpid(), seq);
	(void)unlink(done_path);
	int fd = open(pending_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (fd < 0) {
		rw_log("nezha_store27[installd]: prepare publish stage=open errno=%d\n", errno);
		return false;
	}
	size_t path_len = strlen(bundle_path);
	size_t written = 0u;
	while (written < path_len) {
		ssize_t count = write(fd, bundle_path + written, path_len - written);
		if (count < 0 && errno == EINTR) continue;
		if (count <= 0) break;
		written += (size_t)count;
	}
	bool complete = written == path_len;
	if (close(fd) != 0) complete = false;
	if (!complete || rename(pending_path, req_path) != 0) {
		int saved_errno = errno;
		(void)unlink(pending_path);
		rw_log("nezha_store27[installd]: prepare publish stage=rename complete=%d errno=%d\n",
		    complete ? 1 : 0, saved_errno);
		return false;
	}
	bool ready = false;
	for (int i = 0; i < 450; i++) {
		int rfd = open(done_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
		if (rfd >= 0) {
			char reply_bytes[512];
			ssize_t count = read(rfd, reply_bytes, sizeof(reply_bytes));
			close(rfd);
			if (count > 0) {
				NSData *data = [NSData dataWithBytes:reply_bytes length:(NSUInteger)count];
				id parsed = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
				if ([parsed isKindOfClass:[NSDictionary class]]) {
					NSDictionary *reply = (NSDictionary *)parsed;
					BOOL complete_reply =
					    [reply[@"inspected"] isKindOfClass:[NSNumber class]] &&
					    [reply[@"errors"] isKindOfClass:[NSNumber class]] &&
					    [reply[@"unmatched"] isKindOfClass:[NSNumber class]] &&
					    [reply[@"rc"] isKindOfClass:[NSNumber class]];
					if (complete_reply &&
					    ([reply[@"status"] isEqual:@"ready"] || [reply[@"status"] isEqual:@"error"])) {
						ready = [reply[@"status"] isEqual:@"ready"] &&
						    [reply[@"inspected"] unsignedLongLongValue] > 0ULL &&
						    [reply[@"errors"] unsignedLongLongValue] == 0ULL &&
						    [reply[@"unmatched"] unsignedLongLongValue] == 0ULL &&
						    [reply[@"rc"] intValue] == 0;
						rw_log("nezha_store27[installd]: prepare receipt rc=%d inspected=%llu unmatched=%llu errors=%llu ready=%d\n",
						    [reply[@"rc"] intValue],
						    [reply[@"inspected"] unsignedLongLongValue],
						    [reply[@"unmatched"] unsignedLongLongValue],
						    [reply[@"errors"] unsignedLongLongValue], ready ? 1 : 0);
						break;
					}
				}
			}
		}
		usleep(100000);
	}
	(void)unlink(req_path);
	(void)unlink(done_path);
	return ready;
}

static BOOL
hook_mi_finalize_installation(id self, SEL _cmd, NSError *__autoreleasing *error)
{
	BOOL placeholder = nezha_installd_is_placeholder(self);
	const char *before_type = "none";
	NSString *before_path = placeholder ? nil : nezha_installd_extract_bundle_path(self, &before_type);
	BOOL installed = orig_mi_finalize_installation ?
	    orig_mi_finalize_installation(self, _cmd, error) : YES;
	if (!installed) return NO;
	if (placeholder || nezha_installd_is_placeholder(self)) {
		if (__atomic_fetch_add(&g_installd_placeholder_log_cnt, 1u, __ATOMIC_RELAXED) < 16u) {
			rw_log("nezha_store27[installd]: prepare skipped type=placeholder native_result=1\n");
		}
		return installed;
	}
	if (access("/private/var/containers/Bundle/Application/.rw_fpdec_armed", F_OK) == 0) {
		const char *path_type = "none";
		NSString *path = nezha_installd_extract_bundle_path(self, &path_type);
		if (path == nil && nezha_installd_bundle_has_program(before_path)) {
			path = before_path;
			path_type = before_type;
		}
		rw_log("nezha_store27[installd]: prepare completed bundle type=customer path_type=%s program=%d\n",
		    path_type, path != nil ? 1 : 0);
		if (path == nil || !nezha_installd_dropbox_decrypt_sync(path.fileSystemRepresentation)) {
			if (error) {
				*error = [NSError errorWithDomain:NSCocoaErrorDomain
				    code:NSFileReadUnknownError userInfo:@{
				        NSLocalizedDescriptionKey: @"应用准备未完成，请重试下载"
				    }];
			}
			return NO;
		}
	}
	return installed;
}

static bool
install_nezha_installd_sinf_hook(void)
{
	if (__atomic_load_n(&g_installd_sinf_hooked, __ATOMIC_ACQUIRE) != 0) {
		return true;
	}
	bool ok1 = rw_hook_method("MIExecutableBundle", "validateSinfWithError:", false,
	    (IMP)hook_mi_validate_sinf, (IMP *)&orig_mi_validate_sinf);
	bool ok2 = rw_hook_method("MIInstallableBundle", "finalizeInstallationWithError:", false,
	    (IMP)hook_mi_finalize_installation, (IMP *)&orig_mi_finalize_installation);
	if (ok1) {
		__atomic_store_n(&g_installd_sinf_hooked, 1, __ATOMIC_RELEASE);
		rw_log("nezha_store27[installd]: installed validateSinf=%d finalizeInstall=%d\n", ok1 ? 1 : 0, ok2 ? 1 : 0);
		return true;
	}
	return false;
}

static void
nezha_installd_add_image_cb(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	if (__atomic_load_n(&g_installd_sinf_hooked, __ATOMIC_ACQUIRE) == 0) {
		(void)install_nezha_installd_sinf_hook();
	}
}

static void
rw_ensure_proc_flags(void)
{
	static volatile int proc_flags_state = 0; /* 0=init, 1=running, 2=done */
	if (__atomic_load_n(&proc_flags_state, __ATOMIC_ACQUIRE) == 2) {
		return;
	}
	int expected = 0;
	if (__atomic_compare_exchange_n(&proc_flags_state, &expected, 1, false,
	        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		const char *pn = getprogname();
		if (pn != NULL && *pn != '\0') {
			strlcpy(g_proc, pn, sizeof(g_proc));
		}
		g_store_verbose = rw_store_verbose_enabled(getenv("RW_STORE_VERBOSE"));
		g_fp_force_probe = rw_store_force_fp_probe_enabled(getenv("RW_FAIRPLAYD_FORCE_PROBE"));
		g_is_appstore = (strcmp(g_proc, "AppStore") == 0);
		g_is_appstored = (strcmp(g_proc, "appstored") == 0);
		g_is_accountsd = (strcmp(g_proc, "accountsd") == 0);
		g_is_appleaccountd = (strcmp(g_proc, "appleaccountd") == 0);
		g_is_preferences = rw_proc_is_preferences_only(g_proc);
		g_is_mobilesms = rw_proc_is_mobilesms_only(g_proc);
		g_is_incallservice = rw_proc_is_incallservice_only(g_proc);
		g_is_icloud_daemon = rw_proc_is_icloud_daemon(g_proc);
		g_is_passd = false;
		g_is_itunescloudd = rw_proc_is_itunescloudd_only(g_proc);
		g_is_installd = (strcmp(g_proc, "installd") == 0);
		g_is_fp_guard_only = rw_proc_is_fp_guard_only(g_proc) || g_is_installd;
		g_is_weather_mescal = rw_proc_is_weather_mescal(g_proc);
		g_is_akd = (strcmp(g_proc, "akd") == 0);
		g_is_mad = (strcmp(g_proc, "mobileactivationd") == 0);
		g_wants_vfx = false;
		g_is_store_proc = g_is_appstore || g_is_accountsd ||
		    strcmp(g_proc, "appstored") == 0 ||
		    strcmp(g_proc, "amsaccountsd") == 0 ||
		    strcmp(g_proc, "amsengagementd") == 0 ||
		    strcmp(g_proc, "storekitd") == 0 ||
		    strcmp(g_proc, "jetpackassetd") == 0 ||
		    strcmp(g_proc, "itunesstored") == 0;
		g_needs_kc_compat = g_is_akd || g_is_accountsd || g_is_appleaccountd ||
		    g_is_preferences || g_is_appstore ||
		    strcmp(g_proc, "itunesstored") == 0 ||
		    strcmp(g_proc, "appstored") == 0 ||
		    strcmp(g_proc, "amsaccountsd") == 0 ||
		    strcmp(g_proc, "amsengagementd") == 0 ||
		    strcmp(g_proc, "storekitd") == 0;
		g_needs_fp_ipc_guard = (!g_fp_force_probe) &&
		    (g_is_store_proc || g_is_akd || g_is_appleaccountd ||
		     g_is_preferences || g_is_fp_guard_only || g_is_weather_mescal);
		__atomic_store_n(&proc_flags_state, 2, __ATOMIC_RELEASE);
	} else {
		while (__atomic_load_n(&proc_flags_state, __ATOMIC_ACQUIRE) != 2) {
			sched_yield();
		}
	}
}

__attribute__((constructor))
static void
redwood_store26_init(void)
{
	char hooks_buf[256];
	rw_ensure_proc_flags();
	rw_init_swift_24mhz_dispatch_fix();
	rw_store_boot_summary_init(&g_boot_summary);
	g_storefront = @DEFAULT_STOREFRONT;

	if (g_is_appstored) {
		rw_store_log_reset_on_boot();
	}
	if (g_is_installd) {
		install_fp_ipc_hooks();
		bool ok = install_nezha_installd_sinf_hook();
		if (!ok) {
			_dyld_register_func_for_add_image(nezha_installd_add_image_cb);
		}
		rw_log("nezha_store27[installd]: loaded (fpipc=1 sinf_hook=%d)\n", ok ? 1 : 0);
		return;
	}
	if (g_is_mad) {
		install_mad_hooks();
		rw_log("nezha_store27[mobileactivationd]: loaded\n");
		return;
	}
	if (g_is_incallservice) {
		rw_install_all_objc_hooks();
		os_log(OS_LOG_DEFAULT, "nezha_store27[InCallService]: loaded (all_done=%{public}d)",
		    __atomic_load_n(&g_incallservice_all_done, __ATOMIC_ACQUIRE) != 0 ? 1 : 0);
		if (!rw_store_hooks_complete_for_proc()) {
			install_bundle_rehook();
			rw_register_add_image_cb();
		}
		return;
	}
	if (g_is_mobilesms) {
		rw_install_all_objc_hooks();
		os_log(OS_LOG_DEFAULT, "nezha_store27[MobileSMS]: loaded (all_done=%{public}d swift24=%{public}d)", __atomic_load_n(&g_mobilesms_all_done, __ATOMIC_ACQUIRE) != 0 ? 1 : 0, __atomic_load_n(&g_swift_24mhz_fix_enabled, __ATOMIC_ACQUIRE) != 0 ? 1 : 0);
		rw_log("nezha_store27[MobileSMS]: loaded (linkservices_done=%d swift24=%d)\n",
		    __atomic_load_n(&g_mobilesms_all_done, __ATOMIC_ACQUIRE) != 0 ? 1 : 0,
		    __atomic_load_n(&g_swift_24mhz_fix_enabled, __ATOMIC_ACQUIRE) != 0 ? 1 : 0);
		if (!rw_store_hooks_complete_for_proc()) {
			install_bundle_rehook();
			rw_register_add_image_cb();
		}
		return;
	}
	if (g_is_passd) {
		rw_install_all_objc_hooks();
		install_fp_ipc_hooks();
		if (rw_store_should_log_boot_banner(false, false, g_store_verbose)) {
			rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
			rw_log("redwood_store[passd]: loaded (passd_finance_cloud_guard=1 hooks=%s)\n", hooks_buf);
		}
		if (!rw_store_hooks_complete_for_proc()) {
			install_bundle_rehook();
			rw_register_add_image_cb();
		}
		return;
	}
	if (g_is_fp_guard_only) {
		rw_install_all_objc_hooks();
		install_fp_ipc_hooks();
		os_log(OS_LOG_DEFAULT, "nezha_store27[%{public}s]: loaded (fp_guard_only=1 fp_ipc=%{public}d)", g_proc, g_needs_fp_ipc_guard ? 1 : 0);
		if (rw_store_should_log_boot_banner(false, false, g_store_verbose)) {
			rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
			rw_log("redwood_store[%s]: loaded (fp_guard_only=1 hooks=%s)\n", g_proc, hooks_buf);
		}
		if (!rw_store_hooks_complete_for_proc()) {
			install_bundle_rehook();
			rw_register_add_image_cb();
		}
		return;
	}
	if (g_is_weather_mescal) {
		rw_install_all_objc_hooks();
		install_fp_ipc_hooks();
		rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
		os_log(OS_LOG_DEFAULT, "nezha_store27[%{public}s]: loaded (weather_mescal=1 fp_ipc=%{public}d hooks=%{public}s)",
		    g_proc, g_needs_fp_ipc_guard ? 1 : 0, hooks_buf);
		rw_log("nezha_store27[%s]: loaded (weather_mescal=1 fp_ipc=%d hooks=%s)\n",
		    g_proc, g_needs_fp_ipc_guard ? 1 : 0, hooks_buf);
		if (!rw_store_hooks_complete_for_proc()) {
			install_bundle_rehook();
			rw_register_add_image_cb();
		}
		return;
	}
	if (g_is_preferences) {
		rw_maybe_seed_checkpoint_plist_async();
		rw_install_all_objc_hooks();
		rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
		rw_log("nezha_store27[Preferences]: loaded (kc=%d fpipc=%d hooks=%s)\n",
		    g_needs_kc_compat ? 1 : 0, g_needs_fp_ipc_guard ? 1 : 0, hooks_buf);
		if (!rw_store_hooks_complete_for_proc()) {
			install_bundle_rehook();
			rw_register_add_image_cb();
		}
		return;
	}
	if (g_is_icloud_daemon) {
		rw_maybe_seed_checkpoint_plist_async();
		rw_install_all_objc_hooks();
		rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
		rw_log("nezha_store27[%s]: loaded (icloud=1 hooks=%s)\n", g_proc, hooks_buf);
		install_bundle_rehook();
		rw_register_add_image_cb();
		return;
	}
	rw_maybe_seed_checkpoint_plist_async();
	if (rw_store_proc_needs_storefront(g_is_store_proc)) {
		rw_load_storefront();
	}

	rw_install_all_objc_hooks();
	if (g_wants_vfx) {
		try_hook_metal_vfx();
	}
	/* nezha iOS 27 K1 (AppleKeyStoreState/securityd) is native; no libsubstrate SecItem hook needed. */
	install_fp_ipc_hooks();
	rw_format_boot_hooks(hooks_buf, sizeof(hooks_buf));
	rw_log("nezha_store27[%s]: loaded (store=%d appstore=%d akd=%d kc=%d fpipc=%d sf=%s hooks=%s)\n",
	    g_proc, g_is_store_proc ? 1 : 0, g_is_appstore ? 1 : 0, g_is_akd ? 1 : 0,
	    g_needs_kc_compat ? 1 : 0, g_needs_fp_ipc_guard ? 1 : 0,
	    g_storefront != nil ? g_storefront.UTF8String : DEFAULT_STOREFRONT,
	    hooks_buf);
	if (!rw_store_hooks_complete_for_proc() || g_wants_vfx) {
		install_bundle_rehook();
		rw_register_add_image_cb();
	}
}
