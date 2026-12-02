#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# N3 boot image from the phone's `pinfile extents /data/unixnu/root.img --json` output.
#
#   tools/n3-payload.sh [--cpus1] [--skip-setup] [--data DATA_EXTENTS_JSON --persist 1|2] [--log LOG_EXTENTS_JSON] [--phone-ui] [--arg NAME=VALUE]... EXTENTS_JSON OUT_DIR
#
# Steps: root-extents.py (map cut at the root image size) -> trust cache bundle (once) ->
# UNIXNU_ADT_CHOSEN=... unixnu payload --trust-cache --data-ramdisk -> nezha_bootimg.py -> OUT_DIR/boot.img.
# Uses the kernel already built by `./unixnu build kernel`; nothing touches the phone.
# --cpus1: single-core fallback (adds cpus=1), no kernel rebuild.
# --data/--persist (N5): Data store file /data/unixnu/data.img, sheng-data-persist=1 (read only) or 2 (write).
# --log (N5): log file /data/unixnu/log.img (unixnu-log-extents; the kernel writes it with nezha-log=N).
# --menu-timeout N (or NEZHA_MENU_TIMEOUT): menu countdown to iPadOS (board.toml default 5; -1 waits for a key).
# The menu Restart entry is retitled "Reboot to Android" (fastboot boot is one-shot, so a reset returns to Android).
# --skip-setup: Data seed data-skip-setup.dbr (upstream seed-data-skip-setup.py preferences, same Data volume UUID).
# --phone-ui: iPhone interface (cas ph-001 method): UNIXNU_ADT_OVERLAY=configs/phone-ui.adt.toml (iPhone 13 mini identity),
#   offline-legacy-unit-scale=3 (1200x2608 -> 400x869 points), NEZHA_DATA_RESET=1 adds sheng-data-reset=1 once (drops Data pages kept under the iPad identity);
#   side-effect fixes from UniXNU-myron: sheng-gpu-addon=1 with the wallpaper addon (NEZHA_GPU_ADDON, default
#   private/phone-ui/wallpaper.ngpu from scripts/nezha-wallpaper-addon.py), myron-dp-none=1 (also gates the poster directories), and
#   com.apple.nearbyd,com.apple.PerfPowerServices added to sheng-disable-jobs.
# NEZHA_OUT_ROOT: framework output root (default $FW/out; the n5-data build uses its own).
set -euo pipefail

DEV=$(cd "$(dirname "$0")/.." && pwd)
WORK=${NEZHA_WORK:-/home/hua/nezha-work}
FW=$WORK/UniXNU
OUT_ROOT=${NEZHA_OUT_ROOT:-$FW/out}
OUT=$OUT_ROOT/nezha/ipados-17.7.11-21H461/nezha
ROOT_IMG=${NEZHA_ROOT_IMAGE:-$WORK/private/root/userdata-root.img}
SEED=$WORK/private/data-seed/data.dbr
extra=()
data=()
log=()
persist=0
phone=0
menu_timeout=${NEZHA_MENU_TIMEOUT:-}
while [[ $# -gt 2 ]]; do
  case $1 in
    --cpus1) extra+=(--kernel-arg cpus=1); shift ;;
    --skip-setup) SEED=$WORK/private/data-seed/data-skip-setup.dbr; shift ;;
    --arg) extra+=(--kernel-arg "$2"); shift 2 ;;
    --data) data=(--data "$(realpath "$2")"); shift 2 ;;
    --persist) persist=$2; shift 2 ;;
    --menu-timeout) menu_timeout=$2; shift 2 ;;
    --log) log=(--log "$(realpath "$2")"); shift 2 ;;
    --phone-ui) export UNIXNU_ADT_OVERLAY=$DEV/configs/phone-ui.adt.toml
      extra+=(--kernel-arg offline-legacy-unit-scale=3
              --kernel-arg sheng-gpu-addon=1 --kernel-arg myron-dp-none=1
              --kernel-arg sheng-lite=1 --kernel-arg sheng-disable-jobs=com.apple.nearbyd,com.apple.PerfPowerServices,com.apple.routined)
      NEZHA_GPU_ADDON=${NEZHA_GPU_ADDON:-$WORK/private/phone-ui/wallpaper.ngpu}; phone=1; shift ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
# --phone-ui: load-based cpufreq (nezha-cpufreq=3) in place of any other level; n5-ui-004 reached 91 C at the top level during the
# PosterBoard crash loop. NEZHA_PHONE_CPUFREQ overrides it.
if [[ $phone == 1 ]]; then
  [[ ${NEZHA_DATA_RESET:-0} == 1 ]] && extra+=(--kernel-arg sheng-data-reset=1)
  for i in "${!extra[@]}"; do [[ ${extra[$i]} == nezha-cpufreq=* ]] && extra[$i]=nezha-cpufreq=${NEZHA_PHONE_CPUFREQ:-3}; done
  [[ " ${extra[*]} " == *" nezha-cpufreq="* ]] || extra+=(--kernel-arg nezha-cpufreq=${NEZHA_PHONE_CPUFREQ:-3})
