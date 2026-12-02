#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Standard N5 unattended-run boot image (log file + resets) from an already built kernel; payload only, no kernel rebuild.
#
#   tools/nezha-log-image.sh OUT_DIR [REBOOT_AFTER] [--arg NAME=VALUE]...
#
# Defaults (every N5 line, coordinator 2026-10-27): nezha-log=3 nezha-log-fb=30 nezha-panic-reset=5 nezha-reboot-after=180,
# nezha-cpufreq=2 nezha-battery=2 nezha-volup-home=2, Data read-only (sheng-data-persist=1).
# Menu: 5 s countdown to iPadOS (NEZHA_MENU_TIMEOUT=N to change, -1 waits for a key); any key stops it.
# iPhone interface and Setup skipped by default (human, 2026-10-27): --skip-setup --phone-ui; NEZHA_PHONE_UI=0 gives the iPad
# interface with the Hello seed. NEZHA_DATA_RESET=1 once after switching identity on a persistent Data store.
# Env: NEZHA_OUT_ROOT / NEZHA_CONFIG (kernel output and config, default out-log), NEZHA_PERSIST (1 or 2).
# Inputs: private/root/root-extents.json, private/data/data-extents.json, private/log/log-extents.json.
set -euo pipefail
DEV=$(cd "$(dirname "$0")/.." && pwd)
WORK=${NEZHA_WORK:-/home/hua/nezha-work}
DEST=$1; shift
REBOOT=180
if [[ $# -gt 0 && $1 != --* ]]; then REBOOT=$1; shift; fi
export NEZHA_OUT_ROOT=${NEZHA_OUT_ROOT:-$WORK/out-log} NEZHA_CONFIG=${NEZHA_CONFIG:-$WORK/n5-log.local.toml}
ui=(--skip-setup --phone-ui)
[[ ${NEZHA_PHONE_UI:-1} == 0 ]] && ui=()
exec flock /home/hua/cas-work/.build.lock "$DEV/tools/n3-payload.sh" \
  --data "$WORK/private/data/data-extents.json" --persist "${NEZHA_PERSIST:-1}" "${ui[@]}" --log "$WORK/private/log/log-extents.json" \
  --menu-timeout "${NEZHA_MENU_TIMEOUT:-5}" --arg nezha-cpufreq=2 --arg nezha-battery=2 --arg nezha-volup-home=2 \
  --arg nezha-log=3 --arg nezha-log-fb=30 --arg nezha-panic-reset=5 --arg nezha-reboot-after="$REBOOT" \
  "$@" "$WORK/private/root/root-extents.json" "$DEST"
