#!/bin/bash
# Phase 3: rootfs に入れるサーバー (nginx、redis、PostgreSQL) を WSL の Ubuntu の apt から取得して展開する。
# システムには入れない (apt-get download と dpkg -x だけ。root は要らない)。
# 出力: ~/lkl/debs/stage (tools/image/mkrootfs.sh が rootfs にコピーする)
set -eu
D=${DEBS:-$HOME/lkl/debs}
PKGS="nginx nginx-common redis-server redis-tools libjemalloc2 liblzf1 postgresql-16 postgresql-client-16 libpq5"
mkdir -p "$D"
cd "$D"
# shellcheck disable=SC2086
apt-get download $PKGS
rm -rf stage
mkdir stage
for d in *.deb; do
	dpkg -x "$d" stage
done
echo "展開しました: $D/stage ($(du -sh stage | cut -f1))"
