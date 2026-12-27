#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_APK="${1:-${SCRIPT_DIR}/demo.apk}"

DETECTED_ANDROID_HOME=""
for cand in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" "${HOME}/.android-sdk" "/opt/android-sdk"; do
  if [[ -n "$cand" && -d "$cand" ]]; then
    DETECTED_ANDROID_HOME="$cand"
    break
  fi
done
ANDROID_HOME="$DETECTED_ANDROID_HOME"
if [[ -z "$ANDROID_HOME" || ! -d "$ANDROID_HOME" ]]; then
  echo "error: Android SDK not found (checked ANDROID_HOME, ANDROID_SDK_ROOT, \$HOME/.android-sdk, /opt/android-sdk)" >&2
  exit 1
fi

JAVAC="$(command -v javac || true)"
KEYTOOL="$(command -v keytool || true)"
for jbin in "${JAVA_HOME:-}/bin" "${HOME}/.local/opt/jdk-17/bin" "/usr/lib/jvm/java-17-openjdk-amd64/bin"; do
  if [[ -z "$JAVAC" && -x "${jbin}/javac" ]]; then
    JAVAC="${jbin}/javac"
  fi
  if [[ -z "$KEYTOOL" && -x "${jbin}/keytool" ]]; then
    KEYTOOL="${jbin}/keytool"
  fi
done
if [[ -z "$JAVAC" || -z "$KEYTOOL" ]]; then
  echo "error: javac or keytool not found (checked PATH, JAVA_HOME/bin, \$HOME/.local/opt/jdk-17/bin, /usr/lib/jvm/java-17-openjdk-amd64/bin)" >&2
  exit 1
fi
export PATH="$(dirname "$JAVAC"):$PATH"

for component in build-tools platforms; do
  if [[ ! -d "${ANDROID_HOME}/${component}" ]]; then
    echo "error: Android SDK component missing: ${ANDROID_HOME}/${component} (install it with sdkmanager)" >&2
    exit 1
  fi
done

BUILD_TOOLS="$(find "${ANDROID_HOME}/build-tools" -mindepth 1 -maxdepth 1 -type d | sort -V | tail -n 1)"
PLATFORM_DIR="$(find "${ANDROID_HOME}/platforms" -mindepth 1 -maxdepth 1 -type d | sort -V | tail -n 1)"
ANDROID_JAR="${PLATFORM_DIR}/android.jar"

if [[ -z "$BUILD_TOOLS" || ! -f "$ANDROID_JAR" ]]; then
  echo "error: build-tools or android.jar missing under $ANDROID_HOME" >&2
  exit 1
fi

AAPT2="${BUILD_TOOLS}/aapt2"
D8="${BUILD_TOOLS}/d8"
ZIPALIGN="${BUILD_TOOLS}/zipalign"
APKSIGNER="${BUILD_TOOLS}/apksigner"

WORK="$(mktemp -d -t blood-droid-demo-apk.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

mkdir -p "${WORK}/classes" "${WORK}/dex"

echo "[demo-apk] compiling Java sources (release 11)"
"$JAVAC" --release 11 -cp "$ANDROID_JAR" -d "${WORK}/classes" \
  "${SCRIPT_DIR}/src/com/blooddroid/demo/MainActivity.java"

echo "[demo-apk] converting bytecode to classes.dex via d8"
"$D8" --lib "$ANDROID_JAR" --output "${WORK}/dex" $(find "${WORK}/classes" -name '*.class')

echo "[demo-apk] linking AndroidManifest.xml via aapt2"
"$AAPT2" link \
  -I "$ANDROID_JAR" \
  --manifest "${SCRIPT_DIR}/AndroidManifest.xml" \
  -o "${WORK}/unsigned.apk"

echo "[demo-apk] injecting classes.dex via python3 zipfile"
python3 - "${WORK}/unsigned.apk" "${WORK}/dex/classes.dex" <<'PYEOF'
import sys, zipfile
apk_path, dex_path = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(apk_path, "a", compression=zipfile.ZIP_DEFLATED) as zf:
    zf.write(dex_path, "classes.dex")
PYEOF

echo "[demo-apk] aligning APK"
"$ZIPALIGN" -f 4 "${WORK}/unsigned.apk" "${WORK}/aligned.apk"

KEYSTORE="${WORK}/debug.keystore"
"$KEYTOOL" -genkeypair \
  -keystore "$KEYSTORE" \
  -storepass android \
  -keypass android \
  -alias androiddebugkey \
  -keyalg RSA \
  -keysize 2048 \
  -validity 10000 \
  -dname "CN=BloodDroid Debug,O=BloodDroid,C=US" >/dev/null 2>&1

echo "[demo-apk] signing APK -> ${OUT_APK}"
mkdir -p "$(dirname "$OUT_APK")"
"$APKSIGNER" sign \
  --ks "$KEYSTORE" \
  --ks-pass pass:android \
  --key-pass pass:android \
  --out "$OUT_APK" \
  "${WORK}/aligned.apk"

echo "[demo-apk] built ${OUT_APK} ($(stat -c '%s' "$OUT_APK") bytes)"
