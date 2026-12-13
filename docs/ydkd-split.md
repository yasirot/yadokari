# ydkd を 2 つに分ける

LKL（Linux のカーネル）を動かす側をサンドボックスに入れ、Windows に触る操作を小さな仲介役（broker）に移す。カーネルの不具合で
ydkd の中で任意のコードを動かされても、Windows のユーザーの権限をそのまま使わせないようにする。

ydk.conf の `split = true`（`ydkd serve --split`）で使える。既定は分けない。既定にするかは決めていない（下の「速さ」）。
直接起動（`ydkd rootfs.img プログラム`。compat、LTP、smoke が使う形）は分けない。

## 作ったもの

`src/ydkd/split.c`（受け渡しと broker の受け付け）、`src/split.h`（受け渡しの形と頼みの種類）。

- **プロセス**: ydk.exe が起動した `ydkd serve` が broker になり、LKL は起動しない。カーネル側は同じ `ydkd.exe` を
  `serve --kernel` で起動する。カーネル側は ydk.conf を読まず、broker が決めた値とイメージのハンドル（`@<16 進>`）だけを
  引数で受け取る
- **寿命**: カーネル側と ydkproc は、broker が作るジョブ（閉じたら中を終わらせる）に入る。カーネル側は broker を、
  ydkproc はカーネル側を見張る。broker かカーネル側が終わると、全部が終わる
- **受け渡し**: broker が作る共有メモリに枠が 16 個あり、枠ごとにイベントが 2 つ。枠 0 は LKL のホスト操作（hostfs、
  hostsock）だけが使う。待つ側は 300µs 回ってから眠り、眠っているときだけイベントで起こす。broker は枠の中身を 1 度だけ
  コピーしてから確かめる
- **broker が行うこと**: 下の「仲介役の操作」。ydk.conf と hostfs のセキュリティの規則を持つのも broker
- **カーネル側に残すもの**: LKL、syscall の処理、ydkproc とのやりとり（fork の子は pid で開く）、hostfs の読み書きと
  fsync と一覧の続きと fd の stat、ソケットの送受信と bind・connect・listen、libslirp、スキャンのキャッシュの表
- **サンドボックス**: 制限トークン（グループはすべて deny-only、特権は最小、制限の SID は NULL SID とインスタンスの SID）、
  整合性レベル Low、能力なしの AppContainer `yadokari.ydkk`、ジョブ（子プロセスを作らせない、UI の制限）、
  ミティゲーション（拡張ポイント、フォント、リモートと Low のファイルからの DLL）。動的なコードの禁止は付けない
  （下の表の 10）。win32k は既定では切らない（`YDK_SPLIT_WIN32K=0` で切れるが、`--net` では試していない）
- **起動の間**: 同じアクセスの制限トークンを同じ AppContainer にしたもので DLL を読み、Winsock を温めてから
  `RevertToSelf` で捨てる。AppContainer はその SID の無いファイルを読めないので、broker が exe のフォルダの `lkl.dll` と
  libslirp とその依存に、カーネル側の AppContainer の SID の読むことと実行を足す
- **libslirp**（`--net`）: 取り込み表の `socket`、`accept`、`GetNetworkParams`、`IcmpCreateFile` を差し替える。ソケットと
  ICMP のハンドルは broker に作らせ、DNS サーバーは broker が調べて渡した値を答える
- **broker が受け取る値**: カーネル側の言うハンドルの値は信用しない。擬似ハンドル（負の値）を断り、複製した後に種類を
  確かめる。hostfs は、乗っ取られたカーネル側がほかの枠から同時に頼めるので、1 つずつ処理する
- **使えないもの**: `gui = win32-rail` と `win32-gpu-rail`（カーネル側は GUI の ydkproc を作らない。`gui = rail` を使う）。
  `file-cache`（書いても使わない。カーネル側はファイルを作れない。`serve.c` の `apply`）。`sandbox = false` との組み合わせ
  では、broker は起動しない（下の「境界になるのは、いちばん緩い ydkproc」）。フォルダの rootfs（hostfs を / にする形）は
  今は動かない（`ld-linux-x86-64.so.2` を開けない）
