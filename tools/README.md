# tools

ビルドとイメージ作りのスクリプト。試験を動かすものは [tests/](../tests) に置く。

| 場所 | 中身 |
|---|---|
| `build.ps1` | 入口。MSYS2 の bash で `build/` か `image/` のスクリプトを名前で動かす（`tools\build.ps1 build-progs.sh`）。引数なしなら全部ビルドする |
| `wsl-build.ps1` | 速く作るとき: LKL のカーネルだけを WSL2 の専用インスタンス（既定の名前 `yadokari-build`）でビルドし、lkl.dll と ydkd などは MSYS2 でビルドする（ファイル 1 つの変更で、カーネルが 10 分超から 38 秒に）。インスタンスの用意は `build/wsl-setup.sh` |
| `export-public.ps1` | 公開用のリポジトリ（隣の `yadokari`）への書き出し。HEAD から `internal/` を除いて 1 つのコミットにする。出したくない語（git の外の `download\export-deny.txt`）、秘密の鍵の形、Claude のセッションの ID、`internal/` へのリンクがあれば止める。push はしない |
| `mkdist.ps1` | 配布用の `build\DIST.zip`（ydk、ydkd、ydkproc、lkl.dll、slirp の DLL、system.img を組み立てるもの、linux-headers の .deb、ライセンス）。添える説明は `dist/README.txt` |
| `mksources.ps1` | DIST.zip を配るときに同じ場所に置くソースを `build\sources` に集める（LKL、DLL の MSYS2 のソース、glibc）。版は DIST.zip の `licenses\SOURCES.txt` から決める |
| `dist/mksystem.ps1` | system.img を使う人の PC で組み立てる（`ydk --setup` が動かす）。Windows の PowerShell 5.1、curl、tar だけで動く |
| `build/` | LKL のカーネルと lkl.dll、ydkd などのビルド。`build-all.sh`（全部）、`lkl-build.sh`（カーネル）、`host-build.sh`（lkl.dll と boot.exe）、`build-progs.sh`（ydkd、ydkproc、ydk など）、`build-exp.sh`（exp/）、共通の設定 `env.sh`、コンパイラの前段 `lkl-cc` と `mingw-as`、カーネルの設定 `lkl.config`、後処理 `llp64.py` と `pe-weak-fixup.py`、外部のカーネルモジュールのビルドが読む Module.symvers を作る `lkl-symvers.py`、外部モジュールをビルドする木の .deb（`build\host\linux-headers-<版>_amd64.deb`。`wsl-build.ps1` が呼ぶ）を作る `lkl-extmod.sh` とその木の `GNUmakefile` になる `extmod.mk`、MSYS2 の準備 `msys2-setup.sh`、WSL2 の専用インスタンスの準備 `wsl-setup.sh`。WSL2 の専用インスタンスで動かす `mesa-dzn.sh`（Mesa の dzn。build\mesa-dzn）、`mesa-ydk.sh`（絵を読み戻さずに Weston に渡す Mesa の d3d12 の EGL。patches/mesa-ydk を当てる。build\ydk-mesa.tar）、`mesa-android.sh`（Waydroid の Android 向けの、Windows の d3d12.dll を直接呼ぶ Mesa の d3d12。patches/mesa-ydk と patches/mesa-android を当てる。build\android-mesa）と `ydkg-rail.sh`（アプリ単位の窓の Weston。system.img に入る build\ydkg-rail.tar）。ほかに、WSL2 のビルドの道具の有無を出す `wsl-check.sh` と、MSYS2 で LKL を上流の CI と同じ手順でビルドする `msys2-lkl-build.sh`（build\msys2） |
| `waydroid/` | Waydroid（Android）を ydk のディストリで動かす。入口の `waydroid.ps1`（`setup`、`start`、`show`、`logcat`、`compile`（アプリを AOT でコンパイルし直す）、`stop`）と、中で動かす `setup.sh`（Android のイメージの手当て）、`start.sh`、`session.sh`、`show.sh`、`stop.sh`、`logcat.sh`。`gpu.sh`（`on` で描画を build\android-mesa の GPU の道に、`off` で SwiftShader に戻す）、`pkgabi.py`（packages.xml に残った 32 ビットの ABI を直す。`setup.sh` が使う）。`audiohal/` は 64 ビットの音声の HAL の入れ物（bionic 向けに gcc でビルドする）。調べるための道具: `watchdog.ps1`（試す間ホストのメモリを見張り、危なくなったら ydkd と ydkproc を終わらせる）、`memmap.ps1`（プロセスのコミットの内訳）、`stackwalk.ps1`（ydkproc のスレッドの Windows の側のスタック）、`elfof.ps1`（番地を Linux のライブラリと位置に直す）、`hangmon.sh`（Android の中で、system_server の Watchdog が「半分待った」と出したら HAL などのスタックを残す） |
| `poc/` | 組み込む前の試し。`rail/`（RAIL の Weston を動いているシステムディストリで試すスクリプトと mstsc の .rdp） |
| `image/` | rootfs のイメージを作って中身を入れる。`mkrootfs-ubuntu.sh`（build\ubuntu.img）、`mkrootfs-busybox.sh`（busybox だけの最小の build\busybox.img）、その共通部分 `rootfs-lib.sh` と LKL の中で動く `mkrootfs-lkl.sh`、`mkimage.ps1`（使うためのイメージ。Docker、デスクトップ、CUDA、ROCm）、`mksystem.sh`（システムディストリ build\host\system.img。土台は Docker Hub の debian:trixie-slim。中身は `system-setup.sh`、build\ydkg-rail.tar（あれば）と、中に置くスクリプトの `system/`: 起動の `ydkg-init`、`ydkg-weston`、取り込みの `ydk-import`、`ydk-docker-pull`、`ydk-fixup`）、`mkrootdir.ps1`（hostfs を / にするディレクトリ）、Docker Hub の linux/amd64 の層を取る `dockerhub-pull.py`（`rootfs-lib.sh` が使う）、LKL の中で動かす `docker-setup.sh`、`desktop-setup.sh`、`cuda-setup.sh`、`rocm-setup.sh`、WSL2 で試験用の busybox の rootfs.img を作る `mkrootfs.sh` と `fetch-servers.sh` |

