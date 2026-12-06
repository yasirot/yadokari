#!/system/bin/sh
# Android の中で Bench を動かす。$1: int (インタプリタ) | aot (dex2oat64 の speed) | jit (JIT あり)、$2: 回数
mode=${1:-int}; rounds=${2:-2}
eval "$(sed -n 's/^export \([A-Z_]*\) \(.*\)$/export \1=\2/p' /data/system/environ/classpath)"
export ANDROID_ROOT=/system ANDROID_ART_ROOT=/apex/com.android.art ANDROID_I18N_ROOT=/apex/com.android.i18n \
	ANDROID_TZDATA_ROOT=/apex/com.android.tzdata ANDROID_DATA=/data/local/tmp/dc
mkdir -p /data/local/tmp/dc/dalvik-cache
cd /data/local/tmp
rm -rf oat
case $mode in
aot)
	mkdir -p oat/x86_64
	/apex/com.android.art/bin/dex2oat64 --dex-file=/data/local/tmp/bench.dex --oat-file=/data/local/tmp/oat/x86_64/bench.odex \
		--instruction-set=x86_64 --compiler-filter=speed || exit 1
	opt=-Xusejit:false ;;
jit) opt=-Xusejit:true ;;
*) opt=-Xusejit:false ;;
esac
echo "mode $mode"
exec /apex/com.android.art/bin/dalvikvm64 $opt -cp /data/local/tmp/bench.dex Bench "$rounds"
