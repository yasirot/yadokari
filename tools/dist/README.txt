yadokari (配布用。tools\mkdist.ps1 で作ったもの)

Hyper-V も VM もカーネルドライバも使わずに、Linux の x86-64 のプログラムを Windows で動かす。
Linux のカーネル (LKL) は ydkd.exe の中で動き、Linux のプログラムは 1 つずつ ydkproc.exe で動く。

■ 中身

  ydk.exe       使う側のコマンド (wsl.exe に当たるもの)
  ydkd.exe      LKL を動かす常駐のプロセス (ydk が要るときに起動する)
  ydkproc.exe   Linux のプログラム 1 つにつき 1 つ動く
  ydkrdp.exe    ydk --desktop weston の窓と、gui = rail のアプリの窓 (Windows の RDP の部品を使う。
                gui = win32-rail では使わない)
  lkl.dll       Linux のカーネル (LKL)
  libslirp-0.dll ほか 4 つ   ydk.conf の net = true (Docker のコンテナが外に出る道) で使う
  system.img    システムディストリ (音、Weston、ydk --install の道具。読み取り専用)
  linux-headers-<版>_amd64.deb   外部のカーネルモジュールをビルドするもの (要る人だけディストリに入れる。下)
  ydk.conf.sample   ydk.conf の見本
  licenses\     LICENSE (MIT。yadokari)、GPL-2.0.txt (LKL。lkl.dll、ydkd.exe、ydkproc.exe が従う)、
                NOTICE.md (どのファイルがどのライセンスか)、同梱の DLL のライセンス、system.img の中の
                アプリ単位の窓の Weston (ydkg-rail-*。weston-mirror、FreeRDP-mirror、wslg)

すべて同じフォルダに置いたまま使う (ydk.exe は隣の ydkd.exe と system.img を使う)。

■ 始め方

1. このフォルダを好きな場所に置き、PATH に足す (例: %LOCALAPPDATA%\yadokari)
2. ディストリを入れる (Docker Hub から取ってくる。%LOCALAPPDATA%\ydk\ubuntu に置き、%USERPROFILE%\.ydk.conf に書く)

     ydk --install --list
     ydk --install ubuntu

3. 動かす

     ydk -n ubuntu                 (シェル)
     ydk -n ubuntu uname -a

   %USERPROFILE%\.ydk.conf の [ydk] に default = ubuntu と書けば -n を省ける。

■ よく使うもの

  ydk --list                         名前と、動いているか
  ydk -n 名前 --shutdown             止める
  ydk --import 名前 置き場 元        tar (.tar .gz .xz .zst)、https://...、docker://イメージ:タグ から
                                     (--dir を付けると、イメージでなく 置き場\rootfs のフォルダに展開する)
  ydk --unregister 名前              消す (イメージと ydk.conf の節)
  ydk --system コマンド              システムディストリで root として動かす
  ydk --desktop weston               Weston のデスクトップを窓に出す (ydkrdp.exe)
                                     (最初の証明書の警告は「今後確認しない」に印を付けて「はい」)
  ydk.conf の節に gui = rail         Linux の GUI のアプリの窓を 1 枚ずつ Windows の窓に出す (WSLg と同じ形。試作)
  ydk.conf の節に gui = win32-rail   同じく窓を 1 枚ずつ出すが、RDP を通さず Weston が Windows の窓を直接作る (試作。
                                     X のアプリは uid 1000 のユーザーで動かす。クリップボードの文字は Windows と
                                     やり取りする。GTK や Firefox の入力欄で Windows の IME を使う形を入れた
                                     (まだ試している途中))
  ydk.conf の節に gui = win32-gpu-rail  win32-rail と同じで、Weston が窓の絵を DirectComposition (GPU) で出す
                                     (試作。絵が正しく出るかと速さは確かめている途中)
  ydk.conf の節に gui-scale = 100    win32-rail と win32-gpu-rail は、窓のあるモニターの Windows の表示倍率に合わせて
                                     アプリに大きく描かせる (foot や GTK 4 はくっきり、X のアプリは広げるのでぼやける)。
                                     auto (既定) か 100〜500 の % (どのモニターもその倍率)。100 にすると倍率 1 で描く。
                                     変えたら ydk --shutdown。モニターの抜き差しや表示倍率の変更の後も ydk --shutdown
  読み戻さない Mesa (system.img の中)  win32-gpu-rail で、OpenGL (EGL) の Wayland のアプリの絵を CPU に読み戻さずに
                                     Weston に渡す (試作。ディストリの Mesa は替えず、選んだアプリだけ)。
                                     ydk.conf の節に次の 1 行を足すと、そのディストリのアプリが使う
                                     (ほかに env があれば env2、env3…)
       env = __EGL_VENDOR_LIBRARY_FILENAMES=/mnt/ydkg/distro/opt/ydk-mesa/ydk-egl.json
     アプリ 1 つだけなら ydk -u ユーザー -e __EGL_VENDOR_LIBRARY_FILENAMES=(同じ) アプリ。
     Ubuntu 24.04 で作ったもの (それより古いディストリでは使えない。ディストリの Mesa (libegl-mesa0) が入って
     いること)。X のアプリ (Xwayland) には効かない。Firefox は既定で GPU を使わない (ソフトウェアで描く) ので、
     about:config の gfx.webrender.all を true にしたときだけ効く。Mesa の d3d12 は threaded context で動かすと
     Firefox の絵の一部が崩れて落ちる (WSL2 でも同じ) ので、ydkd が GALLIUM_THREAD=0 を付ける

- Linux のプログラムが listen したポートは、そのまま Windows のポートになる
- Windows のドライブは /mnt/c など
- GPU: WSL の部品 (C:\Program Files\WSL\lib など) があれば /usr/lib/wsl に見える (nvidia-smi、CUDA、ROCm)。
  OpenGL は、使える GPU があれば D3D12 で動く (ydkd が GALLIUM_DRIVER=d3d12 を付ける。CPU に戻すなら
  ydk.conf の節に env = GALLIUM_DRIVER=llvmpipe)。NVIDIA をやめるなら Windows の環境変数に YDK_DXG_WSL_UMD=0
- 音: PulseAudio のクライアント (paplay など) の音が Windows の既定の出力で鳴る
- カーネルモジュール: ソフトだけで動くものは、ディストリの中でビルドして insmod、modprobe、DKMS で読める。
  このフォルダの linux-headers-<版>_amd64.deb (版は uname -r と同じ) を、ディストリから見える場所 (ダウンロードの
  フォルダなど。このフォルダはディストリから読めない) にコピーしてから入れる
       sudo apt install /mnt/c/Users/<名前>/Downloads/linux-headers-$(uname -r)_amd64.deb
       make -C /lib/modules/$(uname -r)/build M=$PWD
  新しい版にしたら、新しい .deb を入れ直す (DKMS のモジュールはそのとき作り直される)。ディストリの .ko は読めない
- Linux のプロセスは閉じ込めて動かす (Windows のファイル、レジストリ、ほかのプロセス、クリップボード、画面に直接は
  届かない。Windows のファイルは /mnt/c などから使う)。閉じ込めないなら ydk.conf の節に sandbox = false

■ 気をつけること

- system.img は 2GB (中身は 600MB ほど)。zip から出すと 2GB を使う
- 新しい版にするときは、exe と system.img を全部入れ替える (ydk.exe と system.img の版が違うと動かないことがある)
- まだ試作。ydk.conf のキーは ydk.conf.sample に説明がある。仕組みと守りは、ソースの README.md と docs\ の文書