- **調べるとき**: `YDK_SPLIT_LOCK=0` はカーネル側をサンドボックスに入れない。`YDK_SPLIT_SELFTEST=1` は、カーネル側が起動の後に、
  ユーザーのフォルダ、一時フォルダ、`ydkd.exe`、HKCU、broker、`cmd.exe` の起動、自分でソケット、名前付きのセクションを試し、
  broker に悪い頼みを送って、ログに出す。`YDK_SPLIT_STATS=1` はホスト操作の時間の平均をログに出す。
  `YDK_SPLIT_SPIN=<µs>` は回って待つ時間。`YDK_SPLIT_NETCAPS`（値は問わない）は、サンドボックスに入れたカーネル側の AppContainer に
  ネットワークの能力（S-1-15-3-1〜3）を付ける

## 目的と前提

- **守りたいこと**: LKL の中で起きたメモリの破壊（BPF の verifier、nf_tables など）から、Windows のユーザーのファイル、
  レジストリ、ネットワーク、ほかのプロセスに届かせない。届いてよいのは、Linux の側にもともと許していたもの（ディストリの
  イメージ、`share` で許したフォルダ、hostsock のネットワーク、GPU）だけ。WSL2 で VM を乗っ取られたときと同じところまで
  抑えるのが目標。BPF を絞る手当ては別に進める（[security.md](security.md) の「まだのこと」）
- **前提**: カーネル側は、ydkproc と同じ部品でサンドボックスに入れる（[security.md](security.md) の「3 の手当て」）
- **守ること**: 互換性と速さを落とさない。Linux のプログラムから見て、分けたことが分からないようにする

### 境界になるのは、いちばん緩い ydkproc

カーネル側は ydkproc のメモリを書く（`WriteProcessMemory`、`VirtualAllocEx`）ので、乗っ取られたカーネル側は、どの
ydkproc の権限でもコードを動かせる。セキュリティの強さは、カーネル側のトークンではなく、いちばん緩い ydkproc で決まる。

- `sandbox = false` のときは、分けても何も得られない。そのため broker は起動しない
- `gpu = true`（既定）のときは、ydkproc が win32k を持つので、カーネル側の届く範囲もそこまで広がる
- `native_gpu = true` のときは、ydkproc のトークンが UWP のアプリと同じ形になる（[security.md](security.md) の「残る弱い
  ところ」）ので、カーネル側の届く範囲もそこまで広がる。分けた形で native_gpu を試した記録は無い
- `kvm = true` のときも同じで、ydkproc は加えて WHP のパーティションを作れる。WHP を使えるかは broker が確かめ（カーネル側は能力を
  持たないので確かめられない）、使えるときだけカーネル側に `--kvm` を渡す。分けた形で kvm を試した記録は無い
- `interop = true` のときは、カーネル側は broker に頼んで（`BK_INTEROP`）、Windows のプログラムをユーザーの権限で
  動かせる（broker は起動のときにログに注意を出す）。分けても、乗っ取られたカーネル側がユーザーの権限で何でもできる
  ことになるので、セキュリティを求めるなら interop を切る。入れるかは broker が自分の読んだ ydk.conf で決める。
  `tests/lx/interop-check.ps1` が分けた形で試す
- 確かめ方は、[security.md](security.md) の「考え方」にある、失敗しないといけないものの一覧を、`gpu = true` の ydkproc と
  カーネル側の両方から試して、全部失敗すること

## 境界をまたぐもの、またがないもの

切れ目は LKL のホスト操作（`hostfs_ops`、`hostsock_ops`、ディスク）にそろえ、broker は分けないときと同じコードで同じ
操作を行う。速さに効く道は境界をまたがせない。

