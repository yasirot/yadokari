yadokari (配布用。tools\mkdist.ps1 で作ったもの)

Hyper-V も VM もカーネルドライバも使わずに、Linux の x86-64 のプログラムを Windows で動かす。
Linux のカーネル (LKL) は ydkd.exe の中で動き、Linux のプログラムは 1 つずつ ydkproc.exe で動く。

■ 中身

  ydk.exe       使う側のコマンド (wsl.exe に当たるもの)
  ydkd.exe      LKL を動かす常駐のプロセス (ydk が要るときに起動する)
  ydkproc.exe   Linux のプログラム 1 つにつき 1 つ動く
  ydkproc32.exe 32 ビット (i386) の Linux のプログラムを動かすもの (ydkproc.exe と同じ中身)
  ydkrdp.exe    ydk --desktop weston のウィンドウと、gui = rail のアプリのウィンドウ (Windows の RDP の部品を使う。
                gui = win32-rail では使わない)
  lkl.dll       Linux のカーネル (LKL)
  libslirp-0.dll ほか 4 つ   ydk.conf の net = true (Docker のコンテナが外に出る道) で使う
  system\       システムディストリ system.img (音、Weston、ydk --install の道具。読み取り専用) を組み立てるもの。
                system.img は、最初の ydk --install か ydk --setup がこのフォルダに作る
  waydroid\     Waydroid の GPU の道の部品 (ydk.conf の native_gpu = true のとき)。vendor は ydkd が Waydroid に置く
                Android の Mesa と 32 ビットの Vulkan の部品、vk32 は 32 ビットのアプリの GPU に使う dzn (Mesa)
                ydk-waydroid.tar.gz は Waydroid を入れる一式、*.ps1 は下の 2 つの bat の中身 (下の「Waydroid」)
  waydroid_install.bat、waydroid.bat   Waydroid (Android) を入れる・動かす
  linux-headers-<版>_amd64.deb   外部のカーネルモジュールをビルドするもの (要る人だけディストリに入れる。下)
  ydk.conf.sample   ydk.conf の見本
  licenses\     LICENSE (MIT。yadokari)、GPL-2.0.txt (LKL。lkl.dll、ydkd.exe、ydkproc.exe、ydkproc32.exe が従う)、
                NOTICE.md (どのファイルがどのライセンスか)、SOURCES.txt (ソースの版と場所)、同梱の DLL、
                アプリ単位のウィンドウの Weston (ydkg-rail-*。weston-mirror、FreeRDP-mirror、wslg)、Mesa のライセンス

すべて同じフォルダに置いたまま使う (ydk.exe は隣の ydkd.exe、system.img、system\ を使う)。

■ 始め方

1. このフォルダを自分が書ける場所に置き、PATH に足す (例: %LOCALAPPDATA%\yadokari)
2. ディストリを入れる (Docker Hub から取ってくる。%LOCALAPPDATA%\ydk\ubuntu に置き、%USERPROFILE%\.ydk.conf に書く)

     ydk --install --list
     ydk --install ubuntu

   最初の 1 回は、先に system.img を組み立てる (数分)。中身の大部分は Debian のパッケージで、Docker Hub と Debian の
   サーバーから取ってくる。先に済ませておくなら ydk --setup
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
  ydk --setup                        system.img を組み立てる (もうあれば何もしない。作り直すなら --force)
  ydk --desktop weston               Weston のデスクトップをウィンドウに出す (ydkrdp.exe)
                                     (最初の証明書の警告は「今後確認しない」に印を付けて「はい」)
  ydk.conf の節に gui = rail         Linux の GUI のアプリのウィンドウを 1 枚ずつ Windows のウィンドウに出す (WSLg と同じ形。試作)
  ydk.conf の節に gui = win32-rail   同じくウィンドウを 1 枚ずつ出すが、RDP を通さず Weston が Windows のウィンドウを直接作る (試作。
                                     X のアプリは uid 1000 のユーザーで動かす。クリップボードの文字は Windows と
                                     やり取りする。GTK や Firefox の入力欄で Windows の IME を使う形を入れた
                                     (まだ試している途中))
  ydk.conf の節に gui = win32-gpu-rail  win32-rail と同じで、Weston がウィンドウの絵を DirectComposition (GPU) で出す
                                     (試作。絵が正しく出るかと速さは確かめている途中)
  ydk.conf の節に gui-scale = 100    win32-rail と win32-gpu-rail は、ウィンドウのあるモニターの Windows の表示スケールに合わせて
                                     アプリに大きく描かせる (foot や GTK 4 はくっきり、X のアプリは広げるのでぼやける)。
                                     auto (既定) か 100〜500 の % (どのモニターもその倍率)。100 にすると倍率 1 で描く。
                                     変えたら ydk --shutdown。モニターの抜き差しや表示スケールの変更の後も ydk --shutdown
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
  デスクトップのセッション           gui = win32-gpu-rail のとき、ディストリに入れたデスクトップ (Hyprland、sway、XFCE、i3 など)
                                     をウィンドウ 1 枚の中で動かす (試作)。ディストリの中で ydk-start-session --list (一覧)、
                                     ydk-start-session 名前 (例: hyprland)。名前を省くと ~/.config/ydk/xstartup、~/.xsession、
                                     ~/.xinitrc を読む (VNC の xstartup と同じ)。ydk -u ユーザー Hyprland のように ydk で起動しても同じ
                                     (やめるなら ydk.conf の節に gui-session = off)。Wayland のものは GPU で描き、Windows の
                                     IME も使える。X のもの (XFCE、i3 など) はディストリに Xwayland と xauth が要る。
                                     Alt+Enter (かウィンドウのメニュー) で全画面

