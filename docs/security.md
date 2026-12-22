# セキュリティ

yadokari のセキュリティの前提、見つけた穴と今の手当て、ydkproc のサンドボックスと hostfs のセキュリティ。試験は `tests/security-check.ps1`、
`tests/sandbox-check.ps1`、`tests/hostfs-check.ps1`、`tests/share-check.ps1`。

この文書の ydk.conf は、ホストの `%USERPROFILE%\.ydk.conf`（環境変数 `YDK_CONFIG` で替えられる）のこと。Linux の側の
`/etc/ydk.conf` とは別。

## 前提: LKL の中のコードは、ydkd の Windows の権限をそのまま持つ

ydkd の中の Linux の root は、ydkd の Windows の権限で hostfs（`/mnt/c` など）を読み書きする。それだけでなく、
**root でない Linux のプロセスも、Windows の API を直接呼べる**。uid 65534（nobody）のプロセスが、`%gs` の TEB → PEB →
読み込み済みの kernel32.dll とたどって WinExec を呼び、ydkd を動かしているユーザーの権限で cmd.exe を起動できた。
syscall の書き換えは互換のためのもので、隔離ではない。

同じ nobody のプロセスから、ydkd のプロセスを `OpenProcess(VM_OPERATION | VM_READ | VM_WRITE)` で開けた。ydkd の中には
LKL のカーネルがいるので、どの Linux のプロセスも、カーネルのメモリを書き換えて Linux の root になれる。ほかの
ydkproc も、同じユーザーのプロセスなので開ける。

そのため、サンドボックスが無ければ、Windows に対しても、Linux の中でも、分離はセキュリティの境界にならない。乗っ取られた nginx の worker
（www-data）も、信用できないイメージの Docker のコンテナも、ユーザーのファイルを読み書きでき、Linux の root にもなれる。

既定の WSL も、Linux と Windows の間はセキュリティの境界ではない（interop で cmd.exe を起動でき、`wsl.exe -u root` で
root になれる）。違いは、WSL の interop は既定で入っているが yadokari の interop は既定で切ってあり（入れるのは
ydk.conf の `interop = true`）、サンドボックスがそれ以外の道を塞いでいることと、WSL2 の Docker のコンテナは Linux の
カーネルが隔離するが、yadokari では破れること。この 3 番目の穴の手当てが、下の「3 の手当て」のサンドボックス。

下の 1、2、4、5 のセキュリティの手当ては、この前提の上で「ydkd を動かしているユーザー以外が、その権限を得られないようにする」もの。

## 見つけたものと、どうしたか

| # | 穴 | どうしたか |
|---|---|---|
| 1 | サービスが LocalSystem で動き、ydkd.exe、lkl.dll、slirp の DLL、rootfs.img、system.img、ログがユーザーの書ける場所にあれば、それを書き換えるだけで SYSTEM になれる（ログは SYSTEM が `OPEN_ALWAYS` で開くので、ジャンクションでも狙える）。上の前提から、LKL の中のプロセスもみな SYSTEM になる | **直した**。`ydkd service install` は断る。`ydkd service-run` も SYSTEM、LocalService、NetworkService では動かない（前の版で登録したものは `ydkd service uninstall` で消す）。常駐は ydk.exe が起動する `ydkd serve`（ユーザーの権限） |
| 2 | パイプ `ydkd-<名前>` の DACL が `(A;;GRGW;;;AU)` で、同じマシンのほかのユーザーもつなげ、LKL の root になれた | **直した**。`src/ydkd/pipesec.c` の `pipe_user_sa` で、ydkd を動かしているユーザー、SYSTEM、Administrators だけにする（`D:P`。中継のパイプ `relay.c` も同じものを使う）。作れなければ、パイプを作らずに止める（既定の DACL は Everyone に読みを許すため） |
| 2' | `FILE_FLAG_FIRST_PIPE_INSTANCE` で作った最初のインスタンスを閉じてから作り直していて、その間に名前を取られうる | **直した**。最初のインスタンスをそのまま待ち受けに使う |
| 3 | 上の「前提」。Linux のどのプロセスも Windows の API を呼べ、ydkd（LKL のカーネル）とほかの ydkproc のメモリを書ける | **一部を直した**（下の「3 の手当て」）。ydkproc を既定でサンドボックスに入れる（ydk.conf の `sandbox = false` か `--no-sandbox` で切る）。`ydk --import` はいつもサンドボックスに入れる |
| 4 | `ydk --import` / `--install` で、取り込む元（tar、Docker の層）が Windows のファイルを消せた。白抜き `../../mnt/c/.../.wh.名前` は `rm -rf` が `/tmp/new` の外に出て、`.wh..wh..opq` ならフォルダの中身ごと消える。前の層のシンボリックリンクを通した白抜きや書き込みも同じ。`ydk-fixup` は取り込んだ `etc/os-release` を `.` で読んでいて、そこに書いたコマンドが root で動いた | **直した**（`tools/image/system/ydk-import`、`ydk-fixup`）。Windows のファイルの元は新しいイメージの中にコピーしてから、展開の前に Windows のドライブ（`/mnt/a`〜`/mnt/z`）を外す（外せなければ止める）。白抜きの名前に `..`、`.`、先頭の `/` があれば断り、`realpath` で消す先が新しいイメージの中にあることを確かめる。os-release は `sed` で値だけ取り出す（引用符と制御文字は落とす）。`etc/hostname` はリンクならたどらずに置き換える |
| 5 | ydk.exe がパイプの相手を確かめず、なりすまし（Impersonation）も許していた。ほかのユーザーが `\\.\pipe\ydkd-<名前>` を先に作ると、コマンドや入力（sudo のパスワードも）がそこへ行く。SeImpersonatePrivilege を持つアカウント（サービスのアカウントなど）なら、そのユーザーになりすませる | **直した**（`src/ydk/main.c` の `open_ydkd_pipe`）。`SECURITY_SQOS_PRESENT \| SECURITY_IDENTIFICATION` で開き（相手は名前を知れるだけ）、パイプの持ち主が自分、Administrators（管理者として動かした ydkd）、SYSTEM のどれかでなければつながない。ほかの一般のユーザーは、持ち主を自分以外にできない |
| 6 | Weston の RDP（127.0.0.1:3390）に認証が無く、同じマシンのほかのユーザーも、LKL の中のどのプロセス（nobody も）もつないで、デスクトップの端末からコマンドを打てる | **直した**（`src/ydkd/rdp.c`）。mstsc は TCP でしかつなげないので、unix ソケットにはできない。ydkd は起動のときに、Windows から見えないネットワーク名前空間を作り、システムディストリの `/run/ydkg/rdp-netns` に bind する。Weston は `nsenter` でその中の 127.0.0.1:3390 で待つ（hostsock を通らない）。Windows の 127.0.0.1:3390 は ydkd が待ち、つないできたプロセス（`GetExtendedTcpTable` の持ち主）が ydkd と同じユーザーで、制限トークンでなく、ydkproc のジョブにも入っていないときだけ中継する。ydkd 自身からは受けない（LKL の中のプログラムのソケットは、hostsock で ydkd のものになる） |
| 7 | 音の TCP のポート（127.0.0.1 の空いた番号）に、ほかのユーザーもつないで、ディストリの音を録れる | **直した**。pulseaudio は `module-simple-protocol-unix` でシステムディストリの `/run/ydkg/audio` に流し、ydkd は LKL の中でそこにつなぐ（`src/ydkd/audio.c`）。Windows のポートは無い。`/run/ydkg` は ydkg（1000）の 0700 で、LKL の中で音を録れるのは root と uid 1000（ふつうは既定のユーザー）だけ |
| 8 | Weston の RDP の鍵が、LKL の中ではだれでも読める（ドライブの hostfs は持ち主とモードを残さない） | **直した**。状態のフォルダは ydkg（1000）の 0700 に見せる（下の「hostfs のセキュリティ」） |
| 9 | 0.0.0.0 で listen したポートは LAN からも見える（WSL2 の既定は localhost だけ）。VcXsrv の `-listen tcp` も全部のインターフェースで待つ（クッキーで守られている） | **残り**。既定をどちらにするかは決めていない |

