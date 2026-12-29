# ビルド

LKL のカーネルから ydkd などまでは、Windows の MSYS2 だけでビルドできる。

```powershell
tools\build.ps1 msys2-setup.sh        # 初回だけ: MSYS2 (既定 C:\msys64) にパッケージを入れる
tools\build.ps1                       # LKL のカーネル → lkl.dll → ydkd など (tools/build/build-all.sh)
tools\build.ps1 mkrootfs-ubuntu.sh    # build\ubuntu.img (2GB。LKL 自身で ext4 を作る)
tools\build.ps1 mksystem.sh           # build\host\system.img (システムディストリ。音、Weston、ydk --import)
tools\mkdist.ps1                      # build\DIST.zip (配布用。説明は tools\dist\README.txt。-Src でビルドのフォルダを選ぶ)
tools\mksources.ps1                   # build\sources (DIST.zip を配るときに、同じ場所に置くソース)
```

## 必要なもの

- Windows 11（x64、FSGSBASE に対応した CPU）
- MSYS2（ビルドに使う。既定の場所は `C:\msys64`。WSL2 は要らない）。clang、mingw-w64 の gcc / binutils、gcc、python など

## ビルド（Windows だけ）

MSYS2 を入れる（[msys2.org](https://www.msys2.org/) のインストーラー）。既定の場所は `C:\msys64` で、別の場所なら
`$env:MSYS2_ROOT` にその場所を入れる。初回だけ、パッケージを入れ、カーネルのソースを置くフォルダで大文字と小文字を
区別するようにする。Linux のソースには、`xt_CONNMARK.h` と `xt_connmark.h` のように大文字小文字だけ違うファイルがある。

```powershell
tools\build.ps1 msys2-setup.sh
$lkl = "$(if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT } else { 'C:\msys64' })\home\$env:USERNAME\lkl"
mkdir $lkl
icacls $lkl /grant "${env:USERNAME}:(OI)(CI)F"   # 次の設定に要る権限
fsutil file setCaseSensitiveInfo $lkl enable
```

ビルドは PowerShell から次の 1 行で行う（中身は MSYS2 の bash で `tools/build/build-all.sh`）。

```powershell
tools\build.ps1
```

次の順に作る。生成物は `build\` に出る（git には入れない）。下の「MSYS2 の場所」は既定なら `C:\msys64`。

1. LKL のカーネル。`LKL_COMMIT` のソースを `（MSYS2 の場所）\home\<ユーザー>\lkl\linux` に取得し、`patches/lkl/` の
   パッチを当ててビルドする（`tools/build/lkl-build.sh`）。ログは `（MSYS2 の場所）\home\<ユーザー>\lkl\lkl-build.log`
2. `build\host\lkl.dll`（カーネルと LKL のホスト側のライブラリ）と boot テスト（`build\host\boot.exe`）。
   `tools/build/host-build.sh`
3. `ydkd.exe`、`ydkproc.exe`、`ydkrun.exe`、`ydk.exe`、`ydkrdp.exe`（Weston の RDP のウィンドウ）と、試験と調べに使う exe
   （`tools/build/build-progs.sh`）。Linux 側の道具（`src/lx/`。ydkpath と interop の中継）は、MSYS2 の clang（`--target=x86_64-linux-gnu`）と
   ld.lld で libc を使わない静的な ELF にし、ydkd.exe に埋め込む

`tools\build.ps1 build-progs.sh` のように、`tools/` のスクリプトを 1 つだけ動かすこともできる。出力先は環境変数 `OUT`
で変えられる（例: `$env:OUT = '/c/path/to/yadokari/build/host-new'`）。動いている ydkd の exe を置き換えずに試すときに使う。

カーネルは `lkl.dll` に分けてある。ydkd.exe、ydkrun.exe、boot.exe はこれを使うので、同じフォルダに置く（ydkproc.exe と
ydk.exe は LKL を含まない）。`lkl.dll` を別のビルドのものに入れ替えれば、カーネルだけを替えられる。パッチで lkl.dll の
取り決めを変えたときは exe も作り直す。デバッグ情報（`lkl.dll.debug`）と作業ディレクトリは [tools/README.md](../tools/README.md)。

### 配布物

`tools\mkdist.ps1` は `build\DIST.zip` を作る。system.img は入れず、使う人の PC で組み立てるもの（`tools/dist/mksystem.ps1`
と、下の自前の Weston と Mesa）を `system\` に入れる。中身の大部分が Debian のパッケージで、配ると GPL などのソース（約
1GB）も一緒に出すことになるためだ。使う人は `ydk --setup` で組み立てる（`ydk --install` なども、無ければ自動で行う）。
Linux 側のスクリプトは `mksystem.sh` と同じものを使う。

配るときは、`tools\mksources.ps1` が `build\sources` に集めるソース（LKL、LGPL の DLL、glibc など）も同じ場所に置く。何の
どの版が要るかは、DIST.zip の `licenses\SOURCES.txt` から決める。

### WSL2 が要るもの

次のものは Linux の道具を使うので、WSL2 で動かす。

- カーネルだけを速くビルドする `tools\wsl-build.ps1`。MSYS2 ではファイルを 1 つ変えただけで 10 分を超えるが、WSL2 の
  専用のインスタンスなら 38 秒ほどになる。lkl.dll と ydkd などは MSYS2 でビルドする
- system.img に入れる Weston（`tools/build/ydkg-rail.sh`。`gui = rail` と `gui = win32-rail` に要る）と、読み戻さない
  Mesa（`tools/build/mesa-ydk.sh`）。ディストリにコピーして使う Vulkan の Mesa（`tools/build/mesa-dzn.sh`）
- system.img に入れる、native_gpu のディストリに ydkd が差し込む Mesa（`tools/build/mesa-ydk-native.sh`。Windows の
  d3d12.dll を直接呼ぶもの）。Ubuntu 22.04 の chroot（`/root/jammy`。無ければ作る）で作るので、glibc はそれ以上の
  ディストリで読める。出力は `build\ydk-mesa-native.tar`。`tools/image/system-setup.sh` が `/opt/ydk-mesa-native` に入れる
- Waydroid の Android に入れる Mesa（`tools/build/mesa-android.sh`。native_gpu で Windows の d3d12.dll を呼ぶもの）。
  mesa-ydk.sh が作る chroot と Android の NDK（`NDK_ZIP`）を使うので、先に mesa-ydk.sh を 1 度動かす。出力は
  `build\android-mesa`。32 ビットのアプリの Vulkan の HAL は `tools/vk32/build-android.sh`（`build\vk32\android`。先に要るものは
  `tools/vk32/build32.sh` の先頭）。どちらも
  `build-progs.sh` が `build\host\waydroid\vendor` に置き、ydkd が Waydroid の overlay に入れる。dzn（32 ビットのアプリの
  GPU。`tools/build/mesa-win.sh`）は `build\host\waydroid\vk32`。`mkdist.ps1` は waydroid のフォルダーごと DIST に入れる
- 外部モジュールをビルドする `linux-headers-<版>_amd64.deb`（`tools/build/lkl-extmod.sh`。`tools\wsl-build.ps1` が
  カーネルの後に作る）。MSYS2 だけでビルドしたときは無く、`mkdist.ps1` は警告して入れない
- LTP（`tests/ltp/build-ltp.sh`）と、試験用の busybox の rootfs.img（`tools/image/mkrootfs.sh`。[tools/README.md](../tools/README.md)）

```powershell
wsl --install Ubuntu-26.04 --name yadokari-build --no-launch                                # 初回だけ
wsl -d yadokari-build -u root -e bash /mnt/c/path/to/yadokari/tools/build/wsl-setup.sh   # 初回だけ
tools\wsl-build.ps1                                               # カーネル (WSL2) → lkl.dll → ydkd など (MSYS2)
wsl -d yadokari-build -u root -e bash tools/build/ydkg-rail.sh    # build\ydkg-rail.tar (リポジトリのフォルダで)
```

`tests/linux/` のテストのプログラムは、`tests/linux/build-tests.sh` で LKL の中の gcc でビルドできる（`build\tests` に出る）。

### Ubuntu のイメージ（apt が使える）

素の Ubuntu 24.04（ubuntu-base。docker の ubuntu イメージと同じ中身）を `build\ubuntu.img`（2GB）にする。先に
`tools\build.ps1` で ydkd をビルドしておく。アーカイブは最初の 1 回だけ取得する（`（MSYS2 の場所）\home\<ユーザー>\lkl\cache`）。
Windows には mke2fs が無いので、LKL の中で Ubuntu の mke2fs を動かして作る（手順は `tools/image/rootfs-lib.sh` の頭）。

```powershell
tools\build.ps1 mkrootfs-ubuntu.sh
build\host\ydkd.exe build\ubuntu.img /bin/bash
build\host\ydkd.exe build\ubuntu.img /bin/bash -c "apt-get update && apt-get install -y iputils-ping vim-tiny"
build\host\ydk.exe --image build\ubuntu.img          # 常駐させるなら
```

- 中身は ubuntu-base のまま（bash、coreutils、dpkg、apt）。足りないものは LKL の中で `apt-get install` する。TCP は
  Windows に中継されるので、archive.ubuntu.com にそのまま届く
- `/etc/resolv.conf` は ydkd が起動時に Windows の DNS から作る（Ubuntu の systemd-resolved へのリンクは外してある）。
  apt は `/etc/apt/apt.conf.d/90lkl` で `APT::Cache-Fallback` にしてある
- tzdata は入っていない（`apt-get install tzdata` で入る）。それでも時刻は ydkd が Windows のタイムゾーンに合わせる
  （`/etc/localtime` を Windows の規則から作った TZif へのリンクにする。tzdata を入れると、次の起動から
  `/usr/share/zoneinfo` の名前へのリンクになる）
- ping は ICMP の SOCK_DGRAM で動く（iputils の ping はまずこれを使う）。SOCK_RAW は未対応
- LKL が使ったイメージは、debugfs などで外から書き換えない（ジャーナルの再生で壊れる）。変えるなら LKL の中から。
  1 回だけ動かす ydkd は、終わるときに読み書きの `--disk` を外し、/ を読み取り専用にし直してジャーナルを書き出す。
  常駐の ydkd（`ydkd serve`）と、使い中で外せなかったとき（ydkd がそう知らせる）はジャーナルが残る
- イメージ（`--disk` のものも）は、ydkd が NTFS のスパースファイルにし、ext4 を `-o discard` でマウントする。ファイルを
  消すと、その分の領域が Windows に返る。前に使っていたイメージは、LKL の中で一度 `fstrim -v /` を動かすと縮む。
  ydkd が終わるとイメージの Windows のキャッシュが捨てられるので、起動し直した直後は読み込みが遅い
- **VHDX**: rootfs のイメージ（ydk.conf の `image`）、`--disk`、`disk =` には、ext4 の入った VHDX（可変長と固定長）も
  書ける。WSL2 のディストリの `ext4.vhdx` を、管理者の権限なしで / や `/mnt/xxx` にできる（`src/boot/vhdx.c`）
  - ydkd は開くときに VHDX のログを再生する（`:ro` ならメモリの上で当てる）。書き込みは電源が落ちたときには守られない
    （生のイメージと同じ）。信用できる VHDX だけを使う（VHDX の形は、既定ではサンドボックスに入れていない ydkd が読む）
  - 使えないもの: 差分ディスク（親のある VHDX）、VHD（固定長の VHD は生のイメージとして使える）、中身が NTFS のもの
  - ydk が作った容量可変の VHDX（`--new-disk` と `--import --vhdx`。作り手の名前が yadokari）は、ファイルの大きさが
    使った分になる（上限は仮想ディスクの大きさ）。WSL や Hyper-V、qemu-img が作った VHDX は前のまま（スパースの印も
    付けず、詰めない）。どの VHDX でも、無いブロックへの 0 だけの書き込みではブロックを足さない。ydk のものは、書く形で
    開くとスパースファイルにし、消したブロックは DISCARD（`-o discard` と
    `fstrim`）で穴にして使い回し、ydkd が終わるときに後ろのブロックを前の空きへコピーしてファイルを切り詰める（1 回に
    2GB まで。コピーしたデータをフラッシュしてから BAT を書く）。64GB の VHDX で
    試した: 作った直後 56MB、1GB を書いて 1081MB、256MB を書いて 1GB を消して終わると 314MB（コピーしたファイルの md5 は
    合う）。1 回の実行の中で消して空いた場所に書き直すと伸びない。`e2fsck -fn` と `qemu-img check` はエラーなし
  - 動いている間に縮むのはディスクで使う量（エクスプローラーの「ディスク上のサイズ」）で、ファイルの大きさが縮むのは
    ydkd が終わるとき。Hyper-V や WSL で開けるかと、詰めている途中で止まったときの扱いは、作りの上ではそうなるように
    したが、まだ試していない
  - WSL2 が使っている VHDX は開けない（エラー 32）。WSL の VM が離さないときは `wsl --shutdown` する
- イメージを大きくする: ydkd を止めてファイルを伸ばし（伸ばした分は穴のままなので、すぐにはディスクを使わない）、次に
  起動したときに LKL の中で ext4 を広げる。/ のまま広げられる（rootfs は `/dev/vda`、`--disk` は `/dev/vdb` から）。
  大きくするほど ext4 の inode の表が増える（2GB の ubuntu.img から広げると、1GB あたり 16MB ほど）

  ```powershell
  build\host\ydk.exe --shutdown
  fsutil file seteof C:\path\to\yadokari\build\lkl.img 64424509440   # 新しい大きさ (バイト。この例は 60GB)。今より小さくしない
  build\host\ydk.exe resize2fs /dev/vda
  ```

### 最小のイメージ（busybox だけ）

`busybox:musl`（静的リンク）だけの ext4 を、`build\busybox.img`（64MB、使うのは 1.3MB ほど）にする。共有ライブラリも
apt も無い。作り方は Ubuntu のイメージと同じ。`OUT` と `SIZE` で出力と大きさを変えられる。

```powershell
tools\build.ps1 mkrootfs-busybox.sh
build\host\ydkd.exe build\busybox.img /bin/sh
```

### Docker、デスクトップ、CUDA、ROCm を入れたイメージ

```powershell
tools\image\mkimage.ps1 -Out build\lkl.img -SizeGB 12 -Docker -Desktop
```

付けられるものは次のとおり。どれも LKL の中で apt-get を使って入れる。

- `-Docker`: docker.io など（`tools/image/docker-setup.sh`）と、`/var/lib/docker` 用の `build\docker.img`（16GB）
- `-Desktop`: XFCE、日本語、一般ユーザー `user`（パスワード `user`、sudo 可）。中身は `tools/image/desktop-setup.sh`。
  Weston はシステムディストリのものを使う
- `-Cuda`: CUDA の Toolkit（nvcc）（`tools/image/cuda-setup.sh`）
- `-Rocm`: WSL 向けの ROCm と hipcc（`tools/image/rocm-setup.sh`）。`-Cuda` か `-Rocm` を付けると、既定の大きさは 40GB

イメージはスパースファイルなので、D: などが NTFS なら、使った分しかディスクを使わない。ディストリは
`ydk --import ... --vhdx` で、容量可変の VHDX にもできる。

```powershell
tools\image\mkimage.ps1 -Out build\cuda.img -Cuda                    # CUDA の Toolkit (nvcc)
tools\image\mkimage.ps1 -Out build\rocm.img -Rocm                    # ROCm と hipcc
tools\image\mkimage.ps1 -Out build\rocm.img -Rocm -RocmRuntimeOnly   # rocminfo と HIP の実行時だけ
```

- Windows の GPU の部品（`/usr/lib/wsl`）はイメージに入れない。ydkd が起動のたびに見せる
- `-Cuda` は `tools/image/cuda-setup.sh`（NVIDIA の WSL-Ubuntu 向けのリポジトリの `cuda-toolkit` と g++。引数で
  `cuda-toolkit-13-0` のように版を選べる）、`-Rocm` は `tools/image/rocm-setup.sh`（版はスクリプトの先頭）を動かす。
  すでにあるイメージに足すなら、イメージの中で root でスクリプトを動かす
  （`ydkd lkl.img /bin/sh /mnt/c/path/to/yadokari/tools/image/rocm-setup.sh`）

## LKL のソースとパッチ

LKL のソースはこのリポジトリに含めず、ビルドのときに [LKL_COMMIT](../LKL_COMMIT) のコミットを取ってくる。LKL への変更は、
上流に提案するつもりのパッチ（[patches/lkl/](../patches/lkl/README.md)。ほとんどは `arch/lkl`）だけにして、ビルドの
ときに当てる。カーネルの設定の追加は `tools/build/lkl.config` に書く。Windows で動かすための手当ては、LKL のソースでは
なく、ビルドしたものやホスト側のコピーに対して行う（`tools/build/` の `pe-weak-fixup.py` と `llp64.py`、`host/jmp_buf.c`）。

ほかのパッチは次のとおり。

- `patches/weston-mirror/`: gui = rail と win32-rail の Weston
- `patches/mesa/`: Mesa の dzn
- `patches/mesa-ydk/`: win32-gpu-rail と入れ子のコンポジタで、GPU の絵を読み戻さずに渡す Mesa（dmabuf も）
- `patches/mesa-android/`: Android（Waydroid）の Mesa の d3d12 が、Windows の d3d12.dll を直接呼ぶ

## ディレクトリ

| ディレクトリ | 内容 |
|---|---|
| `src/ydkd/` | LKL を動かすプロセス。ydkproc の起動、スロット、Linux のスレッドごとのサーバースレッド、共有メモリと futex、常駐とセッション |
| `src/ydk/` | 常駐の ydkd につなぐクライアント ydk.exe（取り決めは `src/lkc.h`） |
| `src/conf/` | INI の形の設定（ホストの ydk.conf）。ydk.exe と ydkd が使う |
| `src/ydkproc/` | Linux のプロセスを動かすプロセス。syscall の引数の詰め替えと ydkd とのラウンドトリップ |
| `src/lkp.h`、`src/split.h` | ydkd と ydkproc の取り決め、ydkd を分けたとき（`split = true`）の取り決め |
| `src/runtime/` | Linux 側の実行部（ELF ローダ、命令デコーダ、syscall のファストパスと変換、VEH、`/dev/dxg` と binder）。ydkproc と ydkrun で共有 |
| `src/boot/` | LKL の起動、rootfs のマウント（VHDX も）、標準入出力の中継、ソケットの Winsock への中継（hostsock.c）。ydkd と ydkrun で共有 |
| `src/weston-win32/` | win32-rail の Weston のバックエンド（Linux のウィンドウを Windows のウィンドウにする） |
| `src/ydk-nest/` | 入れ子のコンポジタ（Hyprland など）を win32-rail のウィンドウ 1 枚で動かす ydk-nest |
| `src/ydk-start-session/` | ディストリのデスクトップのセッションをウィンドウ 1 枚で動かす ydk-start-session（sh。system.img の `/opt/ydk/bin`） |
| `src/android/` | Android（bionic）の libd3d12.so と libdxcore.so の代わり。Windows の d3d12.dll を呼ぶ |
| `src/ydkrdp/` | Weston の RDP につなぐウィンドウ ydkrdp.exe（RDP の ActiveX） |
| `src/ydkrun/` | 単一プロセス版（LKL を直接呼ぶ） |
| `src/lx/` | Linux 側の道具（libc を使わない静的な ELF。ydkd に埋め込み、起動のたびに `/usr/lib/ydk` に置く）。パスの変換 `ydkpath`、Windows の .exe を動かす中継 `interop` |
| `src/ydkdbg/` | 調べ用のデバッガ |
| `patches/` | LKL（`lkl/`）、weston-mirror、Mesa へのパッチ |
| `tests/` | 試験。ふだんの確認（`phase1-smoke.ps1`）、Linux 側のテストプログラム、端末、サーバー、LTP、互換性、性能、gui = rail と win32-rail、GPU、カーネルモジュール、セキュリティなど（[tools/README.md](../tools/README.md)） |
| `host/` | ホスト側の補助（クラッシュしたときの情報の表示、jmp_buf の差し替え） |
| `tools/` | `build.ps1`（ビルドのスクリプトを呼ぶ）、ビルド（`build/`）、イメージの作成と Docker・デスクトップの設定（`image/`）、Waydroid の用意と操作（`waydroid/`）（[tools/README.md](../tools/README.md)） |
| `exp/` | 実験のプログラム（最初の段階のものと、調べるときに作ったもの） |
| `docs/` | 文書。できることと使い方、仕組み、ビルド、セキュリティ |
| `assets/` | README の図 |
