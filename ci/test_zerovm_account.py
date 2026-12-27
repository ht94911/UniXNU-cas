#!/usr/bin/env python3
"""Host ASan+UBSan verification for zero-VM FairPlay auto-enroll, APNs crypto,
and libNezhaStore27/nezha-stored gating helpers."""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def extract_block(text: str, start_marker: str, end_marker: str) -> str:
    i = text.index(start_marker)
    j = text.index(end_marker, i)
    return text[i:j + len(end_marker)]


def test_store27_helpers(work: Path, cc: str) -> int:
    store_src = (ROOT / 'userland/libNezhaStore27.m').read_text(encoding='utf-8')
    stored_src = (ROOT / 'userland/nezha-stored.mm').read_text(encoding='utf-8')

    # Extract pure-C helper snippets directly from production sources
    v59_block = extract_block(stored_src, '/* BEGIN RW_V59_FP_ENROLL_LOGIC */', '/* END RW_V59_FP_ENROLL_LOGIC */')
    fpdec_src = (ROOT / 'userland/redwood_fpdec.c').read_text(encoding='utf-8')
    dir_prune_block = extract_block(fpdec_src, '/* BEGIN RW_FPDEC_DIR_PRUNE */', '/* END RW_FPDEC_DIR_PRUNE */')
    html_cors_block = extract_block(store_src, '/* BEGIN RW_HTML5_CORS_SANITIZE */', '/* END RW_HTML5_CORS_SANITIZE */')
    m_retry = re.search(r'static inline __attribute__\(\(unused\)\) bool\s+rw_anisette_should_retry_connect\b.*?\n\}', store_src, re.S)
    m_push = re.search(r'#define RW_AK_PUSH_CMD_LOGIN_CODE\b.*?rw_ak_push_should_suppress_cmd\b.*?\n\}', store_src, re.S)
    m_fp = re.search(r'static inline __attribute__\(\(unused\)\) bool\s+rw_fp_should_auto_enroll\b.*?\n\}', store_src, re.S)
    m_nac = re.search(r'static inline __attribute__\(\(unused\)\) bool\s+rw_proc_wants_nac_signer_hooks\b.*?\n\}', store_src, re.S)
    m_so = re.search(r'static inline __attribute__\(\(unused\)\) bool\s+rw_proc_wants_signout_hooks\b.*?\n\}', store_src, re.S)
    m_rm = re.search(r'static inline __attribute__\(\(unused\)\) bool\s+rw_acd_should_allow_remove_override\b.*?\n\}', store_src, re.S)
    assert m_retry and m_push and m_fp and m_nac and m_so and m_rm, 'Failed to locate required pure-C helpers in libNezhaStore27.m'

    cors_tests = r'''
    // 7. HTML5 CORS/SRI sanitizer for Preferences RemoteUI (/appleid/settings/account/manage*)
    {
        const char *sample =
            "<!DOCTYPE html><html><head>"
            "<base href=\"https://gsa.apple.com/\">"
            "<link rel=\"stylesheet\" crossorigin=\"anonymous\" integrity=\"sha384-abc\" href=\"https://appleid.cdn-apple.com/static/module-assets/settingsGraphite-1f26cd16be1ae17f.css\">"
            "<link rel=\"modulepreload\" crossorigin href=\"https://appleid.cdn-apple.com/static/module-assets/mod.js\">"
            "<!-- <script crossorigin=\"anonymous\" src=\"commented.js\"></script> -->"
            "</head><body>"
            "<script id=\"boot_args\" type=\"application/json\">{\"html\":\"<script crossorigin=\\\"anonymous\\\" integrity=\\\"sha256-x\\\">x<\\/script>\"}</script>"
            "<script crossorigin=\"anonymous\" src=\"https://appleid.cdn-apple.com/static/module-assets/initLocalizationStrings-1acf9f8a6b2be8ca.js\"></script>"
            "<script CROSSORIGIN Integrity='sha384-xyz==' src=\"https://appleid.cdn-apple.com/static/module-assets/settingsGraphite-6c488e2efb15dc17.js\"></script>"
            "<script type=\"module\" crossorigin src=\"https://appleid.cdn-apple.com/static/module-assets/esm.js\"></script>"
            "<script type=\"module\" crossorigin src=\"https://appleid.cdn-apple.com/static/module-assets/esm2.js?v=1\"></script>"
            "</body></html>";
        rw_html5_cors_stats_t st;
        size_t out_len = 0;
        uint8_t *out = rw_html5_sanitize_cors_for_rui((const uint8_t *)sample, strlen(sample), &out_len, &st);
        assert(out != NULL && out_len > 0);
        char *s = (char *)malloc(out_len + 1);
        assert(s != NULL);
        memcpy(s, out, out_len);
        s[out_len] = '\0';
        free(out);

        assert(st.script_tags == 5u);
        assert(st.link_tags == 2u);
        assert(st.stripped_co == 3u);   // 1 link stylesheet + 2 classic scripts
        assert(st.stripped_sri == 2u);  // 1 link stylesheet + 1 classic script
        assert(st.mod_bust == 3u);      // 1 link modulepreload + 2 module scripts

        // Classic scripts & stylesheet must have crossorigin & integrity stripped
        assert(strstr(s, "settingsGraphite-1f26cd16be1ae17f.css") != NULL);
        assert(strstr(s, "settingsGraphite-6c488e2efb15dc17.js") != NULL);
        assert(strstr(s, "sha384-abc") == NULL);
        assert(strstr(s, "sha384-xyz==") == NULL);
        // Comment and inline JSON script body must remain 100% verbatim
        assert(strstr(s, "<!-- <script crossorigin=\"anonymous\" src=\"commented.js\"></script> -->") != NULL);
        assert(strstr(s, "\"<script crossorigin=\\\"anonymous\\\" integrity=\\\"sha256-x\\\">") != NULL);
        // ES module & modulepreload must preserve crossorigin and cache-bust cdn-apple.com
        assert(strstr(s, "mod.js?_o=gsa\"") != NULL);
        assert(strstr(s, "esm.js?_o=gsa\"") != NULL);
        assert(strstr(s, "esm2.js?v=1&_o=gsa\"") != NULL);
        assert(strstr(s, "<script type=\"module\" crossorigin src=\"https://appleid.cdn-apple.com/static/module-assets/esm.js?_o=gsa\">") != NULL);

        // Idempotency check: second pass must strip 0 and bust 0
        rw_html5_cors_stats_t st2;
        size_t out_len2 = 0;
        uint8_t *out2 = rw_html5_sanitize_cors_for_rui((const uint8_t *)s, out_len, &out_len2, &st2);
        assert(out2 != NULL && out_len2 == out_len && memcmp(out2, s, out_len) == 0);
        assert(st2.stripped_co == 0u && st2.stripped_sri == 0u && st2.mod_bust == 0u);
        free(out2);
        free(s);

        // Boundary / malformed inputs: NULL, 0-length, unterminated tag/comment
        assert(rw_html5_sanitize_cors_for_rui(NULL, 10u, &out_len, &st) == NULL);
        assert(rw_html5_sanitize_cors_for_rui((const uint8_t *)"", 0u, &out_len, &st) == NULL);
        const char *trunc = "<script crossorigin src=\"abc";
        uint8_t *out3 = rw_html5_sanitize_cors_for_rui((const uint8_t *)trunc, strlen(trunc), &out_len, &st);
        assert(out3 != NULL && out_len == strlen(trunc) && memcmp(out3, trunc, out_len) == 0);
        free(out3);
    }
    passed++;
'''
    harness = f"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static inline int rw_ani_ascii_tolower(int c) {{
    return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}}

