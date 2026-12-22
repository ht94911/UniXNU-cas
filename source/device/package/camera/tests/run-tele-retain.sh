#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/.."
: "${OUT:?}" "${PROFILES:?}" "${SMMU:?}"
args=()
for f in read read_byte write_word write_byte write_burst;do
    args+=("-Wl,--wrap=nezha_camera_cci_$f")
done
gcc -I. -I../audio27/upstream -I../../../soc/kits -I"$SMMU" -std=gnu11 -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-sanitize-recover=all tests/tele-retain.c \
    NezhaCamera{Secondary,Lens,LensBus,LensPower,Cci,MainPins,Rdi1080}.c ../audio27/upstream/GeniI2c.c \
    "${args[@]}" -o "$OUT/tele-retain"
(cd "$PROFILES"; "$OUT/tele-retain")
