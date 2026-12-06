#!/bin/bash
# rootfs を ext4 イメージにする。出力: build/rootfs.img
# - /bin: 静的リンクの busybox とテスト用プログラム (tests/linux/*.c)
# - /usr/bin: 動的リンクのプログラム (WSL の Ubuntu の bash と coreutils の一部、テスト用プログラムの
#   動的リンク版)。共有ライブラリと ld.so は ldd で調べて同じパスに入れる (Phase 2e)
# YDK_REPO はリポジトリの WSL から見たパス (例 /mnt/c/path/to/yadokari。標準入力で流すので場所から求められない)
set -eu
ROOT=${YDK_REPO:?YDK_REPO にリポジトリのパスを入れてください (例 /mnt/c/path/to/yadokari)}
OUT=$ROOT/build/rootfs.img
SIZE=${SIZE:-768M}
# サーバー (tools/image/fetch-servers.sh で展開したもの)。無ければ入れない
STAGE=${STAGE:-$HOME/lkl/debs/stage}
BB=${BB:-/bin/busybox}
# 動的リンクで入れるホストのプログラム
DYN_PROGS=${DYN_PROGS:-"bash ls cat echo env id uname wc sort head tail mkdir rm cp mv ln date sleep true false expr seq tr grep sed vim"}

if ! file -L "$BB" | grep -q 'statically linked\|static-pie'; then
	echo "$BB は静的リンクではありません (busybox-static パッケージが必要です)" >&2
	exit 1
