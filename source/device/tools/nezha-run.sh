#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# One unattended nezha iOS run from this PC (Git Bash), phone on the remote laptop (cmd.exe over SSH):
#   fastboot boot IMAGE -> iOS runs until nezha-reboot-after / panic reset -> Android -> pinfile rawread of
#   /data/unixnu/log.img -> tools/nezha_log.py -> RUNS_DIR/RUN_ID/{log.txt,diag.txt,frame-*.png}.
#
#   tools/nezha-run.sh RUN_ID BOOT_IMG [WAIT_SECONDS]
#
# WAIT_SECONDS: the image's nezha-reboot-after plus slack (default 900). Read-only on the phone: the only
# writes are the temporary /data/local/tmp/nezha-log.raw (deleted afterwards); no flash, no rawwrite.
# Every adb/fastboot call carries -s c7fea50c and the product is checked first (420f4b38 is never touched).
# REBOOT_AFTER=N: no kernel rebuild; WSL tools/nezha-log-image.sh makes a new payload/boot image with
#   nezha-reboot-after=N (other defaults unchanged) in C:/Users/Hua/NezhaTrials/RUN_ID and boots that; BOOT_IMG is then
#   ignored (pass "-"). EXTRA_ARGS="a=1 b=2" adds boot-args to that image. WAIT defaults to N + 300.
# From data-a-live tools/ios_test.sh (wait for Android, rawread, decode), adapted to the SSH laptop.
set -euo pipefail
export MSYS_NO_PATHCONV=1
RUN=$1 IMG=$2 WAIT=${3:-900}
SERIAL=c7fea50c
HOST=hua@192.168.8.113
KEY='C:\Users\Hua\.ssh\cas_laptop_ed25519'
PT='C:\Android\platform-tools'
REMOTE_DIR="C:/Users/Hua/NezhaTrials/$RUN"
ROOT=$(cd "$(dirname "$0")/.." && pwd)
RUNS=${RUNS_DIR:-/i/Code/UniXNU-nezha/runs}
OUT="$RUNS/$RUN"
EXT_REF=${LOG_EXTENTS:-}      # optional: the log-extents.json the image was built with
mkdir -p "$OUT"
if [[ -n ${REBOOT_AFTER:-} ]]; then
  [[ $REBOOT_AFTER =~ ^[0-9]+$ ]] || { echo "REBOOT_AFTER must be seconds" >&2; exit 2; }
  [[ -n ${3:-} ]] || WAIT=$((REBOOT_AFTER + 300))
  extra=(); for a in ${EXTRA_ARGS:-}; do extra+=(--arg "$a"); done
  wsl -d Ubuntu -- /home/hua/nezha-work/UniXNU-nezha/tools/nezha-log-image.sh "/mnt/c/Users/Hua/NezhaTrials/$RUN" "$REBOOT_AFTER" "${extra[@]}" | tail -2
  IMG="/c/Users/Hua/NezhaTrials/$RUN/boot.img"
fi

