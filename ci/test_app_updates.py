#!/usr/bin/env python3
"""Verify App Store update eligibility, updateProduct capture, cloned body, and delta rewrite rules."""
from pathlib import Path
import argparse
import json
import platform
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SRC_FILE = ROOT / 'userland' / 'libNezhaStore27.m'

def extract_fn(src: str, name: str) -> str:
    m = re.search(rf'(static\s+(?:inline\s+)?[^\n;]*?\n{re.escape(name)}\s*\([^)]*\)\s*\{{)', src)
    assert m, f'function {name} not found'
    start = m.start(1)
    depth = 0
    i = m.end(1) - 1
    while i < len(src):
        if src[i] == '{':
            depth += 1
        elif src[i] == '}':
            depth -= 1
            if depth == 0:
                return src[start:i + 1]
        i += 1
    raise RuntimeError(f'unterminated function {name}')

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--work', type=Path, required=True)
    args = ap.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    src = SRC_FILE.read_text(encoding='utf-8')

    assert 'mut[@"package_type"] = @0;' in src, 'missing package_type reset to 0'
    assert 'applicationMissingRequiredSINF' in src, 'missing LSApplicationRecord SINF hook'
    assert 'NSJSONSerialization JSONObjectWithData:body' in src, 'missing JSON fallback for updateProduct body'
    assert 'if (!g_is_appstore && !g_is_appstored)' in src, 'missing appstored fetchMediaToken guard'
    assert 'rw_dd_should_rewrite_package_ex(' in src, 'missing delta-aware rewrite helper call'
    assert src.count('mut[@"package_type"] = @0;') >= 2, 'expected package_type=0 in both DownloadTask and InstallTask'

    fns = [
        'rw_dd_ascii_tolower',
        'rw_dd_str_eq_ci',
        'rw_dd_has_suffix_ci',
        'rw_dd_header_value_safe',
        'rw_dd_cookie_host_allowed',
        'rw_dd_is_buy_host',
        'rw_dd_should_rewrite_package_ex',
        'rw_dd_should_rewrite_package',
        'rw_appstored_should_clear_missing_sinf',
        'rw_dd_is_buy_product_path',
        'rw_dd_is_update_product_request',
        'rw_dd_is_purchase_capture_target',
    ]
    extracted = '\n\n'.join(extract_fn(src, fn) for fn in fns)

    c_test = f"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

{extracted}

int main(void) {{
    unsigned asserts = 0;

    assert(rw_dd_should_rewrite_package_ex(true, true, 0u, true, 1467190251ULL) == true); asserts++;
    assert(rw_dd_should_rewrite_package_ex(true, true, 88u, true, 1467190251ULL) == true); asserts++;
    assert(rw_dd_should_rewrite_package_ex(true, true, 88u, false, 1467190251ULL) == true); asserts++;
    assert(rw_dd_should_rewrite_package_ex(true, true, 0u, false, 1467190251ULL) == false); asserts++;
    assert(rw_dd_should_rewrite_package_ex(false, true, 88u, true, 1467190251ULL) == false); asserts++;
    assert(rw_dd_should_rewrite_package_ex(true, false, 88u, true, 1467190251ULL) == false); asserts++;
    assert(rw_dd_should_rewrite_package_ex(true, true, 88u, true, 0ULL) == false); asserts++;
    assert(rw_dd_should_rewrite_package(true, true, 88u, 1467190251ULL) == true); asserts++;
    assert(rw_dd_should_rewrite_package(true, true, 0u, 1467190251ULL) == false); asserts++;

    assert(rw_appstored_should_clear_missing_sinf(true, true, false, 1467190251ULL) == true); asserts++;
    assert(rw_appstored_should_clear_missing_sinf(true, false, false, 1467190251ULL) == false); asserts++;
    assert(rw_appstored_should_clear_missing_sinf(true, true, true, 1467190251ULL) == false); asserts++;
    assert(rw_appstored_should_clear_missing_sinf(true, true, false, 0ULL) == false); asserts++;
    assert(rw_appstored_should_clear_missing_sinf(false, true, false, 1467190251ULL) == false); asserts++;

    assert(rw_dd_is_update_product_request("downloaddispatch.itunes.apple.com", "/up/updateProduct") == true); asserts++;
    assert(rw_dd_is_update_product_request("DOWNLOADDISPATCH.ITUNES.APPLE.COM", "/up/updateProduct") == true); asserts++;
    assert(rw_dd_is_update_product_request("downloaddispatch.itunes.apple.com", "/r/redownload") == false); asserts++;
    assert(rw_dd_is_update_product_request("p35-buy.itunes.apple.com", "/up/updateProduct") == false); asserts++;
    assert(rw_dd_is_update_product_request(NULL, "/up/updateProduct") == false); asserts++;
    assert(rw_dd_is_update_product_request("downloaddispatch.itunes.apple.com", NULL) == false); asserts++;

    assert(rw_dd_is_buy_host("downloaddispatch.itunes.apple.com") == false); asserts++;
    assert(rw_dd_is_buy_host("p35-buy.itunes.apple.com") == true); asserts++;

    assert(rw_dd_is_purchase_capture_target("p35-buy.itunes.apple.com", "/WebObjects/MZBuy.woa/wa/buyProduct") == true); asserts++;
    assert(rw_dd_is_purchase_capture_target("p35-buy.itunes.apple.com", "/WebObjects/MZFinance.woa/wa/buyProduct") == true); asserts++;
    assert(rw_dd_is_purchase_capture_target("downloaddispatch.itunes.apple.com", "/up/updateProduct") == true); asserts++;
    assert(rw_dd_is_purchase_capture_target("evil.example.com", "/up/updateProduct") == false); asserts++;
    assert(rw_dd_is_purchase_capture_target("p35-buy.itunes.apple.com", "/commerce/device/addPushNotificationType") == false); asserts++;

    printf("APP_UPDATES_C_TESTS_OK assertions=%u\\n", asserts);
    return 0;
}}
"""
    c_path = work / 'test_app_updates_c.c'
    bin_path = work / 'test_app_updates_c'
    c_path.write_text(c_test, encoding='utf-8')
    cc = 'clang' if platform.system() == 'Darwin' else 'gcc'
    cmd = [cc, '-Wall', '-Wextra', '-Werror', '-O2', '-fsanitize=address,undefined', str(c_path), '-o', str(bin_path)]
    subprocess.run(cmd, check=True)
    out_c = subprocess.check_output([str(bin_path)], text=True).strip()
    print(out_c)

    objc_asserts = 0
    if platform.system() == 'Darwin':
        cloned_fn = extract_fn(src, 'rw_dd_build_cloned_body')
        m_test = f"""