`PIPE_REJECT_REMOTE_CLIENTS`（ネットワーク越しの接続を断る）は、2 つのパイプの両方に付いている。

ほかに直したもの（syscall のポインタの引数を確かめていなかった穴、Fable の見直しで見つかったもの、読むだけのセクションと
i ノードの使い回し、vfork の子、Linux の root から LKL のカーネルに届く口）もある。ポインタの引数は、パッチ 0015 で、LKL が読み書きできる
ユーザーのメモリをそのスレッドのスロットのデータ部に限った。

カーネルモジュール（パッチ 0029。`CONFIG_MODULES=y`）は、Linux の root（CAP_SYS_MODULE）が LKL のカーネルの中、つまり
ydkd の中でコードを動かす口になる。読み込んだモジュールは ydkd の Windows の権限を持ち、ydkd のメモリにも届く。
ydkproc をサンドボックスに入れても（下の「3 の手当て」）、サンドボックスの中の Linux の root はこの口で ydkd に出られる。普通の Linux で
root がモジュールでカーネルを握れるのと同じ扱いにすると決めた（ユーザー）。Docker のコンテナは既定で CAP_SYS_MODULE を
持たない。止めるなら、起動のあとに `sysctl kernel.modules_disabled=1` で、それ以後は読めなくなる（戻せない）。

loop デバイス（`CONFIG_BLK_DEV_LOOP`）は、Linux の root が好きなファイルをファイルシステムとしてマウントできる口になる。
作り込んだイメージで ext4 などの読み手の不具合を突けば、ydkd の中でコードが動きうる。届くのは初めの名前空間の root
（`/dev/loop*` は root の 0660 で、つなぐのもマウントするのも CAP_SYS_ADMIN が要る）だけで、その root はモジュールで
もっと簡単に ydkd に届くので、モジュールと同じ扱いにした。Docker のコンテナは既定で `/dev/loop*` を持たない。

binder（パッチ 0037。`CONFIG_ANDROID_BINDER_IPC` と `CONFIG_ANDROID_BINDERFS`）は LKL のカーネルに組み込んである。
デバイスは binderfs をマウントしたときだけできるが、binderfs は `FS_USERNS_MOUNT` なので、ユーザー名前空間の中の root も
マウントできる。作りの上では、ユーザー名前空間を作れる一般ユーザーも binder のコードに届く（下の「まだのこと」の
netfilter と同じ。試してはいない）。0037 は MMU の代わりに yadokari だけの ioctl を 3 つ足した（`BINDER_HOST_MAP`、
`BINDER_HOST_UNMAP`、`BINDER_HOST_READ_BUFFER`）。使えるのはデバイスを開いたプロセスだけで、受け取ったバッファの中身は
ydkproc がスロットを通して自分のマップにコピーする。

VHDX の読み手（`src/boot/vhdx.c`。ヘッダ、領域の表、メタデータ、BAT を読み、ログを再生する）は ydkd の中で動く。
分けたとき（`split = true`）は、broker が開いたハンドルをサンドボックスに入れたカーネル側が読む。作り込んだ VHDX で読み手の不具合を
突けば、ydkd の中でコードが動きうる。読む VHDX は Windows 側の ydk.conf（`image`、`disk`、`upper`）と `--disk` で決まり、ydk.conf に
書いたものは hostfs から断っている。信用できる VHDX だけを使う。

hostfs のファイルを Windows のファイルのままマップするセクション（パッチ 0024。`src/boot/hostfs.c` の `h_map`）は、ydkd が
自分のハンドルを `FILE_EXECUTE` 付きで開き直して作る。ydkproc にはセクションの読む・マップする・実行の権限（`SECTION_RO`）
だけを渡す。コピーオンライトのページはそのプロセスのプライベートメモリになり、Windows のファイルには届かない。セクションからファイルの
ハンドルは取れない。頼めるのは、そのタスクが読める形で開いた hostfs のファイルだけで、それは LKL が確かめる。

スキャンのキャッシュは、項目を入れたタスクの実効の uid とユーザー名前空間を覚え、同じものか、初めの名前空間の root が
入れたものだけを使う（`scancache.c`）。常駐の ydkd はディスクにも残す（`%LOCALAPPDATA%\ydk\scan-<名前>.bin`）。書くのは
ydkd だけで、置き場は hostfs から断っているので、Linux の root もサンドボックスに入れた ydkproc も書けない。そのため、同じ uid の
乗っ取られたプロセス（Firefox のタブなど）が入れた偽の項目は、ydkd を起動し直しても残る。効くのはその uid の
プロセスだけで、同じ uid はもともとホームのファイル（.bashrc など）を書き換えて居座れるので、セキュリティの範囲は変わらない
とみている。疑わしいときはファイルを消すか、`YDK_NOSCANDISK=1` で使わない。