fi
[[ $# -eq 2 ]] || { sed -n '3,10p' "$0" >&2; exit 2; }
EXTENTS=$(realpath "$1"); DEST=$(realpath -m "$2"); mkdir -p "$DEST"

export PATH="$HOME/.local/bin:$PATH"
[[ -f $OUT/kernel/kernel.macho ]] || { echo "no kernel: run ./unixnu build kernel" >&2; exit 1; }
root_bytes=$(stat -c %s "$ROOT_IMG")

# 1. Extent map -> /chosen properties (refuses holes, overlaps, out-of-partition runs, short files).
if [[ ${#data[@]} -gt 0 ]]; then
  [[ $persist == 1 || $persist == 2 ]] || { echo "--data needs --persist 1|2" >&2; exit 2; }
  seed_bytes=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["bytes"])' "${SEED%.dbr}.json" 2>/dev/null || echo $((4 << 30)))
  data+=(--data-seed-bytes "$seed_bytes")
  extra+=(--kernel-arg "sheng-data-persist=$persist")
fi
python3 "$DEV/tools/root-extents.py" "$EXTENTS" --out "$DEST/root.adt.json" --root-bytes "$root_bytes" "${data[@]}" "${log[@]}"

# 2. Original trust caches (built once in the tree).
TRUST=$OUT/tree/build/original-static-system-trust/original-static-system.bundle
[[ -f $TRUST ]] || python3 "$OUT/tree/scripts/nezha-original-system-trust.py"
# n5-metal: NEZHA_TRUST (owner trust bundle with the plugin's module in front) and NEZHA_GPU_ADDON (make-gpu-addon.py file).
[[ -n ${NEZHA_TRUST:-} ]] && extra+=(--owner-trust-cache "$NEZHA_TRUST")
[[ -n ${NEZHA_GPU_ADDON:-} ]] && extra+=(--gpu-addon "$NEZHA_GPU_ADDON")

# 3. Payload with the extent map, trust cache and RAM Data seed.
cd "$FW"
export GITHUB_TOKEN="${GITHUB_TOKEN:-$(cat /home/hua/cas-work/private/github-token 2>/dev/null || true)}"
UNIXNU_OUT="$OUT_ROOT" UNIXNU_ADT_CHOSEN="$DEST/root.adt.json" ./unixnu payload -D "$DEV" ${NEZHA_CONFIG:+--config "$NEZHA_CONFIG"} --trust-cache "$TRUST" --data-ramdisk "$SEED" "${extra[@]}"
cp "$OUT/payload/payload.img" "$DEST/payload.img"
# Menu: countdown override and the Android wording of Restart, edited in the payload FAT.
[[ -z $menu_timeout || $menu_timeout =~ ^-?[0-9]+$ ]] || { echo "bad --menu-timeout $menu_timeout" >&2; exit 2; }
mtype -i "$DEST/payload.img" ::/EFI/UniXNU/unixnu.toml | tr -d '\r' > "$DEST/unixnu.toml"
sed -i 's/^title = "Restart"$/title = "Reboot to Android"/' "$DEST/unixnu.toml"
[[ -n $menu_timeout ]] && sed -i "0,/^timeout = /s/^timeout = .*/timeout = $menu_timeout/" "$DEST/unixnu.toml"
mcopy -o -i "$DEST/payload.img" "$DEST/unixnu.toml" ::/EFI/UniXNU/unixnu.toml
echo "menu: $(grep -m1 '^timeout = ' "$DEST/unixnu.toml"), default xnu"
cp "$OUT/payload/payload.json" "$DEST/payload.json"
# The menu edit above changes the FAT image after unixnu wrote its manifest.
# Describe the final payload that will actually be embedded in boot.img.
python3 - "$DEST/payload.img" "$DEST/payload.json" <<'PYMETA'
import hashlib, json, sys
from pathlib import Path
payload, path = map(Path, sys.argv[1:])
meta = json.loads(path.read_text())
data = payload.read_bytes()
meta['payload_sha256'] = hashlib.sha256(data).hexdigest()
meta['payload_bytes'] = len(data)
if len(meta['kernel_args'].encode()) > 1000:
    raise SystemExit('kernel arguments exceed 1000 bytes')
if len(data) > 144 * 1024 * 1024:
    raise SystemExit('payload exceeds 144 MiB')
path.write_text(json.dumps(meta, indent=2) + '\n')
PYMETA


# 4. Header v4 boot image (BootShim + FD + embedded payload).
python3 "$DEV/scripts/nezha_bootimg.py" --uefi "$WORK/uefi-nezha" --toolchain "$OUT/toolchain" \
  --fd "$WORK/uefi-nezha/Build/nezhaPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd" \
  --payload "$DEST/payload.img" --out "$DEST/boot.img"
cp "$EXTENTS" "$DEST/extents.json"
printf "seed=%s\nadt_overlay=%s\n" "$(basename "$SEED")" "${UNIXNU_ADT_OVERLAY:-none}" > "$DEST/variant.txt"
[[ ${#data[@]} -gt 0 ]] && cp "${data[1]}" "$DEST/data-extents.json"
[[ ${#log[@]} -gt 0 ]] && cp "${log[1]}" "$DEST/log-extents.json"
sha256sum "$DEST/boot.img" | tee "$DEST/boot.img.sha256"