ssh_() { ssh -i "$KEY" -o IdentitiesOnly=yes -o BatchMode=yes -o ConnectTimeout=15 -o LogLevel=ERROR "$HOST" "$@"; }
adb_() { ssh_ "$PT\\adb.exe -s $SERIAL $*"; }
# Root shell on the phone: double quotes keep cmd.exe off > and |; the phone's sh sees su -c '...'.
su_()  { ssh_ "$PT\adb.exe -s $SERIAL shell \"su -c '$*'\""; }
# fastboot waits forever for a missing device, so every call has a time limit (FB_T seconds, default 60).
fb_()  { timeout "${FB_T:-60}" ssh -i "$KEY" -o IdentitiesOnly=yes -o BatchMode=yes -o ConnectTimeout=15 -o LogLevel=ERROR "$HOST" "$PT\\fastboot.exe -s $SERIAL $*"; }
fb_running() { ssh_ 'tasklist /FI "IMAGENAME eq fastboot.exe" /NH'; }
# LOCAL=1: phone on this PC. Same command strings, run through cmd.exe here; scp becomes cp.
if [[ -n ${LOCAL:-} ]]; then
  PT='C:\Users\Hua\platform-tools-latest\platform-tools'
  REMOTE_DIR="C:/Users/Hua/NezhaTrials/$RUN-local"
  ssh_() { case "$*" in *mkdir*) mkdir -p "$REMOTE_DIR" ;; *certutil*) echo; sha256sum "$REMOTE_DIR/boot.img" | cut -c1-64 ;; *) echo "LOCAL ssh_ unsupported: $*" >&2; return 1 ;; esac; }
  # adb/fastboot directly (cmd.exe would mangle the nested quotes); eval keeps the callers' quoting.
  adb_() { eval "\"/c/Users/Hua/platform-tools-latest/platform-tools/adb.exe\" -s $SERIAL $*"; }
  su_()  { "/c/Users/Hua/platform-tools-latest/platform-tools/adb.exe" -s $SERIAL shell "su -c '$*'"; }
  fb_()  { eval "timeout \"${FB_T:-60}\" \"/c/Users/Hua/platform-tools-latest/platform-tools/fastboot.exe\" -s $SERIAL $*"; }
  fb_running() { tasklist.exe /FI "IMAGENAME eq fastboot.exe" /NH; }
  scp() { local a=("$@"); local n=${#a[@]}; cp "${a[n-2]#$HOST:}" "${a[n-1]#$HOST:}"; }
fi
log()  { echo "[$(date +%H:%M:%S)] $*" | tee -a "$OUT/host.log"; }

# One run at a time, and no fastboot left over from an earlier run: a leftover `fastboot boot` takes the phone
# as soon as it enters fastboot and boots its own old image (wifi2-001 booted metal-009 that way, 2026-10-27).
LOCK=/tmp/nezha-run.lock
if ! mkdir "$LOCK" 2>/dev/null; then
  old=$(cat "$LOCK/pid" 2>/dev/null || true)
  if [[ -n $old ]] && kill -0 "$old" 2>/dev/null; then log "nezha-run.sh pid $old is still running: stop"; exit 1; fi
  rm -rf "$LOCK"; mkdir "$LOCK"
fi
echo $$ > "$LOCK/pid"
trap 'rm -rf "$LOCK"' EXIT
if [[ -z ${READ_ONLY:-} ]] && fb_running 2>/dev/null | tr -d '\r' | grep -qi '^fastboot'; then
  log "a fastboot.exe is already running (leftover from an earlier run?): stop, end it first"
  exit 1
fi

sha=$(sha256sum "$IMG" | cut -c1-64)
log "run $RUN image $IMG sha256 ${sha:0:12} wait ${WAIT}s"
ssh_ "if not exist \"${REMOTE_DIR//\//\\}\" mkdir \"${REMOTE_DIR//\//\\}\"" >/dev/null
scp -q -i "$KEY" -o IdentitiesOnly=yes -o BatchMode=yes -o LogLevel=ERROR "$IMG" "$HOST:$REMOTE_DIR/boot.img"
rsha=$(ssh_ "certutil -hashfile \"${REMOTE_DIR//\//\\}\\boot.img\" SHA256" | sed -n 2p | tr -d ' \r')
[[ $rsha == "$sha" ]] || { log "copy on the laptop has sha256 $rsha, expected $sha"; exit 1; }

if [[ -z ${READ_ONLY:-} ]]; then
# 1. Into fastboot (from Android, or already there).
state=$(adb_ get-state 2>/dev/null | tr -d '\r' || true)
if [[ $state == device ]]; then
  dev=$(adb_ shell getprop ro.product.device | tr -d '\r')
  [[ $dev == nezha ]] || { log "adb $SERIAL is '$dev', not nezha: stop"; exit 1; }
  # iOS writes log.img by the block list baked into the image: check it before booting, not only afterwards.
  ref=${EXT_REF:-$(dirname "$IMG")/log-extents.json}
  if [[ -f $ref ]]; then
    su_ /data/local/tmp/pinfile extents /data/unixnu/log.img --json | tr -d '\r' > "$OUT/log-extents-before.json"
    python -c 'import json,sys; a,b=(json.load(open(p))["extents"] for p in sys.argv[1:]); sys.exit(a!=b)' \
      "$(cygpath -w "$OUT/log-extents-before.json")" "$(cygpath -w "$ref")" || { log "log.img extents differ from $ref: stop, nothing booted"; exit 1; }
    log "log.img extents match $ref"
  fi
  log "Android up; adb reboot bootloader"
  adb_ reboot bootloader
fi
seen=
for i in $(seq 60); do
  fb_ devices 2>/dev/null | tr -d '\r' | grep -q "^$SERIAL" && { seen=1; break; }
  sleep 2
done
[[ -n $seen ]] || { log "$SERIAL never showed up in fastboot: stop"; exit 1; }
product=$(fb_ getvar product 2>&1 | tr -d '\r' | sed -n 's/^product: *//p' || true)
log "fastboot product '$product'"
[[ $product == nezha ]] || { log "fastboot $SERIAL product '$product' is not nezha: stop"; exit 1; }

# 2. Boot the image (temporary; nothing is flashed).
bootout=$(FB_T=300 fb_ boot "\"${REMOTE_DIR//\//\\}\\boot.img\"" 2>&1 | tr -d '\r') || true
echo "$bootout" | tee -a "$OUT/host.log"
grep -q '^Booting.*OKAY' <<<"$bootout" || { log "fastboot boot failed or timed out: stop"; exit 1; }
start=$(date +%s)
log "booted; waiting up to ${WAIT}s for Android"

# 3. Back in Android.
sleep 60
while :; do
  [[ $(adb_ shell getprop sys.boot_completed 2>/dev/null | tr -d '\r') == 1 ]] && break
  if (( $(date +%s) - start > WAIT )); then
    log "phone not back in Android after ${WAIT}s: probably stopped on a panic screen; needs a long press of power"
    exit 3
  fi
  sleep 10
done
log "back in Android after $(( $(date +%s) - start ))s"
sleep 15
fi
# adb right after boot can drop once; wait until the serial is a device again.
for i in $(seq 30); do [[ $(adb_ get-state 2>/dev/null | tr -d $'') == device ]] && break; sleep 5; done
[[ $(adb_ shell getprop ro.product.device | tr -d $'') == nezha ]] || { log "adb $SERIAL is not nezha: stop"; exit 1; }

# 4. Log file: same extents as recorded (if given), then a raw read (read only).
su_ /data/local/tmp/pinfile extents /data/unixnu/log.img --json | tr -d '\r' > "$OUT/log-extents-now.json"
if [[ -n $EXT_REF ]]; then
  python -c 'import json,sys; a,b=(json.load(open(p))["extents"] for p in sys.argv[1:]); sys.exit(a!=b)' \
    "$(cygpath -w "$OUT/log-extents-now.json")" "$(cygpath -w "$EXT_REF")" || { log "log.img extents changed: stop"; exit 1; }
fi
su_ '/data/local/tmp/pinfile rawread /data/unixnu/log.img $(readlink -f /dev/block/by-name/userdata) > /data/local/tmp/nezha-log.raw'
adb_ pull /data/local/tmp/nezha-log.raw "\"${REMOTE_DIR//\//\\}\\log.raw\"" | tr -d '\r' | tail -1
su_ rm -f /data/local/tmp/nezha-log.raw
scp -q -i "$KEY" -o IdentitiesOnly=yes -o BatchMode=yes -o LogLevel=ERROR "$HOST:$REMOTE_DIR/log.raw" "$OUT/log.raw"

# 5. Decode.
python -I "$(cygpath -w "$ROOT/tools/nezha_log.py")" "$(cygpath -w "$OUT/log.raw")" "$(cygpath -w "$OUT")" | tee -a "$OUT/host.log"
rm -f "$OUT/log.raw"
log "done: $OUT (RUNS.md row: $RUN | ${sha:0:12})"
