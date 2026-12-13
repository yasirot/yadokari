#!/system/bin/sh
# chroot (android-chroot.sh) の中で 32 ビットの ART (dalvikvm32) を動かす。$1: int | jit、$2: 回数
mode=${1:-int}; rounds=${2:-1}
export PATH=/system/bin
# リンカーの名前空間の設定 (Android では起動時に linkerconfig が作る。chroot では linkerconfig が abort したので、
# default と、ART などが探す名前空間 (中身は同じ) だけの最小の設定を書く)
P='/system/${LIB}:/apex/com.android.art/${LIB}:/apex/com.android.i18n/${LIB}:/apex/com.android.runtime/${LIB}/bionic:/apex/com.android.runtime/${LIB}:/apex/com.android.conscrypt/${LIB}:/apex/com.android.os.statsd/${LIB}'
mkdir -p /linkerconfig
NS="system com_android_art com_android_i18n com_android_conscrypt com_android_runtime com_android_os_statsd"
NSC=system,com_android_art,com_android_i18n,com_android_conscrypt,com_android_runtime,com_android_os_statsd
{
	for d in /system/bin/ /apex/com.android.art/bin/ /apex/com.android.runtime/bin/ /apex/com.android.conscrypt/bin/ /data/; do
		echo "dir.all = $d"
	done
	echo "[all]"
	echo "additional.namespaces = $NSC"
	echo "namespace.default.isolated = false"
	echo "namespace.default.search.paths = $P"
	echo "namespace.default.links = $NSC"
	for n in $NS; do
		echo "namespace.default.link.$n.allow_all_shared_libs = true"
		echo "namespace.$n.isolated = false"
		echo "namespace.$n.visible = true"
		echo "namespace.$n.search.paths = $P"
		echo "namespace.$n.links = default"
		echo "namespace.$n.link.default.allow_all_shared_libs = true"
	done
} > /linkerconfig/ld.config.txt
[ "$mode" = setup-only ] && exit 0
A=/apex/com.android.art/javalib
export BOOTCLASSPATH=$A/core-oj.jar:$A/core-libart.jar:$A/okhttp.jar:$A/bouncycastle.jar:$A/apache-xml.jar:/apex/com.android.i18n/javalib/core-icu4j.jar
export ANDROID_ROOT=/system ANDROID_ART_ROOT=/apex/com.android.art ANDROID_I18N_ROOT=/apex/com.android.i18n \
	ANDROID_TZDATA_ROOT=/apex/com.android.tzdata ANDROID_DATA=/data/local/tmp/dc
mkdir -p /data/local/tmp/dc/dalvik-cache
cp=/data/local/tmp/host/${DEX:-bench}.dex
case $mode in
jit) opt=-Xusejit:true ;;
aot)
	# dex2oat32 で x86 のコードにしてから (dex の隣の oat/x86/ に置くと ART が使う)
	mkdir -p /data/local/tmp/aot/oat/x86
	cp /data/local/tmp/host/${DEX:-bench}.dex /data/local/tmp/aot/${DEX:-bench}.dex
	/apex/com.android.art/bin/dex2oat32 --dex-file=/data/local/tmp/aot/${DEX:-bench}.dex \
		--oat-file=/data/local/tmp/aot/oat/x86/${DEX:-bench}.odex --instruction-set=x86 --compiler-filter=speed || exit 1
	cp=/data/local/tmp/aot/${DEX:-bench}.dex
	opt=-Xusejit:false ;;
*) opt=-Xusejit:false ;;
esac
echo "mode $mode"
exec /apex/com.android.art/bin/${VM:-dalvikvm32} $opt $ARTOPT -cp $cp ${CLS:-Bench} "$rounds"