file-cache（ydk.conf の `file-cache`。既定は使わない。まだ試していない）は、読むだけの MAP_PRIVATE でマップする
LKL の中のファイルの中身を、Windows のディレクトリのファイル（`ydkd-fc-*`）にコピーする（`src/ydkd/shm.c` の
`fc_create`）。root だけが読めるファイルも、マップするプロセスがあればコピーされる。ydkd はファイルに ACL を付けない
（ディレクトリのものを受け継ぐ）ので、Windows の側で誰が読めるかは置き場で決まる。置き場はその ydkd の hostfs からは
断る（`serve.c` の `apply`）。ydk.conf のほかの節の `file-cache` も、image、log、disk と同じく断る（`hostfs_policy`）。
コマンドラインの `--file-cache` だけで使った置き場は、ほかの ydkd には分からないので断らない（常に断る場所の下か、
ほかのディストリの `share` の外に置く）。ydkd が落ちると、次に起動するまでコピーが残る。分けたとき（`split = true`）は
使わない。

## 3 の手当て: ydkproc のサンドボックス

`src/ydkd/sandbox.c`。ydkproc を、制限トークン（整合性レベル Low）、能力を 1 つも渡さない AppContainer、画面に出ない
別のデスクトップ、ジョブ、プロセスを作るときのミティゲーションで動かす。Chromium の Windows のサンドボックスと同じ
形で、ydkd が仲介役（broker）、ydkproc がサンドボックスに入る側（target）。既定でサンドボックスに入れ、ydk.conf の `sandbox = false`
（`ydkd serve --no-sandbox`、1 回だけの ydkd の `--no-sandbox`）で切る。Linux 側の `/etc/ydk.conf` からは変えられない。

AppContainer は、制限トークンだけではネットワークを閉じられないと分かってから重ねた（下の「残る弱いところ」と
「AppContainer を重ねた」）。

### 考え方

- NT の syscall を出すこと自体は、Windows のどの仕組みでも止められない（AppContainer でも同じ）。セキュリティは「何を
  開こうとしてもアクセスの判定で落ちる」「判定の無い機能は、プロセスを作るときに切る（戻せない）」の 2 つで守る
- ntdll を隠す、PEB を消す、instrumentation callback を付けるなどは、セキュリティの対策にならない（同じプロセスの中から戻せる）
- 確かめ方は、nobody の Linux のプロセスから次のどれもが**失敗する**こと（`tests/security-check.ps1`）:
  - リポジトリの README.md とユーザーのプロファイル（`%USERPROFILE%`）を開く、作業のフォルダにファイルを作る
  - HKCU のキーを開く
  - ydkd とほかの ydkproc を開く
  - WinExec
  - ws2_32 の読み込みと、`\Device\Afd` を開く（下の名前の `\Device\Afd\Endpoint` も試さないと足りなかった。
    「残る弱いところ」）
  - クリップボードを読む、画面を BitBlt で取り込む
  - 名前付きのオブジェクトを作る

### 作り

1. **引き継ぐハンドルの整理**（どのトークンの変更もすり抜けるので最初）。ydkproc が持つ ydkd のプロセスのハンドルは
   SYNCHRONIZE だけ、継承は `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` で明示、共有メモリはプロセスごと、予備の制御のセクションは
   割り当てたら閉じる。ydkproc に ydkd の `PROCESS_DUP_HANDLE` を持たせない（持てば何でもできる）。fork のハンドルの
   受け渡しは、ydkd が ydkproc から取り出す向きにする
2. **制限トークン**: 制限の SID（restricting SIDs）は NULL SID（S-1-0-0）。アクセスの判定はユーザーの SID と制限の SID の
   両方で通らないといけないので、ユーザーのファイル、データ用のドライブ、レジストリ、ydkd、ほかの ydkproc のほぼすべてが
   開けなくなる。Chromium のいちばん弱い段階の {Users, RESTRICTED} は、データ用のドライブと HKCU の多くを読めたので
   取らない。グループは deny-only、特権は最小。GPU を使う段階も同じで、win32k を切らない代わりに別のウィンドウ
   ステーションに置く（下の表）
3. **整合性レベル**: Low。Untrusted では GPU が動かず（制限の SID に関係なく）、得るものも少なかった
4. **起動の間だけ緩いトークン**: 主のトークンを厳しいものにし、初期化の間だけ緩いトークンでなりすます。初期化が済んだら
   RevertToSelf で厳しいものに落とす。落とした後は System32 の DLL も読めないので、後から読み込む処理（`src/runtime/dxg.c`
   の gdi32 と D3DKMT の GetProcAddress など）は初期化に移す
5. **プロセスを作るときのミティゲーション**（`PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY`。戻せない）: 下の「ミティゲーション」
6. **ジョブと別のデスクトップ**: UI の制限（クリップボード、グローバルアトム、デスクトップの切り替え、ほかのプロセスの
   USER ハンドル）、breakaway を許さない。Low だけでは画面の取り込みとクリップボードの読み取りを防げないので、画面に
   出ない別のデスクトップに置く
7. **プロセスとスレッドのセキュリティ記述子**: ユーザーの SID と SYSTEM だけに許す。制限トークンの ydkproc は NULL SID の
   判定で落ちるので、ydkd もほかの ydkproc も開けない。ydkd（制限していない）は今どおり ydkproc を開ける。fork
   （RtlCloneUserProcess）の子にも同じものを付ける。ydkd を分けたとき（`split = true`）は、カーネル側が開けるように、
   インスタンスの SID とカーネル側の AppContainer の SID も足す（[ydkd-split.md](ydkd-split.md) の「インスタンスの SID」）
8. **子プロセス**: 子プロセスを作らせないポリシーは fork も止めた（`STATUS_CHILD_PROCESS_BLOCKED`）ので付けない。制限
   トークンは子に引き継がれるので、WinExec で起動したものも同じくサンドボックスに入る
9. **共有メモリの要求の扱い**: サンドボックスに入れた後は、共有メモリの要求が境界になる。要求は確かめる前に 1 度だけコピーしてから
   使う（ydkd が処理している間に、ydkproc の別のスレッドが中身を書き換えられる。double-fetch）。長さ、番地、番号の
   どれにも当てる
