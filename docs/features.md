# できることと使い方

動くもの、速さ、動かす PC の条件、ビルドしたものの使い方をまとめる。概要は [README.md](../README.md)、配布物の使い方は
[tools/dist/README.txt](../tools/dist/README.txt)、イメージの作り方は [build.md](build.md)。

## できること

- Ubuntu 24.04 の rootfs で、bash、apt、vim、strace、gcc などが動く。fork、スレッド、シグナル、端末とジョブ制御も動く。
  Alpine（musl）のディストリも動く。gdb で止めて、レジスタとメモリを見て、ステップできる
- 32 ビット（i386）のプログラムも動く
- Linux のプログラムが listen したポートは、Windows のポートになる（nginx、redis、PostgreSQL）。Windows のドライブは
  `/mnt/c` などに見える
- Linux のシェルから Windows の .exe を動かせる（WSL の interop に当たる。`.ydk.conf` の `interop = true`。既定は無効）
- Docker Engine（dockerd、containerd、runc）が動く。Windows の `docker.exe` と `docker compose` から使え、bridge
  ネットワークと `-p` も使える
- 名前空間、cgroup v2、overlayfs、loop デバイス（`mount -o loop`、`losetup`）が使える。flatpak で Flathub のアプリが
  一般ユーザーで動く
- 外部のカーネルモジュールを、ディストリの中でビルドして読み込める（`insmod`、`modprobe`、DKMS。ソフトだけで動くもの）
- Linux のアプリのウィンドウを、1 枚ずつ Windows のウィンドウに出せる。WSLg と同じく Weston の RDP の RAIL を使う形
  （`gui = rail`）と、Weston が Windows のウィンドウを直接作る形（`gui = win32-rail`）がある。win32-rail では、Windows の枠、
  クリップボードの文字、Windows の IME の日本語入力も使える。ほかに、Windows の X サーバー（VcXsrv）に XFCE やアプリごとの
  ウィンドウを出す形と、Weston のデスクトップもある。Firefox 160 も動く
- ディストリに入れたデスクトップのセッション（Hyprland、sway、KDE Plasma、XFCE、i3 など）を、ウィンドウ 1 枚の中で
  動かせる（`ydk-start-session`）。Wayland のものは `gui = win32-gpu-rail`（win32-rail のウィンドウの絵を GPU で出す形）で
  使い、GPU で描く。KDE Plasma は Arch の 6.8 で試した。Plasma と X のセッション（XFCE、i3 など）の中では、Windows の
  IME は使えない
- systemd を PID 1 にできる（`/etc/ydk.conf` の `systemd = true`）。`service docker start` も使える
- rootfs は、ext4 のイメージ（生のイメージか VHDX）か、Windows のディレクトリ（hostfs）に置ける。生のイメージは
  スパースファイルで、消した分は縮む。ydk が作る VHDX も、使った分の大きさに保つ。WSL2 のディストリの `ext4.vhdx` も、
  管理者の権限なしで使える。hostfs は WSL1 の lxfs に当たる
- GPU が使える（既定で有効。`.ydk.conf` の `gpu = false` で切る）。WSL2 と同じ `/dev/dxg` を Windows の D3DKMT で作り、
  D3D12 と Mesa の d3d12 の OpenGL が GPU で動く。AMD の Radeon では、ディストリに入れた WSL 向けの ROCm（HIP）が、
  NVIDIA の GeForce では CUDA と nvidia-smi が動く。GPU の部品は、WSL2 と同じく ydkd が起動のたびに `/usr/lib/wsl` に
  見せるので、素の ubuntu.img でも `ydk nvidia-smi` が動く。Vulkan は、Mesa の dzn を WSL2 で
  ビルドして（`tools/build/mesa-dzn.sh`）ディストリに入れれば動く
- GPU が 2 つ以上ある PC では、OpenGL は主のモニターをつないだ GPU で動く（それが使えなければほかの GPU）。変えるには、
  `.ydk.conf` に `env = MESA_D3D12_DEFAULT_ADAPTER_NAME=NVIDIA` のように GPU の名前の一部を書く。`gui = win32-gpu-rail` で
  使う `ydk-start-session` の Wayland のデスクトップと、`native_gpu = true` の EGL は、ここに書いた名前より、ウィンドウを
  出している GPU を先に選ぶ
