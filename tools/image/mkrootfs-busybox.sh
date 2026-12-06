#!/bin/bash
# 最小の rootfs: Docker Hub の busybox:musl (静的リンク) だけの ext4。共有ライブラリも apt も無い。
# 出力: build/busybox.img (SIZE、OUT で変えられる)
#   tools\build.ps1 mkrootfs-busybox.sh
#   build\host\ydkd.exe build\busybox.img /bin/sh
# 先に tools/build/build-all.sh で ydkd をビルドしておく。ext4 にするのに Ubuntu の mke2fs を使うので、
# ubuntu-base も取得する (作り方は tools/image/rootfs-lib.sh)。
# テスト用プログラムやサーバーも入った busybox の rootfs は WSL2 で tools/image/mkrootfs.sh
set -eu
. "$(dirname "${BASH_SOURCE[0]}")/rootfs-lib.sh"
mkrootfs_lkl "${OUT:-$BUILD/busybox.img}" "${SIZE:-64M}" busybox
