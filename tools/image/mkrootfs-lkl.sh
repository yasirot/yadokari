# tools/image/rootfs-lib.sh が LKL の中 (ydkd --ram-root) で busybox の sh に実行させる部分。
#   引数: busybox のパス ubuntu-base の tar.gz のパス 種類 (ubuntu | debian | busybox) 中身の tar.gz のパス
#   (パスはどれも hostfs の /mnt/x/...。中身は ubuntu なら ubuntu-base、debian なら debian:trixie-slim の層)
# 2 つ目は mke2fs を使うためのもので、tools/dist/mksystem.ps1 は中身と同じ debian を渡す (mke2fs は下で入れる)
# / は空の ramfs、/dev/vdb が空のイメージ。Ubuntu の mke2fs で ext4 にするため、ubuntu-base をいったん ramfs に
# 展開して chroot で使う (Windows には mke2fs が無い)。そのあと ext4 に中身を入れる
set -eu
BB=$1
TAR=$2
KIND=$3
CONTENT=${4:-$TAR}
"$BB" mkdir -p /bin
"$BB" --install -s /bin
export PATH=/bin
case $KIND in
ubuntu) LABEL=ubuntu ;;
debian) LABEL=debian ;;
busybox) LABEL=busybox ;;
*) echo "種類が違います: $KIND (ubuntu、debian か busybox)" >&2; exit 2 ;;
esac

echo "$(basename "$TAR") を ramfs に展開します (mke2fs を使うため)"
mkdir -p /u /new
tar -xzf "$TAR" -C /u
mkdir -p /u/dev /u/proc
mount --bind /dev /u/dev
mount -t proc proc /u/proc
# Docker Hub の debian:trixie-slim には mke2fs が無い。ramfs の中だけで入れる (ext4 に入れる中身は変えない)
if [ ! -x /u/usr/sbin/mke2fs ]; then
	echo "mke2fs を入れます (e2fsprogs。ramfs の中だけ)"
	sh "$(dirname "$0")/system/ydk-fixup" /u lkl >/dev/null
	cat /etc/resolv.conf > /u/etc/resolv.conf
	# ramfs は空き容量を 0 と答え、apt が断る。ダウンロード先だけ、イメージの tar と同じ Windows のフォルダにする
	mkdir -p "$(dirname "$TAR")/apt" /u/var/cache/apt/archives
	mount --bind "$(dirname "$TAR")/apt" /u/var/cache/apt/archives
	chroot /u /usr/bin/env PATH=/usr/sbin:/usr/bin:/sbin:/bin DEBIAN_FRONTEND=noninteractive sh -c \
		'apt-get update -q && apt-get install -y -q --no-install-recommends -o APT::Sandbox::User=root e2fsprogs'
	umount /u/var/cache/apt/archives
fi
echo "/dev/vdb を ext4 にします"
chroot /u /usr/sbin/mke2fs -q -F -t ext4 -L "$LABEL" /dev/vdb
mount -t ext4 /dev/vdb /new

# resolv.conf、hostname、hosts、apt の設定などはシステムディストリの取り込み (ydk --import) と同じ ydk-fixup で
FIXUP=$(dirname "$0")/system/ydk-fixup

tar_root() {
	echo "$KIND の中身を ext4 に展開します"
	tar -xzf "$CONTENT" -C /new
	sh "$FIXUP" /new lkl
	cd /
}

busybox_root() {
	echo "busybox を ext4 に入れます"
	cd /new
	mkdir -p bin sbin etc proc sys dev run tmp root home mnt var/log usr/bin usr/sbin
	chmod 1777 tmp
	chmod 700 root
	cp "$BB" bin/busybox
	chmod 755 bin/busybox
	# アプレットは /bin/busybox への相対のリンク (--install -s は実行中のパス、つまり hostfs を指してしまう)
	for a in $("$BB" --list); do
		[ "$a" = busybox ] || ln -s busybox "bin/$a"
	done
	printf 'root:x:0:0:root:/root:/bin/sh\nnobody:x:65534:65534:nobody:/nonexistent:/bin/false\n' > etc/passwd
	printf 'root:x:0:\nnogroup:x:65534:\n' > etc/group
	# ログインシェル (ydk で入ったとき) のプロンプト
	printf 'export PS1='\''\\u@\\h:\\w\\$ '\''\n' > etc/profile
	sh "$FIXUP" /new lkl
	echo "busybox: $("$BB" | head -n 1)"
	cd /
}

case $KIND in
ubuntu | debian) tar_root ;;
busybox) busybox_root ;;
esac
umount /new

echo "e2fsck"
chroot /u /usr/sbin/e2fsck -fn /dev/vdb
umount /u/proc
umount /u/dev
sync