- `gui = win32-gpu-rail` では、Wayland のアプリが OpenGL（EGL）で描いた絵を、CPU に読み戻さずにウィンドウに出せる。
  `system.img` に入っている yadokari の Mesa をアプリに使わせる（設定は [tools/dist/README.txt](../tools/dist/README.txt)）。
  DRM の render node（`/dev/dri/renderD128`）も真似ていて、ウィンドウの中で動かすデスクトップも絵を dmabuf で渡す。
  X のアプリの絵は読み戻す
- `/dev/kvm` が使える（`.ydk.conf` の `kvm = true`。試験的）。KVM の ioctl に Windows ハイパーバイザー プラットフォームで
  答える形で、QEMU と libvirt の VM が動く
- WSL2 のように、ディストリを後から足せる。読み取り専用のシステムディストリ（`system.img`。WSLg の system.vhd に
  当たる）が、音（pulseaudio を WASAPI で鳴らす）と Weston を受け持つ。`ydk --install ubuntu` や
  `ydk --import 名前 置き場 docker://debian:stable-slim` でディストリを足す
- Android の binder（binderfs）が使える。ディストリの中で Waydroid（Android 13）が動き、Android の画面が
  `gui = win32-rail` のウィンドウに出る。32 ビットのアプリも動く。描画はソフトウェア（SwiftShader）か、Android 向けに
  ビルドした Mesa が Windows の d3d12.dll を直接呼ぶ GPU の形（`native_gpu = true` と `gui = win32-gpu-rail`。配布物の
  `waydroid_install.bat` はこちらに設定する）。まだ試験的な段階

## 速度

作りの近い WSL1 を目標にしている。コンパイルとファイルの読み書きは WSL1 と同じか速く、プログラムの起動は少し遅い
（python3 で 1.2 倍）。スレッドの作成は WSL1 と同じくらいで、fork はまだ遅い。LKL の CPU は既定で物理コアの数の半分
（1〜4）で、複数のプロセスが同時に出す syscall はその数まで並ぶ。`.ydk.conf` の `cpus` で変えられる。

動きの正しさは、WSL2（本物の Linux）と比べて確かめている。使っているのは gVisor の syscall テスト、LTP、Python と
Go の標準テスト。仕組みは [docs/architecture.md](architecture.md)。

## 動作条件

- x64 の Windows 11。試したのは Windows 11 の PC 3 台で、GPU は Intel Arc、AMD の Radeon RX 9070 XT、NVIDIA の
  GeForce RTX 3090。Windows 10 と Arm の Windows は未テストです。
- CPU は、FSGSBASE の命令（`rdfsbase` / `wrfsbase`）がある x86-64 のもの。Linux のプログラムの TLS（`%fs`）を、
  この命令でユーザーモードから設定する
- 管理者の権限、Hyper-V、仮想マシン プラットフォーム、カーネルドライバは要らない。例外は `/dev/kvm`（`kvm = true`）で、
  Windows の機能「Windows ハイパーバイザー プラットフォーム」を有効にしておく
- GPU を使うときも、WSL2 の VM は要らない。WSL のパッケージ（`C:\Program Files\WSL\lib` の部品）が要るかは、使うもので違う
  - CUDA、nvidia-smi、ROCm には要らない。無ければ yadokari の代わりの部品で動く（nvidia-smi と小さな試験で確かめた。
    PyTorch などの大きなものは未確認）
  - OpenGL（EGL）には、`.ydk.conf` に `native_gpu = true` と書いたディストリなら要らない。Windows の d3d12.dll を直接呼ぶ
    試験的な形で、サンドボックスが少し緩む（[docs/security.md](security.md)）ので、既定では無効
  - Waydroid の GPU の描画にも要らない。64 ビットも 32 ビットも、Windows の d3d12.dll を直接呼ぶ（`native_gpu = true`）
  - 既定の設定の OpenGL、GLX を使う X のアプリ、64 ビットの Linux のアプリの Vulkan には、今も要る（libd3d12.so を使う）。
    無ければ、OpenGL は CPU で描く
