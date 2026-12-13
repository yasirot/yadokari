#!/bin/bash
# Waydroid の描画を、Windows の d3d12.dll を直接呼ぶ Mesa (tools/build/mesa-android.sh の build/android-mesa。
# internal/android.md) にする / 戻す。waydroid のディストリの root で:
#   bash gpu.sh on    build/android-mesa を overlay の /vendor に入れ、gralloc を gbm、EGL を mesa、Mesa の gallium の
#                     ドライバを d3d12 にする (Waydroid が GPU のあるときに使う形と同じ。gralloc.gbm.so が Mesa の GBM で
#                     d3d12 の共有のテクスチャを確保し、hwcomposer が dmabuf で Weston に渡す)
#                     32 ビットのアプリは、EGL を vendor の ANGLE にし (/vendor/lib/egl の *_mesa.so を *_angle.so への
#                     リンクに)、ANGLE の Vulkan を 32 ビットのブリッジの HAL (build/vk32/android。internal/vk32.md) から
#                     64 ビットの dzn (Windows の DLL) へつなぐ
#   bash gpu.sh off   overlay から消し、setup.sh の形 (gralloc=default、egl=swiftshader) に戻す
# セッションを起動し直すと効く。ydk.conf の [waydroid] に native_gpu = true と gui = win32-gpu-rail (dmabuf を受ける
# Weston) が要る
set -eu
W=/var/lib/waydroid
O=$W/overlay/vendor/lib64
O32=$W/overlay/vendor/lib
R=$(cd "$(dirname "$0")/../.." && pwd)
S=$R/build/android-mesa/lib64
VK32=$R/build/vk32/android/vulkan.default.so
LIBS="libgallium_dri.so libgbm_mesa.so dri_gbm.so libd3d12.so libdxcore.so"
EGL="libEGL_mesa.so libGLESv1_CM_mesa.so libGLESv2_mesa.so"
case "${1:-}" in
on)
	mkdir -p $O/egl
	for f in $LIBS; do install -m 644 $S/$f $O/$f; done
	for f in $EGL; do install -m 644 $S/egl/$f $O/egl/$f; done
	# 32 ビット: 公式のイメージの 32 ビットの Mesa は d3d12 を持たず、64 ビットの gralloc が作った d3d12 のバッファを描けない。
	# EGL の名前 (mesa) はそのままで、中身を同じフォルダの ANGLE にする。Vulkan の HAL の名前は ro.board.platform (waydroid)。
	# ro.hardware.vulkan が無いと Android のローダーはその名前で探す (ydkd が置くとき (src/ydkd/waydroid.c) と同じ)
	mkdir -p $O32/egl $O32/hw
	for f in $EGL; do ln -sfn ${f/_mesa/_angle} $O32/egl/$f; done
	install -m 644 $VK32 $O32/hw/vulkan.waydroid.so
	# Mesa の d3d12 は GPU の名前の指定が無いと内蔵の GPU (Intel) を選び、Weston (win32-gpu-rail) の GPU と違うと共有の
	# テクスチャを開けない。ydkd が Linux のプロセスに付ける名前 (session.c。OpenGL の既定にした GPU) をプロパティにして
	# 全部のプロセスに使わせる (Android のプロセスは環境を受け継がない。Mesa は os_get_option でプロパティも見るように直した)
	# zygote にグラフィックスのドライバを先読みさせない (ro.zygote.disable_gl_preload)。先読みすると zygote が Mesa から
	# Windows の dxcore.dll を初期化し、fork (RtlCloneUserProcess) の子は複製されないハンドルを指す状態を受け継ぐ。子が
	# GPU を使い始めると RPCRT4 がその古いハンドルを使い、STATUS_INVALID_HANDLE で終わるか、番号が別のものに当たって
	# 止まっていた (ANR)
	# mesa.gallium.driver (d3d12) と mesa.libgl.always.software は付けない。64 ビットの Mesa は指定が無くても先に d3d12 を
	# 試す。付けると 32 ビットの公式の Mesa (d3d12 が無い) の初期化が失敗して落ちる (古い形から移るときは消す)
	PROPS='{"ro.hardware.gralloc": "gbm", "ro.hardware.egl": "mesa", "persist.graphics.egl": "mesa",
		"gralloc.gbm.device": "/dev/dri/renderD128", "ro.zygote.disable_gl_preload": "true"'
	if [ -n "${MESA_D3D12_DEFAULT_ADAPTER_NAME:-}" ]; then
		PROPS="$PROPS, \"mesa.d3d12.default.adapter.name\": \"$MESA_D3D12_DEFAULT_ADAPTER_NAME\""
	fi
	PROPS="$PROPS}"
	DROP='["mesa.gallium.driver", "mesa.libgl.always.software", "ro.hardware.vulkan"]'
	;;
off)
	for f in $LIBS; do rm -f $O/$f; done
	for f in $EGL; do rm -f $O/egl/$f; done
	rmdir $O/egl 2>/dev/null || true
	for f in $EGL; do rm -f $O32/egl/$f; done
	rm -f $O32/hw/vulkan.waydroid.so $O32/hw/vulkan.ydk.so
	rmdir $O32/egl $O32/hw 2>/dev/null || true
	PROPS='{"ro.hardware.gralloc": "default", "ro.hardware.egl": "swiftshader"}'
	DROP='["persist.graphics.egl", "gralloc.gbm.device", "mesa.gallium.driver", "mesa.libgl.always.software",
		"mesa.d3d12.default.adapter.name", "ro.zygote.disable_gl_preload", "ro.hardware.vulkan"]'
	;;
*)
	echo "使い方: $0 on|off" >&2
	exit 2
	;;
esac
# プロパティ (setup.sh の 5. と同じく waydroid.cfg の [properties] と waydroid_base.prop の両方に)
python3 - "$PROPS" "$DROP" <<'EOF'
import configparser, json, sys
want, drop = json.loads(sys.argv[1]), json.loads(sys.argv[2])
cfg = "/var/lib/waydroid/waydroid.cfg"
c = configparser.ConfigParser()
c.optionxform = str
c.read(cfg)
if not c.has_section("properties"):
    c.add_section("properties")
for k in drop:
    c.remove_option("properties", k)
for k, v in want.items():
    c["properties"][k] = v
with open(cfg, "w") as f:
    c.write(f)
base = "/var/lib/waydroid/waydroid_base.prop"
lines = [l for l in open(base).read().splitlines() if l.split("=", 1)[0] not in want and l.split("=", 1)[0] not in drop]
lines += [k + "=" + v for k, v in want.items()]
open(base, "w").write("\n".join(lines) + "\n")
print("プロパティ:", ", ".join(k + "=" + v for k, v in want.items()) + ("" if not drop else "。消したもの: " + ", ".join(drop)))
EOF
ls -la $O $O/egl $O32/egl $O32/hw 2>/dev/null | grep -E "\.so" || true
