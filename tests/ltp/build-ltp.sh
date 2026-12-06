#!/bin/bash
# LTP (Linux Test Project) をビルドし、LKL の rootfs に入れるための tar を作る (Phase 4g)。
# 出力: build/ltp.tar (中身は opt/ltp)。LKL の中で `tar -xf build/ltp.tar -C /` で展開する
# (tests/ltp/run.sh が無ければ展開する)。ubuntu.img と同じ Ubuntu 24.04 の glibc にリンクするので動的リンクのまま
#   wsl -d <ディストリ> -- bash -c 'export YDK_REPO=/mnt/c/path/to/yadokari; tr -d "\r" < $YDK_REPO/tests/ltp/build-ltp.sh | bash'
# (YDK_REPO はリポジトリの WSL から見たパス。標準入力で流すので、スクリプトの場所からは求められない)
set -eu
VER=${VER:-20260930}
W=${W:-$HOME/lkl/ltp}
OUT=${YDK_REPO:?YDK_REPO にリポジトリのパスを入れる (例 /mnt/c/path/to/yadokari)}/build/ltp.tar
URL=https://github.com/linux-test-project/ltp/releases/download/$VER
mkdir -p "$W"
cd "$W"
if [ ! -f ltp-full-$VER.tar.xz ]; then
	curl -fsSL -o ltp-full-$VER.tar.xz.part "$URL/ltp-full-$VER.tar.xz"
	curl -fsSL -o ltp-full-$VER.tar.xz.sha256 "$URL/ltp-full-$VER.tar.xz.sha256"
	sed "s/ltp-full-$VER.tar.xz/ltp-full-$VER.tar.xz.part/" ltp-full-$VER.tar.xz.sha256 | sha256sum -c -
	mv ltp-full-$VER.tar.xz.part ltp-full-$VER.tar.xz
fi
if [ ! -d ltp-full-$VER ]; then
	tar -xf ltp-full-$VER.tar.xz
fi
cd ltp-full-$VER
if [ ! -f config.status ]; then
	# configure は pkg-config を要る。WSL に入っていなくてもよいように、何も見つからないと答える代わりを渡す
	# (省けるライブラリ (libnuma など) を使うテストはビルドされないだけ)
	if ! command -v pkg-config > /dev/null; then
		printf '#!/bin/sh\ncase "$1" in --version) echo 0.29.2 ;; --atleast-pkgconfig-version) ;; *) exit 1 ;; esac\n' \
			> "$W/pkg-config"
		chmod +x "$W/pkg-config"
		export PKG_CONFIG="$W/pkg-config"
	fi
	./configure --prefix=/opt/ltp > configure.log 2>&1 || { tail -20 configure.log; exit 1; }
fi
make -j"$(nproc)" > make.log 2>&1 || { tail -30 make.log; exit 1; }
rm -rf "$W/install"
make DESTDIR="$W/install" install > install.log 2>&1 || { tail -30 install.log; exit 1; }
# デバッグ情報付きで 1.7GB ある。落として rootfs に入る大きさにする (スクリプトは strip が飛ばす)
find "$W/install/opt/ltp/testcases/bin" -type f -print0 | xargs -0 -n 200 strip --strip-unneeded 2> /dev/null || true
du -sh "$W/install/opt/ltp"
tar -cf "$OUT" -C "$W/install" opt/ltp
ls -la "$OUT"
