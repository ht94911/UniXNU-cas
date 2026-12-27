#!/usr/bin/env python3
"""Build arm64e nezha-stored (with zero-VM FairPlay auto_enroll) and pure-arm64
nezha-nacd (Unicorn 2.1.1 AMFI-safe W^X/MAP_JIT + iOSStore NAC/APNs) on macOS CI."""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

UNICORN_SHA = 'd568885d64c89db5b9a722f0c1bef05aa92f84ca'
IOSSTORE_SHA = '9883225cbacb7af257477d009eaa2ef1dda2abba'
MBEDTLS_VER = '3.6.3'

IOSSTORE_SRCS = [
    'assets/apfs.cpp', 'assets/decmpfs.cpp', 'assets/dyld_cache.cpp', 'assets/dyld_export.cpp',
    'assets/lzbitmap.cpp', 'assets/lzfse.cpp', 'assets/sap_aea.cpp', 'assets/sap_archive.cpp',
    'assets/sap_remote.cpp', 'assets/sap_system_os.cpp',
    'core/bytes.cpp', 'core/compress.cpp', 'core/crypto.cpp', 'core/crypto_aes.cpp',
    'core/crypto_p256.cpp', 'core/crypto_rsa.cpp', 'core/der.cpp', 'core/error.cpp',
    'core/fmt.cpp', 'core/fs.cpp', 'core/http.cpp', 'core/io.cpp', 'core/json.cpp',
    'core/log.cpp', 'core/operation.cpp', 'core/strings.cpp', 'core/timeutil.cpp',
    'core/url.cpp', 'core/zip.cpp',
    'emu/unicorn_engine.cpp',
    'sap/arm64_compat.cpp', 'sap/machfixups.cpp', 'sap/machimage.cpp',
    'sap/sap_images.cpp', 'sap/sap_machine.cpp', 'sap/sap_prelinked.cpp',
    'sap/sap_shims.cpp', 'sap/sap_util.cpp',
]


