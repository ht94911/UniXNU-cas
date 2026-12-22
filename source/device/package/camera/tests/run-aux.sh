#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# The private inputs remain outside the Git tree. Run in Ubuntu.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${OUT:?set OUT to an empty private build directory}"
: "${SMMU:?set SMMU to the ArmSmmu4K source directory}"
: "${FIXTURE:?set FIXTURE to the existing tests/camera-platform/kernel-fixture}"
: "${PROFILES:?set PROFILES to the local NZL1 directory}"
: "${AUX:?set AUX to an NZP1 file with a verified HPE v2 slot}"
: "${DPHY2:?set DPHY2 to the local PHY2 json}"
: "${DPHY4:?set DPHY4 to the local PHY4 json}"
mkdir -p "$OUT"
out=$(realpath "$OUT")
profiles=$(realpath "$PROFILES")
aux=$(realpath "$AUX")
common=(-I. -I../audio27/upstream -I../../../soc/kits -I"$SMMU" -std=gnu11 -Wall -Wextra -Werror
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
run_case() {
    local test=$1; shift
    local files=()
    for unit in "$@"; do
        if [[ $unit == */* ]]; then files+=("$unit"); else files+=("NezhaCamera$unit.c"); fi
    done
    gcc "${common[@]}" "tests/$test.c" "${files[@]}" -o "$out/$test"
    (cd "$profiles"; "$out/$test")
}
bash tests/check-native-headers.sh
run_case capture MainCapture Lens Rdi1080 Cci
run_case cci-clock Cci
gcc "${common[@]}" -ffunction-sections -Wl,--gc-sections tests/rear-delivery.c \
    NezhaCamera{FrameProbe,MainCapture,Camss1080,Lens,Rdi1080}.c -o "$out/rear-delivery"
ASAN_OPTIONS=quarantine_size_mb=16 "$out/rear-delivery"
gcc "${common[@]}" -ffunction-sections -Wl,--gc-sections tests/rear-dma.c NezhaCamera{Dma,Rdi1080,Lens}.c "$SMMU/ArmSmmu4K.c" -o "$out/rear-dma"
"$out/rear-dma"
gcc "${common[@]}" -ffunction-sections -Wl,--gc-sections tests/parked.c NezhaCameraOvx10500u.c -o "$out/parked"
"$out/parked"
run_case stop-rx Camss1080 Rdi1080
run_case aon
run_case lens Lens Rdi1080
run_case warm Lens Rdi1080
run_case secondary Secondary Lens LensBus LensPower Cci MainPins Rdi1080 ../audio27/upstream/GeniI2c.c
bash tests/run-tele-retain.sh
run_case lens-power LensPower Lens Rdi1080
run_case lens-bus LensBus Cci Lens Rdi1080 ../audio27/upstream/GeniI2c.c
run_case dphy-exposure Lens Rdi1080
run_case rear-exposure
gcc "${common[@]}" -ffunction-sections -Wl,--gc-sections tests/rear-ports.c \
    NezhaCamera{RearSession,Ovx10500u,Lens}.c -o "$out/rear-ports"
"$out/rear-ports"
run_case gpio-i2c Lens LensBus Cci Rdi1080 ../audio27/upstream/GeniI2c.c
run_case phy-votes Rpmh upstream/QcomRpmh.c
run_case secondary-pins MainPins
run_case camcc-lens Camcc Crm
gcc "${common[@]}" -ffunction-sections -Wl,--gc-sections tests/sibling.c NezhaCameraCaptureResources.c -o "$out/sibling"
"$out/sibling"
run_case flash Flash
run_case route
run_case qup Qup
gcc "${common[@]}" -Wno-unused-function tests/lens-rpmh.c NezhaCameraRpmh.c upstream/QcomRpmh.c -o "$out/lens-rpmh"
"$out/lens-rpmh"
gcc "${common[@]}" tests/aux.c NezhaCamera{AuxProfile,Lens,Rdi1080}.c -o "$out/aux"
"$out/aux" "$aux" tele2
TMPDIR="$out" python3 -B tests/dphy.py "$DPHY2" "$DPHY4"
# Use private assembly only in the private output tree.
printf '.section .rodata\n.balign 4096\n.global nz_aux_slots\nnz_aux_slots:\n.incbin "%s"\n.section .note.GNU-stack,"",@progbits\n' "$aux" > "$out/profile.S"
common+=(-I"$FIXTURE")
gcc "${common[@]}" -Dmemcpy=nezha_camera_test_memcpy -c NezhaCameraNativeDevice.c -o "$out/device.o"
units=("$out/device.o" NezhaCamera{Ovx10500u,Cci,AuxProfile,Lens,Rdi1080}.c tests/device.c -pthread)
gcc "${common[@]}" "${units[@]}" -o "$out/main"
gcc "${common[@]}" -DNZ_TEST_SLOTS "$out/profile.S" "${units[@]}" -ffunction-sections -Wl,--gc-sections \
    NezhaCamera{FrameProbe,MainCapture,Camss1080,RearSession}.c -o "$out/ports"
for mode in normal AF-readonly copy-service-failure copy-service-reopen;do
    "$out/main" "$mode" >"$out/$mode.log"
    tail -1 "$out/$mode.log"
done
for mode in route1 route2 route3 route4 route5 route6 route7 route8 route9 route10 route11 route12 route13 route14 route15 route16 route17 route18 route19 route20 route21 route22 route23 route24 route25 route26 route27;do
    "$out/ports" "$mode" >"$out/$mode.log"
    tail -1 "$out/$mode.log"
done
bash tests/run-receiver-irqs.sh
bash tests/run-rear-memory.sh
bash tests/run-rear-smmu.sh
