#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-$ROOT/out-arm64e}"
WORK="${RUNNER_TEMP:-$ROOT/build-tmp}/store27-work"
mkdir -p "$OUT" "$WORK"

SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
CC="$(xcrun --sdk iphoneos --find clang)"
CXX="$(xcrun --sdk iphoneos --find clang++)"
AR="$(xcrun --sdk iphoneos --find ar)"
COMMON_FLAGS=(-target arm64e-apple-ios27.0 -isysroot "$SDK" -O2)

# 1. Build static MbedTLS 3.6.3 (mbedcrypto + mbedx509) for arm64e-apple-ios27.0
MBED_SRC="$WORK/mbedtls-3.6.3"
if [ ! -d "$MBED_SRC" ]; then
  curl -sSL https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.3/mbedtls-3.6.3.tar.bz2 | tar -xj -C "$WORK"
fi
cmake -S "$MBED_SRC" -B "$WORK/mbed-build" \
  -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT="$SDK" \
  -DCMAKE_OSX_ARCHITECTURES=arm64e \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=27.0 \
  -DCMAKE_C_COMPILER="$CC" \
  -DCMAKE_C_FLAGS="-target arm64e-apple-ios27.0 -O2" \
  -DENABLE_PROGRAMS=OFF -DENABLE_TESTING=OFF -DUSE_SHARED_MBEDTLS_LIBRARY=OFF
cmake --build "$WORK/mbed-build" --target mbedcrypto mbedx509 -j"$(sysctl -n hw.ncpu)"

# 2. Build static apple_auth (core + store_core)
cmake -S "$ROOT/apple-auth" -B "$WORK/aa-build" \
  -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT="$SDK" \
  -DCMAKE_OSX_ARCHITECTURES=arm64e \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=27.0 \
  -DCMAKE_C_COMPILER="$CC" \
  -DCMAKE_CXX_COMPILER="$CXX" \
  -DCMAKE_CXX_FLAGS="-target arm64e-apple-ios27.0 -O2" \
  -DBUILD_SHARED_LIBS=OFF \
  -DAPPLE_AUTH_WITH_CLIENT=OFF \
  -DAPPLE_AUTH_WITH_CURL=OFF \
  -DAPPLE_AUTH_BUILD_EXAMPLES=OFF \
  -DMbedTLS_ROOT="$WORK/mbed-build" \
  -DMbedTLS_INCLUDE_DIR="$MBED_SRC/include" \
  -DMbedTLS_CRYPTO_LIBRARY="$WORK/mbed-build/library/libmbedcrypto.a" \
  -DMbedTLS_X509_LIBRARY="$WORK/mbed-build/library/libmbedx509.a"
cmake --build "$WORK/aa-build" -j"$(sysctl -n hw.ncpu)"

"$CXX" "${COMMON_FLAGS[@]}" -std=c++20 -DAPPLE_AUTH_STATIC_DEFINE \
  -I"$ROOT/apple-auth/include" -I"$WORK/aa-build/include" -I"$ROOT/apple-auth/src" -I"$MBED_SRC/include" \
  -c "$ROOT/apple-auth/src/store/core.cpp" -o "$WORK/store_core.o"

# 3. Compile unified nezha-stored
"$CXX" "${COMMON_FLAGS[@]}" -std=c++20 -fobjc-arc -ObjC++ -DAPPLE_AUTH_STATIC_DEFINE \
  -I"$ROOT/apple-auth/include" -I"$WORK/aa-build/include" \
  -I"$ROOT/userland" \
  "$ROOT/userland/nezha-stored.mm" \
  "$WORK/aa-build/libapple_auth.a" \
  "$WORK/store_core.o" \
  "$WORK/mbed-build/library/libmbedcrypto.a" \
  "$WORK/mbed-build/library/libmbedx509.a" \
  -framework Foundation -framework Security -framework SystemConfiguration \
  -o "$OUT/nezha-stored"

codesign --force --sign - --pagesize 4096 --digest-algorithm sha256 \
  --identifier org.unixnu.nezha.stored \
  --entitlements "$ROOT/userland/nezha-stored-entitlements.plist" \
  "$OUT/nezha-stored"
codesign --verify --strict "$OUT/nezha-stored"

# 4. Compile nezha-fpdec (pure-C FairPlay cryptid=1 decryptor + in-process libunixnu-ldid resign)
"$CC" "${COMMON_FLAGS[@]}" -std=c11 -I"$ROOT/userland" \
  "$ROOT/userland/redwood_fpdec.c" \
  -o "$OUT/nezha-fpdec"

codesign --force --sign - --pagesize 4096 --digest-algorithm sha256 \
  --identifier org.unixnu.nezha.fpdec \
  --entitlements "$ROOT/userland/nezha-stored-entitlements.plist" \
  "$OUT/nezha-fpdec"
codesign --verify --strict "$OUT/nezha-fpdec"

# 5. Generate libxpc / libsystem_kernel private symbol stub .tbd for dyld __interpose
cat > "$WORK/libxpc_interpose_stub.tbd" <<'EOF'
--- !tapi-tbd
tbd-version:     4
targets:         [ arm64e-ios ]
install-name:    '/usr/lib/system/libxpc.dylib'
exports:
  - targets:         [ arm64e-ios ]
    symbols:         [ _bootstrap_look_up, _bootstrap_look_up2, _bootstrap_check_in, _xpc_connection_create_mach_service, _xpc_connection_create, _xpc_connection_set_target_queue, _xpc_get_type, __xpc_type_connection ]
...
EOF

cat > "$WORK/libsysk_ptrace_stub.tbd" <<'EOF'
--- !tapi-tbd
tbd-version:     4
targets:         [ arm64e-ios ]
install-name:    '/usr/lib/system/libsystem_kernel.dylib'
exports:
  - targets:         [ arm64e-ios ]
    symbols:         [ _ptrace ]
