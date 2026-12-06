# ビルドスクリプトが共通に読み込む設定 (. tools/build/env.sh)。
#   ROOT  このリポジトリ (MSYS2 なら /c/path/to/yadokari のような形)
#   BUILD 生成物の置き場 ($ROOT/build)
#   WORK  LKL のソースとホスト側の作業ディレクトリ。MSYS2 では /home/<ユーザー>/lkl (C:\msys64\home\...)。
#         Windows の環境変数 HOME があると MSYS2 の ~ はそちら (C:\Users\...) になるので ~ は使わない。
#         カーネルのソースがあるので、大文字小文字を区別するフォルダにしておく (internal/usage.md)
# MSYS2 (MSYSTEM=MSYS) が前提。mingw-w64-cross の x86_64-w64-mingw32-* は /opt/bin にあるので PATH に足す。
ROOT=${ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)}
BUILD=${BUILD:-$ROOT/build}
case $(uname -o 2>/dev/null) in
Msys|Cygwin)
	WORK=${WORK:-/home/$(id -un)/lkl}
	case ":$PATH:" in
	*:/opt/bin:*) ;;
	*) PATH=/opt/bin:$PATH ;;
	esac ;;
*)
	WORK=${WORK:-$HOME/lkl} ;;
esac
export ROOT BUILD WORK PATH

# カーネルの版の接尾辞 (uname -r が 6.12.0-ydk-1a2b3c4 になる)。LKL_COMMIT、patches/lkl、tools/build/lkl.config から
# 決めるので、カーネルが変わると版も変わり、古いヘッダで作ったモジュール (vermagic で見分ける) を読まず、DKMS は作り
# 直す。make に LOCALVERSION を渡すと setlocalversion は git の木の「+」も付けない。木を make するときはいつも渡す
# (modules_prepare などが include/config/kernel.release を書き直す)
lkl_localversion() {
	echo "-ydk-$(cat "$ROOT/LKL_COMMIT" "$ROOT"/patches/lkl/*.patch "$ROOT/tools/build/lkl.config" |
		tr -d '\r' | sha256sum | cut -c1-7)"
}
