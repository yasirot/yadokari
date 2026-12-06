#!/bin/sh
# LKL の中で AMD の WSL 向けの ROCm (librocdxg) を入れる。root で、Ubuntu 24.04 の rootfs の中で:
#   ydkd lkl.img /bin/sh /mnt/c/path/to/yadokari/tools/image/rocm-setup.sh [--runtime-only]
# 既定は HIP のコンパイラ (hipcc) まで入れる。--runtime-only なら動かすための部品 (rocminfo、HIP の実行時) だけ。
# Windows 側は AMD のドライバだけでよい (WSL の libdxcore.so は ydkd が /usr/lib/wsl/lib に見せる)。internal/usage.md の ROCm の節
# 版を上げるときは下の 4 つを変える (ROCM_VER は /opt/rocm/core-<版> とパッケージの名前に出る)
set -e
AMDGPU_INSTALL_DIR=31.60
AMDGPU_INSTALL=amdgpu-install_31.60.316000-1_all.deb
ROCDXG_VER=1.2.2
ROCM_VER=10.1
DEV=1
case ${1:-} in
"") ;;
--runtime-only) DEV= ;;
*) echo "使い方: rocm-setup.sh [--runtime-only]" >&2; exit 2 ;;
esac
export DEBIAN_FRONTEND=noninteractive
apt-get update -q
apt-get install -y -q --no-install-recommends ca-certificates curl
T=$(mktemp -d)
curl -fsSL -o "$T/$AMDGPU_INSTALL" "https://repo.radeon.com/amdgpu-install/$AMDGPU_INSTALL_DIR/ubuntu/noble/$AMDGPU_INSTALL"
curl -fsSL -o "$T/rocdxg.deb" \
	"https://github.com/ROCm/librocdxg/releases/download/v$ROCDXG_VER/rocdxg-roct_${ROCDXG_VER}_amd64.deb"
apt-get install -y -q "$T/$AMDGPU_INSTALL"
apt-get update -q
pkgs="amdrocm-runtime$ROCM_VER"
[ -n "$DEV" ] && pkgs="$pkgs amdrocm-runtime-dev$ROCM_VER libstdc++-14-dev"
# $pkgs は分けて渡す
# shellcheck disable=SC2086
apt-get install -y -q --no-install-recommends $pkgs
dpkg -i "$T/rocdxg.deb"
rm -rf "$T"
echo "/opt/rocm/core-$ROCM_VER/lib" > /etc/ld.so.conf.d/rocm-core.conf
ldconfig
# ydk は /etc/profile.d を読まないので、コマンドを /usr/local/bin にリンクする
for f in "/opt/rocm/core-$ROCM_VER/bin"/*; do
	[ -f "$f" ] && [ -x "$f" ] && ln -sf "$f" /usr/local/bin/
done
echo "ROCm $ROCM_VER を入れました ($([ -n "$DEV" ] && echo hipcc まで || echo 実行時だけ))"
