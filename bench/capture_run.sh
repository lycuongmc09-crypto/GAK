#!/usr/bin/env bash
# capture_run.sh — record one benchmark run of the GAK frame generator on a device.
#
# Usage: capture_run.sh <mode:off|passthrough|blend|flow> <duration_sec> <pkg> [outdir]
#
# Notes:
#   * The app does NOT expose an adb broadcast to switch mode. This script only
#     records the mode you tell it; select the matching mode manually in the app
#     (and start the overlay) BEFORE launching this script.
#   * Works with non-root adb. Every optional probe degrades to an empty/NA file.
set -euo pipefail

usage() {
    echo "Usage: $0 <mode:off|passthrough|blend|flow> <duration_sec> <pkg> [outdir]" >&2
    exit 2
}

[ $# -ge 3 ] || usage
MODE="$1"
DURATION="$2"
PKG="$3"

case "$MODE" in
    off|passthrough|blend|flow) ;;
    *) echo "ERROR: mode must be one of off|passthrough|blend|flow (got '$MODE')" >&2; exit 2 ;;
esac

case "$DURATION" in
    ''|*[!0-9]*) echo "ERROR: duration_sec must be a positive integer (got '$DURATION')" >&2; exit 2 ;;
esac
[ "$DURATION" -gt 0 ] || { echo "ERROR: duration_sec must be > 0" >&2; exit 2; }

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TS="$(date +%Y%m%d_%H%M%S)"
OUTDIR="${4:-$SCRIPT_DIR/out/${MODE}_${TS}}"
mkdir -p "$OUTDIR"
OUTDIR="$(cd "$OUTDIR" && pwd)"

mkdir -p "$OUTDIR"
LOG="$OUTDIR/run.log"
: > "$LOG"

log() { echo "[capture_run] $*" | tee -a "$LOG" >&2; }

# ---------------------------------------------------------------- adb checks
if ! command -v adb >/dev/null 2>&1; then
    echo "ERROR: adb not found in PATH" >&2
    exit 1
fi
STATE="$(adb get-state 2>/dev/null | tr -d '\r' || true)"
if [ "$STATE" != "device" ]; then
    echo "ERROR: no adb device in 'device' state (got '${STATE:-none}'). Run 'adb devices' / authorize USB debugging." >&2
    exit 1
fi

# Strip CR from any adb output (Windows adb.exe emits CRLF).
adbs() { adb shell "$@" 2>/dev/null | tr -d '\r' || true; }

# ---------------------------------------------------------------- metadata
DATE_ISO="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
DEVICE_MODEL="$(adbs getprop ro.product.model)"
DEVICE_BRAND="$(adbs getprop ro.product.brand)"
ANDROID_REL="$(adbs getprop ro.build.version.release)"
ANDROID_SDK="$(adbs getprop ro.build.version.sdk)"
DEVICE_SERIAL="$(adb get-serialno 2>/dev/null | tr -d '\r' || true)"

log "mode=$MODE duration=${DURATION}s pkg=$PKG out=$OUTDIR"
log "device=${DEVICE_BRAND} ${DEVICE_MODEL} android=${ANDROID_REL} (sdk ${ANDROID_SDK})"

# ---------------------------------------------------------------- cleanup
PIDS=()
cleanup() {
    for p in "${PIDS[@]:-}"; do
        [ -n "${p:-}" ] || continue
        kill "$p" 2>/dev/null || true
    done
    wait 2>/dev/null || true
}
trap cleanup EXIT INT TERM

# ---------------------------------------------------------------- thermals.csv poller
THERMALS_CSV="$OUTDIR/thermals.csv"
echo "time,epoch_s,battery_temp_c,cpu_temp_c,soc_temp_c,battery_level,thermal_status" > "$THERMALS_CSV"

DEVICE_SAMPLE_SCRIPT='
now=$(date +%s); hm=$(date +%H:%M:%S)
bat=$(dumpsys battery 2>/dev/null)
lvl=$(echo "$bat" | sed -n "s/.*level: \([0-9]*\).*/\1/p" | head -1)
bt=$(echo "$bat" | sed -n "s/.*temperature: \([0-9-]*\).*/\1/p" | head -1)
if [ -n "$bt" ]; then bt=$(awk -v t="$bt" "BEGIN{printf \"%.1f\", t/10}"); else bt=""; fi
maxz=""; socz=""
for z in /sys/class/thermal/thermal_zone*; do
  [ -r "$z/temp" ] || continue
  v=$(cat "$z/temp" 2>/dev/null) || continue
  case "$v" in ""|*[!0-9-]*) continue;; esac
  if [ "$v" -gt 1000 ] || [ "$v" -lt -1000 ]; then v=$((v/1000)); fi
  if [ -z "$maxz" ] || [ "$v" -gt "$maxz" ]; then maxz=$v; fi
  typ=$(cat "$z/type" 2>/dev/null)
  case "$typ" in *soc*|*SOC*|*battery*|*BATTERY*|*batt*) socz=$v;; esac