10. **GPU の共有のハンドルの仲立ち**: ydkproc 同士は互いのプロセスを開けないので、/dev/dxg の共有の NT ハンドルを
   ほかのプロセスに渡すのは ydkd がする（`src/ydkd/dxgshare.c`）。ydkd は種類が `DxgkSharedResource` か
   `DxgkSharedSyncObject` のものだけを預かり、それを表す fd（LKL の unix ソケット）を返す。Linux の dxgkrnl と同じく
   fd が資格で、ほかの ydkproc に複製するのは、呼んだタスクがその fd を持つとき（デバイスと i ノードの両方で引く）だけ。
   どのプロセスからも fd が閉じられたら、ydkd はハンドルを閉じる

### interop と hostfs

- サンドボックスに入れた後に Windows に届く道は、ydkd の hostfs、hostsock、GPU と、入れたときの interop だけ。interop
  （Linux から .exe を動かす。`src/ydkd/interop.c`）は既定で切り、ydk.conf の `interop = true` で入れる。切っていれば、
  ydkd は LKL の中で頼みを待たず（`/usr/lib/ydk/interop.sock` が無い）、MZ のファイルの execve は ENOEXEC のまま
- 入れると、Linux の中のどのプロセスも（uid を問わず。乗っ取られたものも）、ydkd を動かしているユーザーの権限で
  Windows のプログラムを動かせる。サンドボックスは、それ以外の道で Windows に届かないことを守るだけになる。hostfs の `share`
  の許可の一覧も、動かした Windows のプログラム（`cmd.exe /c type ...` など）には効かない。プロセスを作るのは
  ydkd（`split = true` なら broker。broker は自分で読んだ ydk.conf で interop を決め、カーネル側の言うことは信じない）。
  broker はカーネル側から来た .exe のパスと引数を、`X:\` で始まるパスかと、長さと NUL の終わりを確かめてから使う
  （`interop_spawn`）。作ったプロセスのハンドルは、終わりを待つ権利（`SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION`）
  だけにしてカーネル側に渡す。ジョブを終わらせる、ウィンドウを閉じるなどは、broker が番号で引いた、broker が作ったものにだけする
- アプリ実行エイリアス（hostfs の 0 バイトの、開けない `.exe`）を中継に渡すのは、execve を呼んだタスクに実行の権限が
  あるときだけ（`server.c` の `app_alias`。Linux の権限の確かめを飛ばさない）
- Windows のプログラムはサンドボックスに入れず、ジョブ（孫ごと終わらせるため。`JOB_OBJECT_LIMIT_BREAKAWAY_OK`）に入れるだけ。
  Store のパッケージのアプリはジョブに入れられないので、ジョブ無しで動かす。
  ydkd が終わってもジョブは終わらせない（WSL と同じ。疑似コンソールにつないだコンソールのプログラムは、疑似コンソールが
  閉じると終わる）
- ydkopen（Linux から URL とファイルを Windows の既定のアプリで開く。`src/ydkd/open.c`）は既定で入れ、ydk.conf の
  `open = false` で切る。ShellExecute にファイルを渡すと .exe、.bat、.lnk も動き、URL も `ms-settings:` のような
  scheme は Windows のアプリを動かすので、ファイルと、`http`、`https`、`mailto` 以外の URL は interop を入れたときだけ
  開く（interop より広くしない）。開くのは ydkd（`split = true` なら broker。broker は自分で読んだ ydk.conf の `open` と
  `interop` で決める）。URL は、RFC 3986 の unreserved と reserved と `%` のほかを `%XX` にしてから渡す（ブラウザの
  既定のコマンド行 `"browser.exe" "%1"` に `"` や空白で引数を足させない）。ファイルは `X:\` で始まるパスだけで、UNC は
  開かない
- **セキュリティの設定は Windows 側の ydk.conf だけから読む**。WSL の `[interop]` と `[automount]` が弱いのは、Linux の root が
  書ける `/etc/wsl.conf` にあるため
