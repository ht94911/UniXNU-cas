#!/bin/bash
# Build pinfile as a static arm64 Android binary with the Linux NDK (r27c).
set -euo pipefail
cd "$(dirname "$0")"
NDK="${NDK:-/home/hua/nezha-work/ndk/android-ndk-r27c}"
T="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
"$T/clang" --target=aarch64-linux-android31 -static -O2 -Wall -Wextra -Werror -o pinfile pinfile.c
"$T/llvm-strip" pinfile
sha256sum pinfile
