# yadokari

*Run Linux x86-64 programs on Windows as ordinary Windows processes, without a VM, using the Linux Kernel Library.
The docs are in Japanese; see the [English summary](#english-summary).*

Linux の x86-64 のプログラムを、Windows のふつうのプロセスとして動かすプロジェクトです。Hyper-V も VM もカーネルドライバも
使いません。Linux のカーネルには、カーネルをライブラリにした [LKL](https://github.com/lkl/linux)（Linux Kernel Library）を
使い、Windows のプロセスの中で動かします。

> **研究と自己満足で作っている、実験的なプロジェクトです。** WSL の代わりになることを目指しています。

## 仕組み

![yadokari の構成。ユーザーモードに、Linux のプロセス (ydkproc.exe) と、Linux カーネル (LKL) の入った ydkd.exe がある。syscall は ydkd.exe に送り、ウィンドウと GPU は ydkproc.exe から直接 Windows を呼ぶ。カーネルモードは Windows 11 の標準のまま](assets/architecture.svg)

- Linux のプロセスは、1 つずつ別の Windows のプロセス（ydkproc.exe）になります。タスク マネージャーにも 1 つずつ並びます
- Linux のカーネル（LKL 6.12）は ydkd.exe の中で動き、ydkproc.exe から syscall を受け取ります
- ファイルと通信は、ydkd.exe が Windows の API に中継します。GPU（`/dev/dxg`）は、ydkproc.exe が Windows を直接呼びます

詳しくは [docs/architecture.md](docs/architecture.md) にあります。

## WSL1、WSL2 との違い

| | WSL1 | WSL2 | yadokari |
|---|---|---|---|
| Linux のプログラム | Windows のプロセス | VM の中のプロセス | Windows のプロセス |
| Linux のカーネル | 無い | 本物（Microsoft が配る） | LKL 6.12（ビルドし直して上げる） |
| Docker | 動かない | 動く | 動く |
| GPU | 使えない | `/dev/dxg` | `/dev/dxg`（WSL2 と同じインターフェース） |
| Windows のファイル | 直接読む | VM の外と 9P でやり取りする | 直接読む |
| 入れるとき | 管理者の権限と再起動が要る | 同じ | zip を展開するだけ（どちらも要らない） |

## できること

- **Linux のプログラム**: Ubuntu 24.04 の bash、apt、gcc、gdb などが動きます。Alpine のディストリ、systemd、32 ビット（i386）の
  プログラムも動きます
- **サーバーと Docker**: Linux で listen したポートは、そのまま Windows のポートになります。Docker Engine は、Windows の
  `docker.exe` から使えます
- **GUI**: Linux のアプリのウィンドウを、1 枚ずつ Windows のウィンドウに出せます。Hyprland や KDE Plasma などのデスクトップも、
  ウィンドウ 1 枚の中で動きます
- **GPU**: OpenGL、CUDA、ROCm が動きます。WSL2 の VM は要りませんが、既定の設定の OpenGL には WSL のパッケージが要ります
  （無ければ CPU で描きます）
- **試験的なもの**: Waydroid（Android 13）と `/dev/kvm`

コンパイルとファイルの読み書きは WSL1 と同じか速く、fork はまだ遅いです。細かい条件と設定は
[docs/features.md](docs/features.md) にまとめています。

## 始め方

x64 の Windows 11 と、FSGSBASE の命令がある CPU が要ります。管理者の権限は要りません。例外は `/dev/kvm` で、Windows の機能
「Windows ハイパーバイザー プラットフォーム」を有効にしておきます。

配布物の `DIST.zip` はまだ公開していないので、[docs/build.md](docs/build.md) の手順で作ります。できたら、PowerShell で次の
3 行を実行すると Ubuntu の bash が開きます。

```powershell
Expand-Archive DIST.zip $env:LOCALAPPDATA                      # %LOCALAPPDATA%\yadokari に出る
& $env:LOCALAPPDATA\yadokari\ydk.exe --install ubuntu          # Docker Hub から Ubuntu を取ってくる
& $env:LOCALAPPDATA\yadokari\ydk.exe -n ubuntu                 # bash
```

最初の `--install` は、先に音や GUI の部品（`system.img`）を組み立てるので、数分かかります。中身の大部分は Debian の
パッケージで、Docker Hub と Debian のサーバーから取ってきます。

設定は `%USERPROFILE%\.ydk.conf` に書きます。sampleは [tools/dist/ydk.conf](tools/dist/ydk.conf) です。

## 注意

- **悪意のあるプログラムを防ぐセキュリティの境界ではありません。** Linux のプログラムは Windows の API を直接呼べます。
  そのため既定でサンドボックスに入れますが、それでも、信用できないプログラムやコンテナを安全に動かせる作りとしては
  扱いません。LKL のカーネルは、ydkd.exe の中でユーザーの権限のまま動きます。残る弱いところは
  [docs/security.md](docs/security.md) にあります
- **カーネルは自動では更新されません。** 上げるときは、[patches/lkl/](patches/lkl/README.md) を新しい LKL に当て直して
  ビルドし直します
- **Linux のプログラムのメモリの上限は、まだ決められません。** WSL2 の `memory=` に当たる設定はありません
  （[くわしく](docs/features.md#メモリの上限)）
- **試した環境は少ないです。** Windows 11 の PC 3 台だけで、GPU は Intel Arc、Radeon RX 9070 XT、GeForce RTX 3090 です。
  Windows 10 と Arm の Windows では試していません
- **配布物の exe には署名がありません。** 動かすと、SmartScreen の警告が出ることがあります

## 文書

| 文書 | 中身 |
|---|---|
| [docs/features.md](docs/features.md) | できること、速度、動作条件、使い方 |
| [docs/build.md](docs/build.md) | ビルド、イメージの作り方、ディレクトリ |
| [docs/architecture.md](docs/architecture.md) | 仕組みの詳しい図解 |
| [docs/security.md](docs/security.md) | セキュリティの前提、サンドボックス、残る弱いところ |
| [docs/ydkd-split.md](docs/ydkd-split.md) | ydkd を 2 つのプロセスに分ける形（`split = true`） |
| [tools/dist/README.txt](tools/dist/README.txt) | 配布物の使い方 |
| [NOTICE.md](NOTICE.md) | ライセンスと第三者のソフトウェア |

## 制作経緯

WSL1 のように、Linux のプログラムが Windows のプロセスとして動く形が好きで作りました。WSL2 は VM なので何か違うと
思っていたところで LKL を知り、AI に Vibe コーディングで実装させました。この場をお借りして、
[LKL](https://github.com/lkl/linux) の関係者の皆様に心より御礼申し上げます。

## ライセンス

自前のコード、スクリプト、文書は [MIT](LICENSE) です。LKL へのパッチ（`patches/lkl/`）など、いくつかのファイルは GPL-2.0 です。

ydkd.exe と ydkrun.exe のソースは MIT ですが、lkl.dll（Linux カーネル）と一緒に配るときは GPL-2.0 の条件にも従います。
ydkproc.exe と ydkproc32.exe も、GPL-2.0 の `src/runtime/seccomp.c` を含むので、GPL-2.0 の条件に従います。LKL の中で動かす
Linux のプログラムには、ふつうの Linux で動くプログラムと同じく、カーネルの GPL は及びません。

ファイルごとの一覧と、ほかから使うもののライセンスは [NOTICE.md](NOTICE.md) にあります。

## English summary

yadokari runs Linux x86-64 programs on Windows without Hyper-V, a VM, or a kernel driver. The Linux kernel runs inside a
Windows process as the [Linux Kernel Library](https://github.com/lkl/linux) (LKL, Linux 6.12), and each Linux program
runs as its own Windows process (`ydkproc.exe`), much like WSL1.

Because there is a real Linux kernel underneath, Docker Engine, systemd, namespaces, and cgroups also work. The GPU is
reached through the same `/dev/dxg` interface as WSL2 (OpenGL, CUDA, ROCm). It never needs the WSL2 VM, but OpenGL needs
the WSL package by default. Linux GUI apps can appear as individual Windows windows, and whole desktop sessions can run
inside a single window. Waydroid (Android 13) and `/dev/kvm` are experimental. No administrator rights are needed, except
to enable the Windows Hypervisor Platform feature for `/dev/kvm`.

It is experimental. It is not a security boundary, it has only been tested on three Windows 11 PCs, and the kernel does
not update itself. There is no binary release yet, so you need to build it yourself. The author, who liked WSL1's process
model, built it by vibe coding with AI after discovering LKL, and is deeply grateful to the LKL developers. yadokari's own
code is under the MIT License; the LKL patches and a few other files are GPL-2.0, as listed in NOTICE.md. The
documentation is in Japanese only.
