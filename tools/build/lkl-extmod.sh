#!/bin/bash
# 外部モジュールをビルドするためのパッケージ linux-headers-<版>_amd64.deb を、LKL をビルドした木から作る。
#   tools/build/lkl-extmod.sh [出力のディレクトリ]   # 既定は $BUILD/host (lkl.dll の隣。DIST にも入る)
# 中身は usr/src/linux-headers-<版>/ (build の木。Debian の linux-headers と同じく scripts/package/install-extmod-build
# で作る) と lib/modules/<版>/ (modules.builtin など、build へのリンク)。入れると depmod と、DKMS の autoinstall
# (/etc/kernel/header_postinst.d) が動く。ユーザーのディストリで sudo apt install <パス>/linux-headers-$(uname -r)_amd64.deb
# WSL2 の専用インスタンスで、tools/build/lkl-build.sh の後に動かす (scripts の道具を Linux 向けに作るため。MSYS2 で
# ビルドした木の scripts は PE)。tools\wsl-build.ps1 が呼ぶ
set -eu
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
OUTD=${1:-$BUILD/host}
cd "$WORK/linux"
grep -qx CONFIG_MODULES=y .config || { echo "エラー: CONFIG_MODULES=y でビルドした木ではありません" >&2; exit 1; }
[ -f Module.symvers ] || { echo "エラー: Module.symvers がありません (tools/build/lkl-build.sh)" >&2; exit 1; }
REL=$(cat include/config/kernel.release)
case $REL in
*"$(lkl_localversion)") ;;
*) echo "エラー: 木の版 $REL が今のパッチと設定のもの ($(lkl_localversion)) ではありません (tools/build/lkl-build.sh)" >&2
	exit 1 ;;
esac
STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
HDR=usr/src/linux-headers-$REL
# install-extmod-build が呼ぶ make。カーネルをビルドしたときと同じ変数を渡す
cat > "$STAGE/kmake" <<EOF
#!/bin/sh
exec make ARCH=lkl CROSS_COMPILE=x86_64-w64-mingw32- CC="$WORK/bin/lkl-cc" CLANG_TARGET_FLAGS=x86_64-pc-cygwin LLVM_IAS=0 \
	LOCALVERSION="$(lkl_localversion)" "\$@"
EOF
chmod +x "$STAGE/kmake"
# install-extmod-build は CC と HOSTCC が違うと scripts/basic と modpost を CC で作り直す。それを使って静的にリンクし、
# ビルドした機械 (Ubuntu 26.04) より古い glibc のディストリでも動くようにする。glibc (LGPL) が中に入るので、版を
# Built-Using に書き、tools/mksources.ps1 が同じ版のソースを配布物に添えるものに入れる
srctree=. SRCARCH=lkl CC="gcc -static" HOSTCC=gcc MAKE="$STAGE/kmake" \
	sh scripts/package/install-extmod-build "$STAGE/pkg/$HDR"
rm "$STAGE/kmake"
P=$STAGE/pkg
# 外部モジュール向けの設定: カーネルの .config を、モジュールのコンパイラ (lkl-mcc。gcc の -mabi=ms) で評価し直す。
# kbuild はこれで gcc のオプションを付け、DKMS も clang を前提にしない (CC=clang を足さない)。違ってよいのは
# コンパイラと道具の情報だけで、構造体の並びなどに効く設定が違えば止める
MC=$STAGE/mcfg
mkdir -p "$MC/include/config" "$MC/include/generated"
cp .config "$MC/.config"
mvars=(ARCH=lkl CROSS_COMPILE= CC="$WORK/bin/lkl-mcc" LD=ld)
KCONFIG_CONFIG=$MC/.config make -s "${mvars[@]}" olddefconfig >/dev/null
KCONFIG_CONFIG=$MC/.config KCONFIG_AUTOCONFIG=$MC/include/config/auto.conf \
	KCONFIG_AUTOHEADER=$MC/include/generated/autoconf.h make -s "${mvars[@]}" syncconfig >/dev/null
