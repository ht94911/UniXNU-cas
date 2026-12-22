#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Native XNU builds all C++ camera translation units as gnu++2b.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${SMMU:?set SMMU to the ArmSmmu4K directory}"
for src in NezhaCameraNative{Memory,Capture,Irq,Rpmh,Smmu,Gcc}.h; do
    printf '#include "%s"\n' "$src" | clang++ -std=gnu++2b -target arm64e-apple-ios \
        -ffreestanding -fno-exceptions -fno-rtti -Wall -Wextra -Werror -I. -I"$SMMU" \
        -I../audio27/upstream -I../../../soc/include -I../../../soc/kits -fsyntax-only -xc++ -
done
echo "PASS six C++23 arm64e camera header trees"