| 処理 | 分けたあと | 速さ |
|---|---|---|
| Linux の syscall、スロットとセクション、futex、fork のメモリ | カーネル側の中。セクションには名前を付けない（下の表の 2） | 変わらない |
| ディスクのイメージ | broker が起動のときに開いてハンドルを渡す | 変わらない |
| hostfs の read、write、fsync、readdir の続き | broker が開いたハンドルで、カーネル側が直接 | 変わらない |
| hostfs のパスによる操作（stat、open、rename など） | 1 回ごとに broker に頼む | 1 回数十 µs 増える（下の「速さ」） |
| hostsock の send、recv、poll、bind、connect、listen | broker が作ったソケットで、カーネル側が直接 | 変わらない |
| hostsock の socket と accept、ICMP のハンドル | broker に頼む | 接続ごとに数 µs |
| ydkproc の起動（execve、予備） | broker が起動してハンドルを渡す | execve（約 2〜8 ms）に数 µs |
| fork の子、GPU の待ちのイベントと共有の NT ハンドル | カーネル側が ydkproc を開いて扱う（下の「インスタンスの SID」） | 変わらない |
| ydk.exe のセッション、パイプの中継、RDP の中継 | broker が待ち受け、つながったハンドルを渡す | 接続ごとに数 µs |
| 音 | カーネル側が LKL の unix ソケットから読み、broker からもらったパイプに書く。broker が WASAPI で鳴らす | 変わらない |

### インスタンスの SID

ydkd の起動ごとに作る SID（インスタンスの SID）を、カーネル側のトークンの制限の SID と、ydkproc の記述子の両方に入れる。
ydkproc の記述子と既定の DACL には、カーネル側の AppContainer の SID も足す。こうするとカーネル側は、自分の ydkproc
（fork の子も）だけを開けて、ほかのものは開けない。ydkproc のトークンには入れないので、ydkproc どうしは開けない。

### hostsock の決まり

hostsock には、connect や bind の先を絞る決まりが無い（[security.md](security.md) の 9 も「残り」）。乗っ取られた
カーネル側は、broker が作ったソケットで、Windows の localhost のサービスを含むネットワーク全体につなげる。これは境界では
なく、残る弱いところとして扱う。broker はソケットを作って渡すだけで、connect と bind はカーネル側が直接行うので、先を
絞るには connect と bind も broker の操作に移す必要がある。

### ydkproc の起動

broker がプロセスを作る唯一の操作なので、要求から受け取るものを最小にする。exe、トークン、デスクトップ、ジョブ、
ミティゲーションは broker が決め、要求からは決まった 2 つの形（ふつうと予備）のどちらかと引数の値だけを受け取る。
スロットとイベントはカーネル側が作り、broker が自分に複製して種類を確かめてから継がせる。カーネル側が持つ broker の
ハンドルは SYNCHRONIZE だけ。

ydkd から ydk.exe に届くのは、標準出力、標準エラー、終了コード、エラーの文字列だけ（`src/lkc.h`）で、ydk.exe はそれを
画面に出すだけなので、カーネル側を信用しなくなっても ydk.exe の側で新しく危なくなることは無い。

## 仲介役の操作

要求は broker が 1 度だけコピーしてから確かめる（double-fetch を防ぐ。[security.md](security.md) の「作り」の 9）。

| 種類 | 操作 | broker が確かめること |
|---|---|---|
| hostfs | stat、open、create、unlink、rename、mkdir、rmdir、symlink、readlink、link、mknod、setattr、statfs、opendir | 分けないときの hostfs のセキュリティ（`share` の一覧、断る規則）。パスは broker が組み立て直す |
| hostsock | socket、ICMP のハンドル、accept | 種類だけ（上の「hostsock の決まり」） |
| ディスク | 起動のときに開いて渡す | ydk.conf にあるものだけ |
| ydkproc | 起動（予備も）、ジョブを問い合わせの権限で渡す | 上の「ydkproc の起動」 |
| パイプ | セッションと中継の待ち受け | パイプの DACL（`pipesec.c`） |
| RDP | 待ち受け、相手のプロセスの確かめ（`peer_allowed`） | broker 自身とカーネル側からのつなぎも断る |
| 音、スキャンのキャッシュ、Windows の値 | パイプ、ファイルのハンドル、調べた値を渡す | — |