bad=$(diff <(sort include/config/auto.conf) <(sort "$MC/include/config/auto.conf") | sed -n 's/^[<>] //p' |
	grep -vE '^CONFIG_(CC_|GCC_|CLANG_|AS_|LD_|TOOLS_SUPPORT_RELR|HAVE_CFI_ICALL_NORMALIZE_INTEGERS_CLANG|PAHOLE_)' || true)
if [ -n "$bad" ]; then
	echo "エラー: モジュールのコンパイラで評価し直すと、コンパイラの情報のほかにも違う設定があります:" >&2
	echo "$bad" >&2
	exit 1
fi
cp "$MC/.config" "$P/$HDR/.config"
cp "$MC/include/config/auto.conf" "$P/$HDR/include/config/auto.conf"
cp "$MC/include/generated/autoconf.h" "$P/$HDR/include/generated/autoconf.h"
# make modules_install は build の System.map が無いと depmod を飛ばす。vmlinux は PE なので mingw の nm で読む
# (ld -r のままなので番地は節の中の位置。depmod が使うのは名前だけ)
x86_64-w64-mingw32-nm -n vmlinux | sed -f scripts/mksysmap > "$P/$HDR/System.map"
tr -d '\r' < "$ROOT/tools/build/lkl-mcc" > "$P/$HDR/scripts/lkl-mcc"
chmod +x "$P/$HDR/scripts/lkl-mcc"
tr -d '\r' < "$ROOT/tools/build/extmod.mk" > "$P/$HDR/GNUmakefile"
for f in "$P/$HDR/scripts/basic/fixdep" "$P/$HDR/scripts/mod/modpost"; do
	file "$f" | grep -q 'statically linked' || { echo "エラー: $f が静的にリンクされていません" >&2; exit 1; }
done
MOD=lib/modules/$REL
mkdir -p "$P/$MOD"
cp modules.builtin modules.builtin.modinfo modules.order "$P/$MOD/"
ln -s "/$HDR" "$P/$MOD/build"

# depmod が作るもの (パッケージの中身にはせず、postinst が作り、purge で消す)
DEPMOD_FILES="modules.alias modules.alias.bin modules.builtin.alias.bin modules.builtin.bin modules.dep modules.dep.bin
modules.devname modules.softdep modules.symbols modules.symbols.bin modules.weakdep"
mkdir -p "$P/DEBIAN"
cat > "$P/DEBIAN/control" <<EOF
Package: linux-headers-$REL
Version: $REL
Architecture: amd64
Maintainer: yasirot <54184397+yasirot@users.noreply.github.com>
Depends: make, gcc, binutils
Recommends: kmod
Built-Using: $(dpkg-query -W -f '${source:Package} (= ${source:Version})' libc6-dev)
Section: kernel
Priority: optional
Description: yadokari のカーネル $REL の外部モジュールをビルドするもの
 make -C /lib/modules/$REL/build M=\$PWD と DKMS で、yadokari の LKL に読み込める
 モジュールをビルドする (gcc の -mabi=ms)。
EOF
cat > "$P/DEBIAN/postinst" <<EOF
#!/bin/sh
set -e
if [ "\$1" = configure ]; then
	if command -v depmod >/dev/null; then
		depmod -a $REL
	fi
	# DKMS などに、この版のヘッダが入ったことを知らせる (Debian の linux-headers と同じ)
	if [ -d /etc/kernel/header_postinst.d ]; then
		run-parts --report --exit-on-error --arg=$REL /etc/kernel/header_postinst.d
	fi
fi
EOF
cat > "$P/DEBIAN/postrm" <<EOF
#!/bin/sh
set -e
if [ "\$1" = purge ]; then
	for f in $(echo $DEPMOD_FILES); do
		rm -f /$MOD/\$f
	done
	if [ -d /$MOD ]; then
		rmdir --ignore-fail-on-non-empty /$MOD
	fi
fi
EOF
chmod 755 "$P/DEBIAN/postinst" "$P/DEBIAN/postrm"
mkdir -p "$OUTD"
rm -f "$OUTD"/linux-headers-*_amd64.deb
DEB=$OUTD/linux-headers-${REL}_amd64.deb
dpkg-deb --root-owner-group -Zgzip --build "$P" "$DEB" >/dev/null
echo "$DEB ($(du -h "$DEB" | cut -f1))"