def sha256_file(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def run(cmd, **kw):
    print('+', ' '.join(str(x) for x in cmd), flush=True)
    subprocess.run([str(x) for x in cmd], check=True, **kw)


def clone_pinned(name: str, url: str, sha: str, stage: Path) -> Path:
    d = stage / name
    if not (d / '.git').exists():
        run(['git', 'clone', '--filter=blob:none', url, str(d)])
    run(['git', '-C', str(d), 'checkout', '--force', sha])
    return d


def patch_unicorn_ios_amfi_wx(uc_src: Path):
    """Patch Unicorn 2.1.1 translate-all.c with 3-tier Apple-AMFI-safe W^X / MAP_JIT
    allocator & mprotect toggle (zero Apple SPRR MSRs on non-Apple ARM64 silicon)."""
    tb_gen = uc_src / 'qemu/accel/tcg/translate-all.c'
    txt = tb_gen.read_text(encoding='utf-8')
    if 'NEZHA_IOS_WX_JIT' in txt:
        return

    old_alloc = """static inline void *alloc_code_gen_buffer(struct uc_struct *uc)
{
    TCGContext *tcg_ctx = uc->tcg_ctx;
    int prot = PROT_WRITE | PROT_READ | PROT_EXEC;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    size_t size = tcg_ctx->code_gen_buffer_size;
    void *buf;
#ifdef USE_MAP_JIT
    flags |= MAP_JIT;
#endif
    buf = mmap(NULL, size, prot, flags, -1, 0);
    if (buf == MAP_FAILED) {
        return NULL;
    }"""

    new_alloc = """#if defined(NEZHA_IOS_WX_JIT)
#ifndef MAP_JIT
#define MAP_JIT 0x0800
#endif
static int g_nezha_jit_wx_mode = 0;
static int g_nezha_jit_mode_logged = 0;
#endif

static inline void *alloc_code_gen_buffer(struct uc_struct *uc)
{
    TCGContext *tcg_ctx = uc->tcg_ctx;
    size_t size = tcg_ctx->code_gen_buffer_size;
    void *buf = MAP_FAILED;
#if defined(NEZHA_IOS_WX_JIT)
    if (size > (32u * 1024u * 1024u)) {
        size = 32u * 1024u * 1024u;
        tcg_ctx->code_gen_buffer_size = size;
    }
    const char *mode_name = "none";
    /* Tier 1: strict W^X anonymous mmap (RW <-> RX via mprotect) */
    buf = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf != MAP_FAILED) {
        if (mprotect(buf, 4096, PROT_READ | PROT_EXEC) == 0 &&
            mprotect(buf, 4096, PROT_READ | PROT_WRITE) == 0) {
            g_nezha_jit_wx_mode = 1;
            mode_name = "wx-anon";
        } else {
            munmap(buf, size);
            buf = MAP_FAILED;
        }
    }
    /* Tier 2: strict W^X on MAP_JIT (RW <-> RX via mprotect) */
    if (buf == MAP_FAILED) {
        buf = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
        if (buf != MAP_FAILED) {
            if (mprotect(buf, 4096, PROT_READ | PROT_EXEC) == 0 &&
                mprotect(buf, 4096, PROT_READ | PROT_WRITE) == 0) {
                g_nezha_jit_wx_mode = 1;
                mode_name = "wx-mapjit";
            } else {
                munmap(buf, size);
                buf = MAP_FAILED;
            }
        }
    }
    /* Tier 3: MAP_JIT RWX (no Apple SPRR MSR on Qualcomm SM8850) */
    if (buf == MAP_FAILED) {
        buf = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
        if (buf != MAP_FAILED) {
            g_nezha_jit_wx_mode = 0;
            mode_name = "rwx-mapjit";
        }
    }
    /* Tier 4: fallback RWX anonymous */
    if (buf == MAP_FAILED) {
        buf = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (buf != MAP_FAILED) {
            g_nezha_jit_wx_mode = 0;
            mode_name = "rwx-anon";
        }
    }
    if (buf == MAP_FAILED) {
        fprintf(stderr, "[nezha-unicorn] alloc_code_gen_buffer(%zu) FAILED errno=%d\\n", size, errno);
        return NULL;
    }
    if (!g_nezha_jit_mode_logged) {
        g_nezha_jit_mode_logged = 1;
        fprintf(stderr, "[nezha-unicorn] jit_mode=%s size=%zu wx=%d\\n", mode_name, size, g_nezha_jit_wx_mode);
    }
    uc->current_executable = false;
#else
    int prot = PROT_WRITE | PROT_READ | PROT_EXEC;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef USE_MAP_JIT
    flags |= MAP_JIT;
#endif
    buf = mmap(NULL, size, prot, flags, -1, 0);
    if (buf == MAP_FAILED) {
        return NULL;
    }
#endif"""

    assert old_alloc in txt, 'Unexpected Unicorn translate-all.c alloc_code_gen_buffer layout'
    txt = txt.replace(old_alloc, new_alloc, 1)

    old_tb = '#if defined(__APPLE__) && defined(HAVE_PTHREAD_JIT_PROTECT) && defined(HAVE_SPRR) && (defined(__arm__) || defined(__aarch64__))'
    new_tb = """#if defined(NEZHA_IOS_WX_JIT)
static bool tb_exec_is_locked(struct uc_struct *uc)
{
    return g_nezha_jit_wx_mode ? uc->current_executable : false;
}

static void tb_exec_change(struct uc_struct *uc, bool executable)
{
    if (!g_nezha_jit_wx_mode) {
        return;
    }
    if (uc->current_executable != executable) {
        TCGContext *tcg_ctx = uc->tcg_ctx;
        void *base = tcg_ctx ? (tcg_ctx->initial_buffer ? tcg_ctx->initial_buffer : tcg_ctx->code_gen_buffer) : NULL;
        size_t total_len = tcg_ctx ? (tcg_ctx->initial_buffer_size ? tcg_ctx->initial_buffer_size : tcg_ctx->code_gen_buffer_size) : 0;
        size_t page_sz = uc->qemu_real_host_page_size ? (size_t)uc->qemu_real_host_page_size : 4096u;
        if (base && total_len) {
            size_t len = (total_len > page_sz) ? (total_len - page_sz) : total_len;
            int prot = executable ? (PROT_READ | PROT_EXEC) : (PROT_READ | PROT_WRITE);
            if (mprotect(base, len, prot) != 0) {
                fprintf(stderr, "[nezha-unicorn] mprotect(base=%p len=%zu exec=%d) failed errno=%d\\n",
                        base, len, executable ? 1 : 0, errno);
            }
        }
        uc->current_executable = executable;
    }
}
#elif defined(__APPLE__) && defined(HAVE_PTHREAD_JIT_PROTECT) && defined(HAVE_SPRR) && (defined(__arm__) || defined(__aarch64__))"""

    old_unlock = """#ifdef HAVE_PTHREAD_JIT_PROTECT
    tb_exec_unlock(cpu->uc);
#endif"""
    new_unlock = """#if defined(HAVE_PTHREAD_JIT_PROTECT) || defined(NEZHA_IOS_WX_JIT)
    tb_exec_unlock(cpu->uc);
#endif"""
    assert old_unlock in txt, 'Unexpected Unicorn translate-all.c tb_gen_code unlock guard'
    txt = txt.replace(old_unlock, new_unlock, 1)

    assert old_tb in txt, 'Unexpected Unicorn translate-all.c tb_exec_change layout'
    txt = txt.replace(old_tb, new_tb, 1)
    tb_gen.write_text(txt, encoding='utf-8')

    # Cross-compiling Unicorn on Intel macOS for iOS arm64: pass -target arm64-apple-ios27.0
    # to the CMake compiler macro probe (so UNICORN_TARGET_ARCH=aarch64 and no -m64/-mcx16),
    # pass --cpu=aarch64 and -target to qemu/configure, and drop macOS-only -framework IOKit.
    cm = uc_src / 'CMakeLists.txt'
    cm_txt = cm.read_text(encoding='utf-8')
    old_probe = 'execute_process(COMMAND ${CMAKE_C_COMPILER} -dM -E -'
    new_probe = 'execute_process(COMMAND ${CMAKE_C_COMPILER} -target arm64-apple-ios27.0 -dM -E -'
    assert old_probe in cm_txt, 'Unexpected Unicorn CMakeLists.txt compiler macro probe'
    cm_txt = cm_txt.replace(old_probe, new_probe, 1)
    old_sysroot = 'set (EXTRA_CFLAGS "${EXTRA_CFLAGS} -isysroot ${CMAKE_OSX_SYSROOT} ")'
    new_sysroot = 'set (EXTRA_CFLAGS "${EXTRA_CFLAGS} -target arm64-apple-ios27.0 -isysroot ${CMAKE_OSX_SYSROOT} ")'
    assert old_sysroot in cm_txt, 'Unexpected Unicorn CMakeLists.txt CMAKE_OSX_SYSROOT line'
    cm_txt = cm_txt.replace(old_sysroot, new_sysroot, 1)
    old_cfg = 'execute_process(COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/qemu/configure\n        --cc=${CMAKE_C_COMPILER}'
    new_cfg = 'execute_process(COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/qemu/configure\n        --cc=${CMAKE_C_COMPILER}\n        --cpu=aarch64'
    assert old_cfg in cm_txt, 'Unexpected Unicorn CMakeLists.txt configure call'
    cm_txt = cm_txt.replace(old_cfg, new_cfg, 1)
    cm.write_text(cm_txt, encoding='utf-8')

    qcfg = uc_src / 'qemu/configure'
    q_txt = qcfg.read_text(encoding='utf-8')
    q_txt = q_txt.replace(
        'QEMU_LDFLAGS="-framework CoreFoundation -framework IOKit $QEMU_LDFLAGS"',
        'QEMU_LDFLAGS="-framework CoreFoundation $QEMU_LDFLAGS"',
    )
    q_txt = q_txt.replace(
        'libs_softmmu="-F/System/Library/Frameworks -framework -framework IOKit $libs_softmmu"',
        'libs_softmmu="-framework CoreFoundation $libs_softmmu"',
    )
    qcfg.write_text(q_txt, encoding='utf-8')
    print('Patched Unicorn translate-all.c (NEZHA_IOS_WX_JIT) + CMakeLists/qemu/configure (iOS arm64 cross)', flush=True)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--work', type=Path, required=True)
    ap.add_argument('--output', type=Path, required=True)
    args = ap.parse_args()

    work = args.work.resolve()
    out = args.output.resolve()
    work.mkdir(parents=True, exist_ok=True)
    out.mkdir(parents=True, exist_ok=True)

    ncpu = subprocess.check_output(['sysctl', '-n', 'hw.ncpu'], text=True).strip()
    sdk = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
    cc = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--find', 'clang'], text=True).strip()
    cxx = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--find', 'clang++'], text=True).strip()
    ar = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--find', 'ar'], text=True).strip()
    ranlib = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--find', 'ranlib'], text=True).strip()

    # 1. Download MbedTLS 3.6.3 source & build static arm64e libs
    mbed_src = work / f'mbedtls-{MBEDTLS_VER}'
    if not mbed_src.exists():
        tb = work / f'mbedtls-{MBEDTLS_VER}.tar.bz2'
        run(['curl', '-fsSL', '-o', str(tb),
             f'https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-{MBEDTLS_VER}/mbedtls-{MBEDTLS_VER}.tar.bz2'])
        run(['tar', '-xjf', str(tb), '-C', str(work)])

    mbed_build = work / 'mbed-build-arm64e'
    run([
        'cmake', '-S', str(mbed_src), '-B', str(mbed_build),
        '-DCMAKE_SYSTEM_NAME=iOS',
        '-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY',
        f'-DCMAKE_OSX_SYSROOT={sdk}',
        '-DCMAKE_OSX_ARCHITECTURES=arm64e',
        '-DCMAKE_OSX_DEPLOYMENT_TARGET=27.0',
        f'-DCMAKE_C_COMPILER={cc}',
        '-DCMAKE_C_FLAGS=-target arm64e-apple-ios27.0 -O2',
        '-DENABLE_PROGRAMS=OFF', '-DENABLE_TESTING=OFF', '-DUSE_SHARED_MBEDTLS_LIBRARY=OFF',
    ])
    run(['cmake', '--build', str(mbed_build), '--target', 'mbedcrypto', 'mbedx509', f'-j{ncpu}'])

    # 2. Build static apple_auth (core + store_core) + redwood_fp_enroll.o -> nezha-stored (arm64e)
    aa_build = work / 'aa-build-arm64e'
    run([
        'cmake', '-S', str(ROOT / 'apple-auth'), '-B', str(aa_build),
        '-DCMAKE_SYSTEM_NAME=iOS',
        '-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY',
        f'-DCMAKE_OSX_SYSROOT={sdk}',
        '-DCMAKE_OSX_ARCHITECTURES=arm64e',
        '-DCMAKE_OSX_DEPLOYMENT_TARGET=27.0',
        f'-DCMAKE_C_COMPILER={cc}',
        f'-DCMAKE_CXX_COMPILER={cxx}',
        '-DCMAKE_CXX_FLAGS=-target arm64e-apple-ios27.0 -O2',
        '-DBUILD_SHARED_LIBS=OFF',
        '-DAPPLE_AUTH_WITH_CLIENT=OFF',
        '-DAPPLE_AUTH_WITH_CURL=OFF',
        '-DAPPLE_AUTH_BUILD_EXAMPLES=OFF',
        f'-DMbedTLS_ROOT={mbed_build}',
        f'-DMbedTLS_INCLUDE_DIR={mbed_src / "include"}',
        f'-DMbedTLS_CRYPTO_LIBRARY={mbed_build / "library/libmbedcrypto.a"}',
        f'-DMbedTLS_X509_LIBRARY={mbed_build / "library/libmbedx509.a"}',
    ])
    run(['cmake', '--build', str(aa_build), f'-j{ncpu}'])

    store_core_o = work / 'store_core.o'
    run([
        cxx, '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk, '-O2',
        '-std=c++20', '-DAPPLE_AUTH_STATIC_DEFINE',
        f'-I{ROOT / "apple-auth/include"}', f'-I{aa_build / "include"}',
        f'-I{ROOT / "apple-auth/src"}', f'-I{mbed_src / "include"}',
        '-c', str(ROOT / 'apple-auth/src/store/core.cpp'), '-o', str(store_core_o),
    ])

    fp_enroll_o = work / 'redwood_fp_enroll.o'
    run([
        cxx, '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk, '-O2',
        '-std=c++20', '-Wall', '-Wextra', '-Werror',
        f'-I{ROOT / "userland"}', f'-I{mbed_src / "include"}',
        '-c', str(ROOT / 'userland/redwood_fp_enroll.cpp'), '-o', str(fp_enroll_o),
    ])

    stored_bin = out / 'nezha-stored'
    run([
        cxx, '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk, '-O2',
        '-std=c++20', '-fobjc-arc', '-ObjC++', '-DAPPLE_AUTH_STATIC_DEFINE',
        f'-I{ROOT / "apple-auth/include"}', f'-I{aa_build / "include"}',
        f'-I{ROOT / "userland"}', f'-I{mbed_src / "include"}',
        str(ROOT / 'userland/nezha-stored.mm'),
        str(aa_build / 'libapple_auth.a'),
        str(store_core_o),
        str(fp_enroll_o),
        str(mbed_build / 'library/libmbedcrypto.a'),
        str(mbed_build / 'library/libmbedx509.a'),
        '-framework', 'Foundation', '-framework', 'Security', '-framework', 'SystemConfiguration',
        '-o', str(stored_bin),
    ])
    run([
        'codesign', '--force', '--sign', '-', '--pagesize', '4096', '--digest-algorithm', 'sha256',
        '--identifier', 'org.unixnu.nezha.stored',
        '--entitlements', str(ROOT / 'userland/nezha-stored-entitlements.plist'),
        str(stored_bin),
    ])
    run(['codesign', '--verify', '--strict', str(stored_bin)])
    stored_raw = stored_bin.read_bytes()
    for tok in (b'/v1/fairplay/auto_enroll', b'/v1/fairplay/enroll_status', b'commerce/machine/authorize',
                b'com.apple.commcenter.xpc', b'kCUPolicySet', b'kCUPolicyKeyWiFiAllowed',
                b'com.apple.commcenter.ne.cellularusage', b'YlEtTtHlNesRBMal1CqRaA'):
        assert tok in stored_raw, f'nezha-stored missing {tok!r}'
    stored_otool = subprocess.check_output(['xcrun', 'otool', '-L', str(stored_bin)], text=True)
    assert 'PrivateFrameworks' not in stored_otool and '/var/jb' not in stored_otool

    # 2b. Build arm64e nezha-fpdec (Phase 3 /dev/hakios_fp zero-write registration + libunixnu-ldid offline fallback)
    fpdec_bin = out / 'nezha-fpdec'
    run([
        cc, '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk, '-O2',
        '-std=c11', f'-I{ROOT / "userland"}',
        str(ROOT / 'userland/redwood_fpdec.c'),
        '-o', str(fpdec_bin),
    ])
    run([
        'codesign', '--force', '--sign', '-', '--pagesize', '4096', '--digest-algorithm', 'sha256',
        '--identifier', 'org.unixnu.nezha.fpdec',
        '--entitlements', str(ROOT / 'userland/nezha-stored-entitlements.plist'),
        str(fpdec_bin),
    ])
    run(['codesign', '--verify', '--strict', str(fpdec_bin)])
    fpdec_raw = fpdec_bin.read_bytes()
    for tok in (b'/dev/hakios_fp', b'unixnu_ldid_sign_bundle', b'/private/var/nezha_store/fairplay'):
        assert tok in fpdec_raw, f'nezha-fpdec missing {tok!r}'
    fpdec_otool = subprocess.check_output(['xcrun', 'otool', '-L', str(fpdec_bin)], text=True)
    assert 'PrivateFrameworks' not in fpdec_otool and '/var/jb' not in fpdec_otool

    # 3. Clone pinned Unicorn 2.1.1 + WindySha/iOSStore and cross-compile pure-arm64 (non-PAC) nezha-nacd
    uc_src = clone_pinned('unicorn-2.1.1', 'https://github.com/unicorn-engine/unicorn.git', UNICORN_SHA, work)
    iosstore_src = clone_pinned('iOSStore', 'https://github.com/WindySha/iOSStore.git', IOSSTORE_SHA, work)
    patch_unicorn_ios_amfi_wx(uc_src)

    uc_build = work / 'unicorn-build-arm64'
    run([
        'cmake', '-S', str(uc_src), '-B', str(uc_build),
        '-DCMAKE_SYSTEM_NAME=iOS',
        '-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY',
        f'-DCMAKE_OSX_SYSROOT={sdk}',
        '-DCMAKE_OSX_ARCHITECTURES=arm64',
        '-DCMAKE_OSX_DEPLOYMENT_TARGET=27.0',
        f'-DCMAKE_C_COMPILER={cc}',
        f'-DCMAKE_CXX_COMPILER={cxx}',
        '-DCMAKE_C_FLAGS=-target arm64-apple-ios27.0 -O2 -DNEZHA_IOS_WX_JIT=1 -UHAVE_SPRR',
        '-DCMAKE_CXX_FLAGS=-target arm64-apple-ios27.0 -O2 -DNEZHA_IOS_WX_JIT=1 -UHAVE_SPRR',
        '-DUNICORN_ARCH=aarch64',
        '-DBUILD_SHARED_LIBS=OFF',
        '-DUNICORN_BUILD_TESTS=OFF',
        '-DUNICORN_INSTALL=OFF',
    ])
    if not (uc_build / 'config-host.mak').is_file():
        cfg_log = uc_build / 'config.log'
        if cfg_log.is_file():
            print('=== unicorn config.log ===\n' + cfg_log.read_text(errors='replace'), flush=True)
        raise RuntimeError('Unicorn qemu/configure failed to generate config-host.mak')
    run(['cmake', '--build', str(uc_build), '--target', 'bundling_target', f'-j{ncpu}'])
    libunicorn = uc_build / 'libunicorn.a'
    assert libunicorn.is_file()
    lipo_uc = subprocess.check_output(['lipo', '-info', str(libunicorn)], text=True)
    assert 'architecture: arm64' in lipo_uc and 'arm64e' not in lipo_uc, lipo_uc

    iosstore_cpp = iosstore_src / 'app/src/main/cpp'
    ipa_obj_dir = work / 'ipa_nac_obj'
    ipa_obj_dir.mkdir(parents=True, exist_ok=True)
    ipa_objs = []
    procs = []
    max_jobs = max(2, int(ncpu))
    for rel in IOSSTORE_SRCS:
        obj = ipa_obj_dir / (rel.replace('/', '_')[:-4] + '.o')
        ipa_objs.append(obj)
        p = subprocess.Popen([
            cxx, '-target', 'arm64-apple-ios27.0', '-isysroot', sdk,
            '-std=c++20', '-O2',
            f'-I{iosstore_cpp}', '-isystem', str(uc_src / 'include'),
            '-c', str(iosstore_cpp / rel), '-o', str(obj),
        ])
        procs.append((rel, p))
        if len(procs) >= max_jobs:
            r0, p0 = procs.pop(0)
            if p0.wait() != 0:
                raise RuntimeError(f'Failed compiling iOSStore/{r0}')
    for r0, p0 in procs:
        if p0.wait() != 0:
            raise RuntimeError(f'Failed compiling iOSStore/{r0}')

    libipa_nac = work / 'libipa_nac_ios.a'
    if libipa_nac.exists():
        libipa_nac.unlink()
    run([ar, 'rcs', str(libipa_nac), *[str(o) for o in ipa_objs]])
    run([ranlib, str(libipa_nac)])

    nacd_bin = out / 'nezha-nacd'
    run([
        cxx, '-target', 'arm64-apple-ios27.0', '-isysroot', sdk,
        '-std=c++20', '-O2', '-fobjc-arc', '-Wall', '-Wextra', '-Werror', '-Wno-deprecated-declarations',
        f'-I{ROOT / "userland"}', f'-I{iosstore_cpp}', '-isystem', str(uc_src / 'include'),
        str(ROOT / 'userland/nezha-nacd.mm'),
        str(libipa_nac),
        str(libunicorn),
        '-framework', 'Foundation', '-framework', 'CoreFoundation', '-framework', 'Security', '-lz', '-lpthread',
        '-o', str(nacd_bin),
    ])
    run([
        'codesign', '--force', '--sign', '-', '--pagesize', '4096', '--digest-algorithm', 'sha256',
        '--identifier', 'org.unixnu.nezha.nacd',
        '--entitlements', str(ROOT / 'userland/nezha-nacd-entitlements.plist'),
        str(nacd_bin),
    ])
    run(['codesign', '--verify', '--strict', str(nacd_bin)])

    nacd_file = subprocess.check_output(['file', str(nacd_bin)], text=True)
    assert 'arm64' in nacd_file and 'arm64e' not in nacd_file, nacd_file
    nacd_otool = subprocess.check_output(['xcrun', 'otool', '-L', str(nacd_bin)], text=True)
    assert 'PrivateFrameworks' not in nacd_otool and '/var/jb' not in nacd_otool
    nacd_raw = nacd_bin.read_bytes()
    for tok in (b'qualify/session', b'nac-sign', b'deviceActivation?device=MacOS',
                b'apns_identity.p12', b'--mint-apns', b'nezha-unicorn', b'Unicorn ARM64 selftest'):
        assert tok in nacd_raw, f'nezha-nacd missing {tok!r}'

    # Copy LaunchDaemon plists to output so packager receives exact tested plists
    shutil.copy2(ROOT / 'userland/org.unixnu.nezha.stored.plist', out / 'org.unixnu.nezha.stored.plist')
    shutil.copy2(ROOT / 'userland/org.unixnu.nezha.nacd.plist', out / 'org.unixnu.nezha.nacd.plist')

    # Run zero-VM host tests using the downloaded MbedTLS 3.6.3 source tree
    run([
        sys.executable, str(ROOT / 'ci/test_zerovm_account.py'),
        '--work', str(work / 'zerovm-account-test'),
        '--mbedtls-dir', str(mbed_src),
    ])

    report = dict(
        status='passed',
        stored_sha256=sha256_file(stored_bin),
        stored_bytes=stored_bin.stat().st_size,
        fpdec_sha256=sha256_file(fpdec_bin),
        fpdec_bytes=fpdec_bin.stat().st_size,
        nacd_sha256=sha256_file(nacd_bin),
        nacd_bytes=nacd_bin.stat().st_size,
        nacd_file_info=nacd_file.strip(),
        unicorn_sha=UNICORN_SHA,
        iosstore_sha=IOSSTORE_SHA,
        mbedtls_version=MBEDTLS_VER,
        amfi_wx_jit_patched=True,
        native_codesign_verified=True,
    )
    (out / 'zerovm-daemons-qualified.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print('BUILD_ZEROVM_DAEMONS_OK', json.dumps(report), flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
