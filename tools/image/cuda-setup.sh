#!/bin/sh
# LKL の中で CUDA の Toolkit (nvcc など) を入れる。root で、Ubuntu の rootfs の中で:
#   ydkd lkl.img /bin/sh /mnt/c/path/to/yadokari/tools/image/cuda-setup.sh [パッケージ]
# パッケージの既定は cuda-toolkit (いちばん新しい版)。版を決めるなら cuda-toolkit-13-0 などを渡す。
# - ドライバ (libcuda.so、nvidia-smi) は Windows の NVIDIA のドライバのものを ydkd が /usr/lib/wsl/lib に見せる
#   (src/boot/boot.c の boot_gpu)。Toolkit は NVIDIA の WSL-Ubuntu 向けのリポジトリから取る (ドライバを含まない。
#   ふつうの Ubuntu 向けの cuda や cuda-drivers を入れると Linux のドライバが入ってしまう)
# - 作ったプログラムを動かすだけなら Toolkit は要らない
# - nvcc はホストのコードを g++ でコンパイルするので g++ も入れる
set -e
PKG=${1:-cuda-toolkit}
REPO=https://developer.download.nvidia.com/compute/cuda/repos/wsl-ubuntu/x86_64
KEYRING=cuda-keyring_1.1-1_all.deb
export DEBIAN_FRONTEND=noninteractive
apt-get update -q
apt-get install -y -q --no-install-recommends ca-certificates curl g++
curl -fsSL -o "/tmp/$KEYRING" "$REPO/$KEYRING"
dpkg -i "/tmp/$KEYRING"
rm "/tmp/$KEYRING"
apt-get update -q
apt-get install -y -q --no-install-recommends "$PKG"
ldconfig
# ydk は /etc/profile.d を読まないので、/usr/local/cuda/bin のコマンドを /usr/local/bin から呼べるようにする。
# nvcc は argv[0] から自分の場所 (nvcc.profile と include) を求めるので、リンクでなく実体を exec する
for f in /usr/local/cuda/bin/*; do
	[ -f "$f" ] && [ -x "$f" ] || continue
	w=/usr/local/bin/$(basename "$f")
	rm -f "$w"
	printf '#!/bin/sh\nexec %s "$@"\n' "$f" > "$w"
	chmod 755 "$w"
done
# ydkd を直接動かしたときの PATH には /usr/local/bin が無い
echo "CUDA の Toolkit を入れました: $(/usr/local/cuda/bin/nvcc --version | tail -n 2 | head -n 1)"
