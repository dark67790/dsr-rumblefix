#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
PKG_MATCH="$(tr -d '\r\n ' < pkg_match.txt)"
SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-/usr/local/lib/android/sdk}}"
NDK="${ANDROID_NDK_LATEST_HOME:-${ANDROID_NDK_HOME:-$(ls -d "$SDK"/ndk/* | sort -V | tail -1)}}"
JAR="$(ls -d "$SDK"/platforms/android-[0-9]*/android.jar | grep -v ext | sort -V | tail -1)"
D8="$(ls -d "$SDK"/build-tools/*/d8 | sort -V | tail -1)"
echo "jar=$JAR d8=$D8 ndk=$NDK match=$PKG_MATCH"

rm -rf out stage && mkdir -p out/classes stage/zygisk
javac --release 8 -cp "$JAR" -d out/classes java/rumblefix/Rumble.java
"$D8" --release --min-api 26 --lib "$JAR" --output out $(find out/classes -name '*.class')

python3 - <<'PY'
d = open('out/classes.dex', 'rb').read()
with open('out/dex_data.h', 'w') as f:
    f.write('static const unsigned char kDex[] = {' + ','.join(str(b) for b in d) + '};\n')
    f.write('static const unsigned kDexLen = %d;\n' % len(d))
PY

CXX="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android26-clang++"
"$CXX" -shared -fPIC -O2 -s -std=c++17 -fno-exceptions -fno-rtti -nostdlib++ \
  -Wl,-z,max-page-size=16384 -DPKG_MATCH="\"$PKG_MATCH\"" -Iout -Inative \
  -o out/arm64-v8a.so native/mod.cpp -llog -lm
readelf -d out/arm64-v8a.so | grep NEEDED

cp module.prop stage/ && cp out/arm64-v8a.so stage/zygisk/
cp -r webroot stage/
(cd stage && zip -r ../rumblefix.zip .)
