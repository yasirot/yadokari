# mkrootfs-ubuntu.sh と mkrootfs-busybox.sh が読み込む部分 (. tools/image/rootfs-lib.sh)。MSYS2 の bash で使う。
# Windows には mke2fs が無いので、ext4 は LKL 自身で作る:
#   1. 空のイメージを作り、ydkd --ram-root (rootfs なし、/ は空の ramfs) に --disk で /dev/vdb として渡す
#   2. Docker Hub の busybox (musl の静的リンク) を hostfs から動かし、tools/image/mkrootfs-lkl.sh を実行する。
#      ubuntu-base を ramfs に展開し、chroot して Ubuntu の mke2fs で ext4 にし、中身を入れる
#      (種類が debian なら、中身は Docker Hub の debian:trixie-slim。mke2fs は ubuntu-base のものを使う)
. "$(dirname "${BASH_SOURCE[0]}")/../build/env.sh"
REL=${REL:-24.04}
VER=${VER:-24.04.5}
# debian:trixie-slim は debootstrap --variant=minbase に、文書 (copyright のほか) と翻訳を入れない dpkg の設定を足したもの
DEBIAN_TAG=${DEBIAN_TAG:-trixie-slim}
# 取得したアーカイブの置き場 (2 回目からは取得しない)
CACHE=${CACHE:-$WORK/cache}
YDKD=${YDKD:-$BUILD/host/ydkd.exe}
UBUNTU_TAR=$CACHE/ubuntu-base-$VER-base-amd64.tar.gz
BB=$CACHE/busybox/busybox

[ -x "$YDKD" ] || { echo "$YDKD がありません (先に tools/build/build-all.sh を動かしてください)" >&2; exit 1; }
mkdir -p "$CACHE"

# ubuntu-base (cdimage.ubuntu.com。docker の ubuntu イメージと同じ中身)。SHA256SUMS で確かめる
fetch_ubuntu_base() {
	[ -f "$UBUNTU_TAR" ] && return
	local tar url
	tar=$(basename "$UBUNTU_TAR")
	url=https://cdimage.ubuntu.com/ubuntu-base/releases/$REL/release
	echo "$url/$tar を取得します"
	curl -fsSL -o "$UBUNTU_TAR.part" "$url/$tar"
	curl -fsSL -o "$CACHE/SHA256SUMS" "$url/SHA256SUMS"
	(cd "$CACHE" && grep "$tar\$" SHA256SUMS | sed "s/$tar/$tar.part/" | sha256sum -c -)
	mv "$UBUNTU_TAR.part" "$UBUNTU_TAR"
}

# Docker Hub の busybox:musl (静的リンク。glibc 版は共有ライブラリを使う)
fetch_busybox() {
	[ -f "$BB" ] && return
	local layers x l
	echo "Docker Hub から busybox:musl を取得します"
	layers=$(python3 "$ROOT/tools/image/dockerhub-pull.py" busybox:musl "$CACHE/busybox/layers")
	x=$CACHE/busybox/x
	rm -rf "$x"
	mkdir -p "$x"
	for l in $layers; do
		tar -xzf "$l" -C "$x"
	done
	if x86_64-w64-mingw32-readelf -l "$x/bin/busybox" | grep -q INTERP; then
		echo "busybox が静的リンクではありません" >&2
		exit 1
	fi
	cp "$x/bin/busybox" "$BB"
	rm -rf "$x"
}

# Docker Hub の debian (層は 1 つ)。タグの指す先が変わったら取り直す。DEBIAN_TAR に層のパスを入れる
fetch_debian() {
	local layers
	echo "Docker Hub から debian:$DEBIAN_TAG を確かめます"
	layers=$(python3 "$ROOT/tools/image/dockerhub-pull.py" "debian:$DEBIAN_TAG" "$CACHE/debian-$DEBIAN_TAG")
	if [ "$(echo "$layers" | wc -l)" != 1 ]; then
		echo "debian:$DEBIAN_TAG の層が 1 つではありません:" >&2
		echo "$layers" >&2
		exit 1
	fi
	DEBIAN_TAR=$layers
}

# LKL の中から見たパス (hostfs: D:/x → /mnt/d/x)
lkpath() {
	local w
	w=$(cygpath -m "$1")
	echo "/mnt/${w:0:1}" | tr 'A-Z' 'a-z' | tr -d '\n'
	echo "${w:2}"
}

# mkrootfs_lkl 出力 大きさ 種類 (ubuntu | debian | busybox)
mkrootfs_lkl() {
	local out=$1 size=$2 kind=$3 content
	fetch_ubuntu_base
	fetch_busybox
	content=$UBUNTU_TAR
	if [ "$kind" = debian ]; then
		fetch_debian
		content=$DEBIAN_TAR
	fi
	mkdir -p "$(dirname "$out")"
	rm -f "$out"
	truncate -s "$size" "$out"
	# ydkd は MSYS2 のプログラムではないので、/mnt/... の引数を Windows のパスに変換させない
	MSYS2_ARG_CONV_EXCL='*' "$YDKD" --no-tty --ram-root --disk "$(cygpath -w "$out")" \
		"$(lkpath "$BB")" sh "$(lkpath "$ROOT/tools/image/mkrootfs-lkl.sh")" \
		"$(lkpath "$BB")" "$(lkpath "$UBUNTU_TAR")" "$kind" "$(lkpath "$content")"
	ls -la "$out"
}
