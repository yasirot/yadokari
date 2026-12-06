#!/bin/bash
# 本物の nvidia-cdi-hook update-ldcache を、OCI の bundle を用意して動かす (GPU は要らない。internal/usage.md)。
# NVIDIA Container Toolkit のフックの手順 (/proc を tmpfs で隠し、コンテナの / に pivot_root して、封印した memfd の
# ldconfig を execveat する) が通るかを確かめる。root で、パッケージはイメージに入れずに /tmp に展開する:
#   nvcdihook.sh /mnt/c/.../nvidia-container-toolkit-base_1.20.2-1_amd64.deb
# パッケージは https://nvidia.github.io/libnvidia-container/stable/deb/amd64/ から (Windows 側で取ってよい)。
# 通れば終了コード 0 で、コンテナの / の etc/ld.so.cache に libz が入る。WSL2 でも同じに動く
set -u
DEB=${1:?nvidia-container-toolkit-base の .deb}
H=/tmp/nvcdihook
rm -rf $H
mkdir -p $H
cd $H
dpkg -x "$DEB" pkg
HOOK=$H/pkg/usr/bin/nvidia-cdi-hook
$HOOK --version | head -1
# コンテナの / (runc と同じく、マウントポイントにして /proc と /sys をマウントしておく)
R=$H/bundle/rootfs
mkdir -p $R
mount -t tmpfs rootfs $R
mkdir -p $R/etc/ld.so.conf.d $R/proc $R/sys $R/usr/lib/x86_64-linux-gnu $R/tmp
cp /etc/debian_version $R/etc/
printf 'include /etc/ld.so.conf.d/*.conf\n' > $R/etc/ld.so.conf
cp /usr/lib/x86_64-linux-gnu/libz.so.1* $R/usr/lib/x86_64-linux-gnu/
mount -t proc proc $R/proc
mount -t sysfs sysfs $R/sys 2>/dev/null
echo '{"ociVersion":"1.0.2","root":{"path":"rootfs"}}' > $H/bundle/config.json
echo "{\"ociVersion\":\"1.0.2\",\"id\":\"t\",\"status\":\"creating\",\"pid\":$$,\"bundle\":\"$H/bundle\"}" |
	$HOOK update-ldcache --ldconfig-path /sbin/ldconfig.real --folder /usr/lib/x86_64-linux-gnu
rc=$?
echo "update-ldcache の終了コード $rc"
grep -q libz $R/etc/ld.so.cache 2>/dev/null && echo "ld.so.cache に libz がある" || { echo "ld.so.cache に libz が無い"; rc=1; }
umount $R/sys $R/proc 2>/dev/null
umount $R
exit $rc
