#!/bin/bash
# LKLを取得し、Windows x86_64 向けにビルドする。
#
# コンパイルは tools/build/lkl-cc (clang --target=x86_64-pc-cygwin, LP64)、
# リンクは x86_64-w64-mingw32 の binutils/gcc を使う。理由は tools/build/lkl-cc の先頭を参照。
# MSYS2 (MSYSTEM=MSYS) で動かす。tools/build.ps1 から呼ぶか、MSYS2 の bash で直接実行する。
# ソースは ~/lkl/linux (MSYS2 なら C:\msys64\home\<ユーザー>\lkl\linux。大文字小文字を区別するフォルダにする。
# docs/build.md の「ビルド（Windows だけ）」)。
set -u
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
OUT=$BUILD/lkl
JOBS=${JOBS:-$(nproc)}
CCWRAP=$WORK/bin/lkl-cc
mkdir -p "$WORK/bin" "$OUT"
# CRLF を除いてコピーし、実行可能にする
tr -d '\r' < "$ROOT/tools/build/lkl-cc" > "$CCWRAP"
# モジュールのコンパイラ (lkl-cc が -DMODULE のときに呼ぶ。カーネルの木の中では scripts/mod の empty.o)
tr -d '\r' < "$ROOT/tools/build/lkl-mcc" > "$WORK/bin/lkl-mcc"
chmod +x "$CCWRAP" "$WORK/bin/lkl-mcc"
# Makefile.clang は `which x86_64-w64-mingw32-elfedit` のディレクトリを clang の --prefix にする。
# そこに as の前段 (tools/build/mingw-as) を置き、PATH の先頭に足す
ASDIR=$WORK/bin/as-wrap
mkdir -p "$ASDIR"
tr -d '\r' < "$ROOT/tools/build/mingw-as" > "$ASDIR/x86_64-w64-mingw32-as"
chmod +x "$ASDIR/x86_64-w64-mingw32-as"
mkdir -p "$WORK/bin/as-only"
cp -f "$ASDIR/x86_64-w64-mingw32-as" "$WORK/bin/as-only/as"
export MINGW_AS_REAL=$(command -v x86_64-w64-mingw32-as)
cp -f "$(command -v x86_64-w64-mingw32-elfedit)" "$ASDIR/x86_64-w64-mingw32-elfedit"
export PATH="$ASDIR:$PATH"
cd "$WORK"

LKL_COMMIT=$(tr -d '\r\n' < "$ROOT/LKL_COMMIT")
# -e: git worktree の作業木では .git はファイル
if [ ! -e linux/.git ]; then
	# 指定のコミットだけを取得する (LKL のソースはこのリポジトリに含めない)
	git init -q linux && cd linux &&
		git remote add origin https://github.com/lkl/linux.git &&
		git fetch -q --depth 1 origin "$LKL_COMMIT" &&
		git checkout -q FETCH_HEAD && cd .. || exit 1
fi
cd linux
echo "commit: $(git log -1 --format='%H %cd %s')"
if [ "$(git rev-parse HEAD)" != "$LKL_COMMIT" ]; then
	echo "警告: LKL のコミットが LKL_COMMIT ($LKL_COMMIT) と違います" >&2