#import <Foundation/Foundation.h>
#include <assert.h>
#include <sys/time.h>

{cloned_fn}

int main(void) {{
    @autoreleasepool {{
        unsigned asserts = 0;
        NSDictionary *staleBuy = @{{
            @"salableAdamId": @"590338362",
            @"appExtVrsId": @"897726149",
            @"guid": @"AABBCCDDEEFF",
            @"kbsync": @"KBDATA",
            @"pricingParameters": @"STDQ",
            @"installedVersionId": @"893573483",
            @"isUpdate": @YES,
            @"delta": @YES,
            @"mtEventTime": @"1700000000000",
            @"clientCorrelationKey": @"CORRKEY1"
        }};
        NSMutableDictionary *b1 = rw_dd_build_cloned_body(
            staleBuy, @"1467190251", @"899999999", @"112233445566", @"KB2", @"SER", @"STDRDL", @".r1");
        assert([b1[@"salableAdamId"] isEqualToString:@"1467190251"]); asserts++;
        assert([b1[@"appExtVrsId"] isEqualToString:@"899999999"]); asserts++;
        assert([b1[@"pricingParameters"] isEqualToString:@"STDRDL"]); asserts++;
        assert([b1[@"needDiv"] isEqualToString:@"0"]); asserts++;
        assert([b1[@"productType"] isEqualToString:@"C"]); asserts++;
        assert(b1[@"installedVersionId"] == nil); asserts++;
        assert(b1[@"isUpdate"] == nil); asserts++;
        assert(b1[@"delta"] == nil); asserts++;
        assert([b1[@"clientCorrelationKey"] isEqualToString:@"CORRKEY1.r1"]); asserts++;

        NSDictionary *updBody = @{{
            @"salableAdamId": @"1467190251",
            @"externalVersionId": @"893573483",
            @"installedBundleVersion": @"1257",
            @"guid": @"AABBCCDDEEFF",
            @"kbsync": @"KBDATA"
        }};
        NSMutableDictionary *b2 = rw_dd_build_cloned_body(
            updBody, @"1467190251", nil, @"AABBCCDDEEFF", @"KB2", @"SER", @"STDRDL", @".r2");
        assert([b2[@"salableAdamId"] isEqualToString:@"1467190251"]); asserts++;
        assert(b2[@"externalVersionId"] == nil); asserts++;
        assert(b2[@"appExtVrsId"] == nil); asserts++;
        assert(b2[@"installedBundleVersion"] == nil); asserts++;
        assert([b2[@"productType"] isEqualToString:@"C"]); asserts++;
        assert([b2[@"creditDisplay"] isEqualToString:@""]); asserts++;
        printf("APP_UPDATES_OBJC_TESTS_OK assertions=%u\\n", asserts);
    }}
    return 0;
}}
"""
        m_path = work / 'test_app_updates_objc.m'
        m_bin = work / 'test_app_updates_objc'
        m_path.write_text(m_test, encoding='utf-8')
        subprocess.run([
            'clang', '-Wall', '-Wextra', '-Werror', '-fobjc-arc', '-O2',
            '-fsanitize=address,undefined', str(m_path), '-framework', 'Foundation', '-o', str(m_bin)
        ], check=True)
        out_m = subprocess.check_output([str(m_bin)], text=True).strip()
        print(out_m)
        objc_asserts = 15

    res = {'status': 'passed', 'c_assertions': 27, 'objc_assertions': objc_asserts}
    (work / 'result.json').write_text(json.dumps(res, indent=2) + '\n', encoding='utf-8')
    print('TEST_APP_UPDATES_PASS', json.dumps(res))

if __name__ == '__main__':
    main()