...
EOF

# 6. Compile libNezhaStore27.dylib (preserving exact ee5beaa interpose flags + Stage 2 installd 80% hook)
"$CC" "${COMMON_FLAGS[@]}" -dynamiclib -fobjc-arc -Wl,-not_for_dyld_shared_cache \
  -DNEZHA_HAVE_INTERPOSE_BS1=1 \
  -DNEZHA_HAVE_INTERPOSE_BS2=1 \
  -DNEZHA_HAVE_INTERPOSE_XPC_MACH=1 \
  -install_name /usr/lib/libNezhaStore27.dylib \
  -I"$ROOT/userland" \
  "$ROOT/userland/libNezhaStore27.m" \
  "$WORK/libxpc_interpose_stub.tbd" \
  -framework Foundation -framework Security \
  -o "$OUT/libNezhaStore27.dylib"

echo "=== __interpose section check ==="
xcrun otool -l "$OUT/libNezhaStore27.dylib" | grep -A4 -E 'sectname __interpose'

codesign --force --sign - --pagesize 4096 --digest-algorithm sha256 \
  --identifier org.unixnu.nezha.store27 \
  "$OUT/libNezhaStore27.dylib"
codesign --verify --strict "$OUT/libNezhaStore27.dylib"

# Native APNs is isolated from the verified Store27 interpose library.
"$CC" "${COMMON_FLAGS[@]}" -dynamiclib -fobjc-arc -Wl,-not_for_dyld_shared_cache \
  -install_name /usr/lib/libNezhaAPNS27.dylib -I"$ROOT/userland" \
  "$ROOT/userland/libNezhaAPNS27.m" -framework Foundation -framework Security \
  -o "$OUT/libNezhaAPNS27.dylib"
codesign --force --sign - --pagesize 4096 --digest-algorithm sha256 \
  --identifier org.unixnu.nezha.apns27 "$OUT/libNezhaAPNS27.dylib"
codesign --verify --strict "$OUT/libNezhaAPNS27.dylib"

# 7. Compile Stage 2 one-time arm64e enrollment relay helper (libinproc_fpd.dylib + e2e_arm64e_wait)
"$CC" "${COMMON_FLAGS[@]}" -dynamiclib -Os -Wall -Wextra \
  -install_name /usr/libexec/libinproc_fpd.dylib \
  -Wl,-not_for_dyld_shared_cache \
  "$ROOT/userland/libinproc_fpd.c" \
  "$WORK/libxpc_interpose_stub.tbd" \
  -Wl,-U,_ptrace \
  -Wl,-U,_SecTaskCreateWithAuditToken -Wl,-U,_SecTaskCopyValueForEntitlement -Wl,-U,_proc_pidpath \
  -framework CoreFoundation -framework IOKit -framework Security \
  -o "$OUT/libinproc_fpd.dylib"

codesign --force --sign - --pagesize 4096 --digest-algorithm sha256 \
  --identifier org.unixnu.nezha.inprocfpd \
  "$OUT/libinproc_fpd.dylib"
codesign --verify --strict "$OUT/libinproc_fpd.dylib"

"$CC" "${COMMON_FLAGS[@]}" -fobjc-arc \
  "$ROOT/userland/e2e_arm64e_wait.m" \
  "$OUT/libinproc_fpd.dylib" \
  -framework Foundation \
  -o "$OUT/e2e_arm64e_wait"

codesign --force --sign - --pagesize 4096 --digest-algorithm sha256 \
  --identifier org.unixnu.nezha.e2ewait \
  --entitlements "$ROOT/userland/e2e-wait-entitlements.plist" \
  "$OUT/e2e_arm64e_wait"
codesign --verify --strict "$OUT/e2e_arm64e_wait"

# 8. Export public iPhoneOS SDK .tbd symbol names for local VM stub generation
python3 - "$SDK" "$OUT/iphoneos27-tbd-exports.json" <<'PYEOF'
import glob, json, re, sys
from pathlib import Path
sdk, out_p = sys.argv[1], sys.argv[2]
exports, objc_cls = set(), set()
for tf in glob.glob(f"{sdk}/**/*.tbd", recursive=True):
    txt = Path(tf).read_text(errors="ignore")
    exports.update(re.findall(r"_[A-Za-z0-9_$]+", txt))
    for m in re.findall(r"objc-classes:\s*\[([^\]]+)\]", txt, re.S):
        objc_cls.update(re.findall(r"[A-Za-z0-9_]+", m))
fw_tbds = {}
for fw in ("CoreFoundation", "Foundation", "Security", "IOKit"):
    p = Path(f"{sdk}/System/Library/Frameworks/{fw}.framework/{fw}.tbd")
    if p.exists():
        fw_tbds[fw] = p.read_text(errors="ignore")
Path(out_p).write_text(json.dumps({
    "exports": sorted(exports),
    "objc_cls": sorted(objc_cls),
    "fw_tbds": fw_tbds,
}), encoding="utf-8")
print(f"Exported SDK tbd symbols: {len(exports)} exports, {len(objc_cls)} classes")
PYEOF

echo "=== otool -L all Stage 2 binaries ==="
xcrun otool -L "$OUT/nezha-stored" "$OUT/nezha-fpdec" "$OUT/libNezhaStore27.dylib" "$OUT/libinproc_fpd.dylib" "$OUT/e2e_arm64e_wait"
! xcrun otool -L "$OUT/nezha-stored" "$OUT/nezha-fpdec" "$OUT/libNezhaStore27.dylib" "$OUT/libinproc_fpd.dylib" "$OUT/e2e_arm64e_wait" | grep -q '/var/jb'
echo "BUILD OK: Stage 2 userland suite complete"