done
ts=$(dumpsys thermalservice 2>/dev/null | sed -n "s/.*Thermal Status: \([0-9-]*\).*/\1/p" | head -1)
echo "$hm,$now,$bt,$maxz,$socz,$lvl,$ts"
'

# base64 avoids Windows adb.exe mangling newlines/quotes in the multi-line script
SAMPLE_B64="$(printf '%s' "$DEVICE_SAMPLE_SCRIPT" | base64 | tr -d '\n')"

poll_thermals() {
    while true; do
        adb shell "echo $SAMPLE_B64 | base64 -d | sh" 2>/dev/null | tr -d '\r' | grep -E '^[0-9]{2}:[0-9]{2}:[0-9]{2},' >> "$THERMALS_CSV" || true
        sleep 2
    done
}

# ---------------------------------------------------------------- battery before
if ! adb shell dumpsys battery > "$OUTDIR/battery_before.txt" 2>/dev/null; then
    : > "$OUTDIR/battery_before.txt"
fi
tr -d '\r' < "$OUTDIR/battery_before.txt" > "$OUTDIR/battery_before.txt.tmp" && mv "$OUTDIR/battery_before.txt.tmp" "$OUTDIR/battery_before.txt" || true

# ---------------------------------------------------------------- clear logcat + start background jobs
adb logcat -c 2>/dev/null || log "WARN: adb logcat -c failed (continuing)"

LOGCAT_FILE="$OUTDIR/logcat.txt"
: > "$LOGCAT_FILE"
adb logcat -v time -s FgEngine:V FgService:V FgPacer:V FgHud:V FrameGen:V FgMetrics:V > "$LOGCAT_FILE" 2>&1 &
PIDS+=("$!")

poll_thermals &
PIDS+=("$!")

START_EPOCH="$(date +%s)"
log "capturing for ${DURATION}s ..."
sleep "$DURATION"
END_EPOCH="$(date +%s)"
ELAPSED=$(( END_EPOCH - START_EPOCH ))

# ---------------------------------------------------------------- final snapshots while app is still rendering
adb shell dumpsys SurfaceFlinger --latency 2>/dev/null | tr -d '\r' > "$OUTDIR/latency.txt" || : > "$OUTDIR/latency.txt"
if ! adb shell dumpsys SurfaceFlinger --latency "$PKG" 2>/dev/null | tr -d '\r' > "$OUTDIR/latency_pkg.txt"; then
    : > "$OUTDIR/latency_pkg.txt"
fi
if ! adb shell dumpsys gfxinfo "$PKG" framestats 2>/dev/null | tr -d '\r' > "$OUTDIR/framestats.txt"; then
    : > "$OUTDIR/framestats.txt"
fi

# ---------------------------------------------------------------- battery after
if ! adb shell dumpsys battery > "$OUTDIR/battery_after.txt" 2>/dev/null; then
    : > "$OUTDIR/battery_after.txt"
fi
tr -d '\r' < "$OUTDIR/battery_after.txt" > "$OUTDIR/battery_after.txt.tmp" && mv "$OUTDIR/battery_after.txt.tmp" "$OUTDIR/battery_after.txt" || true

# stop background jobs
cleanup
trap - EXIT INT TERM

# ---------------------------------------------------------------- meta.txt
cat > "$OUTDIR/meta.txt" <<EOF
mode=$MODE
pkg=$PKG
duration_sec=$DURATION
elapsed_sec=$ELAPSED
date_utc=$DATE_ISO
device_brand=$DEVICE_BRAND
device_model=$DEVICE_MODEL
android_release=$ANDROID_REL
android_sdk=$ANDROID_SDK
serial=$DEVICE_SERIAL
mode_switch=manual
EOF

log "done: elapsed=${ELAPSED}s"
log "wrote: $(ls "$OUTDIR" | tr '\n' ' ')"
echo "$OUTDIR"