- hostfs の規則は、パスの文字列では比べない（8.3 の短い名前、`\\?\`、ジャンクションなどですり抜けられる）。開いた後の
  ハンドルの `GetFinalPathNameByHandleW` で照らす（下の「hostfs のセキュリティ」）。権限を確かめるのは LKL（ydkd）
  なので、サンドボックスと組で初めて境界になる

### 残る弱いところ

- **ネットワーク（AppContainer で塞いだ）**: 制限トークンで断られるのはそのままの名前の `\Device\Afd` だけで、下の名前
  `\Device\Afd\Endpoint` を開くと、nobody の Linux のプロセスからでも TCP の端点を作れた（`tests/probe/winprobe.c`）。
  トークン、ジョブ、ミティゲーションでは塞げないので、能力を渡さない AppContainer を重ねた（afd.sys が AppContainer の
  能力を確かめる）
- **hostsock**: connect と bind の先の決まりが無いので、初めのネットワーク名前空間のプロセスは、uid を問わず hostsock で
  Windows の localhost を含むネットワークに出られる（9 と同じく残り）。RDP の中継（127.0.0.1:3390）は、つないできた
  プロセスが制限トークンか ydkproc のジョブの中なら断る（`rdp.c` の `peer_allowed`）
- **GPU を使うディストリ**: win32k を切れない。user32 を読み込め、win32k に届く（セキュリティが一段弱い）。ユーザーの画面には
  届かない。ydkproc は ydkd が作った別のウィンドウステーション（WinSta0 ではない）にいて、WinSta0 を開けない（err 5）
  ので、ユーザーのデスクトップ（`WinSta0\Default`）にもクリップボードにも移れない（`tests/probe/win32hello.c` の desk。
  `tests\win32rail-check.ps1 -Gpu` で見る）
- **win32-rail（`gui = win32-rail`）**: Weston の ydkproc だけ、ユーザーのデスクトップに置き、サンドボックスを緩める
  （win32k、制限の SID、グループ、拡張ポイントの禁止、クリップボードの制限）。Weston を乗っ取られると、画面のキャプチャ、
  ほかのアプリのウィンドウのタイトル、クリップボードが読める。入れ子のコンポジタ（sway など）には、ydk-nest が Weston の
  選択を中継する。知らせるのは、ふつうの Wayland のアプリと同じく、そのウィンドウにキーボードのフォーカスがある間だけ。
  コンポジタの中では、ext-data-control を使うプログラム（wl-paste など）がどれでも読める
- **native_gpu（ydk.conf の `native_gpu = true`、既定 false）**: Linux のプログラムに Windows の d3d12.dll を直接呼ばせる
  ディストリは、ydkproc のトークンを UWP のアプリと同じ形にする（グループは有効、管理者系とログオンの SID は deny-only、
  制限の SID は無し）。d3d12.dll と UMD は使い始めたときに読み込まれるため。AppContainer、Low、別のウィンドウステーション、
  ジョブの制限はそのまま。乗っ取られると、ユーザーかグループに許し、かつ ALL APPLICATION PACKAGES にも許したもの
  （System32、DriverStore、そう許したレジストリのキーなど）を読める。関数は決めたものだけを渡す（`dxg.c` の
  `native_allow`）。`gpu = true` のときだけ効く。fork の子でも D3D12 を使えるように、最初の fork の前に、親が持っている
  `\KnownDlls` と Image File Execution Options のキーのハンドルを継承するものにし、子に引き継がれない CSR と win32k の
  セクションの中身をプライベートメモリにコピーして子で戻す（`dxg.c` の `dxg_fork_before`）
- **kvm（ydk.conf の `kvm = true`、既定 false）**: `/dev/kvm` を見せ、KVM の ioctl に ydkproc が Windows ハイパーバイザー
  プラットフォーム（WHP）で答えるディストリは、ydkproc のトークンを native_gpu と同じ形（UWP のアプリと同じ）にし、
  AppContainer に能力 `hypervisorPlatform` を足す。WHP が開く `\\.\VidExo` の DACL は、この能力と、制限の無いユーザーの
  グループに許しているため（制限の SID が NULL SID のトークンでは、能力を足しても断られた）。乗っ取られたときに読めるものは
  native_gpu と同じだけ広がり、加えて WHP のパーティションを作って動かせる（ゲストはこのプロセスのメモリだけを見る）。その ydkd の
  ydkproc はみな同じトークンになる（`gpu` に関わらない）。fork の子でも WHP の DLL を読めるように、native_gpu と同じ
  fork の前の用意（`\KnownDlls` などのハンドルを継承させる）もする。win32-rail の Weston には能力を足さない。WHP が使えなければ
  ydkd は `/dev/kvm` を作らず、ydkproc も答えない（`YDK_KVM`。Linux のプログラムからは変えられない）
- **interop（ydk.conf の `interop = true`、既定 false）**: 入れると、Linux のどのプロセスもユーザーの権限で Windows の
  プログラムを動かせる（作りの上でそうなる。WSL の interop と同じ）。上の「interop と hostfs」
- **ydkopen（ydk.conf の `open`、既定 true）**: Linux のどのプロセスも、`http`、`https`、`mailto` の URL をユーザーの
  既定のブラウザとメールのアプリで開ける。上の「interop と hostfs」
- **hostfs**: 許可した場所には、Linux の root が ydkd を通して読み書きできる（作りの上でそうなる。WSL の drvfs と同じ）
- **seccomp**: アプリのフィルタは ydkproc の中で評価する（`src/runtime/seccomp.c`）。同じプロセスの中のコードはフィルタの
  メモリを書き換えられるので、Chrome や Firefox のレンダラー、Docker の既定のプロファイルの seccomp は、乗っ取られた
  プログラムを止められない。名前空間のサンドボックスと ydkproc のサンドボックスは残る。フィルタは execve の先にも渡すが、
  権限が上がる execve（setuid）には、no_new_privs のタスクか、CAP_SYS_ADMIN でフィルタを入れるのを ydkd が見たタスク
  （`seccomp_may`。fork とスレッドに受け継ぐ）のものだけを渡す。Linux ではほかのタスクはフィルタを入れられないので、
  それ以外は偽ったものとみなす（権限のあるプログラムの syscall をフィルタで失敗させて付け込ませない）

### AppContainer を重ねた

サンドボックスに入れるとき（既定）、ydkproc を制限トークンのまま、能力を 1 つも渡さない AppContainer（`yadokari.ydkproc`）に
入れる。切るときはサンドボックスごと切る（`sandbox = false`）。

- **作り**: ydkd が起動のときに `CreateAppContainerProfile` でプロファイルを作る（あれば同じ名前から SID を引く。管理者の
  権限は要らない）。ydkproc を作るときに `PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES` を付ける。起動の間のなりすましの
  トークンも、`NtCreateLowBoxToken` で同じ AppContainer にする（AppContainer のプロセスは、そうでないトークンになりすませ
  ない）。別のデスクトップの DACL に AppContainer の SID を足す（無いと gdi32 の初期化が失敗した）
- **プロファイル**（`%LOCALAPPDATA%\Packages\yadokari.ydkproc` と HKCU の登録）は、ほかの ydkd も使うので消さずに残す。
  分けたときのカーネル側の `yadokari.ydkk` も同じ。名前から SID を引くだけでは ydkproc を作れなかったので、登録は要る
- **すべての ydkd で同じ AppContainer**: ディストリが違っても、ydkproc は同じ AppContainer の SID を持つ。記述子で別の
  ディストリの ydkproc には届かないが、ディストリの間を AppContainer で分けてもいない
- **厳しいハンドルの確かめ**: AppContainer のプロセスは、無効なハンドルを使うと例外（0xC0000008）で落ちる。fork の子には
  切っても必ず入るので、切らずにそろえた。ydkproc はいつも `DETACHED_PROCESS` で作る（`server.c` の `spawn_ydkproc2`。
  ydkd のコンソールのハンドルで fork の子が落ちた）。無効なハンドルを使った場所は `runtime/trap.c` がログに出す
- **起動の 0xC0000135**: `splitprobe` の AppContainer の形では、起動がときどき DLL が無いで落ちた。ydkproc では手当てを
  していない。出たら ydkd のログに「ydkproc が syscall の外で終わりました (終了コード 0xc0000135)」と出る

### トークンの段階と、確かめたこと

`ydk --import` / `--install` は、いつもサンドボックスに入れて（`--sandbox` で）動かす（取り込む元を信用しないため）。
展開の前に Windows のドライブ（`/mnt/a`〜`/mnt/z`）を外す。`--dir`（フォルダに展開）では、行き先のフォルダだけを先に
展開の場所に bind してから外すので、展開の間に Windows のファイルとして書けるのはそのフォルダの中だけ。
名前の `\`、`:` などは hostfs が私用領域の文字に置き換え、`\\?\` の形で開くので、`CON` や末尾の `.` もただの名前になる。

| 段階 | 使うとき | 主のトークン |
|---|---|---|
| GPU なし | `gpu = false` | Low、制限の SID は NULL SID だけ、グループはすべて deny-only、特権は最小 |
| GPU あり | `gpu = true`（既定） | 上と同じ。win32k を切らない（D3DKMT は win32k を通る）。win32k を使うプロセスはウィンドウステーションに入らないといけないので、ydkd が作る別のウィンドウステーション（名前はシステムが付ける `Service-0x...$`）のデスクトップに置く。その DACL はユーザー、SYSTEM、AppContainer の SID、NULL SID に許す |

どちらも、既定の DACL とプロセスとスレッドの記述子はユーザーと SYSTEM だけ（分けたときは上の「作り」の 7）。ジョブには
UI の制限（クリップボード、グローバルアトム、ほかのプロセスの USER ハンドル、デスクトップ、システムの設定、画面の設定、
ログオフ）を付ける。画面に出ない別のデスクトップは、GPU なしは `WinSta0\ydk-sandbox-<ydkd の pid>`、GPU ありは別の
ウィンドウステーションの `ydk-sandbox-<ydkd の pid>`。作業フォルダは ydkproc.exe のフォルダ。サンドボックスを
用意できなければ、サンドボックスに入れずに動かすことはせず、Linux のプログラムを起動しない。

nobody の Linux のプロセスから `tests/probe/winprobe.c` で確かめた（`tests/security-check.ps1 -Sandbox` に入れた）。

| 試すもの | なし | GPU なし | GPU あり |
|---|---|---|---|
| Windows のファイルを読む、`%USERPROFILE%` を開く、ファイルを作る | 届く | 断る | 断る |
| HKCU\Software | 届く | 断る | 断る |
| ydkd、exec でできた ydkproc、fork の子（記述子が既定の DACL から来る）を VM の権限で開く、fork の子のスレッドを SET_CONTEXT で開く | 届く | 断る | 断る |
| ydkd を `PROCESS_QUERY_LIMITED_INFORMATION` で開く | 届く | 未確認 | 断る |
| WinExec cmd.exe | 届く | 断る（System32 も読めず、ファイルが無いになる） | 断る |
| ws2_32 の読み込み、`\Device\Afd` を開く | 届く | 断る | 断る |
| `\Device\Afd\Endpoint` に TCP の端点を作る | 届く | 未確認（`splitprobe` の同じ形では、AppContainer で断る） | 断る |
| user32 の読み込み | 届く | 断る | **届く**（gdi32 が引き込む） |
| クリップボードの中身、画面のピクセル | 届く | 断る | 断る（ジョブの制限と別のデスクトップ） |
| 名前付きのオブジェクトを作る | 届く | 断る | 断る |
| 既にある名前付きのセクションを読みで開く（PowerShell が既定の権限で作ったもの、ydkd の MAP_SHARED の `ydkd-<pid>-f-…`） | 届く | 断る | 断る |

ユーザーのトークンの既定の DACL は、ログオンの SID に読みと実行を許している（`GA` はユーザーと SYSTEM、ログオンの SID は
`GR|GX`）。サンドボックスのトークンはどちらの段階もログオンの SID を制限の SID に入れないので、既定の権限で作られた名前付きの
オブジェクトは開けない（上の表）。win32-rail の Weston は別。native_gpu の
トークン（上の「残る弱いところ」）も、制限の SID が無くユーザーの SID が有効なので、この理由は当たらない。既定の DACL は
AppContainer の SID に許さないので、AppContainer で断られる見込み。native_gpu と kvm の形で上の表を試した記録は無い。

ydkproc が引き継ぐハンドルは、自分のスレッドとスロット、ydkd の SYNCHRONIZE だけのハンドル、ydkd が渡した MAP_SHARED の
セクション、HKLM の IFEO と Nls\Sorting のキー（起動の間に開いたもの）、\KnownDlls、ウィンドウステーションとデスクトップ、
標準出力と標準エラー（下の「ydkproc の出力」のパイプ）だけ。ほかのプロセスとスレッドのハンドルも、`PROCESS_DUP_HANDLE`
も無い（動いている ydkproc を NtQuerySystemInformation で調べた）。

ydkproc が Windows の何を開くかは、ソースの grep では分からないので、動かして確かめる。

### ミティゲーション

`spawn_ydkproc2` の属性（`PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY`）で、サンドボックスに入れるときだけ付ける（`sandbox.c` の
`sandbox_mitigation`）。外から `GetProcessMitigationPolicy` で確かめる（`tests/sandbox-check.ps1`）。

| ポリシー | GPU なし | GPU あり | fork の子 |
|---|---|---|---|
| 拡張ポイント（AppInit_DLLs など）を切る | 付ける | 付ける | 受け継がない → 子が自分に掛け直す |
| システム以外のフォントを切る | 付ける | 付ける | 受け継がない → 子が自分に掛け直す |
| リモートと Low のファイルから DLL を読まない | 付ける | 付ける | 受け継ぐ |
| win32k の syscall を切る | 付ける | 付けない（D3DKMT が win32k を通る） | 受け継ぐ |

win32-rail の Weston の ydkproc だけは、拡張ポイントを切るポリシーを付けない。

- fork の子は、拡張ポイントとフォントのポリシーを受け継がないので、子が Linux のコードに戻る前に
  `NtSetInformationProcess` で掛け直す（`src/ydkproc/rpc.c`。掛けられなければ終わる）。**残る穴**: すでに乗っ取られた
  ydkproc は、掛け直さない子を作れる。増えるのは「システム以外のフォントを win32k に読み込ませる」口だけで、win32k を
  切ってある GPU なしの段階では関係ない
- GPU ありの段階では、予備の ydkproc を、DLL を読み込み終えたひな形の ydkproc の複製（fork と同じ RtlCloneUserProcess）
  で作ることがある（CreateProcess の予備が追いつかないときだけ。`src/ydkd/server.c` の `tmpl_*`）。ひな形は Linux の
  コードを動かさない。複製した子は fork の子と同じくミティゲーションを掛け直す。同じひな形から作った ydkproc は、
  Windows の DLL、ヒープ、PEB などの番地と、ユーザー側の乱数の状態（BCryptGenRandom など）がひな形と同じになる。
  Linux のプログラムから見える番地（スタック、mmap、ELF、brk、vdso）は、複製した子ごとにランダムな下限から置き直す
  （`src/runtime/ph.c`）。Linux の乱数（AT_RANDOM、getrandom）は LKL から取るので、複製の影響を受けない
- GPU なしの段階では、ydkproc に `YDK_SANDBOX_GPU=0` を知らせ、/dev/dxg は ENODEV にする（gdi32 を読み込もうとしない）。
  `ydk --import` もこの段階（`--no-gpu --sandbox`）
- GPU ありの段階では、ydkproc はサンドボックスのウィンドウステーションとデスクトップのハンドルを継承するものにし、複製した子
  （fork の子と予備の複製）が同じ所につながって GPU を使えるようにする（`dxg.c` の `desk_inherit`）。渡るのは親がすでに
  持っている権限だけで、WinSta0（ユーザーの画面）には届かない
- 付けないもの: 子プロセスを作らせないポリシー（fork の RtlCloneUserProcess も `STATUS_CHILD_PROCESS_BLOCKED` で止まった。
  WinExec はどちらの段階でも失敗するので、失うものは少ない）、ASLR の強制、CFG、動的なコードの禁止（スロットの番地が
  決まっている、Linux のコードは書き換えのできる実行可能メモリを使う）。厳しいハンドルの確かめはポリシーとしては
  付けないが、AppContainer で入る
- 両方の段階で `tests/sandbox-check.ps1` が通る（スレッドのトークン、ハンドル、ミティゲーション、fork、exec、パイプ、
  python、TCP、pulseaudio、nvidia-smi か ENODEV）

### ydkproc の出力

ydkproc の標準出力と標準エラーには、ydkd が持つパイプを渡す（ログのファイルそのものを渡すと、Linux のコードがログに
偽の行、端末のエスケープ、ディスクを埋めるほどの量を書ける）。ydkd のスレッドが読み続けて、制御文字を `?` にし、
行ごとにログに書く。1 秒に 256KB を超えた分は捨て、捨て始めたことを書く。"ydkd" で始まる行には `[ydkproc] ` を付けて、
ydkd 自身の行に見せかけられないようにする（サンドボックスに入れていないときも同じ）。`tests/sandbox-check.ps1` で確かめる。

### hostfs のセキュリティ

`src/boot/hostfs.c` の「セキュリティ」。Linux の root はマウントをし直せるので、規則はホスト側の各操作で守らせる。

- **持ち主とモード**: Windows のファイルは、既定のユーザー（ydk.conf の `automount = uid=1000,gid=1000,umask=077`。WSL の
  automount の options と同じ書き方）で umask を当てて見せる。GPU の部品（`Program Files\WSL\lib`、`System32\lxss\lib`、
  DriverStore）は root の 0555 で読むだけ（どのユーザーも GPU を使える）。状態のフォルダ（`%LOCALAPPDATA%\ydk\ydkg`）は
  ydkg（1000）の 0700。メタデータの場所（hostfs を / にしたときなど）の下は拡張属性
- **常に断るもの**: yadokari を置いたフォルダ、`%LOCALAPPDATA%\ydk`、ydk.conf（`YDK_CONFIG` の先も）、ydk.conf に書いた
  どのディストリのイメージ、ディスク、上の層（`upper`）、ログも、system.img。書き換えれば次の起動で許可を広げられる、生の ext4 を書けば
  root になれて `/etc/shadow` も読める、ほかのディストリに触れる、というもの。例外は `%LOCALAPPDATA%\ydk\Xauthority-*`
  （読むだけ。`gui = apps` と xfce が `/mnt/c` から読む）と状態のフォルダ（読み書き）。中に例外のある断る場所は、たどる
  （stat）ことだけ許し、中の一覧と中身は見せない
- **照らし方**: 規則のパスは起動のときに `GetFinalPathNameByHandleW` で正規化する。既にあるものを開く操作（open、opendir、
  readlink、setattr、unlink、rmdir）は開いたハンドルの本当のパスで、作る操作（create、mkdir、symlink、link と rename の
  行き先）は親ディレクトリの本当のパスに名前を足して照らす。stat は速さのため名前で照らす（8.3 の名前は開いて照らす）。
  link は元も書けるものでないと断り、rename は元が規則のどれかの祖先なら断る（断る場所を丸ごと外へ運び出させない）。
  hostfs のパスの `.` と `..` は断る（マウントの data は Linux の root が好きに書ける）
- **Linux の側から Windows にたどらせる口が無いこと**: Linux の symlink は LX_SYMLINK（Windows はたどらない）、使えない文字は
  U+F000 に逃がす（`:` が代替データストリームにならない）、ジャンクションを作る口は無い
- **確かめ方**: `tests/hostfs-check.ps1`
- **振る舞いの変化**: `/mnt/c` などは、既定のユーザー（uid 1000）と root しか読めない。ほかのユーザーや、コンテナの root で
  ないプロセスにも読ませるなら `automount = umask=022`
- **残る穴**: Windows の側で既にあるハードリンク（pnpm のストアなど）は、開いた名前のパスで照らすので見分けられない。
  名前で動く操作は、親を照らしてから実際に動くまでの間に、Windows の側のプロセスがものを入れ替えられる（Linux からは
  ジャンクションを作れないので、Linux の側からはできない）。見せるフォルダを絞るのは、下の「hostfs の許可の一覧」

### hostfs の許可の一覧

ydk.conf のディストリの節の `share`、`share2`…`share16`（`C:\path`、`C:\path:ro`、`none`）。`src/boot/hostfs.c` の
`decide()`、`src/ydkd/serve.c` の `hostfs_shares()`。書かなければ、全部のドライブを見せる（WSL と同じ）。

- **照らし方**: 規則（断る場所とその例外、GPU の部品）が当たれば、規則が勝つ（共有に書いても断る場所は開かない）。
  当たらなければ、いちばん長く一致した共有の RW / RO。どれにも入らなければ断る。共有と許す規則の祖先、ドライブのルートは
  stat だけ通す（たどれるが、一覧と中身は見えない）。ドライブはみなマウントする（GPU の部品と状態のフォルダは `/mnt/c`
  から bind する）
- **共有があるときは、いつも本当のパスで照らす**: stat も、開く前の照らし（`share_denied`）も、最後の名前のリンクを
  たどらずに開いた本当のパス（無ければ、親の本当のパスと名前）で照らす。Linux からはジャンクションがシンボリック
  リンクに見えるので `/mnt` からはたどれないが、root が hostfs をジャンクションを途中に含むパスにマウントし直すと、
  Windows がたどる。名前で照らすと、その形で共有の外のものの有無と大きさを調べられる。共有の外は、あるかどうかに
  かかわらず EACCES（ENOENT にしない）
- **確かめられないものは断る**: 共有があるとき、照らすために開けないもの（親が無いなど）は断る。statfs も共有か許す規則の
  あるドライブだけ答える
- **設定の誤りでは起動しない**: 値が空、書いた場所が無い、`C:\...` の形でない。断る規則も、パスを得られない、ANSI の
  コードページに無い文字（`?` に替わると別のパスになる）、表があふれる、のどれでも起動しない
- link と rename は、片方がメタデータの場所（照らさない場所）でも、もう片方を照らす。作る操作は、既にある行き先
  （置き換えるもの、8.3 の名前で書いたもの）を、そのものの本当のパスでも照らす
- **残ること**: 読むのは `ydkd serve`（ydk.exe が起動するもの）だけで、1 回だけ動かす ydkd、ydkrun、`ydk --import` は
  読まない。メタデータの場所の中は照らさない。Windows の側で既に付いているハードリンクと、Windows の側のプロセスとの
  競合は防げない。共有の中の一覧は、断るファイルの名前も見せる。共有があるときの stat は開いて照らすので遅い（3185 個の
  ファイルの find と stat で 445 ms。共有なしは 270 ms）。`share = none` でも、X の認証のクッキー、状態のフォルダ、GPU の
  部品は見せる。知らないキー（`shares`、`share17` など）は黙って飛ばす。ydk.conf の外から来るパス（`--log` など）は
  ANSI で受け取るので、そのコードページに無い文字のパスは断る規則にならない
- **共有なしのときの残る穴**: stat は名前で照らすので、root が hostfs をジャンクションを途中に含むパスにマウントし直すと、
  断る場所のファイルの大きさと有無が分かる（中身と一覧は見えない）。いつも開いて照らすと stat が 6 割ほど遅くなるので、
  共有なしには入れていない。親のディレクトリごとに本当のパスを覚えれば、安く塞げる見込み
- **確かめ方**: `tests/share-check.ps1`（`-Split` で分けた形）。試していないもの: 8.3 の名前での置き換え、ドライブの直下に
  作ること、ディレクトリの rootfs のディストリと共有の組み合わせ、共有ありでの GPU のプログラム

### まだのこと

- metadata をマウントごとに選べるようにする（WSL と同じく任意）
- AppContainer のプロファイル（`yadokari.ydkproc`、分けたときの `yadokari.ydkk`）を消す処理（アンインストールを作る
  とき。上の「AppContainer を重ねた」）
- AppContainer の中で `gui = apps`（VcXsrv）をまだ試していない（試したマシンに VcXsrv が無かった）。X のクライアントは
  ydkd の hostsock で VcXsrv につなぎ、Xauthority は hostfs で読むので、動く見込み
- AppContainer の中で試していないこと: Windows ファイアウォールのサービスを止めたとき、GPU を使ったあとで fork した子の
  D3DKMT、外の相手と `\\host\share`（SMB、WebDAV）。Fable が挙げた案（ydkproc から `ImpersonateAnonymousToken` して
  から開き直す、ACL の無いボリューム、`\Device\` の下のほかのデバイスを下の名前で開く）
- GPU ありの段階は user32 を読み込め、win32k に届く（セキュリティが一段弱い）
- Linux の root は BPF を使える。カーネルのメモリを読む helper が使えないかを、root のソケットフィルタと `BPF_PROG_TEST_RUN` で確かめる
- 一般ユーザー（nobody も）がユーザー名前空間を作れ、その中で CAP_NET_ADMIN を持ち、netfilter（nf_tables、iptables）と
  tc も使える。WSL2 や上流の Linux と同じで、作れるままにした（ユーザーが決めた）。作らせないと Firefox や Chrome の
  サンドボックスが弱い形に切り替わり、rootless の Docker や Podman が自分の iptables の規則を作れない。どちらも過去に
  不具合の多いコードで、一般ユーザーから LKL のカーネルに届く口として大きい。絞りたいときは、ディストリの sysctl で
  `user.max_user_namespaces = 0` にする（root も作れなくなり、rootless のコンテナは動かない）
- LKL に Yama（`CONFIG_SECURITY_YAMA`）は入っていない。WSL2 の Ubuntu は `kernel.yama.ptrace_scope` が 1 で、同じユーザーでも
  親子でないプロセスは ptrace できないが、yadokari ではできる（Yama の無い上流の Linux と同じ）
- ydkd 自身は、既定ではサンドボックスに入れていない。カーネル（LKL）の不具合で ydkd の中で任意のコードを動かされると、Windows の
  ユーザーの権限がそのまま使える。ydk.conf の `split = true` で、LKL を動かす側（カーネル側）もサンドボックスに入れられる
  （[ydkd-split.md](ydkd-split.md)）。hostfs の名前を引く操作が 13〜23% 遅くなるので、既定にするかは決めていない。
  `share` と一緒に使う（`share` が無いと、乗っ取られたカーネル側も broker を通して全部のドライブを読み書きできる）
- ydkd は Windows の 127.0.0.1:3390 で待つ（RDP の中継）。ほかの ydkd（別のディストリ）がもう待っていると、後の ydkd では
  `ydk --desktop weston` を使えない
- GPU の共有のハンドル（dxgkrnl の古い形の共有）に、権限の判定があるかは調べていない。NT ハンドルの形の共有は、ydkd が
  仲立ちする（上の「作り」の 10）
- GPU なしの段階の別のデスクトップは `WinSta0\` 決め打ち（GPU ありの段階は ydkd が作る別のウィンドウステーション）。
  ログオンしていないときにタスクから ydkd を起動する形を作るときに見直す

## 確かめたこと

上の 1〜8 と「3 の手当て」は、`tests/security-check.ps1`（`-Sandbox` でサンドボックスの確かめと、スロットに直接書いた要求の
確かめも）で回帰を見る。

試していないこと: サービスの登録と起動（管理者の権限が要り、システムの設定を変えるため）、ほかのユーザーからの接続
（ユーザーを作る必要があるため）。どちらもコードで確かめた。
