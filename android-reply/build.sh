#!/bin/sh
set -eu
cd "$(dirname "$0")"
sdk=${ANDROID_HOME:-$HOME/Android/Sdk}
tools="$sdk/build-tools/36.0.0"
jar="$sdk/platforms/android-36/android.jar"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
javac --release 11 -cp "$jar" -d "$out" Replies.java
"$tools/d8" --min-api 28 --lib "$jar" --output "$out" "$out"/org/evlink/reply/*.class
"$tools/aapt2" link -I "$jar" --manifest AndroidManifest.xml -o "$out/base.apk"
(cd "$out" && zip -q base.apk classes.dex)
"$tools/zipalign" -f 4 "$out/base.apk" "$out/aligned.apk"
key="$HOME/.android/evlink-local.jks"
if [ ! -f "$key" ]; then
    umask 077
    keytool -genkeypair -keystore "$key" -storepass android -alias local -keyalg RSA -validity 3650 -dname CN=EVlink
fi
"$tools/apksigner" sign --ks "$key" --ks-pass pass:android --out ../EVlink-Reply.apk "$out/aligned.apk"
