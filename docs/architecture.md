# 仕組みの図解

yadokari の構成を図で大まかにまとめる。

図は Mermaid で書いている。GitHub と VS Code（Markdown Preview Mermaid Support などの拡張）で図として表示される。

**目次**

1. [一言でいうと](#一言でいうと)
2. [全体像](#全体像)
3. [syscall の流れ](#syscall-の流れ)
4. [プロセスとスレッド](#プロセスとスレッド)（fork、vfork、execve、ptrace）
5. [シグナル](#シグナル)
6. [ファイルとネットワーク](#ファイルとネットワーク)
7. [端末と常駐](#端末と常駐)
8. [LKL へのパッチの位置](#lkl-へのパッチの位置)
9. [ソースと図の対応](#ソースと図の対応)

## 一言でいうと

Linux x86-64 のプログラムを Hyper-V もカーネルドライバも使わず、Windows のユーザーモードだけで動かす（WSL1 に
当たる）。Linux のカーネルには、カーネルをライブラリにした LKL（Linux Kernel Library）を使い、`ydkd.exe` の中で動かす。
Linux のプログラムは別の Windows のプロセス `ydkproc.exe` に読み込み、`syscall` 命令を書き換えて ydkd に送る。

```mermaid
flowchart LR
  subgraph normal["ふつうの Linux"]
    direction TB
    np["プログラム<br/>（ユーザーモード）"] -- "syscall 命令" --> nk["Linux カーネル<br/>（カーネルモード）"]
  end

  subgraph here["この構成"]
    direction TB
    p1["ydkproc.exe<br/>プログラム A"]
    p2["ydkproc.exe<br/>プログラム B"]
    srv["ydkd.exe<br/>└ lkl.dll（LKL = Linux カーネル本体）"]
    nt["Windows（NT カーネル）"]
    p1 -- "共有メモリ + イベント" --> srv
    p2 -- "共有メモリ + イベント" --> srv
    srv -- "Win32 API" --> nt
  end

  normal ~~~ here
```

右の「この構成」は、NT カーネルより上がすべて Windows のユーザーモードで動く。Linux のプロセス 1 つが、Windows の
プロセス（ydkproc.exe）1 つに当たる。カーネルは ydkd.exe の中に 1 つだけある。

## 全体像

```mermaid
flowchart TB
  console["コンソール<br/>Windows Terminal"]
  lklexe["ydk.exe<br/>（wsl.exe に当たる）"]
  winapp["Windows のプログラム<br/>curl、psql …"]

  procs["ydkproc.exe<br/>× プロセスの数<br/>bash、ls …"]

  subgraph srv["ydkd.exe"]
    st["サーバースレッド<br/>Linux のスレッド<br/>ごとに 1 つ"]
    mgr["スロットとセクションの管理<br/>予備の ydkproc<br/>スキャンのキャッシュ<br/>セッション<br/>コンソール ⇄ pty の中継"]
    subgraph lkl["LKL（Linux カーネル）"]
      task["プロセス、スレッド<br/>シグナル、ptrace<br/>名前空間、cgroup"]
      vfs["VFS<br/>ext4、hostfs、proc<br/>sysfs、devpts、ramfs"]
      ipc["pipe、AF_UNIX、epoll<br/>futex、SysV IPC、tty<br/>binder"]
      hs["hostsock<br/>AF_INET / AF_INET6"]
    end
    st --> lkl
  end

  img[("rootfs.img / ubuntu.img")]
  win32["Win32 のファイル API<br/>C:\、D:\"]
  winsock["Winsock、ICMP の API"]

  console -- "VT の入出力" --> mgr
  lklexe -- "名前付きパイプ" --> mgr
  procs -- "スロット（共有メモリ）" --> st
  vfs -- "/" --> img
  vfs -- "/mnt/c …" --> win32
  hs --> winsock
  winapp -- "TCP / UDP" --> winsock
```

ydkd は ydk.conf の名前ごとに 1 つ動く。一時実行（最初のプロセスが終わると全体が終わる）と、常駐（`ydkd serve`）の
2 通りがある。LKL は Linux 6.12 を nommu で動かしている。LKL の CPU は既定で物理コアの数の半分（1〜4。.ydk.conf の
`cpus`）。ydk.conf の `split = true` では、LKL を動かす側を別の ydkd.exe に分けてサンドボックスに入れ、Windows に触る
操作は仲介役（broker）の ydkd が行う（[ydkd-split.md](ydkd-split.md)）。

| 部品 | 役目 | ソース |
|---|---|---|
| `lkl.dll` | LKL（カーネル本体と LKL のホスト側のライブラリ）。ydkd.exe と ydkrun.exe が読み込む。デバッグ情報は `lkl.dll.debug` | `tools/build/host-build.sh` |
| `ydkd.exe` | LKL（lkl.dll）を 1 つ持つ。Linux のスレッドごとにサーバースレッドを置き、ydkproc から来た syscall を LKL に渡す | `src/ydkd/`、`src/boot/` |
| `ydkproc.exe` | Linux のプロセス 1 つ。ELF を読み込み、`syscall` 命令を書き換え、引数を詰め替えて ydkd に送る。詰め替え表に無い ioctl（外部モジュールのドライバなど）は番地のまま送り、その間はカーネルが ydkproc のメモリを直接読み書きする（パッチ 0050）。シグナルのハンドラの呼び出し、vDSO、`/proc/self/maps` もここで扱う | `src/ydkproc/`、`src/runtime/` |
| `ydk.exe` | 常駐している ydkd にコマンドやシェルを頼むクライアント（wsl.exe に当たる） | `src/ydk/` |
| `ydkrun.exe` | LKL と Linux のプログラムを同じプロセスに置く単一プロセス版。比べるのと測るのに使う。fork は使えない | `src/ydkrun/` |
| `rootfs.img` / `ubuntu.img` | ext4 のディスクイメージ（VHDX も使える）。LKL がマウントして `/` にする | `tools/image/mkrootfs*.sh` |
| LKL のパッチ | 0001〜0038。ほとんどが `arch/lkl`。カーネル本体には小さな変更だけ入れる | `patches/lkl/` |

## syscall の流れ

Linux のプログラムの `syscall` 命令をそのまま実行すると、NT カーネルに入ってしまう。そこで読み込むときに命令を
書き換えて ydkproc のコードに飛ばし、スロット（共有メモリ）を通して ydkd の LKL に届ける。

### ydkproc の中

```mermaid
flowchart TD
  code["Linux のコードの syscall 命令<br/>（読み込み時に書き換え済み）"]
  code --> q{"直前の 1〜2 命令を<br/>トランポリンへコピーできたか"}
  q -- "はい：ファストパス" --> tr["jmp でトランポリンへ<br/>コピーした命令を実行"]
  q -- "いいえ" --> i3["int3 → VEH（例外ハンドラ）<br/>CONTEXT から番号と引数を取る"]
  tr --> chk{"rax が<br/>rt_sigreturn か"}
  chk -- "はい" --> i3
  chk -- "いいえ" --> ks["処理用のスタックに移り<br/>レジスタを push、xsave<br/>clone なら CONTEXT を組む"]
  ks --> sys
  i3 --> sys["sys.c<br/>x86-64 の番号と構造体を asm-generic に直す"]
  sys --> local{"ydkproc の中で済むか"}
  local -- "mmap、brk、mprotect、arch_prctl、<br/>プロセス内の futex、時計、getpid など" --> back
  local -- "それ以外" --> mar["marshal.c<br/>ポインタの先をスロットのデータ部にコピー<br/>不正なポインタは EFAULT（ucopy.c）"]
  mar --> rpc["rpc.c<br/>ydkd とのラウンドトリップ（下の図）"]
  rpc --> back["出力を Linux 側へ書き戻し、<br/>レジスタを戻して syscall 命令の次へ"]
```

- **書き換え**: 自前の命令長デコーダ（`src/runtime/x86dec.c`）で実行できる範囲を先頭からたどり、命令の境界にある
  `0f 05` を探す（スキャン）。ld.so が共有ライブラリを `mmap(PROT_EXEC)` したときも同じように書き換える。スキャンの結果は
  ydkd がファイルごとに覚え（`scancache.c`。常駐ならディスクにも残す）、2 回目からはデコードを省く
- **ファストパス**: 直前の 1〜2 命令が別の番地へコピーできて、合わせて 5 バイト以上あれば、それをトランポリンにコピーして
  `jmp` にする。ld.so では 55 個のうち 54 個、libc では 565 個のうち 558 個がこの経路に乗る。残りは int3 の経路を通る。
  Linux のスタックには何も積まず、TEB の TLS の枠にある処理用のスタックに移ってから動く（Go のゴルーチンのスタックは
  下端に余裕が無い）。レジスタを全部入れ替える rt_sigreturn だけは int3 の経路に回す。clone、clone3、vfork は、子の
  レジスタを作る CONTEXT をファストパスの中で組み立てる（`fast.c` の `lkr_fast_syscall`）
- **seccomp**: アプリが入れたフィルタ（classic BPF）は、`sys.c` の `sys_call` が syscall の入口ごとに ydkproc の中で
  評価する（`seccomp.c`。ptrace の入口の報告の後）。LKL は asm-generic の番号で syscall を受け、ydkproc の中で済む
  syscall は LKL を通らないので、x86-64 の番号で書いたフィルタは LKL では評価できない。TRAP の SIGSYS は、syscall から
  戻るところ（ファストパスは `lkr_fast_sigtrap`）で rax を syscall の番号にして配送する。フィルタはスレッドごとに持ち、
  execve の先には ydkd がスロットの開始情報の後ろに置いて渡す。番号だけで ALLOW と決まる syscall は表で引く（Linux の
  action_cache と同じ）ので、フィルタがあってもふつうの syscall の速さは変わらない。SIGSYS のラウンドトリップは約 2µs
- **vDSO**: `clock_gettime`、`gettimeofday`、`time`、`clock_getres`、`getcpu` は、ydkproc の中の vDSO が答える（29〜62ns）
- **%fs**（TLS）は命令を書き換えず、`wrfsbase` で設定する。Windows に消されたら、例外で入れ直す。Go のコードの
  g の読み出し（`%fs:-8`）だけは書き換える
- **%gs**（ARCH_SET_GS。Firefox の RLBox など）を使う命令は、プロセスが使い始めたときに書き換える
- syscall 1 回のラウンドトリップ（getppid）は約 0.36µs

### ydkd とのラウンドトリップ

```mermaid
sequenceDiagram
  participant P as ydkproc（Linux のスレッド）
  participant S as スロット（共有メモリ）
  participant T as ydkd のサーバースレッド
  participant K as LKL

  P->>S: nr と args を書き、req_seq を 1 進める
  Note over P: 約 30µs 回り、だめならイベントで眠る
  T->>S: req_seq の変化に気づく
  T->>K: lkl_syscall(nr, args)
  Note over K: copy_from_user は memcpy（nommu）<br/>スロットの中を直接読み書きする
  K-->>T: 戻り値
  T->>S: ret を書き、resp_seq を更新
  S-->>P: 応答に気づく
```

### スロット（ydkd と ydkproc の共有メモリ）

Linux のスレッド 1 本につき、2MB のスロットを 1 つ持つ。スロットは**両方のプロセスで同じ仮想アドレス**
（`0x600000000000 + 番号 × 2MB`）にマップする。そのため、ydkproc がスロットの中を指すように書き換えたポインタは ydkd の
中でもそのまま使え、LKL に手を加えずに渡せる（`src/lkp.h`）。LKL が読み書きできるユーザーのメモリは、そのスレッドの
スロットのデータ部だけに限る（パッチ 0015）。

```mermaid
flowchart LR
  subgraph A["ydkproc.exe"]
    direction TB
    a1["Linux のプログラム<br/>.text（書き換え済み）<br/>トランポリン<br/>（±2GB 以内）<br/>heap、mmap、スタック<br/>ld.so、共有ライブラリ<br/>vDSO"]
    a2["0x600000000000 + n × 2MB<br/>スロット n"]
  end
  subgraph B["ydkd.exe"]
    direction TB
    b1["ydkd、LKL"]
    b2["0x600000000000 + n × 2MB<br/>スロット n"]
  end
  sec[("セクション<br/>（ページファイル裏付け）")]
  a2 <-- "同じ番地にマップする" --> sec
  sec <-- "同じ番地にマップする" --> b2
```

| スロットの中 | 中身 |
|---|---|
| 先頭 4KB | 要求（`nr`、`args[6]`、`req_seq`）、応答（`ret`、`resp_seq`）、シグナルのキュー（16 個）、tid、flags、`exec_ack`、`ptrace` |
| 残り約 2MB | データ部。詰め替えたバッファや開始時の情報を置く |

例えば `write(1, buf, 10)` なら、buf の 10 バイトをデータ部にコピーし、第 2 引数をデータ部の番地に替えて送る。`read` の
ような出力は、戻り値の分だけデータ部から Linux 側のバッファに書き戻す。どの引数がポインタで、入力か出力か、大きさが
何で決まるかは、syscall ごとに `src/ydkproc/marshal.c` の表 `mtab` に書いてある。データ部より大きい read / write は、
データ部に入る大きさに分けて繰り返す。

## プロセスとスレッド

Linux のスレッド 1 本につき、Windows のスレッドが 3 本動く（Linux のコードを走らせる本体、監視スレッド、ydkd の
サーバースレッド）。

```mermaid
flowchart LR
  subgraph P["ydkproc.exe（pid 42）"]
    direction TB
    wb["監視スレッド B"]
    tb["スレッド B<br/>Linux のコード"]
    wa["監視スレッド A<br/>非同期のシグナル、futex の中断"]
    ta["スレッド A<br/>Linux のコード"]
  end
  subgraph S["ydkd.exe"]
    direction TB
    sb["サーバースレッド B"]
    sa["サーバースレッド A"]
  end
  subgraph L["LKL"]
    direction TB
    kb["ホストタスク tid 43<br/>（CLONE_THREAD で<br/>tid 42 と fd 表を共有）"]
    ka["ホストタスク tid 42"]
    h0["host0<br/>ydkd の main スレッド"]
  end
  ta -- "スロット 3" --- sa
  wa -.- sa
  tb -- "スロット 7" --- sb
  wb -.- sb
  sa --> ka
  sb --> kb
  h0 -. "親" .- ka
```

LKL は ydkd.exe の中にある。host0 は最初のプロセスの親で、親を失ったプロセス（孤児）も引き取る。

親子関係、wait4、SIGCHLD、プロセスグループ、セッション、fd 表の共有、名前空間、cgroup は、**LKL のカーネル本体が
そのまま扱う**。手を加えていない LKL では、すべてのタスクの親が host0 になってしまう。そこで、「指定したタスクから
fork やスレッドの形で複製する」`host_task_clone` をパッチ 0002 で足した。
孤児を host0 に引き取らせるのはパッチ 0003、名前空間（`CLONE_NEW*`）を受けるのはパッチ 0009。

### fork

Windows に fork は無いので、Windows のプロセスの複製（`RtlCloneUserProcess`、コピーオンライト）と、LKL のタスクの
複製を組み合わせる。

```mermaid
sequenceDiagram
  participant PP as 親の ydkproc
  participant SV as ydkd
  participant K as LKL
  participant CP as 子の ydkproc

  PP->>SV: LKP_REQ_FORK（clone の flags）
  SV->>SV: 子のスロットを割り当てる
  SV->>K: host_task_clone(親の tid, flags)
  Note over K: 子のタスクを作る<br/>fd 表は複製、CLONE_NEW* なら新しい名前空間
  SV-->>PP: 子のスロットとイベントのハンドルを複製して応答
  PP->>CP: RtlCloneUserProcess（コピーオンライトで複製）
  Note over CP: 親のスロットを外して自分のスロットをマップし、<br/>fork() の戻り値 0 で Linux に戻る
  PP->>SV: LKP_REQ_FORK_DONE（子の Windows の pid）
  SV->>SV: 子のサーバースレッドを動かし始める
  Note over PP: fork() の戻り値は子の pid<br/>（親の名前空間で見た値）
```

Windows のプロセスの複製は、Defender のリアルタイム保護があると 1 回 3〜5ms 遅くなる。

LKP_REQ_FORK と LKP_REQ_FORK_DONE の間に親が終わったとき（シグナル、ydkproc の強制終了）は、ydkd が子のタスクを
ydkproc の無いまま exit_group で終わらせる。複製された子の ydkproc が残っていれば、ydkd はその pid を知らないので、
スロットの `orphaned` を立てて起こし、子の ydkproc が自分を終わらせる。

### vfork と posix_spawn

vfork（`CLONE_VM | CLONE_VFORK`）は Windows のプロセスを複製せず、子を親の ydkproc の中の新しいスレッドで execve まで
動かす（`src/runtime/thread.c` の `thread_vfork`）。glibc の posix_spawn と system()、Go の os/exec、Python の
subprocess、dash の外部コマンド、gcc のドライバがこの道を通る。子の LKL のタスクは、fork と同じく別のプロセスになる。

`CLONE_VFORK` の無い `CLONE_VM` の clone（メモリを共有する別のプロセス）も同じ道で動かし、親は待たない。
`CLONE_SIGHAND` があれば、シグナルの処理方法を ydkproc の表でも LKL のタスクでも親と共有する。名前空間の旗は LKL の
タスクの側で効く。同じ Windows のプロセスの中なので、子が動いている間に親のプロセスが終わるか execve すると、子も
終わる（Linux では子が残る）。親の中で動かしている子（vfork と CLONE_VM の子）からのスレッドの作成は断る（ENOSYS）。

### execve

同じ Windows のプロセスの中で入れ替えず、別の ydkproc に引き継ぐ。起動の待ち時間を隠すため、ydkd はスロットの
決まっていない**予備の ydkproc** を前もって起動しておく。ふだんは 3 個で、続けて exec して使い切ったら、しばらく 8 個に
増やす。GPU を使う閉じ込めでは、ydkproc は起動時に gdi32（と user32）を読み込み、user32 の初期化は Windows の
セッション全体で 1 つずつしか進まない。そこで、並列に exec して予備が追いつかない間は、予備を CreateProcess でなく、
DLL を読み込み終えた**ひな形**の ydkproc の複製（fork と同じ RtlCloneUserProcess）で作る（環境変数 `YDK_SPARE_CLONE=0` で
使わない。`native_gpu` と `kvm` ではもともと使わない）。複製した子は、Linux から見える番地をひな形と違えるため、自分でランダムに決めた下限から置く（`src/runtime/ph.c`）。

```mermaid
sequenceDiagram
  participant O as 古い ydkproc
  participant SV as ydkd
  participant K as LKL
  participant N as 予備の ydkproc

  Note over N: 起動済みで、スロットをもらうのを待っている
  O->>SV: LKP_REQ_EXECVE(dirfd, path, argv, envp, flags)
  SV->>K: host_task_exec_file で実行ファイルを開いて持たせ（パッチ 0026）、<br/>頭を読んでシバン行を展開し、インタプリタも持たせる
  SV->>K: host_task_exec_creds（パッチ 0026）
  Note over K: setuid / setgid、ファイルの capability、<br/>nosuid、トレース中の格下げ → commit_creds
  SV->>N: スロットとイベントのハンドルを複製して渡す
  SV->>K: 確定（持たせたものをプロセスの実行ファイルに）、<br/>CLOEXEC の fd を閉じ、読み込み用の fd を作る
  SV-->>O: 応答 0
  O->>SV: スロットの exec_ack を立て、自分を終える
  SV->>N: go を鳴らす（同じスロット、同じタスク、同じ pid）
  N->>SV: LKP_REQ_SCAN（スキャンのキャッシュを引く）
  Note over N: ELF を読み込み、syscall 命令を書き換えて<br/>エントリへ。AT_SECURE などはスロットから受け取る
  Note over SV: 裏のスレッドで次の予備を作る
```

プロセスにほかのスレッドがいれば、応答の前に ydkd がそれらのタスクを終わらせる（Linux の de_thread の前半）。exec した
のがリーダーでないスレッドなら、続けて `host_task_exec_leader`（パッチ 0026）で前のリーダー（ゾンビ）の tid を引き継ぎ、
ゾンビを片付ける。新しいプログラムは Linux と同じく `gettid() == getpid()` で動き、`/proc/self` も生きたタスクを指す。
Go はどのスレッドからでも exec するので、Go のプログラムから起動したものはこの道をよく通る。

実行ファイルは、ydkd が LKL に execve と同じく開かせ、その execve の間持たせる（パッチ 0026 の `host_task_exec_file`）。
実行の権限だけで開け、名前は `/proc` をたどらずに解決する（execveat の dirfd と AT_EMPTY_PATH は O_PATH の fd でも通る）。
ydkd は頭とプログラムヘッダをその参照から読み、資格情報もそこから計算する。戻れない地点で LKL がそれをプロセスの
実行ファイル（Linux の `mm->exe_file`）にするので、`/proc/<pid>/exe` の readlink と open は LKL が答える（シンボリック
リンクをたどった本当のパス。memfd なら `/memfd:名前 (deleted)`。`/proc` が無ければ ENOENT）。fork の子は親のものを
受け継ぐ。ld.so の `$ORIGIN` もこれで決まる。Linux と同じく、持たせている間とプロセスの実行ファイルである間は、
そのファイルを書くために開くと ETXTBSY になる（パッチ 0025）。

ELF のインタプリタ（PT_INTERP）も、Linux の `load_elf_binary` と同じく実行の権限だけで開かせ、プログラムと一緒に
持たせる（パッチ 0026）。読めなければ、プロセスは dumpable にならない。

新しい ydkproc は、ydkd がその実行ファイルとインタプリタから作った fd（スロットの `exec_fd` と `interp_fd`）から
読み込み、プログラムを動かす前に閉じる。実行だけ許されたファイルも読める fd なので、ydkd は同じプロセスのほかの
スレッドを終わらせ、fd の表を分けてから作る。それより前に頭を読むときは fd を介さない。AT_EXECFN は、Linux と同じく
execve に渡された名前（fd からなら `/dev/fd/N`、スクリプトならスクリプトの名前）で、ydkd が開始情報で渡す。

256KB 以上の実行ファイル（動的リンクも静的リンクも）と、ld.so がマップする 128KB 以上の共有ライブラリは、読むだけの
セクションのビューでマップし、プロセスの間で共有する。syscall 命令を書き換えたページだけが、コピーオンライトで
プロセスごとのプライベートメモリになる。posix_spawn で `/bin/true` を動かして待つまでは約 2.3ms（WSL1 は約 2.0ms）。

### ptrace

LKL の汎用の ptrace（付ける、停止と wait4 への報告、シグナルの横取り）はそのまま使う。ただし、レジスタとメモリは
ydkproc にあり、syscall の入口と出口も LKL を通らない。そこで、ydkproc がこれらの出来事を LKL に報告する（パッチ
0008 の `host_task_ptrace`）。

トレースされたタスクが止まるのは、ydkproc のスレッドがレジスタを持って待っている間だけにしている。syscall はトレース
されていれば CONTEXT のある int3 の経路で通し、例外（ハンドラのあるものも）は VEH の CONTEXT を持ったまま LKL に
送ってトレーサーに止まり、execve の停止は新しい ydkproc がプログラムを読み込んで最初のスタックを積んでから報告する。
ydkproc はそのレジスタのありかをスロット（`regs_at`）に書き、トレーサーの PTRACE_GETREGS などはホスト操作
`ptrace_state`（パッチ 0051）で ydkd がそこを読み書きする。syscall の外で止めたタスクはスレッドの CONTEXT、まだ動き
出していない fork や clone の子は、clone を呼んで待っている親の CONTEXT と clone の引数から作る。PTRACE_SINGLESTEP は
TF で 1 命令ずつ進め、syscall 命令は syscall の後で止まる。`/proc/<pid>/mem` は LKL だけでは EIO なので、ydkproc が
EIO を受けたら fd ごと ydkd に頼み直し、`/proc/<pid>/auxv` はトレースされたときに ydkd が入れる（gdb が PIE の
読み込み先を知る）。

```mermaid
flowchart LR
  tracer["トレーサー<br/>strace など"] -- "ptrace(GETREGS、PEEKDATA …)" --> k["LKL の ptrace"]
  lp["トレースされる ydkproc"] -- "LKP_REQ_PTRACE<br/>syscall の入口と出口のレジスタ、<br/>execve、fork の子" --> srv["ydkd"] -- "host_task_ptrace" --> k
  k -- "PEEKDATA / POKEDATA、/proc/pid/mem<br/>（ホスト操作 ptrace_access）<br/>止まっている間のレジスタ<br/>（ホスト操作 ptrace_state）" --> srv
  srv -- "ReadProcessMemory /<br/>WriteProcessMemory" --> lp
```

## シグナル

LKL にはユーザー空間へ戻る場所が無いので、シグナルを「配送する」処理も無い。発生、保留、マスク、グループの終了は
LKL に任せ、**ハンドラを呼ぶところだけを ydkproc が行う**。保留になったことは、LKL が ydkd に知らせる（パッチ 0018）。

```mermaid
flowchart TD
  src["送り主<br/>kill、タイマー、SIGPIPE、Ctrl-C …"] --> k["LKL：シグナルを保留し、<br/>止まっている syscall を中断（-ERESTARTSYS）"]
  k --> d{"処理方法<br/>（LKL のタスクにも同じものを設定してある）"}
  d -- "SIG_IGN、既定の動作<br/>（終了、停止、core）" --> kd["LKL がそのまま行う<br/>host_task_get_signal（パッチ 0005）"]
  d -- "ハンドラあり" --> sv["サーバースレッドが取り出し、<br/>スロットのキューに siginfo と一緒に入れる"]
  sv --> w{"ydkproc の状態"}
  w -- "syscall の中" --> resp["応答と一緒に気づく"]
  w -- "Linux のコードを実行中" --> ev["イベントを鳴らす<br/>監視スレッドが SuspendThread し、<br/>rip を int3 に替えて再開"]
  resp --> veh
  ev --> veh["VEH：rt_sigframe（ucontext、siginfo、xsave）を<br/>Linux のスタックに積み、ハンドラへ"]
  veh --> h["ハンドラ → sa_restorer → rt_sigreturn"]
  h --> r["積んだ状態を戻し、<br/>中断した syscall をやり直すか EINTR"]
```

Linux のコードで起きたアクセス違反なども、VEH が SIGSEGV / SIGBUS / SIGFPE として同じ道で配送する。

## ファイルとネットワーク

### ファイルシステム

```mermaid
flowchart LR
  app["Linux のプログラム"] -- "open / read / stat …" --> vfs["LKL の VFS"]
  vfs --> root["/ ：ext4"] --> img[("rootfs.img /<br/>ubuntu.img")]
  vfs --> proc["/proc：proc<br/>/sys：sysfs"]
  vfs --> dev["/dev：tmpfs + mknod<br/>/dev/pts：devpts"]
  vfs --> run["/run、/dev/shm：tmpfs"]
  vfs --> mnt["/mnt/c …：hostfs<br/>（パッチ 0007）"] --> hops["src/boot/hostfs.c"] --> w32["Win32 のファイル API<br/>C:\、D:\ …"]
```

- tmpfs という名前でマウントしたものの中身は、ramfs になる（shmem は MMU が要る）。パッチ 0010 で、ページキャッシュを
  使う MMU 向けの ramfs に替えた（memfd を大きくできるようになった）
- hostfs は `/mnt/c/Users/x` を `\\?\C:\Users\x` に直して、Win32 の API を呼ぶ
- ydk.conf の `image` に Windows のフォルダを書くと（`ydk --import --dir` で取り込んだものなど）、`/` も hostfs になる
- hostfs のシンボリックリンクは、WSL と同じ再解析ポイント（LX_SYMLINK）で表す。Windows のシンボリックリンクと
  ジャンクションも読める
- `/proc/self/maps` は LKL のタスクに mm が無いので、ydkproc が open を横取りして、自分のマップから作る（`procmaps.c`）
- LKL のページキャッシュは LKL のメモリ（起動の時は ydk.conf の `memory-min`、既定 1G）に入る。捨てられないもので
  足りなくなったときと、ページキャッシュでメモリが埋まったときに `memory-max` まで増える（パッチ 0027、0045）。
  入りきらないファイルは、読むたびにイメージから読み直す。ydkd は、暇な状態が 1 分続くと 30 秒ごとにキャッシュの 1/4 を、
  Windows のメモリが足りなくなるとすぐ半分を捨て（cgroup v2 の根の `memory.reclaim`。古いものから）、空いたページの
  物理メモリを Windows に返す（パッチ 0038。ydk.conf の `memory-return`、既定は true）。コミットは返さない。捨てた
  ファイルは、イメージの Windows のキャッシュ（スタンバイ）に残っていれば、そこから読み直す

### ネットワーク（hostsock）

アプリケーションの AF_INET / AF_INET6 のソケットは、LKL の TCP/IP スタックを使わず、そのまま Windows のソケットに
中継する。Linux のプログラムが listen したポートは、そのまま Windows のポートになる。

```mermaid
flowchart TB
  app["Linux のプログラム"] -- "socket / connect / epoll / read …" --> sock["LKL のソケット層<br/>fd、O_NONBLOCK、poll / epoll、<br/>SO_RCVTIMEO、SIGPIPE"]
  sock --> q{"アプリの<br/>AF_INET / AF_INET6<br/>（初期の名前空間）か"}
  q -- "はい" --> hs["hostsock（パッチ 0006）<br/>lkl_hostsock_ops"]
  q -- "いいえ：カーネル自身、<br/>別の名前空間" --> tcp["LKL の TCP/IP<br/>（lo、--net なら libslirp の eth0）"]
  hs -- "TCP / UDP<br/>（ノンブロッキング）" --> ws["Winsock"]
  hs -- "ping（SOCK_DGRAM の ICMP）" --> icmp["IcmpSendEcho2Ex /<br/>Icmp6SendEcho2"]
  ws -. "WSAPoll の監視スレッドが<br/>割り込みで待ち行列を起こす" .-> hs
```

ソケットの層で決まること（fd、待ち方、シグナル）はカーネルに任せ、送受信だけを Windows に回す。lo、netlink、
`/etc/resolv.conf`（Windows の DNS の設定から作る）は LKL の中で完結する。カーネル自身の番地（コンテナのブリッジ、
TUN の番地）へ bind、connect するソケットと、そこへ最初に sendto する UDP のソケットは、カーネルの TCP/IP のソケットに
取り替える（パッチ 0006。Docker の `-p`）。

### 共有メモリとプロセスをまたぐ futex

```mermaid
flowchart LR
  A["ydkproc A"] -- "mmap(MAP_SHARED)、shmat、<br/>ファイルの MAP_SHARED" --> req["LKP_REQ_SHM"]
  req --> sv["ydkd：セクション（ページファイル裏付け）<br/>を作り、ハンドルを渡す"]
  sv -- "同じセクションをマップする" --> A
  sv -- "同じセクションをマップする" --> B["ydkproc B"]
  A -- "共有の futex<br/>（FUTEX_PRIVATE_FLAG なし）" --> fq["LKP_REQ_FUTEX<br/>ydkd の待ち行列<br/>鍵は（セクション, 位置）"]
  B --> fq
```

- 匿名の共有メモリは fork の子にも共有のまま引き継がれる
- ファイルの MAP_SHARED は、同じファイルをマップするプロセスどうしで同じセクションを使い、write はマップに映る。マップ
  への書き込みは msync / munmap（とプロセスの終わり）でファイルへ書き戻す
- 読むだけのファイルの MAP_PRIVATE（ELF など）も、読むだけのセクションのビューでマップして共有する。書ける MAP_PRIVATE で
  マップするデータのファイル（1MB 以上のマップ）も、同じセクションのコピーオンライトのビューにし、書いたページだけがその
  プロセスのプライベートメモリになる（hostfs でない 256MB より大きなファイルは、マップする長さがファイルの 1/4 以上のとき
  だけ）
- PROT_NONE の予約の途中に MAP_FIXED でマップする、読むだけか実行の 64KB 以上のファイルのセグメント（Android の linker が
  マップするライブラリ、ART の oat）も、その範囲だけ予約を placeholder に戻してセクションのビューを置く（`src/runtime/ph.c`
  の `ph_reserve_split`、`sys.c` の `seg_view`）。書けるセグメントと hostfs のファイルはプライベートなコピーにする
- セクションはふつう、マップするときにファイル全体を読み込み、中身はページファイルに置く。.ydk.conf の `file-cache` を
  書くと、読むだけの MAP_PRIVATE のセクションの中身は、そのディレクトリのファイルに置く（既定は置かない）。hostfs の
  256KB 以上のデータのファイルは、Windows のファイルをマップするセクションを読むだけの権限で渡す（パッチ 0024、
  `src/boot/hostfs.c` の `h_map`）。触ったページだけを Windows が読み、書ける MAP_PRIVATE はコピーオンライトのビューに
  する。セキュリティは [security.md](security.md)
- プロセスの中だけの futex は、ydkproc の中で処理する

## 端末と常駐

### 端末

```mermaid
flowchart TB
  con["Windows のコンソール<br/>VT モード、UTF-8"] -- "ReadConsoleInputW / WriteConsole<br/>ウィンドウの大きさの変更" --> io["ydkd の入力・出力スレッド"]
  io -- "キー入力と出力<br/>大きさは TIOCSWINSZ" --> ptmx["/dev/ptmx（主側）"]
  ptmx --- tty["LKL の tty 層（n_tty）<br/>行編集、エコー<br/>Ctrl-C → SIGINT、Ctrl-Z → SIGTSTP"]
  tty --- pts["/dev/pts/0（従側）"]
  pts -- "制御端末<br/>setsid + TIOCSCTTY" --> bash["bash<br/>ジョブ制御、vim …"]
```

Ctrl-C などのキーは、加工せずに pty に入れる。シグナルに変えるのは LKL の端末の処理。リダイレクトしたときや
`--no-tty` のときは、pty を使わずにパイプでつなぐ。

### 常駐（ydkd serve と ydk.exe）

```mermaid
flowchart LR
  a["ydk.exe<br/>（コンソール A）"]
  b["ydk.exe<br/>（コンソール B）"]
  c["ydk.exe --shutdown"]
  pipe(["名前付きパイプ ydkd-名前<br/>キー入力、出力、ウィンドウの大きさ、終了コード"])
  srv["ydkd serve"]
  s1["セッション 1：bash（pty）"]
  s2["セッション 2：nginx（パイプ）<br/>終わると切断"]
  d["デーモン化した nginx<br/>host0 に引き取られて動き続ける"]
  boot["--boot のコマンド<br/>起動時に /bin/sh -c"]

  a --> pipe
  b --> pipe
  c --> pipe
  pipe --> srv
  srv --> s1
  srv --> s2
  s2 -.-> d
  srv --> boot
```

パイプの名前は `\\.\pipe\ydkd-<名前>`。つながり 1 つが Linux のプロセス 1 つに当たる。`-u` でユーザーを指定すると、
setsid の後に uid / gid を変えてホームディレクトリに移る。Windows のサービスとしての登録は、権限の問題でやめた
（[security.md](security.md)）。

## LKL へのパッチの位置

LKL のうち、ホストとの糊の部分（`arch/lkl` と、ホスト側のライブラリ `tools/lkl`）を中心に手を入れている。カーネル本体への
変更は小さなものだけで、場所は `fs/hostfs`、`fs/ramfs`、`fs/proc`、`fs/open.c`、`fs/exec.c`、`fs/binfmt_*`、`mm`、`ipc`、`lib`、
`kernel/signal.c`、`kernel/sched`、`kernel/time`、`kernel/fork.c`、`kernel/module`、`net/ipv4` と `net/ipv6`、`drivers/android`
（binder。0037）と、モジュールのビルド（`include/linux/export.h`、`scripts`。0028）。全部の一覧と詳しい説明は
[patches/lkl/README.md](../patches/lkl/README.md)。

```mermaid
flowchart TB
  subgraph arch["arch/lkl、tools/lkl（ホストとの糊）"]
    g1["タスクの一生<br/>0001 exit / exit_group<br/>0002 host_task_clone<br/>0003 孤児を host0 に<br/>0004 PF_KTHREAD にしない"]
    g2["シグナルと実行<br/>0005 host_task_get_signal<br/>0008 ptrace<br/>0009 名前空間<br/>0012 CPU 時間<br/>0026 execve（資格情報、実行ファイル、<br/>リーダーの tid、プロセスごとの mm）"]
    g3["ホストへの中継<br/>0006 hostsock<br/>0007 hostfs_ops<br/>0015 NULL ページと user_range<br/>0016 host_shm（SysV）<br/>0017、0024 host_file<br/>0036 DRM の render node"]
    g4["受け渡しと待ち<br/>0018 シグナルの保留<br/>0020 CPU の返し方<br/>0023 cond_resched の割り込み"]
    g5["メモリとディスク<br/>0013 OOM でキャッシュを捨てる<br/>0014 virtio-blk の DISCARD<br/>0027 使う分だけコミット<br/>0035 virtio-blk をホストのスレッドで<br/>0038 空いたページを返す"]
    g6["カーネルモジュール<br/>0029 x86-64 のモジュールを読む<br/>0030 モジュールのファイルをホストのメモリに読む"]
    g7["/proc の数え方<br/>0032 空いている時間を steal に<br/>0033 カーネルの外のタスクの状態<br/>0034 CPU 時間とメモリをホストに聞く<br/>0043 sched_clock をホストの安い時計で"]
  end
  subgraph core["Linux カーネル本体"]
    hostfs["fs/hostfs：0007、0021、0024"]
    ramfs["fs/ramfs：0010、0017"]
    others["fs/proc：0011、0033、0034<br/>fs/open.c：0022<br/>fs/exec.c：0025、0026<br/>fs/binfmt_*、kernel/fork.c：0025<br/>mm：0010、0013、0029<br/>ipc：0016、lib：0015<br/>kernel/signal.c：0018<br/>kernel/sched：0019、0023、0031、0033、0034<br/>kernel/time：0012、kernel/module：0030"]
    mod["include/linux/export.h、scripts：0028<br/>PE でも EXPORT_SYMBOL を残す"]
    net["net/ipv4、net/ipv6：0006<br/>inet_family_ops を static でなくする"]
    binder["drivers/android：0037<br/>binder のマップをアプリケーションに任せる"]
    body["ほかは無改変<br/>プロセス、シグナル、VFS、ext4、tty<br/>epoll、futex、SysV IPC<br/>名前空間、cgroup、TCP/IP"]
  end
```

LKL を mingw でビルドしたときの弱いシンボルは、`tools/build/pe-weak-fixup.py` が後処理で直す（これが無いと起動しない）。

## ソースと図の対応

| ディレクトリ | 図の中の場所 |
|---|---|
| `src/lkp.h` | スロットの配置とラウンドトリップの手順（ydkd と ydkproc の取り決め）、予備の ydkproc |
| `src/lkc.h` | ydk.exe と ydkd serve の名前付きパイプの取り決め |
| `src/ydkd/` | ydkd：サーバースレッドと fork / execve / ptrace（`server.c`）、セクションと共有メモリ（`shm.c`）、スキャンのキャッシュ（`scancache.c`）、常駐（`serve.c`、`session.c`）、ydkproc のサンドボックス（`sandbox.c`）、Go のプロセスのデバッガ（`faultdbg.c`）、ydkd を 2 つに分ける形（`split.c`） |
| `src/boot/` | LKL の起動、rootfs と /mnt のマウント、コンソール ⇄ pty の中継（`boot.c`）、hostsock（`hostsock.c`）、hostfs（`hostfs.c`）、時計とタイマー（`hosttime.c`）、LKL の待ちの受け渡し（`hostsync.c`）。ydkd と ydkrun で共有 |
| `src/ydkproc/` | ydkproc：ラウンドトリップ（`rpc.c`）、詰め替え（`marshal.c`）、起動と fork / execve（`main.c`） |
| `src/runtime/` | Linux 側の実行部：ELF ローダ（`elf.c`）、命令長デコーダ（`x86dec.c`）、ファストパス（`fast.c`）、VEH（`trap.c`）、syscall の変換（`sys.c`）、ユーザーのメモリの読み書き（`ucopy.c`）、シグナルの配送（`signal.c`）、スレッドと vfork（`thread.c`）、seccomp（`seccomp.c`）、futex（`futex.c`）、共有メモリ（`shm.c`）、%gs の命令（`gs.c`、`gsseg.c`。ART の JIT のコードは `jit.c`）、/dev/dxg と native_gpu（Linux のコードに Windows の d3d12.dll を呼ばせる。`dxg.c`。Android 側の入口は `src/android/d3d12shim.c`）、DRM の render node（`drm.c`、`virtgpu.c`）、binder のマップ（`binder.c`）、GPU を使うプロセスの大きな予約の placeholder と、予約の途中に置くファイルのビュー（`ph.c`）、vDSO（`vdso.c`）、`/proc/self/maps`（`procmaps.c`）。ydkproc と ydkrun で共有 |
| `src/ydk/` | ydk.exe |
| `src/ydkrun/` | 単一プロセス版 |
| `patches/lkl/` | LKL のパッチ 0001〜0038 |
| `tools/` | ビルド（`build-all.sh`）、rootfs の作成、テスト |
