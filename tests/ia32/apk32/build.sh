#!/bin/sh
# lib/x86 だけを持つ試しのアプリを作る (root で。Waydroid を入れたディストリ。aapt、apksigner、zipalign、
# dalvik-exchange、openjdk、gcc-multilib が要る)。出力は $OUT/app32.apk
#   sh build.sh [出力先]
# 入れて動かす: waydroid app install app32.apk; waydroid app launch org.yadokari.app32
#   logcat の App32 のタグに結果 (is64Bit=false、native: ptr=32 ...) が出る
set -e
S=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-/tmp/apk32}
W=/var/lib/waydroid/images
SDK=/usr/lib/android-sdk/platforms/android-23/android.jar
JDK=$(dirname "$(dirname "$(readlink -f "$(which javac)")")")
mkdir -p /tmp/s "$OUT"
mountpoint -q /tmp/s || mount -o ro,loop $W/system.img /tmp/s
L=/tmp/s/system/lib
B=$(mktemp -d)
mkdir -p $B/classes $B/apk/lib/x86

# 32 ビットの JNI ライブラリ: bionic の libc と liblog にだけリンクする
gcc -m32 -O2 -fPIC -shared -nostdlib -I$JDK/include -I$JDK/include/linux -Wl,-soname,libapp32.so \
	-o $B/apk/lib/x86/libapp32.so "$S/app32.c" $L/bootstrap/libc.so $L/liblog.so
# (system/lib/libc.so は /apex の中を指すリンクなので、同じ libc の bootstrap の写しにリンクする。NEEDED は libc.so)
readelf -d $B/apk/lib/x86/libapp32.so | grep NEEDED

javac -source 8 -target 8 -bootclasspath $SDK -d $B/classes "$S/Main.java" 2>&1 | grep -v 'warning: \[options\]' || true
dalvik-exchange --dex --output=$B/apk/classes.dex $B/classes
aapt package -f -M "$S/AndroidManifest.xml" -I $SDK -F $B/unsigned.apk
(cd $B/apk && aapt add $B/unsigned.apk classes.dex lib/x86/libapp32.so >/dev/null)
zipalign -f 4 $B/unsigned.apk $B/aligned.apk
[ -f $OUT/debug.keystore ] || keytool -genkeypair -keystore $OUT/debug.keystore -storepass android -keypass android \
	-alias app32 -keyalg RSA -keysize 2048 -validity 10000 -dname CN=app32 >/dev/null 2>&1
apksigner sign --ks $OUT/debug.keystore --ks-pass pass:android --out $OUT/app32.apk $B/aligned.apk
rm -rf $B
ls -la $OUT/app32.apk