- Linux のプログラムが listen したポートは、そのまま Windows のポートになる
- Windows のドライブは /mnt/c など
- GPU: nvidia-smi、CUDA、ROCm の部品が /usr/lib/wsl に見える。WSL の部品 (C:\Program Files\WSL\lib) が無ければ
  yadokari の代わりの部品を使う (nvidia-smi と小さな試験で確かめた。PyTorch などの大きなものは未確認)。
  OpenGL は、WSL の部品と使える GPU があれば D3D12 で動く (ydkd が GALLIUM_DRIVER=d3d12 を付ける。CPU に戻すなら
  ydk.conf の節に env = GALLIUM_DRIVER=llvmpipe)。NVIDIA をやめるなら Windows の環境変数に YDK_DXG_WSL_UMD=0
- 音: PulseAudio のクライアント (paplay など) の音が Windows の既定の出力で鳴る
- カーネルモジュール: ソフトだけで動くものは、ディストリの中でビルドして insmod、modprobe、DKMS で読める。
  このフォルダの linux-headers-<版>_amd64.deb (版は uname -r と同じ) を、ディストリから見える場所 (ダウンロードの
  フォルダなど。このフォルダはディストリから読めない) にコピーしてから入れる
       sudo apt install /mnt/c/Users/<名前>/Downloads/linux-headers-$(uname -r)_amd64.deb
       make -C /lib/modules/$(uname -r)/build M=$PWD
  新しい版にしたら、新しい .deb を入れ直す (DKMS のモジュールはそのとき作り直される)。ディストリの .ko は読めない
- Linux のプロセスはサンドボックスに入れて動かす (Windows のファイル、レジストリ、ほかのプロセス、クリップボード、画面に直接は
  届かない。Windows のファイルは /mnt/c などから使う)。サンドボックスに入れないなら ydk.conf の節に sandbox = false

■ Waydroid (Android)

1. 入れる (1 回。既定のディストリに入れる。別のディストリなら waydroid_install.bat 名前)

     waydroid_install.bat

   ディストリが Ubuntu か Debian かを確かめ、変える内容を見せて聞いてから、%USERPROFILE%\.ydk.conf のその節を
   net = true、gpu = true、native_gpu = true、gui = win32-gpu-rail、memory-max = 8G にし (.ydk.conf.bak に控える)、
   中に Waydroid と Android のイメージ (約 1GB) を入れる。数分かかる。

   - native_gpu = true は Android を GPU で描くためのもので、このディストリの Linux のプログラムが Windows の
     d3d12.dll を直接呼べるようになり、サンドボックスが少し緩くなる。外すと (.ydk.conf から消す) ソフトウェアで描く。
     このディストリの Linux のアプリの OpenGL (EGL) も、ydkd が差し込む yadokari の Mesa で Windows の d3d12.dll を
     直接使う形になる (WSL のパッケージが要らない。外すと次の起動で元に戻る)
   - gui = win32-gpu-rail で、このディストリの GUI のアプリのウィンドウも GPU で出す形になる

2. 使う

     waydroid.bat                     起動して Android の画面を出す (初回は数分)
     waydroid.bat compile             最初に 1 回。アプリを AOT でコンパイルして速くする
     waydroid.bat install C:\path\to\app.apk   アプリを入れる (動いているときに)
     waydroid.bat show                ウィンドウを閉じた後にもう一度出す
     waydroid.bat stop                止める (Android を止めてからディストリも止める)

   既定のディストリでなければ waydroid.bat -n 名前 ...。32 ビットのアプリも動く。Play ストアは使えない
   (Google のアプリ入りのイメージは、ディストリの中で /tmp/ydk-waydroid/install.sh --gapps)。Android は 2〜3GB の
   メモリを使う。

   手で入れるときは waydroid\ydk-waydroid.tar.gz を一時フォルダにコピーし (ydk.exe のフォルダは Linux から見えない)、
   ディストリの中で root で tar xzf して install.sh を動かす。

■ 気をつけること

- system.img の大きさは 1GB と表示されるが、ディスクを使うのは中身の分だけ (600MB ほど)
- 新しい版にするときは、動いているディストリを ydk -n 名前 --shutdown で止めてから、フォルダの中身を全部入れ替え、
  ydk --setup を動かす (system.img が前の版のものなら組み立て直す)
- system.img の Debian のパッケージは、組み立てたときの版のまま。新しくするなら ydk --setup --force。入れたものと
  ソースの版は system.packages.txt にある
- まだ試作。ydk.conf のキーは ydk.conf.sample に説明がある。仕組みとセキュリティは、ソースの README.md と docs\ の文書
