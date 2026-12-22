#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/.."
: "${OUT:?}" "${SMMU:?}"
out="$OUT/rear-smmu"
mkdir -p "$out"/{IOKit,sys}
printf 'extern "C" int printf(const char *,...);\n' >"$out/sys/systm.h"
cat > "$out/IOKit/IOLib.h" <<'EOF'
typedef unsigned long vm_offset_t;
typedef unsigned long vm_size_t;
typedef int IOReturn;
#define kIOReturnSuccess 0
extern "C" void IOSleep(unsigned);
EOF
g++ -I. -I"$SMMU" -I../../../soc/include -I../../../soc/kits -I"$out" -std=c++17 \
    -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    NezhaCameraNativeSmmu.cpp tests/rear-smmu.cpp -o "$out/test"
"$out/test"
