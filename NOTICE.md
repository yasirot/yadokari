# ライセンスと第三者のソフトウェア

yadokari のファイルは、下の表に挙げたものを除いて MIT（ルートの [LICENSE](LICENSE)）で配る。ライセンスの全文は
[LICENSES/](LICENSES) にある。

## このリポジトリの中で MIT でないもの

| 場所 | ライセンス | 中身 |
|---|---|---|
| `patches/lkl/` | GPL-2.0（[LICENSES/GPL-2.0.txt](LICENSES/GPL-2.0.txt)） | LKL へのパッチ。LKL は Linux カーネルで、版は `LKL_COMMIT` にある。パッチで追加する uapi のヘッダ `arch/lkl/include/uapi/asm/host_hostfs.h` は GPL-2.0 WITH Linux-syscall-note（[LICENSES/Linux-syscall-note.txt](LICENSES/Linux-syscall-note.txt)） |
| `host/jmp_buf.c` | GPL-2.0 | LKL の `tools/lkl/lib/jmp_buf.c` の代わりで、lkl.dll に入る |
| `src/runtime/seccomp.c` | GPL-2.0 | seccomp のフィルタの解釈系。フィルタの確かめと `const_allow` は、カーネルの `seccomp_check_filter`、`seccomp_is_const_allow`（`kernel/seccomp.c`）と `bpf_check_classic`、`check_load_and_stores`（`net/core/filter.c`）をコピーして書き換えた。ydkproc.exe に入る |
| `tests/kmod/hello/hello.c` | GPL-2.0 | 試験用のカーネルモジュール |
| `tests/linux/dxgtest.c` | GPL-2.0 WITH Linux-syscall-note | `/dev/dxg` の試験。構造体を WSL2 のカーネルの `include/uapi/misc/d3dkmthk.h` からコピーした。元のファイルの著作権表示は「Copyright (c) 2019, Microsoft Corporation」 |

`src/ydk-nest/input-method-unstable-v2.xml` と `src/ydk-nest/ext-data-control-v1.xml` は wayland-protocols のファイルで、MIT と、
それに近い緩いライセンス（HPND の形）。著作権は、前のものが Kristian Høgsberg、Intel Corporation など、後のものが Simon Ser、
Ivan Molodetskikh、Neal Gompa にあり、その表示はファイルの中にある。

`patches/` の下のパッチと `tests/gpu/psoreplay/mesa-psodump.patch` は、前後の行に元のコードを含む。その行は元の
プロジェクトのライセンスに従う。LKL は GPL-2.0、Mesa は MIT など、weston-mirror は MIT である。

## リポジトリに含めずにほかから使うもの

どれもそれぞれのライセンスに従う。