fi
# patches/lkl/*.patch (上流に提案するパッチ) を当てる。パッチが触るファイルを LKL_COMMIT から
# 一時ディレクトリに取り出して順に当て、作業木と違うファイルだけを置き換える (同じなら触らないので
# 再コンパイルされない)。パッチを足したり直したりしても、いつも LKL_COMMIT + 全パッチの状態になる
PATCHES=$(ls $ROOT/patches/lkl/*.patch 2>/dev/null)
patched=$(cat $PATCHES /dev/null | git apply --numstat - 2>/dev/null | awk '{print $3}' | sort -u)
if [ -n "$PATCHES" ]; then
	PT=$(mktemp -d)
	# パッチで新しく作るファイルは LKL_COMMIT に無いので除く
	existing=$(git ls-tree -r --name-only "$LKL_COMMIT" -- $patched)
	git archive "$LKL_COMMIT" -- $existing | tar -x -C "$PT" || exit 1
	for p in $PATCHES; do
		(cd "$PT" && git apply "$p") || { echo "エラー: $(basename "$p") を当てられません" >&2; exit 1; }
	done
	for f in $patched; do
		if ! cmp -s "$PT/$f" "$f"; then
			cp "$PT/$f" "$f"
			echo "更新: $f"
			# arch のヘッダを新しく置いて、自動生成のラッパー (generated/asm/*.h、asm-generic を
			# include するだけ) を置き換えるとき: make はラッパーを消すが、それを使ったオブジェクトの
			# 依存関係からは変化が見えず作り直されない。ラッパーが include する asm-generic の
			# ヘッダを新しくして作り直させる (0015 の uaccess.h)
			case $f in
			arch/lkl/include/asm/*.h)
				h=$(basename "$f")
				if [ -e "arch/lkl/include/generated/asm/$h" ] && [ -f "include/asm-generic/$h" ]; then
					touch "include/asm-generic/$h"
					echo "作り直させます: include/asm-generic/$h を使うもの"
				fi ;;
			esac
		fi
	done
	rm -rf "$PT"
	echo "パッチ: $(for p in $PATCHES; do basename "$p" | cut -c1-4; done | tr '\n' ' ')"
fi
other=$(git diff --name-only | sort -u | comm -23 - <(echo "$patched"))
if [ -n "$other" ]; then
	echo "警告: patches/lkl 以外で変更されているファイルがあります: $other" >&2
fi

if [ "${CLEAN:-0}" = 1 ]; then
	make -C tools/lkl clean-conf >/dev/null 2>&1
fi

# CLANG_TARGET_FLAGS: scripts/Makefile.clang に lkl アーキテクチャ用の --target が無いので与える
# LLVM_IAS=0: アセンブルは mingw の GNU as に任せる。LLVM の統合アセンブラは COFF で
#   ".weak x; .set x, sys_ni_syscall" (cond_syscall) の弱い別名を作れず、未定義シンボルが残る
KVARS=(CROSS_COMPILE=x86_64-w64-mingw32- CC="$CCWRAP" CLANG_TARGET_FLAGS=x86_64-pc-cygwin LLVM_IAS=0
	LOCALVERSION="$(lkl_localversion)")
# /proc/version と uname -v に出る「ユーザー@ビルド機」。既定ではビルドした PC のユーザー名とホスト名が lkl.dll に入る
export KBUILD_BUILD_USER=${KBUILD_BUILD_USER:-yasirot} KBUILD_BUILD_HOST=${KBUILD_BUILD_HOST:-yadokari}

# defconfig に tools/build/lkl.config を重ねる。.config を (無ければ) 作らせてから、足りない設定があるときだけ
# 書き換える (書き換えなければ再コンパイルされない)
FRAG=$ROOT/tools/build/lkl.config
# tools/lkl/Makefile の規則の名前は $(CURDIR)/../../.config (絶対パス)。../../.config では規則に当たらず、
# .config の無い初回に作られないまま進んで、lkl.config の設定が入らなかった
make -C tools/lkl "${KVARS[@]}" "$PWD/tools/lkl/../../.config" >/dev/null 2>&1
[ -f .config ] || { echo "エラー: .config を作れません (make -C tools/lkl .config)" >&2; exit 1; }
missing=$(tr -d '\r' < "$FRAG" | grep -E '^(CONFIG_|# CONFIG_)' | while IFS= read -r l; do
	grep -qxF "$l" .config || echo "$l"; done)
if [ -n "$missing" ]; then
	echo "設定を足します: $(echo $missing)"
	tr -d '\r' < "$FRAG" > "$WORK/lkl.config"
	scripts/kconfig/merge_config.sh -m -O . .config "$WORK/lkl.config" >/dev/null
	make ARCH=lkl "${KVARS[@]}" olddefconfig >/dev/null
	tr -d '\r' < "$FRAG" | grep -E '^(CONFIG_|# CONFIG_)' | while IFS= read -r l; do
		grep -qxF "$l" .config || echo "警告: 設定が入りません: $l" >&2; done
fi

make -C tools/lkl "${KVARS[@]}" -j"$JOBS" "$@" 2>&1
rc=$?
echo "make exit=$rc"
# 外部モジュールの modpost が読む Module.symvers (PE の vmlinux では modpost が作らない。tools/build/lkl-symvers.py)
if [ $rc = 0 ] && grep -qx CONFIG_MODULES=y .config; then
	python3 "$ROOT/tools/build/lkl-symvers.py" vmlinux > Module.symvers.new || rc=1
	if cmp -s Module.symvers.new Module.symvers; then rm -f Module.symvers.new; else mv -f Module.symvers.new Module.symvers; fi
fi

find tools/lkl -maxdepth 3 \( -name '*.exe' -o -name '*.dll' -o -name 'liblkl*.a' \) \
	-exec cp {} "$OUT"/ \; 2>/dev/null
ls "$OUT"
exit $rc