LKL のソースと作業ディレクトリは `build/env.sh` の `WORK`（MSYS2 では `/home/<ユーザー>/lkl`）。Windows の環境変数
`HOME` があると MSYS2 の `~` が `C:\Users\<ユーザー>` になるので、`~` は使わずに固定している。ログは `$WORK/lkl-build.log`
と `$WORK/host-build.log`。

カーネルのデバッグ情報（約 150MB）は `lkl.dll.debug` に分けてあり、gdb は lkl.dll の debuglink でたどる。落ちたときの
表示（`lkl.dll+0x...`）は、`x86_64-w64-mingw32-addr2line -f -e lkl.dll.debug 0x<ImageBase+オフセット>` で行に直す
（ImageBase は `objdump -p lkl.dll`）。

### 試験用の busybox の rootfs.img（WSL2）

`build\rootfs.img` は、試験のプログラムとサーバーを入れた busybox の rootfs。WSL2 の Ubuntu で `image/mkrootfs.sh` を
動かして作る。nginx、redis、PostgreSQL を入れるなら、先に `image/fetch-servers.sh` でパッケージを取得して展開しておく
（`apt-get download` するだけで、WSL にはインストールしない）。`<ディストリ>` は WSL2 の Ubuntu の名前。

```bash
wsl -d <ディストリ> -- bash -c "tr -d '\r' < /mnt/c/path/to/yadokari/tools/image/fetch-servers.sh | bash"
wsl -d <ディストリ> -- bash -c 'export YDK_REPO=/mnt/c/path/to/yadokari; tr -d "\r" < $YDK_REPO/tools/image/mkrootfs.sh | bash'
```

- `/bin`: Ubuntu の busybox-static とアプレットへのリンク、`tests/linux/*.c` を静的リンクでビルドしたもの（`sysbench`、
  `sigtest`、`thrtest`、`nettest`）
- `/usr/bin`: WSL の Ubuntu の bash と coreutils などの一部と、使う共有ライブラリ、ld.so、`/etc/ld.so.cache`（入れる
  プログラムは `mkrootfs.sh` の `DYN_PROGS`）。動的リンクの試験 `dyntest`、`thrtest-dyn`、`sigtest-dyn`
- PATH は `/bin` が先なので、`ls` などは busybox のもの。Ubuntu のものは `/usr/bin/ls` のように指定する
- サーバー（展開してあれば）: nginx、redis、PostgreSQL 16（JIT は入れていないので `jit = off`）

試験（[tests/](../tests)）:

