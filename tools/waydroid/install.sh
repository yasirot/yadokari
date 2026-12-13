#!/bin/bash
# yadokari の Waydroid の一式を入れる (root で。Ubuntu と Debian)。ydk-waydroid.tar.gz (tools/waydroid/mkpkg.ps1 が作る) を
# ディストリの中で展開したフォルダで動かす:
#   tar xzf /mnt/c/Users/me/Downloads/ydk-waydroid.tar.gz -C /tmp
#   bash /tmp/ydk-waydroid/install.sh [--user 名前] [--gapps] [--no-init]
#     --user 名前   Android のセッションを動かすユーザー (既定は uid 1000 の人。いなければ android を uid 1000 で作る)
#     --gapps       Google のアプリ入りのイメージにする (waydroid init -s GAPPS)
#     --no-init     Android のイメージを取ってこない (waydroid init を後で自分でする。手当ては init の後に ydk-waydroid setup)
# 中でやること: 要るパッケージ、Waydroid の apt のリポジトリと waydroid、/opt/ydk-waydroid と ydk-waydroid のコマンド、
# ユーザー、waydroid init (イメージは約 1GB)、yadokari の手当て (setup.sh。internal/android.md)。何度動かしてもよい
set -eu
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PREFIX=/opt/ydk-waydroid
user=""
gapps=0
init=1
while [ $# -gt 0 ]; do
	case "$1" in
	--user) user=${2:?--user に名前を付けてください}; shift ;;
	--gapps) gapps=1 ;;
	--no-init) init=0 ;;
	-h|--help) sed -n '2,10p' "$0"; exit 0 ;;
	*) echo "知らない引数です: $1" >&2; exit 2 ;;
	esac
	shift
done
fail() { echo "install.sh: $*" >&2; exit 1; }
[ "$(id -u)" = 0 ] || fail "root で動かしてください (ydk -n 名前 で入ると root です)"
[ -f "$HERE/ydk-waydroid" ] && [ -d "$HERE/lib" ] || fail "展開したフォルダの中の install.sh を動かしてください"
. /etc/os-release
case " ${ID:-} ${ID_LIKE:-} " in
*" ubuntu "*|*" debian "*) ;;
*) fail "今は Ubuntu と Debian だけです (このディストリは ${PRETTY_NAME:-不明})" ;;
esac
codename=${VERSION_CODENAME:-}
[ -n "$codename" ] || fail "/etc/os-release に VERSION_CODENAME がありません"
export DEBIAN_FRONTEND=noninteractive

echo "== 1/6 要るパッケージを入れます"
apt-get update -qq
# gcc は音声の HAL の入れ物のビルド (setup.sh)、python3 はイメージの手当て、dbus は Waydroid の container manager
apt-get install -y -qq --no-install-recommends curl ca-certificates gnupg kmod python3 gcc dbus >/dev/null

echo "== 2/6 Waydroid のリポジトリ ($codename) と waydroid を入れます"
curl -fsSI "https://repo.waydro.id/dists/$codename/Release" >/dev/null ||
	fail "repo.waydro.id に $codename がありません (Waydroid が対応している版か確かめてください)"
curl --proto =https --tlsv1.2 -fsS https://repo.waydro.id/waydroid.gpg -o /usr/share/keyrings/waydroid.gpg
echo "deb [signed-by=/usr/share/keyrings/waydroid.gpg] https://repo.waydro.id/ $codename main" > /etc/apt/sources.list.d/waydroid.list
apt-get update -qq
apt-get install -y -qq waydroid >/dev/null
echo "   $(dpkg-query -W -f='${Package} ${Version}' waydroid)"

echo "== 3/6 yadokari の道具を $PREFIX に置きます"
rm -rf "$PREFIX"
mkdir -p "$PREFIX"
cp -r "$HERE/lib/." "$PREFIX/"
# root で動かすものなので、ほかの人が書けないようにする (Windows で作った tar はパーミッションが 666 / 777 のことがある)
chown -R root:root "$PREFIX"
chmod -R u=rwX,go=rX "$PREFIX"
install -o root -g root -m 755 "$HERE/ydk-waydroid" /usr/local/bin/ydk-waydroid

echo "== 4/6 Android のセッションのユーザー"
# win32-rail の Wayland のソケット (/mnt/ydkg/runtime-dir) は uid 1000 の人だけが使える (WSLg と同じ)
[ -n "$user" ] || user=$(getent passwd 1000 | cut -d: -f1 || true)
if [ -z "$user" ]; then
	user=android
	id "$user" >/dev/null 2>&1 || useradd -m -u 1000 -s /bin/bash "$user"
	echo "   uid 1000 の人がいないので、$user を作りました"
elif ! id "$user" >/dev/null 2>&1; then
	if getent passwd 1000 >/dev/null; then useradd -m -s /bin/bash "$user"; else useradd -m -u 1000 -s /bin/bash "$user"; fi
	echo "   $user を作りました"
fi
uid=$(id -u "$user")
echo "   $user (uid $uid)"
[ "$uid" = 1000 ] || echo "   注意: GUI の窓を出せるのは uid 1000 の人だけです ($user は uid $uid)"
echo "YW_USER=$user" > /etc/ydk-waydroid.conf

echo "== 5/6 Android のイメージ (waydroid init)"
if [ -f /var/lib/waydroid/waydroid.cfg ]; then
	echo "   もう用意してあります (取り直すなら waydroid init -f)"
elif [ $init = 1 ]; then
	echo "   イメージを取ってきます (約 1GB。回線によって数分かかります)"
	if [ $gapps = 1 ]; then waydroid init -s GAPPS; else waydroid init; fi
else
	echo "   --no-init なので飛ばしました"
fi

echo "== 6/6 yadokari の手当て"
if [ -f /var/lib/waydroid/waydroid.cfg ]; then
	bash "$PREFIX/setup.sh"
else
	echo "   イメージが無いので飛ばしました (waydroid init の後に ydk-waydroid setup)"
fi

echo
echo "入れ終わりました。"
# waydroid_install.bat (DIST) から呼ばれたときは、設定と使い方の案内はそちらが出す
[ -n "${YDK_WAYDROID_INSTALLER:-}" ] && exit 0
[ -n "${WAYLAND_DISPLAY:-}" ] ||
	echo "- 注意: GUI が使えません。Windows の .ydk.conf のこのディストリの節に gui = win32-rail を書いてください"
[ -e /sys/class/net/eth0 ] ||
	echo "- 注意: eth0 がありません。Android のネットワークに net = true が要ります"
cat <<EOF
- Windows の .ydk.conf のこのディストリの節 (ランチャーの「設定」でも直せます):
    net = true
    gui = win32-rail
    memory-min = 1G
    memory-max = 8G
  GPU で描くときは gui = win32-gpu-rail にして、gpu = true と native_gpu = true も書きます (ydkd が起動のたびに
  GPU の部品を Android に置きます。書かなければソフトウェアで描きます)
  書き足したら ydk -n 名前 --shutdown で止めてから使ってください
- 使い方 (Windows から):
    ydk -n 名前 ydk-waydroid start     起動して、終わったら Android の画面を出します (初回は数分)
    ydk -n 名前 ydk-waydroid show      画面をもう一度出します
    ydk -n 名前 ydk-waydroid stop      止めます (ydk --shutdown の前に)
    ydk -n 名前 ydk-waydroid compile   アプリを AOT でコンパイルします (起動した後に 1 回。速くなります)
EOF
