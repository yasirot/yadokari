#!/bin/bash
# MSYS2 (既定 C:\msys64。MSYSTEM=MSYS) にビルドに使うパッケージを入れる。
#   tools\build.ps1 msys2-setup.sh
# - clang (msys): カーネルのコンパイル (tools/build/lkl-cc が --target=x86_64-pc-cygwin で使う)
# - lld (msys): Linux 側の道具 (src/lx。ydkpath) を、clang の --target=x86_64-linux-gnu と ld.lld で静的な ELF にする
#   (build-progs.sh)。clang とは別のパッケージ
# - gcc (msys): カーネルのビルドで動かすホストの道具 (fixdep、kconfig など)
# - mingw-w64-cross-mingw64-*: Windows 向けの gcc / binutils (/opt/bin/x86_64-w64-mingw32-*。msvcrt)
# - python: tools/build/pe-weak-fixup.py、tools/build/llp64.py、tools/image/dockerhub-pull.py
# - mingw-w64-ucrt-x86_64-libslirp: ydkd --net の NAT (src/boot/netslirp.c が DLL を読む)。mingw64 (msvcrt) には無い
# - mingw-w64-x86_64-vulkan-headers: vk.xml (tools/vk32/gen.py が 32 ビットの Vulkan のブリッジの表を作る。build-progs.sh)
# rootfs のイメージ (ext4) は mke2fs を使わず LKL 自身で作る (tools/image/mkrootfs-ubuntu.sh)
set -e
pacman -Syu --noconfirm --noprogressbar || true
# コア (msys2-runtime) を更新した直後は2回目が要る
pacman -Syu --noconfirm --noprogressbar
pacman -S --needed --noconfirm --noprogressbar \
	base-devel git bc flex bison python clang lld diffutils cpio rsync \
	mingw-w64-cross-mingw64-gcc mingw-w64-cross-mingw64-binutils \
	mingw-w64-ucrt-x86_64-libslirp mingw-w64-x86_64-vulkan-headers
export PATH=/opt/bin:$PATH
clang --version | head -1
x86_64-w64-mingw32-gcc --version | head -1
x86_64-w64-mingw32-ld --version | head -1
