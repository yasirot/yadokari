#!/bin/sh
# Phase 5 (互換性の試験) のイメージ build/compat.img に試験の道具を入れる。root で、LKL の中で動かす:
#   tools\image\mkimage.ps1 -Out build\compat.img -SizeGB 32
#   ydkd --no-tty build\compat.img /bin/sh /mnt/c/path/to/yadokari/tests/compat/compat-setup.sh
# 同じイメージのコピーを WSL2 で chroot して基準にする (tests/compat/compat-wsl.sh)。版を揃えるため、試験の道具は
# このイメージにだけ入れる。
# - Python の回帰テスト (libpython3.12-testsuite)、Go (golang-go)、stress-ng、gVisor のテストが使うもの
# - 一般ユーザー tester (uid 1000)。root だと飛ばされる試験 (権限まわり) を見るため
set -e
export DEBIAN_FRONTEND=noninteractive
apt-get update -q
apt-get install -y -q --no-install-recommends \
	python3 libpython3.12-testsuite python3-venv python3-dev \
	golang-go gcc g++ make libc6-dev pkg-config \
	stress-ng strace procps psmisc iproute2 iputils-ping netbase ca-certificates \
	locales tzdata less file xz-utils git sudo coreutils util-linux time
# Python の試験の一部は UTF-8 のロケールを使う
sed -i 's/^# *\(en_US.UTF-8\)/\1/' /etc/locale.gen
locale-gen
if ! id tester >/dev/null 2>&1; then
	useradd -m -u 1000 -s /bin/bash tester 2>/dev/null || useradd -m -s /bin/bash tester
fi
echo 'tester ALL=(ALL) NOPASSWD:ALL' > /etc/sudoers.d/tester
chmod 440 /etc/sudoers.d/tester
mkdir -p /opt/compat
apt-get clean
echo compat-setup: ok
