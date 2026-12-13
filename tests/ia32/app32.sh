#!/system/bin/sh
# chroot (android-chroot.sh) の中で app_process32 (フレームワーク全体のブートイメージ) を動かす。$1: クラス (既定 Bench)
export PATH=/system/bin
sh /data/local/tmp/art32.sh setup-only 2>/dev/null
mkdir -p /data/system/environ /data/local/tmp/dc/dalvik-cache
# BOOTCLASSPATH: ブートイメージの並び (ART の jar、framework 系、core-icu4j) に APEX の jar を続ける (Android では
# derive_classpath が作るが、chroot では abort した)
A=/apex/com.android.art/javalib F=/system/framework
BOOTCLASSPATH=$A/core-oj.jar:$A/core-libart.jar:$A/okhttp.jar:$A/bouncycastle.jar:$A/apache-xml.jar
BOOTCLASSPATH=$BOOTCLASSPATH:$F/framework.jar:$F/framework-graphics.jar:$F/ext.jar:$F/telephony-common.jar:$F/voip-common.jar:$F/ims-common.jar
BOOTCLASSPATH=$BOOTCLASSPATH:/apex/com.android.i18n/javalib/core-icu4j.jar
for j in /apex/*/javalib/*.jar; do
	case $j in */com.android.art/*|*/com.android.i18n/*|*/service-*) ;; *) BOOTCLASSPATH=$BOOTCLASSPATH:$j ;; esac
done
export BOOTCLASSPATH
echo "BOOTCLASSPATH has $(echo $BOOTCLASSPATH | tr ':' '\n' | wc -l) jars"
export ANDROID_ROOT=/system ANDROID_ART_ROOT=/apex/com.android.art ANDROID_I18N_ROOT=/apex/com.android.i18n \
	ANDROID_TZDATA_ROOT=/apex/com.android.tzdata ANDROID_DATA=/data/local/tmp/dc
rm -f /data/local/tmp/host/app32.out
/system/bin/app_process32 -Djava.class.path=/data/local/tmp/host/${2:-app32}.dex /system/bin ${1:-App32} 1
echo "app_process32 rc=$?"
cat /data/local/tmp/host/app32.out 2>/dev/null