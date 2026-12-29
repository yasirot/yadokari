#!/bin/bash
# Mesa の dzn (D3D12 の上の Vulkan) を Windows の DLL (vulkan_dzn.dll) にビルドし、依存する DLL と一緒に
# $BUILD/host/waydroid/vk32 に置く。32 ビットの Vulkan のブリッジ (internal/vk32.md) で ydkproc32 が読み込む。
# dxil.dll を使わずに DXIL に署名する (patches/mesa-win)。
#   tools\build.ps1 mesa-win.sh
# MSYS2 の mingw-w64-x86_64 の gcc、meson、ninja、python-mako、python-yaml、python-packaging、spirv-tools、
# directx-headers、libsystre と、bison、flex、git が要る
set -eu
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
MESA_TAG=${MESA_TAG:-mesa-25.2.8}
SRC=${SRC:-$WORK/mesa-win}
OUT=${OUT:-$BUILD/host/waydroid/vk32}
export PATH=/mingw64/bin:$PATH

if [ ! -f "$SRC/meson.build" ]; then
	git clone --depth 1 -b "$MESA_TAG" https://gitlab.freedesktop.org/mesa/mesa.git "$SRC"
fi
cd "$SRC"
# 当ててあれば飛ばす (git apply は git の作業ツリーでなくても使える)
for p in "$ROOT"/patches/mesa-win/*.patch; do
	git apply --reverse --check "$p" 2>/dev/null || git apply "$p"
done
if [ ! -d _build ]; then
	meson setup _build --buildtype=release \
		-Dplatforms=windows -Dgallium-drivers= -Dvulkan-drivers=microsoft-experimental -Dllvm=disabled \
		-Dopengl=false -Dgles1=disabled -Dgles2=disabled -Degl=disabled -Dglx=disabled -Dgbm=disabled \
		-Dbuild-tests=false -Dc_args=-DYDK_DXIL_SIGN -Dcpp_args=-DYDK_DXIL_SIGN
fi
ninja -C _build src/microsoft/vulkan/vulkan_dzn.dll
mkdir -p "$OUT"
cp docs/license.rst "$BUILD/mesa-win-license.rst" # 配布物の licenses に入れる (tools/mkdist.ps1)
cp _build/src/microsoft/vulkan/vulkan_dzn.dll "$OUT/"
# 依存する DLL (MSYS2 の mingw64 のもの)。ydkproc32 は vk32 のフォルダから読む (LOAD_WITH_ALTERED_SEARCH_PATH)
for d in libsystre-0.dll libtre-5.dll libintl-8.dll libiconv-2.dll libSPIRV-Tools.dll libstdc++-6.dll \
	libgcc_s_seh-1.dll libwinpthread-1.dll; do
	cp "/mingw64/bin/$d" "$OUT/"
done
ls -la "$OUT"