- ディスクは、配布物が約 130MB、最初に組み立てる `system.img` が約 600MB。ディストリはそれとは別に使う
- 最初の 1 回（`ydk --setup` か `ydk --install`）は、Docker Hub と Debian のサーバーにつながるネットワーク

## メモリの上限

Linux のプログラムのメモリの上限はまだ決められない。Linux のプログラムのメモリは Windows のコミットから取る。
WSL2 の `memory=` に当たる設定は無い（ydk.conf の `memory-min` と `memory-max` は LKL のカーネルのメモリ）。Windows の
コミットの残りが上限の 1/16（1GB 以上）を切ると、それ以上の確保を断る。Windows には overcommit が無いので、Linux
なら数えるだけで済む分（fork の子が受け継ぐプライベートメモリ、スレッドのスタックなど）も、そのままコミットになる

## 使う

下の例の `build\lkl.img` は、[build.md](build.md) の手順で作る `build\ubuntu.img` に Docker と XFCE、一般ユーザー
`user` を足したイメージで、次の 1 行で作る。

```powershell
tools\image\mkimage.ps1 -Out build\lkl.img -SizeGB 12 -Docker -Desktop
```

1 回だけ動かすときは、ydkd にイメージとコマンドを渡す。

```powershell
build\host\ydkd.exe build\lkl.img /bin/bash
```

ydkd を常駐させ、wsl.exe のように ydk.exe でつなぐこともできる。設定は `%USERPROFILE%\.ydk.conf` に書く。説明付きの
見本は [tools/dist/ydk.conf](../tools/dist/ydk.conf)（Docker と GUI のアプリの設定も入っている）、イメージの中の
`/etc/ydk.conf` の見本は [tools/dist/etc-ydk.conf](../tools/dist/etc-ydk.conf)。

```ini
[ydk]
default = lkl

[lkl]
image = C:\path\to\yadokari\build\lkl.img
```

ydk.conf を使わずに、`build\host\ydkd.exe serve --name lkl --net --disk ... build\lkl.img` のようにコマンドラインで
起動してもよい。両方あればコマンドラインが優先する。dockerd は、イメージの `/etc/ydk.conf` の
`[boot] command = service docker start` で起動する（`mkimage.ps1` の `-Docker` が書く）。

```powershell
build\host\ydk.exe                         # root のシェル (ydkd が動いていなければ ydk.conf の設定で起動する)
build\host\ydk.exe -u user                 # 一般ユーザー
docker run --rm -p 8080:80 nginx:alpine    # Windows の docker.exe (scoop install docker)
build\host\ydk.exe --list                  # ydk.conf の名前と、動いているか
build\host\ydk.exe --shutdown              # 止める
```

### デスクトップ、GPU、音、ディストリ、Android

```powershell
build\host\ydk.exe --desktop win32-rail   # アプリ単位のウィンドウ (RDP を通さない)。ydk.conf の gui = win32-rail なら自動
build\host\ydk.exe --desktop rail         # アプリ単位のウィンドウ (RAIL)。gui = rail なら自動
build\host\ydk.exe --desktop              # VcXsrv のウィンドウに XFCE (ydk.conf の desktop で既定を変えられる)
build\host\ydk.exe --desktop weston       # システムディストリの Weston のデスクトップを ydkrdp.exe で
build\host\ydk.exe -n arch -u user ydk-start-session --list      # 動かせるデスクトップのセッションの一覧
build\host\ydk.exe -n arch -u user ydk-start-session hyprland    # ウィンドウ 1 枚の中で動かす (gui = win32-gpu-rail)
build\host\ydk.exe nvidia-smi             # GPU の部品は ydkd が /usr/lib/wsl に見せる
build\host\ydk.exe --install alpine       # %LOCALAPPDATA%\ydk\alpine。ydk.conf に [alpine] (system.img が要る。ビルドしたものなら mksystem.sh で作る)
build\host\ydk.exe --import deb D:\distros\deb docker://debian:stable-slim
tools\waydroid\waydroid.ps1 start         # Waydroid (Android)
```

VcXsrv は `scoop install vcxsrv` で入れる。音は、ydkd.exe と同じフォルダに `system.img` があれば、`PULSE_SERVER` の
pulseaudio に出した音が Windows で鳴る。
