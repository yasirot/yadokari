#!/bin/sh
# Distrobox (Docker の形) を試す。root で、dockerd の動いている ydkd の中で動かす:
#   ydk -n 名前 -- sh /mnt/d/path/to/yadokari/tests/distrobox/check.sh [イメージ]
# distrobox (Ubuntu の apt) と一般ユーザー user (docker の組) が無ければ足す。コンテナ ydkdbox-check を作り直して入り、
# 中のユーザー、ディストリ、/run/host (ホストの /)、HOME、ホストとファイルが同じかを見る。最後に消す。
# distrobox enter は渡したコマンドを eval し直すので、コマンドに $ を書かない
# 注意: ユーザー user を作り、イメージの distrobox を入れる。試験用のイメージだけで使う
IMG=${1:-docker.io/library/debian:stable-slim}
NAME=ydkdbox-check
fail() { echo "NG: $*"; exit 1; }

# / のマウントの伝播 (boot.c が共有にする)。private だと Docker の rslave の bind でコンテナが起動しない
awk '$5 == "/" { for (i = 7; $i != "-"; i++) if ($i ~ /^shared:/) s = 1 } END { exit !s }' /proc/self/mountinfo ||
	fail "/ が shared でない ($(awk '$5 == "/"' /proc/self/mountinfo))"
docker info >/dev/null 2>&1 || fail "dockerd が動いていない"
if ! command -v distrobox >/dev/null; then
	apt-get update -q >/dev/null && DEBIAN_FRONTEND=noninteractive apt-get install -y -q distrobox >/dev/null ||
		fail "distrobox を入れられない"
fi
echo "distrobox: $(distrobox version 2>&1 | sed 's/.*: //')"
id user >/dev/null 2>&1 || useradd -m -s /bin/bash -G docker user || fail "user を作れない"
id -nG user | grep -qw docker || usermod -aG docker user

su - user -c "distrobox rm -f $NAME" >/dev/null 2>&1
su - user -c "distrobox create -n $NAME -i $IMG -Y" || fail "distrobox create"
mark=$(mktemp -p /home/user)
chown user "$mark"
out=$(su - user -c "timeout 900 distrobox enter $NAME -- sh -c 'id -un; sed -n s/^ID=//p /etc/os-release; test -d /run/host/etc && echo host; printenv HOME; test -e $mark && echo mark'" 2>&1)
rc=$?
echo "$out" | tail -8
rm -f "$mark"
[ $rc -eq 0 ] || fail "distrobox enter (rc=$rc)"
want="user $(echo "$IMG" | sed 's|.*/||; s|:.*||') host /home/user mark"
got=$(echo "$out" | tail -5 | tr '\n' ' ' | sed 's/ $//')
[ "$got" = "$want" ] || fail "中身が違う: '$got' (期待 '$want')"
su - user -c "distrobox rm -f $NAME" >/dev/null 2>&1
echo ok
