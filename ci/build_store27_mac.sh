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
cmake -S "$MBED_SRC" -B "$WORK/mbed-build"   -DCMAKE_SYSTEM_NAME=iOS   -DCMAKE_OSX_SYSROOT="$SDK"   -DCMAKE_OSX_ARCHITECTURES=arm64e   -DCMAKE_OSX_DEPLOYMENT_TARGET=27.0   -DCMAKE_C_COMPILER="$CC"   -DCMAKE_C_FLAGS="-target arm64e-apple-ios27.0 -O2"   -DENABLE_PROGRAMS=OFF -DENABLE_TESTING=OFF -DUSE_SHARED_MBEDTLS_LIBRARY=OFF
cmake --build "$WORK/mbed-build" --target mbedcrypto mbedx509 -j"$(sysctl -n hw.ncpu)"

# 2. Build static apple_auth (core + store_core, with apple-auth-store-v1-md.patch already applied)
cmake -S "$ROOT/apple-auth" -B "$WORK/aa-build"   -DCMAKE_SYSTEM_NAME=iOS   -DCMAKE_OSX_SYSROOT="$SDK"   -DCMAKE_OSX_ARCHITECTURES=arm64e   -DCMAKE_OSX_DEPLOYMENT_TARGET=27.0   -DCMAKE_C_COMPILER="$CC"   -DCMAKE_CXX_COMPILER="$CXX"   -DCMAKE_CXX_FLAGS="-target arm64e-apple-ios27.0 -O2"   -DBUILD_SHARED_LIBS=OFF   -DAPPLE_AUTH_WITH_CLIENT=OFF   -DAPPLE_AUTH_WITH_CURL=OFF   -DAPPLE_AUTH_BUILD_EXAMPLES=OFF   -DMbedTLS_ROOT="$WORK/mbed-build"   -DMbedTLS_INCLUDE_DIR="$MBED_SRC/include"   -DMbedTLS_CRYPTO_LIBRARY="$WORK/mbed-build/library/libmbedcrypto.a"   -DMbedTLS_X509_LIBRARY="$WORK/mbed-build/library/libmbedx509.a"
cmake --build "$WORK/aa-build" -j"$(sysctl -n hw.ncpu)"

"$CXX" "${COMMON_FLAGS[@]}" -std=c++20 -DAPPLE_AUTH_STATIC_DEFINE -I"$ROOT/apple-auth/include" -I"$WORK/aa-build/include" -I"$ROOT/apple-auth/src" -I"$MBED_SRC/include" -c "$ROOT/apple-auth/src/store/core.cpp" -o "$WORK/store_core.o"
# 3. Compile unified nezha-stored (Anisette + Store AMD + kbsync + SAP /sign)
"$CXX" "${COMMON_FLAGS[@]}" -std=c++20 -fobjc-arc -ObjC++ -DAPPLE_AUTH_STATIC_DEFINE   -I"$ROOT/apple-auth/include" -I"$WORK/aa-build/include"   -I"$ROOT/userland"   "$ROOT/userland/nezha-stored.mm"   "$WORK/aa-build/libapple_auth.a"   "$WORK/store_core.o"   "$WORK/mbed-build/library/libmbedcrypto.a"   "$WORK/mbed-build/library/libmbedx509.a"   -framework Foundation -framework Security -framework SystemConfiguration   -o "$OUT/nezha-stored"

codesign --force --sign - --pagesize 4096 --digest-algorithm sha256   --identifier org.unixnu.nezha.stored   --entitlements "$ROOT/userland/nezha-stored-entitlements.plist"   "$OUT/nezha-stored"
codesign --verify --strict "$OUT/nezha-stored"

# 4. Compile libNezhaStore27.dylib (iOS 27 24A446 Store/Account + Stage 1 installd SINF bypass)
"$CC" "${COMMON_FLAGS[@]}" -dynamiclib -fobjc-arc   -install_name /usr/lib/libNezhaStore27.dylib   -I"$ROOT/userland"   "$ROOT/userland/libNezhaStore27.m"   -framework Foundation -framework Security   -o "$OUT/libNezhaStore27.dylib"

codesign --force --sign - --pagesize 4096 --digest-algorithm sha256   --identifier org.unixnu.nezha.store27   "$OUT/libNezhaStore27.dylib"
codesign --verify --strict "$OUT/libNezhaStore27.dylib"

# 5. Audit linkages (no /var/jb or private framework hard links)
echo "=== otool -L nezha-stored ==="
xcrun otool -L "$OUT/nezha-stored"
echo "=== otool -L libNezhaStore27.dylib ==="
xcrun otool -L "$OUT/libNezhaStore27.dylib"
! xcrun otool -L "$OUT/nezha-stored" "$OUT/libNezhaStore27.dylib" | grep -q '/var/jb'
echo "BUILD OK: $OUT/nezha-stored & $OUT/libNezhaStore27.dylib"