{v59_block}
{html_cors_block}
{dir_prune_block}
{m_retry.group(0)}
{m_push.group(0)}
{m_fp.group(0)}
{m_nac.group(0)}
{m_so.group(0)}
{m_rm.group(0)}

int main(void) {{
    int passed = 0;

    // 1. Loopback connect retry guard (2x150ms)
    assert(rw_anisette_should_retry_connect(true, 0L, 0));
    assert(rw_anisette_should_retry_connect(true, 0L, 1));
    assert(!rw_anisette_should_retry_connect(true, 0L, 2));
    assert(!rw_anisette_should_retry_connect(false, 0L, 0));
    assert(!rw_anisette_should_retry_connect(true, 200L, 0));
    assert(!rw_anisette_should_retry_connect(true, 503L, 0));
    passed++;

    // 2. akd 2FA login-code push suppression (only cmd=100)
    assert(rw_ak_push_should_suppress_cmd(true, 100ULL));
    assert(!rw_ak_push_should_suppress_cmd(false, 100ULL));
    assert(!rw_ak_push_should_suppress_cmd(true, 0ULL));
    assert(!rw_ak_push_should_suppress_cmd(true, 101ULL));
    assert(!rw_ak_push_should_suppress_cmd(true, 200ULL));
    passed++;

    // 3. appstored zero-VM FairPlay auto_enroll trigger gate
    assert(rw_fp_should_auto_enroll(true, true, false, 123456ULL, true, 0ULL, 0ULL, 1000LL, 0LL));
    assert(!rw_fp_should_auto_enroll(false, true, false, 123456ULL, true, 0ULL, 0ULL, 1000LL, 0LL));
    assert(!rw_fp_should_auto_enroll(true, false, false, 123456ULL, true, 0ULL, 0ULL, 1000LL, 0LL));
    assert(!rw_fp_should_auto_enroll(true, true, true, 123456ULL, true, 0ULL, 0ULL, 1000LL, 0LL));
    assert(!rw_fp_should_auto_enroll(true, true, false, 0ULL, true, 0ULL, 0ULL, 1000LL, 0LL));
    assert(!rw_fp_should_auto_enroll(true, true, false, 123456ULL, false, 0ULL, 0ULL, 1000LL, 0LL));
    assert(!rw_fp_should_auto_enroll(true, true, false, 123456ULL, true, 123456ULL, 0ULL, 500000LL, 0LL));
    assert(!rw_fp_should_auto_enroll(true, true, false, 123456ULL, true, 0ULL, 123456ULL, 100000LL, 50000LL));
    assert(rw_fp_should_auto_enroll(true, true, false, 123456ULL, true, 0ULL, 123456ULL, 200000LL, 50000LL));
    passed++;

    // 4. NAC signer process scope (Preferences, appleaccountd, accountsd, ind)
    assert(rw_proc_wants_nac_signer_hooks("Preferences"));
    assert(rw_proc_wants_nac_signer_hooks("appleaccountd"));
    assert(rw_proc_wants_nac_signer_hooks("accountsd"));
    assert(rw_proc_wants_nac_signer_hooks("ind"));
    assert(!rw_proc_wants_nac_signer_hooks("appstored"));
    assert(!rw_proc_wants_nac_signer_hooks("apsd"));
    assert(!rw_proc_wants_nac_signer_hooks("cloudd"));
    assert(!rw_proc_wants_nac_signer_hooks(""));
    assert(!rw_proc_wants_nac_signer_hooks(NULL));
    passed++;

    // 5. Phase B Sign-Out process scope & ACDAccountNotifier override guard
    assert(rw_proc_wants_signout_hooks("Preferences"));
    assert(rw_proc_wants_signout_hooks("appleaccountd"));
    assert(!rw_proc_wants_signout_hooks("accountsd"));
    assert(!rw_proc_wants_signout_hooks("appstored"));
    assert(!rw_proc_wants_signout_hooks(""));
    assert(!rw_proc_wants_signout_hooks(NULL));
    assert(rw_acd_should_allow_remove_override("com.apple.account.AppleAccount", "com.apple.accounts", 17L));
    assert(!rw_acd_should_allow_remove_override("com.apple.account.AppleAccount", "com.apple.accounts", 9L));
    assert(!rw_acd_should_allow_remove_override("com.apple.account.iTunesStore", "com.apple.accounts", 17L));
    assert(!rw_acd_should_allow_remove_override(NULL, "com.apple.accounts", 17L));
    passed++;

    // 6. nezha-stored FairPlay auto-enroll pure-C validators & 5-computer limit gate
    assert(rw_fp_enroll_is_limit_failure("2015", NULL));
    assert(rw_fp_enroll_is_limit_failure("3005", NULL));
    assert(rw_fp_enroll_is_limit_failure("5002", NULL));
    assert(rw_fp_enroll_is_limit_failure(NULL, "You have authorized 5 computers already"));
    assert(!rw_fp_enroll_is_limit_failure("2002", "Sign in required"));
    assert(rw_fp_enroll_is_auth_expired(401L, NULL));
    assert(rw_fp_enroll_is_auth_expired(200L, "2002"));
    assert(!rw_fp_enroll_is_auth_expired(200L, "2015"));

    char url[128];
    assert(rw_fp_enroll_build_pod_url("p26", url, sizeof(url)));
    assert(strcmp(url, "https://p26-buy.itunes.apple.com/commerce/machine/authorize") == 0);
    assert(rw_fp_enroll_build_pod_url("209", url, sizeof(url)));
    assert(!rw_fp_enroll_build_pod_url("p0", url, sizeof(url)));
    assert(!rw_fp_enroll_build_pod_url("../evil", url, sizeof(url)));
    assert(rw_fp_enroll_valid_apple_url("https://p26-buy.itunes.apple.com/commerce/machine/authorize"));
    assert(!rw_fp_enroll_valid_apple_url("https://evil.example.com/commerce/machine/authorize"));
    assert(!rw_fp_enroll_valid_apple_url("http://buy.itunes.apple.com/commerce/machine/authorize"));

    char fn[32];
    assert(rw_fp_enroll_format_cred_name(0x1a2b3c4du, 0x00000001u, fn));
    assert(strcmp(fn, "1a2b3c4d_00000001.cred") == 0);
    assert(!rw_fp_enroll_format_cred_name(0u, 1u, fn));

    assert(rw_fp_enroll_decide_gate(0u, false, false, false) == RW_FP_ENROLL_RUN);
    assert(rw_fp_enroll_decide_gate(1u, false, false, false) == RW_FP_ENROLL_SKIP_EXISTS);
    assert(rw_fp_enroll_decide_gate(1u, true, false, false) == RW_FP_ENROLL_RUN);
    assert(rw_fp_enroll_decide_gate(0u, false, true, false) == RW_FP_ENROLL_SKIP_LIMIT);
    assert(rw_fp_enroll_decide_gate(0u, false, false, true) == RW_FP_ENROLL_SKIP_BACKOFF);
    passed++;

{cors_tests}
    // 8. redwood_fpdec directory pruning (skip huge non-code asset trees at boot)
    {{
        assert(rw_fpdec_should_descend_dir("SC_Info"));
        assert(rw_fpdec_should_descend_dir("Frameworks"));
        assert(rw_fpdec_should_descend_dir("PlugIns"));
        assert(rw_fpdec_should_descend_dir("Extensions"));
        assert(rw_fpdec_should_descend_dir("Watch"));
        assert(rw_fpdec_should_descend_dir("AppClips"));
        assert(rw_fpdec_should_descend_dir("XPCServices"));
        assert(rw_fpdec_should_descend_dir("Foo.framework"));
        assert(rw_fpdec_should_descend_dir("QQWidgetExtension.appex"));
        assert(rw_fpdec_should_descend_dir("WatchApp.app"));
        assert(rw_fpdec_should_descend_dir("Helper.xpc"));
        assert(!rw_fpdec_should_descend_dir(NULL));
        assert(!rw_fpdec_should_descend_dir(""));
        assert(!rw_fpdec_should_descend_dir(".git"));
        assert(!rw_fpdec_should_descend_dir("Data"));
        assert(!rw_fpdec_should_descend_dir("StreamingAssets"));
        assert(!rw_fpdec_should_descend_dir("Resources"));
        assert(!rw_fpdec_should_descend_dir("zh-Hans.lproj"));
        assert(!rw_fpdec_should_descend_dir("CCBResources.bundle"));
        assert(!rw_fpdec_should_descend_dir("_CodeSignature"));
        assert(!rw_fpdec_should_descend_dir("__MACOSX"));
        passed++;
    }}
    printf("TEST_ZEROVM_HELPERS_PASS groups=%d\\n", passed);
    return 0;
}}
"""
    cfile = work / 'test_zerovm_helpers.c'
    exe = work / 'test_zerovm_helpers'
    cfile.write_text(harness, encoding='utf-8')
    subprocess.run([cc, '-std=c11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(cfile), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    return 8


def find_openssl_flags():
    for prefix in ('/usr/local/opt/openssl@3', '/opt/homebrew/opt/openssl@3', '/usr'):
        inc = Path(prefix) / 'include'
        lib = Path(prefix) / 'lib'
        if (inc / 'openssl' / 'pkcs12.h').is_file():
            flags = [f'-I{inc}']
            if prefix != '/usr':
                flags += [f'-L{lib}', f'-Wl,-rpath,{lib}']
            return flags, prefix
    raise RuntimeError('OpenSSL 3 headers not found')


def test_apns_crypto(work: Path, cxx: str) -> bool:
    ossl_flags, prefix = find_openssl_flags()
    exe = work / 'test_apns_zero_vm'
    cmd = [
        cxx, '-std=c++20', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
        '-Wno-deprecated-declarations',
        '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
        *ossl_flags,
        str(ROOT / 'ci/test_apns_zero_vm_host.cpp'),
        '-lcrypto', '-o', str(exe),
    ]
    subprocess.run(cmd, check=True)
    env = os.environ.copy()
    if prefix != '/usr':
        env['PATH'] = f'{prefix}/bin:' + env.get('PATH', '')
    subprocess.run([str(exe)], check=True, env=env)
    return True


def test_net_heal_host(work: Path, cxx: str) -> bool:
    if sys.platform != 'darwin':
        return False
    nh_work = work / 'net-heal-host'
    nh_work.mkdir(parents=True, exist_ok=True)
    exe = nh_work / 'test_net_heal_host'
    subprocess.run([
        cxx, '-std=c++20', '-ObjC++', '-fobjc-arc', '-O2', '-g',
        '-Wall', '-Wextra', '-Werror', '-Wno-deprecated-declarations',
        '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
        f'-I{ROOT / "userland"}',
        str(ROOT / 'ci/test_net_heal_host.mm'),
        '-framework', 'Foundation', '-framework', 'CoreFoundation',
        '-o', str(exe),
    ], check=True)
    subprocess.run([str(exe), str(nh_work)], check=True)
    return True


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--work', type=Path, required=True)
    ap.add_argument('--mbedtls-dir', type=Path, default=None)
    ap.add_argument('--cc', default='clang')
    ap.add_argument('--cxx', default='clang++')
    args = ap.parse_args()

    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)

    helper_groups = test_store27_helpers(work, args.cc)
    apns_ok = test_apns_crypto(work, args.cxx)
    net_heal_ok = test_net_heal_host(work, args.cxx)

    fp_enroll_ok = False
    if args.mbedtls_dir is not None:
        subprocess.run([
            sys.executable, str(ROOT / 'ci/upstream_test_fp_enroll_host.py'),
            '--mbedtls-dir', str(args.mbedtls_dir),
            '--cc', args.cc, '--cxx', args.cxx,
        ], check=True)
        fp_enroll_ok = True

    result = dict(
        status='passed',
        helper_groups=helper_groups,
        apns_crypto_tests_passed=apns_ok,
        net_heal_host_tests_passed=net_heal_ok,
        fp_enroll_golden_vectors_passed=fp_enroll_ok,
    )
    (work / 'result.json').write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    print('TEST_ZEROVM_ACCOUNT_ALL_PASS', json.dumps(result))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