## 互換性を確かめる試験

分けた形（カーネル側をサンドボックスに入れたもの）で、次が通る。分けない既定の道も、同じ 4 つの試験と smoke が通る。

- `tests/hostfs-check.ps1`、`tests/share-check.ps1 -Split`、`tests/sandbox-check.ps1`（`gpu = false`）、
  `tests/security-check.ps1 -Sandbox`（分けたときは、nobody のプロセスからカーネル側も開けないことを確かめる）。どれも
  `-Bin` で試すビルドを選ぶ
- カーネル側の自己試験（`YDK_SPLIT_SELFTEST=1`）。broker は悪い頼みを断り、動き続ける
- `tests/split/` の `dockercheck.sh`（bridge のコンテナから libslirp を通って外まで）、`slirpcheck.py`、`rdpcheck.sh`
  （Linux のプロセスからの RDP の中継のつなぎを断る）、`acceptloop.py`。ディストリの中で動かす
- ydk.exe からの自動の起動、`--shutdown`、ping、pulseaudio、name_to_handle_at（`tests/linux/fhandletest.c`）

試していないもの:

- `docker_engine` のパイプの中継、`ydk --desktop weston` で画面を出すこと、音を実際に鳴らすこと、slirp の ping
- GPU を使うもの（nvidia-smi、D3D12 の OpenGL）
- Go のプログラム（`faultdbg.c` はカーネル側から pid で `DebugActiveProcess` する。道具では付けて外すことだけ確かめた）
- hostfs のファイルを Windows のファイルのままマップするセクション（`hostfs.c` の `h_map`）。カーネル側では `ReOpenFile`
  が断られる（下の表の 1）ので、実行のできないマップのしかたに落ちる見込み
- 回って待つ間に使う CPU

## 確かめが要ること

分ける前に、前提を `tests/split/splitprobe.c` で試した（`tools/build/build-progs.sh` が `build\host\splitprobe.exe` に作る）。
道具は ydkd を使わず、設計どおりの形のトークンで自分で子を起動する。`splitprobe run base warm <lkl.dll>` が勧める形、
`net warm` が 8、`appc` が 11 の塞ぎ方。終了コードは FAIL の数で、`run` ではネットワークの 4 件（11）が FAIL になる。

| | 分かったこと | 作りにどう入れたか |
|---|---|---|
| 1. 渡されたハンドル | ファイル、フォルダ、セクション、ソケットは使えた。ソケットはサンドボックスに入れる前に Winsock を温めないと使えない。`ReOpenFile` と、フォルダのハンドルからの相対で開くのは断られた | サンドボックスに入れる前に Winsock を温める。ファイルは 1 つずつ broker が開く |
| 2. 名前付きのセクション | 名前の無いセクションは作れた。`Local\…` の名前付きは断られた | カーネル側では `shm.c` のセクションに名前を付けない |
| 3. インスタンスの SID | カーネル側から自分の ydkproc と fork の子を pid で開け、メモリとスレッドの操作も `DebugActiveProcess` もできた。別のインスタンスの ydkproc は開けなかった | カーネル側の既定の DACL にもインスタンスの SID を入れる（LKL の `thread_join` が自分のスレッドを開く） |
| 4. hostfs | 渡したハンドルでの ftruncate、unlink、LockFileEx はできた。行き先がパスの rename は断られた | rename と、読むだけのハンドルの ftruncate は broker の操作 |
| 5. ydkproc に渡す「ydkd 自身」のハンドル | 道具では決められない | カーネル側の SYNCHRONIZE だけのハンドルを渡し、見張らせる |
| 6. ファイアウォールの規則が付く exe | 試していない | カーネル側も同じ ydkd.exe で、ソケットは broker が作る（確かめていない） |
| 7. LKL をカーネル側のトークンで起動する | サンドボックスに入れる前に lkl.dll を読めば、`lkl_init` から `lkl_sys_halt` までできた | DLL の読み込みと Winsock はサンドボックスに入れる前に済ませる |
| 8. slirp の 3 つ目のプロセスの制限の SID | NULL SID だけで、Winsock を温めればネットワークが使えた | 11 のとおり、3 つ目のプロセスには分けなかった |
| 9. ジョブで子プロセスを作らせない | 断られたが、制限トークンが先に効いたとみられる | ジョブの上限は付けておく。効き目の確かめは残り |
| 10. 動的なコードの禁止 | 付けると、ptrace の書き込み（`server.c`）の `VirtualProtectEx` が断られた | 付けない。付けるなら、ptrace の書き込みを ydkproc の側でさせる |
| 11. トークンではネットワークを閉じられない | Winsock を通さずに `\Device\Afd\Endpoint` を開いて、TCP の端点を作れた | ydkproc もカーネル側も、能力なしの AppContainer に入れた（下の 2 つの節） |

