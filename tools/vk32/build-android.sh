#!/bin/bash
# 32 ビットの Vulkan のブリッジの i386 の側を、Android の Vulkan の HAL (vulkan.default.so) として NDK でビルドする。
# 出力は build/vk32/android/vulkan.default.so (Waydroid の /vendor/lib/hw に置く。tools/waydroid/gpu.sh)。
# NDK は tools/build/mesa-android.sh が WSL2 の yadokari-build の chroot に展開したもの:
#   wsl -d yadokari-build -u root -e bash tools/vk32/build-android.sh   (リポジトリのフォルダで)
# 先に gen.py の出力 (build/vk32gen) と Vulkan のヘッダ (build/vk32inc) が要る (tools/vk32/build32.sh と同じ)
set -eu
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
NDK=${NDK:-/root/noble/opt/android-ndk-r30}
API=${API:-33}
T=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
OUT=$ROOT/build/vk32/android
mkdir -p "$OUT"
"$T/i686-linux-android$API-clang" -O2 -fPIC -shared -fvisibility=hidden -Wall \
	-I"$ROOT/build/vk32inc" -I"$ROOT/build/vk32gen" -Wl,-soname,vulkan.default.so \
	-o "$OUT/vulkan.default.so" "$ROOT/tools/vk32/icd.c"
"$T/llvm-readelf" --dyn-syms -W "$OUT/vulkan.default.so" | grep -E ' HMI$| vk_icd' || true
ls -la "$OUT"
