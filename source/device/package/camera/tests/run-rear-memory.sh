#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Host-only memory owner checks. No device or firmware required.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${OUT:?}" "${SMMU:?}"
adreno=$(realpath ../../../adreno)
out="$OUT/rear-memory"
mkdir -p "$out/IOKit"
cat > "$out/IOKit/IOTypes.h" <<'EOF'
#pragma once
#include <stdint.h>
typedef int32_t IOReturn;
#define kIOReturnSuccess 0
#define kIOReturnNoMemory ((IOReturn)0xe00002bd)
#define kIOReturnNoResources ((IOReturn)0xe00002be)
#define kIOReturnBadArgument ((IOReturn)0xe00002c2)
#define kIOReturnUnsupported ((IOReturn)0xe00002c7)
#define kIOReturnBusy ((IOReturn)0xe00002d5)
#define kIOReturnNotReady ((IOReturn)0xe00002d8)
EOF
cat > "$out/IOKit/IOLib.h" <<'EOF'
#include <cstdlib>
#include <cstring>
#define IONewData(type,count) new type[count]
#define IODeleteData(pointer,type,count) delete[]pointer
EOF
flags=(-fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror
       -I. -I"$SMMU" -I"$adreno" -I"$out")
objects=()
for src in "$SMMU"/ArmSmmu4K{,Context,Program,Streams}.c NezhaCamera{Dma,Rdi1080}.c; do
    obj="$out/$(basename "$src" .c).o"
    gcc -std=c11 "${flags[@]}" -c "$src" -o "$obj"
    objects+=("$obj")
done
g++ -std=c++17 "${flags[@]}" tests/rear-memory.cpp "${objects[@]}" -o "$out/test"
ASAN_OPTIONS=quarantine_size_mb=16 "$out/test"