### 11 の塞ぎ方の試し: AppContainer

ydkproc の形に能力なしの AppContainer を重ねて試し（`splitprobe appc`）、ydkproc を AppContainer に入れた
（[security.md](security.md) の「AppContainer を重ねた」）。重ねた形では、`\Device\Afd\Endpoint` での端点も `socket()` も
断られ（fork の子からも）、D3DKMT は通る。起動がときどき 0xC0000135（DLL が無い）で落ちたが、子の
`RTL_USER_PROCESS_PARAMETERS.LoaderThreads`（公開されていない位置 0x40c）を 1 にすると落ちなかった。カーネル側の起動では
これを入れた（`split.c` の `one_loader_thread`）。起動、イベントのラウンドトリップ、fork の速さは、重ねる前と後でばらつきの中だった。

### カーネル側を AppContainer に入れる試し

`splitprobe run base warm <lkl.dll> appc`（`appc-cap` は、起動の間と主のトークンにネットワークの能力を付ける）。親（broker の
役）が作って渡したソケットは、外と 127.0.0.1 への connect、bind と listen、UDP も通り、能力の有無で変わらない。受け付け
（accept）と、自分でソケットを作るのは断られるので、broker が行う。別の AppContainer の ydkproc の形と fork の子は、
カーネル側から開いて操作できた。

## 速さ

Windows のドライブのファイルの名前を引く操作（stat など）が 13〜23% 遅くなる（下の表）。ユーザーの条件（「遅くなるのは
無視できるレベルなら OK」）には当たらないと見て、既定は分けないままにした。既定を切り替えるかは、ユーザーの判断。
決めるのは Windows の側の ydk.conf だけで、Linux の root からは変えられない。

同じビルドで `split` だけを切り替え、share のあるディストリ（`build\ubuntu-test.img`）で、分ける・分けないを交互に測った
（`tests/perf/splitperf3.sh`）。

| 操作 | 分けない | 分ける |
|---|---|---|
| /tmp の stat 5000 回（hostfs を通らない） | 35〜40 ms | 35〜38 ms |
| hostfs の stat 5000 回（ある名前） | 830〜897 ms | 949〜976 ms（+13%、1 回 +22 µs） |
| hostfs の stat 5000 回（無い名前） | 812〜860 ms | 989〜1065 ms（+23%、1 回 +38 µs） |

- `tests/perf/splitperf.sh` と `splitperf2.sh` では、fork + exec、64MB の書き込みと読み込み、小さな書き込みは、ばらつきの
  中で変わらなかった
- 受け渡しそのものは速い。回って待つときのラウンドトリップは 0.35 µs で、ホスト操作のラウンドトリップは broker の処理より 1 µs ほど長いだけ
  （`YDK_SPLIT_STATS=1`）。残りの増え分は、broker の中の hostfs の処理（1 回 45〜50 µs）が分けないときより遅いためと
  見ている（分けない形の同じ処理は測っていないので、差からの推測）
