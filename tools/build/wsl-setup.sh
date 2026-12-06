#!/bin/bash
# LKL のカーネルをビルドする WSL2 の専用インスタンスに、パッケージを入れる (root で動かす。tools\wsl-build.ps1)。
# インスタンスは Ubuntu 26.04 (clang 21。MSYS2 と同じ版) で作る:
#   wsl --install Ubuntu-26.04 --name yadokari-build --no-launch
#   wsl -d yadokari-build -u root -e bash /mnt/c/path/to/yadokari/tools/build/wsl-setup.sh
set -eu
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
# clang: カーネルのコンパイル (tools/build/lkl-cc)。mingw-w64: as / ld / objcopy と、ヘッダ
apt-get install -y -qq clang llvm make bc flex bison python3 git gcc perl cpio \
	binutils-mingw-w64-x86-64 gcc-mingw-w64-x86-64
# VHDX の試験 (tests/vhdx/) で使う
apt-get install -y -qq qemu-utils e2fsprogs
clang --version | head -1
x86_64-w64-mingw32-as --version | head -1
