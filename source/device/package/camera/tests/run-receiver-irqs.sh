#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# CPU-only fixture. Do not attach a real interrupt or map a peripheral.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${FIXTURE:?set FIXTURE to the existing camera-platform/kernel-fixture directory}"
: "${OUT:?set OUT to a private build directory}"
fixture=$(realpath "$FIXTURE"/../irq-fixture)
out="$OUT"/receiver-irqs
mkdir -p "$out"/{IOKit,sys}
printf '#include <stdio.h>\n' > "$out"/sys/systm.h
cat > "$out"/IOKit/IOLib.h <<'EOF'
typedef int IOReturn;
#define kIOReturnSuccess 0
extern "C" void IOSleep(unsigned);
extern "C" void IODelay(unsigned);
EOF
flags=(-I. -I"$fixture" -I"$out" -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
objects=()
for unit in IrqQueue Camss1080 Rdi1080; do
    gcc "${flags[@]}" -c "NezhaCamera$unit.c" -o "$out/$unit.o"
    objects+=("$out/$unit.o")
done
g++ -std=c++17 "${flags[@]}" NezhaCameraNativeIrq.cpp tests/receivers.cpp "${objects[@]}" -o "$out/check"
"$out/check"