fi

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
mkdir -p "$T"/{bin,sbin,etc,proc,sys,dev,tmp,root,usr/bin,usr/sbin}
chmod 1777 "$T/tmp"
cp "$BB" "$T/bin/busybox"
# テスト用プログラム (tests/linux/*.c)。dyn*.c は動的リンクだけ、ほかは静的リンクで /bin に、
# thrtest と sigtest は動的リンク版も /usr/bin に (名前の後ろに -dyn)
for src in "$ROOT"/tests/linux/*.c; do
	n=$(basename "$src" .c)
	case $n in
	dyn*) gcc -O2 -pthread -o "$T/usr/bin/$n" "$src" -ldl ;;
	*) gcc -O2 -static -pthread -mavx2 -o "$T/bin/$n" "$src" ;;
	esac
	case $n in
	thrtest | sigtest) gcc -O2 -pthread -mavx2 -o "$T/usr/bin/$n-dyn" "$src" ;;
	esac
done
for a in $("$BB" --list); do
	[ "$a" = busybox ] || ln -sf busybox "$T/bin/$a"
done

# 動的リンクのプログラムと、それが使う共有ライブラリ (シンボリックリンクはたどって実体を入れる)
bins=()
for p in $DYN_PROGS; do
	src=$(type -P "$p" || true)
	case $src in
	/*) cp -L "$src" "$T/usr/bin/$p"; bins+=("$src") ;;
	*) echo "$p が見つかりません (飛ばします)" >&2 ;;
	esac
done
bins+=("$T"/usr/bin/*)

# サーバー (Phase 3): nginx、redis、PostgreSQL。パッケージの中身をコピーし、使う共有ライブラリは下で足す
SRV_LIBDIR=""
if [ -d "$STAGE" ]; then
	S=$STAGE
	mkdir -p "$T/usr/sbin" "$T/usr/lib/postgresql" "$T/usr/share" "$T/etc/nginx" "$T/etc/redis"
	cp -a "$S/usr/sbin/nginx" "$T/usr/sbin/"
	cp -a "$S/etc/nginx/." "$T/etc/nginx/"
	mkdir -p "$T/etc/nginx/sites-enabled" "$T/etc/nginx/modules-enabled" "$T/var/www/html" "$T/var/log/nginx" "$T/var/lib/nginx"
	ln -sf /etc/nginx/sites-available/default "$T/etc/nginx/sites-enabled/default"
	[ -d "$S/usr/share/nginx" ] && cp -a "$S/usr/share/nginx" "$T/usr/share/"
	printf '<html><body><h1>nginx on LKL</h1></body></html>\n' > "$T/var/www/html/index.html"
	cp -a "$S/usr/bin/redis-"* "$T/usr/bin/"
	cp -a "$S/etc/redis/." "$T/etc/redis/"
	mkdir -p "$T/var/lib/redis" "$T/var/log/redis"
	# PostgreSQL 16 (JIT の llvmjit は LLVM が大きいので入れない。jit = off で使う)
	cp -a "$S/usr/lib/postgresql/16" "$T/usr/lib/postgresql/"
	rm -rf "$T/usr/lib/postgresql/16/lib/llvmjit"* "$T/usr/lib/postgresql/16/lib/bitcode"
	mkdir -p "$T/usr/share/postgresql"
	cp -a "$S/usr/share/postgresql/16" "$T/usr/share/postgresql/"
	ln -sf ../lib/postgresql/16/bin/psql "$T/usr/bin/psql"
	ln -sf ../lib/postgresql/16/bin/pg_ctl "$T/usr/bin/pg_ctl"
	ln -sf ../lib/postgresql/16/bin/initdb "$T/usr/bin/initdb"
	mkdir -p "$T/var/lib/postgresql" "$T/var/log/postgresql"
	mkdir -p "$T/usr/lib/x86_64-linux-gnu"
	cp -a "$S/usr/lib/x86_64-linux-gnu/." "$T/usr/lib/x86_64-linux-gnu/"
	# 時刻帯 (PostgreSQL はシステムの tzdata を使う)
	[ -d /usr/share/zoneinfo ] && cp -a /usr/share/zoneinfo "$T/usr/share/"
	bins+=("$T/usr/sbin/nginx" "$T/usr/bin/redis-check-rdb" "$T/usr/bin/redis-cli"
	       "$T"/usr/lib/postgresql/16/bin/* "$T"/usr/lib/postgresql/16/lib/*.so)
	SRV_LIBDIR=$S/usr/lib/x86_64-linux-gnu
	echo "サーバーを入れました: $(ls "$T/usr/sbin/nginx" "$T/usr/bin/redis-check-rdb" "$T/usr/lib/postgresql/16/bin/postgres" | tr '\n' ' ')"
fi

# dlopen で使うもの: libm (dyntest)、libgcc_s (glibc が pthread_exit / pthread_cancel の巻き戻しに使う)
libs=(/lib/x86_64-linux-gnu/libm.so.6 /lib/x86_64-linux-gnu/libgcc_s.so.1)
for b in "${bins[@]}"; do
	[ -f "$b" ] || continue
	while read -r l; do
		# パッケージからコピーしたもの (サーバーのライブラリ) はもう入っている
		case $l in "$SRV_LIBDIR"/*) continue ;; esac
		libs+=("$l")
	done < <(LD_LIBRARY_PATH=$SRV_LIBDIR ldd "$b" 2>/dev/null | awk '/=> \//{print $3} /^\t\/.*ld-linux/{print $1}')
done
for l in $(printf '%s\n' "${libs[@]}" | sort -u); do
	mkdir -p "$T$(dirname "$l")"
	cp -L "$l" "$T$l"
done
cp /etc/ld.so.cache "$T/etc/ld.so.cache"
# 端末 (Phase 2f): ydkd は TERM=xterm-256color にする。bash の行編集 (readline) は terminfo を見る
for t in x/xterm-256color x/xterm v/vt100 d/dumb l/linux; do
	[ -f "/usr/share/terminfo/$t" ] || continue
	mkdir -p "$T/usr/share/terminfo/$(dirname "$t")"
	cp -L "/usr/share/terminfo/$t" "$T/usr/share/terminfo/$t"
done
[ -f /etc/inputrc ] && cp /etc/inputrc "$T/etc/inputrc"
# vim の実行時のファイル (構文の色分け、ftplugin、ヘルプ) と設定。vi は busybox のまま
if [ -f "$T/usr/bin/vim" ] && [ -d /usr/share/vim ]; then
	cp -a /usr/share/vim "$T/usr/share/"
	[ -d /etc/vim ] && cp -a /etc/vim "$T/etc/"
fi

echo lkl > "$T/etc/hostname"
{
	printf 'root:x:0:0:root:/root:/bin/sh\n'
	printf 'www-data:x:33:33:www-data:/var/www:/usr/sbin/nologin\n'
	printf 'redis:x:101:101:redis:/var/lib/redis:/usr/sbin/nologin\n'
	printf 'postgres:x:102:102:PostgreSQL administrator:/var/lib/postgresql:/bin/sh\n'
	printf 'nobody:x:65534:65534:nobody:/nonexistent:/usr/sbin/nologin\n'
} > "$T/etc/passwd"
{
	printf 'root:x:0:\n'
	printf 'www-data:x:33:\n'
	printf 'redis:x:101:\n'
	printf 'postgres:x:102:\n'
	printf 'nogroup:x:65534:\n'
} > "$T/etc/group"
printf 'Hello from yadokari\n' > "$T/etc/motd"
# 名前の解決 (Phase 3): /etc/hosts を先に見る。/etc/resolv.conf は ydkd が起動時に Windows の DNS から作る
printf '127.0.0.1\tlocalhost\n::1\tlocalhost ip6-localhost ip6-loopback\n' > "$T/etc/hosts"
printf 'passwd: files\ngroup: files\nshadow: files\nhosts: files dns\nnetworks: files\nprotocols: files\nservices: files\n' > "$T/etc/nsswitch.conf"
[ -f /etc/services ] && cp /etc/services "$T/etc/services"
[ -f /etc/protocols ] && cp /etc/protocols "$T/etc/protocols"

rm -f "$OUT"
truncate -s "$SIZE" "$OUT"
# 持ち主: mkfs.ext4 -d はファイルの uid / gid をそのままコピーするので、サーバーのディレクトリは root 以外にする
# (fakeroot が無いので、debugfs で mkfs の後に変える)
mkfs.ext4 -q -F -d "$T" -L lklroot "$OUT"
if [ -d "$STAGE" ]; then
	debugfs -w "$OUT" >/dev/null 2>&1 <<-EOF
	set_inode_field /var/lib/redis uid 101
	set_inode_field /var/lib/redis gid 101
	set_inode_field /var/log/redis uid 101
	set_inode_field /var/log/redis gid 101
	set_inode_field /var/lib/postgresql uid 102
	set_inode_field /var/lib/postgresql gid 102
	set_inode_field /var/log/postgresql uid 102
	set_inode_field /var/log/postgresql gid 102
	set_inode_field /var/lib/nginx uid 33
	set_inode_field /var/lib/nginx gid 33
	EOF
fi
ls -la "$OUT"
file -L "$BB"
echo "共有ライブラリ:"
(cd "$T" && find lib lib64 usr/lib -type f 2>/dev/null | sort)
du -sh "$T"