| 場所 | 中身 |
|---|---|
| `tests/phase1-smoke.ps1` | ふだんの確認（smoke）。busybox、bash、シグナル、スレッド、hostfs、`build\tests` の試験、端末のスクリプトなど。`build\rootfs.img` が無ければ `build\ubuntu-test.img` と `build\tests` のプログラム（`tests/linux/build-tests.sh` が作る）を hostfs から使う。`-Exe build\host\ydkrun.exe` で単一プロセス版、`-NoSandbox` で閉じ込めずに |
| `tests/linux/` | LKL の中で動かす試験のプログラム（C）と、それをビルドする `build-tests.sh` |
| `tests/tty/` | 端末のスクリプトと、疑似コンソール（ConPTY）の中で ydkd を動かしてキーを送る `ptytest.c`（`build\host\ptytest.exe tests\tty\bash-jobs.txt build\host\ydkd.exe build\rootfs.img /usr/bin/bash`） |
| `tests/procstat-check.ps1` | CPU 時間、プロセスの状態、メモリの統計（top と /proc）。`tests/linux/procstattest.c` を動かし、CPU の数、ページファイル、物理メモリを Windows の値と比べる（終了コードは NG の数） |
| `tests/servers/` | nginx、redis、PostgreSQL に Windows（curl.exe と Python）からつなぐ試験（`phase3-servers.ps1`。サーバーの入った rootfs が要る。終了コードは NG の数） |
| `tests/ltp/` | LTP（`build-ltp.sh` でビルド、`ltp.ps1` で動かす） |
| `tests/compat/` | Phase 5 の互換性の試験（`compat.ps1`。WSL2 との差は `compat-wsl.sh`、`compat-diff.py`） |
| `tests/x86dec/` | 命令デコーダを objdump と突き合わせる（WSL2） |
| `tests/vhdx/` | VHDX の読み書き（`src/boot/vhdx.c`）の試験。WSL2 の yadokari-build で、qemu-img で試験用の VHDX を作る `mkvhdx.sh` と、書いた後に `qemu-img check` と e2fsck で確かめる `verify-vhdx.sh` |
| `tests/split/` | ydkd を分ける設計（[docs/ydkd-split.md](../docs/ydkd-split.md)）の前提を試す `splitprobe.c`（`build-progs.sh` がビルドする） |
| `tests/hostfs/`、`tests/perf/` | hostfs の試験、性能の計測 |
| `tests/gsseg/` | %gs の書き換えを Linux のホストで ELF に当てて数える `gsplan.c`。動きは `tests/linux/gstest.c` |
| `tests/rail-check.ps1` | アプリ単位の窓（gui = rail）。動いている ydkd で X と Wayland のアプリの窓が Windows の窓として出て、閉じると終わるか。`rail-keys.ps1` はキーボード（Weston が Ctrl を押したままと思い込む件） |
| `tests/win32rail-check.ps1` | gui = win32-rail と win32-gpu-rail。`win32rail-monitors.ps1` はモニターごとの倍率を仮のモニターで、`win32rail-token.ps1` は Weston のトークンで何に届くか（`tests/probe/w32railtoken.c`）を確かめる。`nestclip-check.ps1` は入れ子の sway とのクリップボードの中継 |
| `tests/security-check.ps1`、`sandbox-check.ps1`、`hostfs-check.ps1`、`share-check.ps1` | 守りの回帰の試験（[docs/security.md](../docs/security.md)）。パイプの DACL など、ydkproc の閉じ込め、hostfs の守り、.ydk.conf の `share` |
| `tests/gpu/` | GPU の試験。`d3d12native.c`（native_gpu）、`android-run.sh`（build\android-mesa を Waydroid の中で試す）、`psoreplay/`（Waydroid で失敗した D3D12 のパイプラインを Windows で作り直す） |
| `tests/kvm/` | /dev/kvm の下調べ。WHP を閉じ込めの形ごとに試す `whpprobe.c` と `whplaunch.c`（Windows の clang でビルドする。使い方は各ファイルの先頭）。/dev/kvm そのものの試験は `tests/linux/kvmtest.c`（WSL2 の KVM と出力を突き合わせる） |
| `tests/lx/` | Linux 側の道具（`src/lx`）。`ydkpath-check.ps1` は ydkd の中で `ydkpath-check.sh` を動かし（期待の値は WSL2 の wslpath の出力）、Linux で作った名前（`a:b?c`、日本語など）の `ydkpath -w` が Windows でその名前で見えるかを確かめる。`interop-check.ps1` は interop（Windows の .exe を動かす）を、`ydkd --interop` と、ydk.conf の `interop = true` と `split = true` の 2 通りで、`interop-check.sh` で試す（引数、作業フォルダー、標準入出力、終了コード、シグナル、疑似コンソール）。`interop-console.ps1` は conhost.exe の窓（本物の端末）で ydk.exe の bash を開き、その窓のコンソールにつないでキーを打ち、画面を読んで、前の画面が残ること、Ctrl-C、窓の大きさの変化、終わった後のプロンプトを確かめる（画面に窓が出る。`-Split` で分けた形） |
| `tests/tz/` | タイムゾーン（`src/boot/wintz.c`）。`tzcheck.c` は作った Windows の規則（夏時間のあり・なし、南半球、30 分のずれ）を POSIX の TZ 文字列にして比べ、TZif を書く。`tzcheck.sh` はその TZif を Linux の libc で読み、1 月と 7 月のずれと、本物のゾーンとの違い（夏時間の切り替わりの前後 1 秒も）を見る（glibc は WSL2、musl は busybox.img で）。使い方は各ファイルの先頭 |
| `tests/kmod/` | カーネルモジュール。外部モジュールの `hello` をビルドする `build.sh`（WSL2）、ydkd の中で insmod などを確かめる `check.sh`、linux-headers の .deb と DKMS を確かめる `deb-check.sh` |
| `tests/probe/` | 調べるための小さなプログラム（閉じ込めで Windows のものに届くか、win32-rail の Weston を読み書きできるか、SysV の共有メモリの権限など） |