| ソフトウェア名 | ライセンス | 使い方 |
|---|---|---|
| LKL（https://github.com/lkl/linux、`LKL_COMMIT`） | GPL-2.0 | ビルドのときに取ってきてパッチを当てる |
| libslirp | BSD-3-Clause | `ydkd --net` が DLL を読む。`tools/build/build-progs.sh` が MSYS2 の ucrt64 から `build\host` にコピーする |
| glib、libintl、libiconv（libslirp が使う） | LGPL-2.1 以降 | 同上（DLL のまま） |
| PCRE2（glib が使う） | BSD-3-Clause | 同上 |
| VcXsrv | GPL-3.0 など | デスクトップの表示（`scoop install vcxsrv`）。別のプログラムとして使う |
| weston-mirror、FreeRDP-mirror、wslg（Microsoft） | MIT、Apache-2.0、MIT | gui = rail と win32-rail の Weston。`tools/build/ydkg-rail.sh` がビルドする。system.img の `/opt/ydkg-rail` に入る（ライセンスと出どころもコピーする） |
| Mesa（DirectX-Headers を含む） | MIT など | `tools/build/` の `mesa-dzn.sh`、`mesa-ydk.sh`、`mesa-android.sh` がパッチを当ててビルドする。ydk-mesa は system.img に、Android のものは Waydroid の overlay（`tools/waydroid/gpu.sh`）に入れる |
| Android NDK | Apache-2.0 など | Android の Mesa のビルドに使う。C++ の実行時ライブラリ（libc++）は静的にリンクする |
| Waydroid と Android のイメージ（LineageOS） | GPL-3.0、Apache-2.0 など | 使う人がディストリの中に入れる（イメージは `waydroid init` が取ってくる）。`tools/waydroid/` は yadokari 向けの手当てを当てるだけ |
| WSL の GPU の部品（`C:\Program Files\WSL\lib` の libdxcore.so、libd3d12.so）と DriverStore の GPU の Linux 用 UMD | Microsoft と GPU の各社のもの | `/dev/dxg` で使う。使う人の Windows にあるものを、コピーせずに使う。WSL の外で使うことの許諾は確かめていない |
| Ubuntu のパッケージ（rootfs のイメージの中身） | 各パッケージのもの | イメージは `build\`（リポジトリに含めない）に作る |
| Debian のパッケージ（system.img の中身） | 各パッケージのもの | 配らない。使う人の PC で `tools/dist/mksystem.ps1` が Docker Hub と Debian のサーバーから取ってくる |
| libstdc++、libgcc、libwinpthread、SPIRV-Tools、libsystre、libtre | GPL-3.0 と GCC Runtime Library Exception（前の 2 つ）、MIT、Apache-2.0、BSD など | Windows 向けの Mesa（dzn）が使う DLL。`tools/build/mesa-win.sh` が MSYS2 の mingw64 からコピーする |
| glibc | LGPL-2.1 以降 | linux-headers の .deb の中の道具（fixdep、modpost、kallsyms）に静的にリンクする |

## 配布物（DIST.zip）

DIST.zip の exe と DLL のライセンスは次のとおり。

- lkl.dll は、LKL と `host/jmp_buf.c` をビルドしたもので、GPL-2.0。ソースは、このリポジトリの同じ版と、`LKL_COMMIT`
  の LKL に `patches/lkl/` を当てたもの
- ydkd.exe は lkl.dll を読み込み、カーネルと同じプロセスで動く。ソースは MIT だが、lkl.dll と一緒に配るので、
  GPL-2.0 の条件にも従う。本文を添え、ソースを手に入れられるようにする
- ydkproc.exe は lkl.dll を読み込まないが、GPL-2.0 の `src/runtime/seccomp.c` を含むので、GPL-2.0 の条件にも従う。
  LKL のヘッダから使うのは、型と定数だけ
- ydk.exe と ydkrdp.exe は、MIT のファイルだけからできている
- linux-headers の .deb には、カーネルのヘッダと道具（GPL-2.0）、道具に静的にリンクした glibc（LGPL）、外部モジュールの
  ビルドに使う yadokari のファイル（MIT）が入る
- system.img は入れない。中身の大部分は Debian のパッケージなので、使う人の PC で組み立てる。`system\` に入るのは、
  組み立てるスクリプト（MIT）と、自前でビルドした Weston、FreeRDP、Mesa（MIT、Apache-2.0 など）

DIST.zip を配る場所には、GPL と LGPL のもののソースも置く。集めるのは `tools/mksources.ps1` で、LKL、glib、gettext
（libintl）、libiconv、GCC（libstdc++ と libgcc）、glibc の、DIST.zip に入れたものと同じ版のソースになる。版は DIST.zip の
`licenses\SOURCES.txt` に書いてある。yadokari のソースとパッチは、このリポジトリの同じ版にある。

`tools/mkdist.ps1` は、LICENSE、`LICENSES/GPL-2.0.txt`、この NOTICE.md を、同梱の DLL、Weston、Mesa の
ライセンスと一緒に `licenses\` に入れる。

## コピーしたコードの確認

2026-12-06 に、`src`、`host`、`tools`、`tests`、`exp` のファイルを、`LKL_COMMIT` の LKL の .c、.h、.S と行ごとに
比べた。行は前後の空白を取り除き、空白の並びを 1 つにしてから比べ、25 文字以上の行が 3 行以上続けて同じ所と、10 文字
以上の行が 5 行以上続けて同じ所を調べた。`src/weston-win32`、`src/ydk-nest`、`src/ydkrdp` は、ビルドに使う
weston-mirror（7fbf693）、FreeRDP-mirror（f31f15e）、wslg（6942bb5）とも、25 文字以上の行が 3 行以上続く所を比べた。
この比べ方で見つかるのは、同じ行が続く所だけで、名前や書き方を変えてコピーした関数は見つからない。

そこで、コメントがカーネルの関数の名前を挙げている所のうち、小さくまとまった関数は、カーネルの関数と並べて読んだ。
読んだのは、`src/runtime/seccomp.c` の 4 つ（上の表）、`src/runtime/drm.c` の `put_field`（`drm_copy_field`）、
`src/runtime/futex.c` の robust list（`exit_robust_list`）。`seccomp.c` は組み立てが同じだったので GPL-2.0 にし、
あとの 2 つは書き方が違ったので MIT のままにした。ほかに「Linux の ○○ と同じ」というコメントのある所は、関数を
並べて読んでいない。

コピーした行のあるファイルは上の表に挙げた。次のものは、決まった書き方や定数だけが同じなので、MIT のままにした。

- LKL のブロックデバイスの定数（`src/boot/vhdx.c`）、loop の ioctl の番号（`src/runtime/sys.c`）、`#include` の並び
- `src/weston-win32/win32.c` で出力を作るときの代入 7 行（`output->base.switch_mode = NULL` など）。weston-mirror の
  headless や x11 のバックエンドと同じ

`src/runtime/dxg.c` は、WSL2 のカーネルの `d3dkmthk.h` の構造体の並びに合わせてあるが、定義はコピーしていない。ioctl の
構造体へのポインタを、Windows の D3DKMT の関数にそのまま渡している。
