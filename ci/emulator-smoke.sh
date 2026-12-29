#!/usr/bin/env bash
# Emulator smoke test: install both APKs, launch both apps, verify the
# processes stay alive and logcat has no crash for our packages.
# Invoked from .github/workflows/build.yml (job emulator-smoke) inside the
# android-emulator-runner, which executes the script one line at a time -
# hence this file is called with a single line: bash ci/emulator-smoke.sh
set -u

mkdir -p emulator-smoke

ADB_BIN="$(command -v adb || true)"
if [ -z "${ADB_BIN}" ]; then
  ADB_BIN="$(find /usr/local/lib/android/sdk "${HOME}/Android/Sdk" -name adb -type f 2>/dev/null | head -n 1)"
fi
echo "ADB_BIN=$ADB_BIN"
"$ADB_BIN" devices -l | tee emulator-smoke/devices.txt

FG_APK="$(find dist/framegen -type f -name '*.apk' -print -quit)"
TS_APK="$(find dist/testscene -type f -name '*.apk' -print -quit)"
echo "FG_APK=$FG_APK TS_APK=$TS_APK"

python3 -c "import zipfile,sys; [print(n) for n in zipfile.ZipFile(sys.argv[1]).namelist() if n.startswith('lib/')]" "$FG_APK" | tee emulator-smoke/framegen-libs.txt

"$ADB_BIN" install -r "$FG_APK" | tee emulator-smoke/install-framegen.txt
"$ADB_BIN" install -r "$TS_APK" | tee emulator-smoke/install-testscene.txt
"$ADB_BIN" shell pm list packages | grep gak | tee emulator-smoke/packages.txt

"$ADB_BIN" logcat -c || true

"$ADB_BIN" shell am start -W -n dev.gak.framegen.testscene/.TestSceneActivity | tee emulator-smoke/start-testscene.txt
sleep 5
"$ADB_BIN" shell pidof dev.gak.framegen.testscene | tee emulator-smoke/pid-testscene.txt || true
"$ADB_BIN" shell screencap -p /sdcard/smoke-testscene.png
"$ADB_BIN" pull /sdcard/smoke-testscene.png emulator-smoke/testscene.png || true

"$ADB_BIN" shell am start -W -n dev.gak.framegen/.MainActivity | tee emulator-smoke/start-framegen.txt
sleep 5
# Dismiss the first-run POST_NOTIFICATIONS system dialog ("Don't allow") if present.
"$ADB_BIN" shell uiautomator dump /sdcard/window_dump.xml > /dev/null 2>&1 || true
"$ADB_BIN" pull /sdcard/window_dump.xml emulator-smoke/window_dump.xml > /dev/null 2>&1 || true
TAP_COORDS="$(python3 - <<'PY'
import re, sys, xml.etree.ElementTree as ET
try:
    root = ET.parse("emulator-smoke/window_dump.xml").getroot()
except Exception:
    sys.exit(0)
for node in root.iter("node"):
    text = (node.get("text") or "").strip().lower()
    if text.startswith("don") and "allow" in text:
        m = re.match(r"\[(\d+),(\d+)\]\[(\d+),(\d+)\]", node.get("bounds") or "")
        if m:
            x1, y1, x2, y2 = map(int, m.groups())
            print((x1 + x2) // 2, (y1 + y2) // 2)
            break
PY
)"
if [ -n "${TAP_COORDS}" ]; then
  echo "Tapping Don't allow at: $TAP_COORDS"
  # shellcheck disable=SC2086
  "$ADB_BIN" shell input tap $TAP_COORDS
  sleep 1
fi
"$ADB_BIN" shell pidof dev.gak.framegen | tee emulator-smoke/pid-framegen.txt || true
"$ADB_BIN" shell screencap -p /sdcard/smoke-framegen.png
"$ADB_BIN" pull /sdcard/smoke-framegen.png emulator-smoke/framegen.png || true

"$ADB_BIN" shell dumpsys activity top > emulator-smoke/activity-top.txt 2>&1 || true
"$ADB_BIN" logcat -d > emulator-smoke/logcat.txt 2>&1 || true

FAIL=0
if ! grep -q . emulator-smoke/pid-testscene.txt; then echo "FAIL: testscene process not running"; FAIL=1; fi
if ! grep -q . emulator-smoke/pid-framegen.txt; then echo "FAIL: framegen process not running"; FAIL=1; fi
if grep -E "FATAL EXCEPTION|Process: dev\.gak\.framegen" emulator-smoke/logcat.txt > emulator-smoke/crashes.txt; then
  echo "FAIL: crash lines found:"
  cat emulator-smoke/crashes.txt
  FAIL=1
fi

ls -la emulator-smoke
exit $FAIL
