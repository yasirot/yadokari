#!/bin/sh
# RAIL の PoC (internal/gui.md の段階 1): tools/build/ydkg-rail.sh が作った build/ydkg-rail.tar を、システムディストリの
# /opt (tmpfs を重ねる。system.img は読み取り専用) に展開する。ユーザーのディストリで root として動かす
# (システムディストリからは Windows のドライブが見えない)。ydkd を起動し直すと消える
#   ydk -u root sh /mnt/c/path/to/yadokari/tools/poc/rail/install.sh
set -eu
T=$(cd "$(dirname "$0")/../../.." && pwd)/build/ydkg-rail.tar
D=/mnt/ydkg/distro
mountpoint -q $D/opt || mount -t tmpfs -o mode=755 tmpfs $D/opt
rm -rf $D/opt/ydkg-rail
tar -C $D/opt -xf "$T"
chown -R root:root $D/opt/ydkg-rail
cp "$(dirname "$0")/start.sh" $D/run/rail-start.sh
echo "installed: $D/opt/ydkg-rail"
