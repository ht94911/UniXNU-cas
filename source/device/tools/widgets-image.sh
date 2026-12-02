#!/usr/bin/env bash
# Widget-only trial based on tested 018A. Local build only; never operates a phone.
set -euo pipefail
W=/home/hua/nezha-work
# 002 tests the existing upstream no-passcode AKS state; 001 stays reproducible.
trial=${1:-001}
extra=()
apps=Weather,Maps,MobileNotes,MobileCal,News
migration=1
case "$trial" in
  001) tag=w001 ;;
  002) tag=w002; extra+=(--arg sheng-aks-sls=3) ;;
  003) tag=w003; apps=remaining; migration=2; extra+=(--arg sheng-aks-sls=3) ;;
  *) echo 'usage: widgets-image.sh [001|002|003]' >&2; exit 2 ;;
esac
D=/mnt/c/Users/Hua/NezhaTrials/n5-widgets-$trial
[[ ! -e $D ]] || { echo 'trial directory already exists; preserve it and choose another run' >&2; exit 1; }
G=$W/private/gpu-userland/n5-metal-018
export NEZHA_OUT_ROOT=$W/out-widgets
export NEZHA_CONFIG=$W/private/widgets.local.toml
export NEZHA_TRUST=$G/owner-trust.bundle
export NEZHA_GPU_ADDON=$G/metal-wallpaper-018.ngpu
export NEZHA_IPSW_CACHE=$W/UniXNU/out/ipsw/21H461
mkdir -p "$D/in"
cp "$W/private/data/data-extents.json" "$D/in/"
cp "$W/private/log/log-extents.json" "$D/in/"
cp "$W/private/root/root-extents.json" "$D/in/extents.json"
cd "$W/wt-widgets"
# Human keeps the system running and reboots manually; no timed or panic reset.
# Keep the existing migration generation and Data; never reset either.
flock /home/hua/cas-work/.build.lock tools/n3-payload.sh \
  --data "$D/in/data-extents.json" --persist 2 --skip-setup --phone-ui \
  --log "$D/in/log-extents.json" --menu-timeout 5 \
  --arg nezha-cpufreq=3 --arg nezha-battery=2 --arg nezha-volup-home=2 \
  --arg nezha-log=3 --arg nezha-log-fb=30 --arg nezha-panic-reset=0 \
  --arg nezha-reboot-after=0 --arg nezha_gpu_metal=1 --arg sheng-vsync=120 \
  --arg nezha-build-tag="$tag" --arg sheng-staged-apps=1 \
  --arg nezha-apps="$apps" --arg nezha-mig="$migration" \
  "${extra[@]}" "$D/in/extents.json" "$D"
cp "$D/in/data-extents.json" "$D/in/log-extents.json" "$D/"
