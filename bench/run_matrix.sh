#!/usr/bin/env bash
# run_matrix.sh — run off -> passthrough -> blend -> flow captures sequentially, then summarize.
#
# Usage: run_matrix.sh [duration_sec=60] [pkg=dev.gak.framegen.testscene] [outroot]
#
# IMPORTANT: capture_run.sh only records the mode name; it cannot switch the app mode
# over adb. For each mode you must select it in the app UI and restart the overlay
# when prompted. This script pauses and asks for Enter between runs. Set AUTO=1 to skip
# prompts (only sane for smoke tests where mode switching is not available).
set -euo pipefail

DURATION="${1:-60}"
PKG="${2:-dev.gak.framegen.testscene}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
STAMP="$(date +%Y%m%d_%H%M%S)"
OUTROOT="${3:-$SCRIPT_DIR/out/matrix_${STAMP}}"

case "$DURATION" in
    ''|*[!0-9]*) echo "ERROR: duration_sec must be a positive integer (got '$DURATION')" >&2; exit 2 ;;
esac
[ "$DURATION" -gt 0 ] || { echo "ERROR: duration_sec must be > 0" >&2; exit 2; }

PYTHON_BIN="${PYTHON:-}"
if [ -z "$PYTHON_BIN" ]; then
    if command -v python3 >/dev/null 2>&1; then
        PYTHON_BIN="python3"
    elif command -v python >/dev/null 2>&1; then
        PYTHON_BIN="python"
    else
        echo "ERROR: python3/python not found in PATH (set PYTHON=...)" >&2
        exit 1
    fi
fi

mkdir -p "$OUTROOT"
OUTDIRS=()

for MODE in off passthrough blend flow; do
    if [ "${AUTO:-0}" != "1" ]; then
        echo
        echo "==> Mode '$MODE': select it in the app and make sure the overlay is running."
        read -r -p "    Press Enter to capture ${DURATION}s for '$MODE' (Ctrl+C to abort)..." _ || true
    fi
    OUT="$OUTROOT/${MODE}"
    echo "==> Capturing $MODE for ${DURATION}s -> $OUT"
    bash "$SCRIPT_DIR/capture_run.sh" "$MODE" "$DURATION" "$PKG" "$OUT"
    OUTDIRS+=("$OUT")
done

echo
echo "==> Summary"
"$PYTHON_BIN" "$SCRIPT_DIR/summarize.py" "${OUTDIRS[@]}"
