#!/data/data/com.termux/files/usr/bin/bash
# Builds dist/Lumen.apk on-device. Requires: openjdk, aapt, aapt2, d8, apksigner, dex2jar, clang,
# make, patchelf (Termux pkgs).
#   ./build.sh            build
#   ./build.sh install    build, install with root, launch
set -e
cd "$(dirname "$0")"

FW_RES=/system/framework/framework-res.apk

# 1. Framework compile stubs from the device's own framework.jar (once): dex -> class jars.
#    Compiling against the real framework lets us use vendor-tag keys and hidden APIs.
mkdir -p tools/dex tools/stubs
#    MediaStore lives in the MediaProvider APEX, not framework.jar.
STUB_SRCS="fw:/system/framework/framework.jar mp:/apex/com.android.mediaprovider/javalib/framework-mediaprovider.jar"
for entry in $STUB_SRCS; do
    tag=${entry%%:*}; jar=${entry#*:}
    ls tools/stubs/$tag-*.jar >/dev/null 2>&1 && continue
    python3 - "$jar" "$tag" <<'PY'
import sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
for n in z.namelist():
    if n.endswith('.dex'):
        open('tools/dex/' + sys.argv[2] + '-' + n, 'wb').write(z.read(n))
PY
    for d in tools/dex/$tag-classes*.dex; do
        d2j-dex2jar -f -o "tools/stubs/$(basename "$d" .dex).jar" "$d"
    done
done
STUBS=$(ls tools/stubs/*.jar | tr '\n' ':' | sed 's/:$//')

# 2. Signing: local debug key (git-ignored).
mkdir -p signing
if [ ! -f signing/debug.keystore ]; then
    keytool -genkeypair -keystore signing/debug.keystore -storepass android -keypass android \
        -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 \
        -dname "CN=Lumen Debug,O=McJosh,C=US"
fi
SIGN_ARGS="--ks signing/debug.keystore --ks-pass pass:android --key-pass pass:android --ks-key-alias androiddebugkey"

# 3. Resources + manifest
rm -rf build && mkdir -p build/gen build/classes build/dex dist
aapt2 compile --dir res -o build/res.zip
aapt2 link -o build/unsigned.apk -I "$FW_RES" --manifest AndroidManifest.xml --java build/gen build/res.zip

# 3b. Native core: liblumen.so plus the bundled libc++_shared.so, checked by native/check-elf.sh.
#     Needs clang, make and patchelf (Termux pkgs).
make -s -C native lib LIBDIR="$PWD/build/native/lib/arm64-v8a"

# 4. Compile + dex
javac -source 17 -target 17 -Xlint:-options -nowarn -encoding UTF-8 -cp "$STUBS" -d build/classes \
    $(find src -name '*.java') build/gen/com/mcjosh/lumen/R.java
jar cf build/classes.jar -C build/classes .
D8_CP=""
for j in tools/stubs/*.jar; do D8_CP="$D8_CP --classpath $j"; done
d8 --min-api 33 --output build/dex $D8_CP build/classes.jar

# 5. Pack, align, sign
(cd build/dex && aapt add ../unsigned.apk classes.dex >/dev/null)
(cd build/native && aapt add ../unsigned.apk lib/arm64-v8a/liblumen.so lib/arm64-v8a/libc++_shared.so >/dev/null)
python3 tools/zipalign.py build/unsigned.apk build/aligned.apk
apksigner sign $SIGN_ARGS --out dist/Lumen.apk build/aligned.apk
rm -f dist/Lumen.apk.idsig
ls -lh dist/Lumen.apk

if [ "$1" = install ]; then
    cp dist/Lumen.apk /data/data/com.termux/files/usr/tmp/Lumen.apk
    su -c 'cp /data/data/com.termux/files/usr/tmp/Lumen.apk /data/local/tmp/Lumen.apk && chmod 644 /data/local/tmp/Lumen.apk && pm install -r /data/local/tmp/Lumen.apk && rm /data/local/tmp/Lumen.apk && am start -n com.mcjosh.lumen/.MainActivity'
fi
