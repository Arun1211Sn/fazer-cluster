#!/bin/bash
# Build the monitor APK without gradle.
#
# Gradle would mean downloading it plus its maven dependency graph, which on
# this machine competes with an AOSP sync for a single wifi link. The app has no
# third-party dependencies, so the four SDK tools do the whole job directly and
# considerably faster.
set -euo pipefail

SDK="${ANDROID_SDK:-$HOME/Android/Sdk}"
BT="$SDK/build-tools/35.0.0"
PLATFORM="$SDK/platforms/android-34/android.jar"
OUT=build
PKG=com.sdv.fzcmonitor

[ -x "$BT/aapt2" ]   || { echo "no aapt2 in $BT" >&2; exit 1; }
[ -f "$PLATFORM" ]   || { echo "no android.jar at $PLATFORM" >&2; exit 1; }

rm -rf "$OUT"; mkdir -p "$OUT/classes" "$OUT/apk"

echo "[1/5] aapt2 link"
"$BT/aapt2" link \
    --manifest AndroidManifest.xml \
    -I "$PLATFORM" \
    --java "$OUT" \
    --min-sdk-version 29 --target-sdk-version 34 \
    -o "$OUT/base.apk"

echo "[2/5] javac"
# android.jar on the classpath, not the bootclasspath: modern javac refuses
# -bootclasspath together with -target, and for an app that only touches
# android.* and java.* the classpath is sufficient.
javac -source 17 -target 17 -nowarn \
    -classpath "$PLATFORM" \
    -d "$OUT/classes" \
    $(find java -name '*.java')

echo "[3/5] d8"
"$BT/d8" --min-api 29 --output "$OUT/apk" \
    $(find "$OUT/classes" -name '*.class')

echo "[4/5] package"
cp "$OUT/base.apk" "$OUT/app-unsigned.apk"
(cd "$OUT/apk" && zip -q ../app-unsigned.apk classes.dex)

echo "[5/5] sign"
# Keystore lives outside $OUT, which is wiped on every build. Regenerating it
# each time produced a new signing key each time, so every rebuild was an
# INSTALL_FAILED_UPDATE_INCOMPATIBLE against the copy already on the device.
KS="debug.keystore"
[ -f "$KS" ] ||
  keytool -genkeypair -keystore "$KS" -storepass android -keypass android \
        -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 \
        -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1
"$BT/zipalign" -f 4 "$OUT/app-unsigned.apk" "$OUT/app.apk"
"$BT/apksigner" sign --ks "$KS" --ks-pass pass:android --key-pass pass:android \
        --min-sdk-version 29 "$OUT/app.apk"

echo "built: $OUT/app.apk ($(du -h "$OUT/app.apk" | cut -f1))"
