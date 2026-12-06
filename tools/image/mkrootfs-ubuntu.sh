#!/bin/bash
# Ubuntu base (cdimage.ubuntu.com の ubuntu-base。docker の ubuntu イメージと同じ中身) から ext4 の rootfs を作る。
# 出力: build/ubuntu.img (SIZE、OUT、VER で変えられる)
#   tools\build.ps1 mkrootfs-ubuntu.sh
# 先に tools/build/build-all.sh で ydkd をビルドしておく。作り方は tools/image/rootfs-lib.sh。
# 中身は apt が使える素の Ubuntu。ping や vim などは LKL の中で apt-get install する (TCP は hostsock で
# Windows に中継されるので、そのまま archive.ubuntu.com に届く)。Docker、デスクトップ、CUDA、ROCm は
# tools/image/mkimage.ps1 で足す
set -eu
. "$(dirname "${BASH_SOURCE[0]}")/rootfs-lib.sh"
mkrootfs_lkl "${OUT:-$BUILD/ubuntu.img}" "${SIZE:-2G}" ubuntu
