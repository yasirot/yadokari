# LKL へのパッチ

上流 (https://github.com/lkl/linux) に提案する前提で作ったパッチ。ビルド時に
`tools/build/lkl-build.sh` が `LKL_COMMIT` のソースへ順に当てる。ここのファイルが正で、開発用のブランチは持たない
（直し方は下の「直し方」）。

新しく足すパッチの線引き: `arch/lkl` の中（LKL のアーキテクチャの層）は足してよい。それより外のカーネル本体
（`kernel/`、`mm/`、`fs/` など Linux 共通のコード）に触るパッチは基本的に足さず、要るときは先に相談する。

| パッチ | 内容 |
|---|---|
| 0001 | ホストタスクを exit() / exit_group() で終了状態付きで終われるようにする。これまでは、ホストスレッドで exit すると、死んだタスクのスケジューリング用セマフォを待ち続けて止まっていた。exit するホストタスクからホストスレッドへ戻る（longjmp）のは、タスクが本当に死んだ（TASK_DEAD）ときだけにする（thread_info の `jb_on_dead`）。LKL 本来の `del_host_task` も含め「切り替えられたら戻る」だと、`do_exit` の途中で眠ったり `cond_resched` されたりしたタスクが途中で取り残されてゾンビにならず、親の wait4 が戻らない（0004 で顕在化する） |
| 0002 | `host_task_clone(pid, flags)` を追加する。ホストタスクを host0 ではなく指定のホストタスクから複製でき、fork（親子関係・fd 表の複製）やスレッド（fd 表の共有）を LKL の中で表せる |
| 0003 | 親が先に終わったホストタスク（孤児）を host0 に引き取らせる。LKL は `init_pid_ns.child_reaper` を NULL にしているので、0002 で親子関係を作ると、子を残して終わったタスクの `do_exit` が NULL を参照して落ちていた。host0 を child subreaper にして、孤児は host0 に移り、host0 は SIGCHLD を無視しているので終われば回収される |
| 0004 | ホストタスクをカーネルスレッド（PF_KTHREAD）にしない。カーネルはカーネルスレッド宛てのシグナルに siginfo を付けないので、`tgkill` で送っても `si_code` が SI_USER、`si_pid` が 0 になり、glibc の SIGCANCEL（pthread_cancel）/ SIGSETXID（setuid など）のハンドラが無視していた。init が exec するときと同じように PF_KTHREAD を外す。fput が task_work に積まれるようになる（`run_syscall` と `do_exit` が走らせる）。カーネルスレッドとして作ったときの kthread の構造体は、PF_KTHREAD を外すと free_task が解放しないので、`arch_free_thread_stack` で解放する |
| 0005 | `host_task_get_signal(info)` を追加する。ホストタスクはユーザー空間に戻らないので、カーネルが戻る前に行うシグナルの処理（`get_signal`）が走らない。これを syscall として呼べるようにする。無視は捨て、既定の動作が停止ならスレッドグループを止めて親に知らせ（SIGCONT まで戻らない）、終了ならそのシグナルでグループを終え（-ESRCH を返し、ホストスレッドはホストタスクを持たなくなる）、ハンドラのあるものは siginfo と番号を返す。exit と同じく jmp_buf から走らせ、死んだタスクからホストスレッドへ戻る。ジョブ制御と、core を吐くシグナルの終了状態に使う |
| 0006 | ホストのソケット（hostsock）。下の「0006 の中身」 |
| 0007 | hostfs: User-Mode Linux の hostfs（`fs/hostfs`）を LKL で使えるようにする。`fs/hostfs` の UML 専用の部分（ホスト側の `hostfs_user.c` と `arch/um` の Makefile.rules、UML のヘッダ、起動オプション `hostfs=`）を `CONFIG_UML`（ホスト側は `__UM_HOST__`）のときだけにする。`arch/lkl` に Kconfig の `HOSTFS` と、`fs/hostfs/hostfs.h` の関数を任意のホスト操作 `struct lkl_hostfs_ops`（`lkl_host_ops.hostfs_ops`）に中継する `hostfs_ops.c` を足す。ホスト操作が無ければマウントは ENODEV。`struct lkl_hostfs_ops` とその周りの構造体は `asm/host_hostfs.h` に置き（ホスト向けにも入れる。`arch/lkl/scripts/headers_install.py`）、`asm/host_ops.h` には前方宣言だけを置く（`asm/host_ops.h` はカーネルのほぼ全部のファイルが読むので、hostfs の操作を変えるたびに全部の作り直しにならないように）。カーネル側の処理で変えるのは 1 つだけで、`CONFIG_LKL` では、root 以外が作ったファイル・ディレクトリ・特殊ファイルの持ち主を set_attr で呼んだ人の fsuid / fsgid にする（ホストは呼んだ人を知らない。hostfs を / にするとき、ydkd が NTFS の拡張属性に持つ） |
| 0008 | ホストタスクの ptrace。`host_task_ptrace(op, arg)` でアプリケーションが syscall の入口・出口、execve、fork / clone を報告し、arch_ptrace がレジスタとメモリ（ホスト操作 `ptrace_access`）を答える |
| 0009 | ホストタスクの名前空間。host_task_clone が CLONE_NEW* を受け、`host_task_pid(tid, kind)` で名前空間の中から見える tid / tgid に直す |
| 0010 | MMU なしでもページキャッシュの ramfs を使う（memfd_create が EFBIG だった）。`CONFIG_SHMEM` が無いとき（MMU の無い LKL）の memfd の封印。memfd のファイルは tiny-shmem（ramfs）になり、`memfd_file_seals_ptr()` が shmem と hugetlbfs しか知らないので、`F_ADD_SEALS` / `F_GET_SEALS` が EINVAL だった（Firefox は IPC の共有メモリを封印できないと止まる）。shm_mnt のファイル（memfd と SysV の共有メモリ）の封印を i_private に持ち（ramfs は使わない）、shmem と同じく F_SEAL_SEAL から始める（`MFD_ALLOW_SEALING` だけが外す）。ramfs のファイル操作で shmem と同じく守る: F_SEAL_WRITE と F_SEAL_FUTURE_WRITE で書き込みを、F_SEAL_GROW で末尾から先の書き込み（またぐものは末尾を含むページの頭まで。shmem はページごとに断る）を、F_SEAL_SHRINK と F_SEAL_GROW で大きさの変更を断る。書ける共有の写像は LKL が作らないので、写すアプリケーション（yadokari のランタイム）が `F_GET_SEALS` で断り、書ける写像があるうちの F_SEAL_WRITE の EBUSY も ydkd が返す |
| 0011 | `/proc/<pid>/cmdline`: `CONFIG_ARCH_HAS_TASK_CMDLINE` と `arch_task_cmdline()`。mm に引数が無いタスク（LKL のホストタスク）はホスト操作 `task_cmdline` に聞く |
| 0012 | `host_task_cputime(utime, stime, maxrss)`: ホストが測ったタスクの CPU 時間と最大の常駐量を知らせる。親の wait4 / getrusage / times、cgroup の cpu.stat、ru_maxrss に入る。RLIMIT_CPU はホストが守る（`CONFIG_LKL` ではプロセスの CPU タイマーで RLIMIT_CPU を見ない）。カーネルはホストタスクの CPU 時間を知らず、遅れて鳴ったり、ホストと二重に鳴ったりしていた |
| 0013 | OOM の通知で、ページキャッシュと slab のキャッシュを捨ててから確保をやり直させる（`echo 3 > /proc/sys/vm/drop_caches` と同じ）。MMU なしではコンパクションが無く、数ページの連続した確保が、メモリの大半が捨てられるページキャッシュでも失敗する。捨てるのは WQ_MEM_RECLAIM のワーカーで（確保した文脈はファイルシステムのロックを持っているかもしれない）、待つのは 1 秒まで、10 秒に 10 回まで。それでも足りなければ、`mm/oom_kill.c` は `CONFIG_LKL` では、殺せるタスクを見つけられなくても panic しない（確保を失敗させる。報告は間引く）。ホストタスクには mm が無いので殺せるものはいつも無く、「System is deadlocked on memory」で panic して ydkd ごと落ちていた（Go の試験、ramfs を埋める stress-ng の dev-shm） |
| 0014 | LKL のホスト側のライブラリ（`tools/lkl/lib`）: virtio-blk の DISCARD。ホストの操作 `discard`（任意）があれば VIRTIO_BLK_F_DISCARD を出し、Windows は FSCTL_SET_ZERO_DATA で範囲を空ける（スパースファイルのイメージが、消したブロックの分だけ縮む） |
| 0015 | ユーザーのアクセスを確かめる。`arch/lkl/include/asm/uaccess.h` で `__access_ok()` を置き換え、先頭のページ（NULL）に触れるものと、番地が一周するものを -EFAULT にする。LKL はユーザーのメモリがホストのメモリで例外表も無く、CONFIG_MMU なしの汎用の `__access_ok()` はどのポインタも通すので、NULL を受け付けない syscall（`open(NULL)` など）に NULL を渡すとカーネルが NULL を読んでホストのプロセスごと落ちていた。大きさ 0 のアクセスは通す。NULL を許す syscall は触る前に NULL を調べるのでそのまま動く。任意のホスト操作 `user_range` は、いまのホストスレッドが触ってよいユーザーのメモリの範囲。`__access_ok()` がすべてのユーザーのポインタをこの範囲で確かめ、`strncpy_from_user()` / `strnlen_user()` は長さを範囲の終わりまでにする（`user_str_max()`）。MMU が無いとユーザーのポインタはホストの番地なので、信用できないアプリの syscall の引数がホスト（ydkd）のメモリを指せないようにする。0 を返すスレッド（ホスト自身の呼び出し）は今まで通り（閉じ込め） |
| 0016 | `host_shm(op, arg, out)`: アプリケーションが自分で写す shmat の attach を数えさせる。`HOST_SHM_HOLD` は呼んだタスクの IPC の名前空間の区画を読めるか確かめて attach を 1 つ数え（do_shmat の写す前まで）、参照（idr の番号）と名前空間の i ノード番号を返す。`HOST_SHM_RELEASE` はどのタスクからでも参照を手放し、IPC_RMID の後の最後の attach なら区画を消す（__shm_close と同じ）。`HOST_SHM_NS` は名前空間を返す。これまでは shm_nattch がいつも 0 で、IPC_RMID が写したままの区画をすぐ消し、GTK の MIT-SHM（X のサーバーが shmat する前に IPC_RMID する）が BadAccess になっていた。boot テストの `host_shm`（`CONFIG_SYSVIPC` が無ければ飛ばす） |
| 0017 | `host_file(op, arg, buf, len, pos)`: 自分で写すアプリケーション（ydkd）に、書ける共有の写像のファイルを開いたまま持たせ、それを通して書き戻させる（Linux の写像もファイルを開いたまま持ち、写像に書いた内容はページキャッシュに残る）。`HOST_FILE_HOLD` は呼んだタスクの fd の通常のファイルを同じアクセスで開き直し（アプリの開き方の O_APPEND などに従わないよう、自分の file を持つ）参照を返す。`HOST_FILE_RELEASE` はどのタスクからでも手放す。`HOST_FILE_PREAD` / `HOST_FILE_PWRITE` は位置を指して読み書きし、書き込みは書ける開き方を求め、memfd の F_SEAL_FUTURE_WRITE を通す（封印の前からある写像に書いた分。F_SEAL_WRITE は断る。0010 の `ramfs_file_write_iter` を断る封印を選べるようにした `ramfs_host_write_iter`）。`HOST_FILE_SIZE` は大きさ。これまでの ydkd はファイルを全部のタスクの fd から探し直していて、SCM_RIGHTS で送っている途中の fd を見つけられず、Firefox の共有メモリの内容を失っていた。boot テストの `host_file` |
| 0018 | `CONFIG_ARCH_HAS_SIGNAL_WAKE_UP` と `arch_signal_wake_up()`: `signal_wake_up_state()` がタスクにシグナルの保留の印を付けた後に呼ぶ。LKL は任意のホスト操作 `signal_wake_up(pid)` でホストタスクの分だけホストに知らせる。ホストタスクはふだんカーネルの外（アプリケーションのコード）にいて、カーネルの中で眠っていないので起こせず（SMP でない `kick_process()` は空）、ホストは全部のタスクを定期的に聞きに行くしかなかった（ydkd は 10ms ごと。Firefox の数百のスレッドで、何もしていなくてもコア 1 つ近く）。シグナルのロックを持って、割り込みからも呼ばれるので、ホストは眠らず LKL を呼ばない |
| 0019 | LKL では sched の `DELAY_DEQUEUE` を既定で切る（`kernel/sched/features.h`。debugfs の `sched/features` で戻せる）。資格（eligible）の無いまま眠ったタスクは実行キューに残って `rq->nr_running` に数えられ、`lkl_cpu_put()` の `single_task_running()` が偽になるので、ホストタスクが syscall のたびに CPU を手放していた。CPU が空いている間 current のままの idle_host_task は、ホストスレッドが入ってくるたびに資格の無いまま眠って残り、syscall 1 回ごとに切り替えが 3 回（ホストタスク → swapper → idle_host_task → ホストタスク）と、ホストスレッドの間の CPU の受け渡しが 2 回起きた。1 プロセスの getppid 5.5µs → 0.85µs |
| 0020 | CPU を返すときに、眠っているホストスレッドを起こす受け渡しを減らす。(1) CPU が空いて idle のタスクが idle_host_task に切り替えるとき、idle_host_task のホストスレッドを起こさず、idle のタスクのホストスレッドが代わりに切り替えの後始末（`schedule_tail`）をして CPU を返す（`lkl_cpu_put`。`arch/lkl/kernel/threads.c` の `__switch_to` と `syscalls.c` の `idle_host_task_switch_in`）。(2) 自分を片付けるホストタスク（親が待たないスレッド、SIGCHLD を無視した親の子、host0 に引き取られた孤児）が exit したとき、最後の切り替えの先を idle_host_task にし、exit したタスクのホストスレッドの上で切り替えの後始末をして CPU を返す（`syscalls.c` の `release_thread` と `idle_host_task_exit_switch`）。exit の途中で積まれた RCU のコールバック（pid を解放するもの）は、`release_task()` から呼ばれる `release_thread()` でその場で流す（tiny RCU では、RCU の読む側の区間の外は静止状態なので、`rcu_qs()` で猶予期間が終わる。softirq を止めて上げた RCU の softirq は、`local_bh_enable()` がその場で流す）。前は ksoftirqd → idle → idle_host_task と渡ってから、CPU を待っていたホストスレッドに届いた。`rcu_qs()` は tiny RCU の中の関数で、`CONFIG_TINY_RCU` のときだけ使う（カーネルを上げるときに確かめる）。pthread create + join の中央値は、(1) で 114µs → 109µs、(2) で 102〜119µs → 85〜88µs |
| 0021 | `fs/hostfs`: `hostfs_write_begin()` が `__filemap_get_folio()` の戻りを NULL で調べていて、確保に失敗したときの ERR_PTR(-ENOMEM) を 0 と一緒に返し、`generic_perform_write()` がそれを読んで、LKL のメモリが尽きた状態で Windows のファイルに書くと ydkd ごと落ちた（0xc0000005）。IS_ERR / PTR_ERR で調べる。上流の Linux の bed2cc482600（"hostfs: Fix the NULL vs IS_ERR() bug for __filemap_get_folio()"。LKL の元の 6.12 より後）と同じ変更の持ち込みなので、LKL に出すものではなく、上流に載せ直せば要らなくなる |
| 0022 | LKL では O_DIRECT の読み書きをページキャッシュを通すものにする（`include/linux/fs.h` の `iocb_flags()` が IOCB_DIRECT を立てない）。O_DIRECT は f_flags に残し、通常のファイルはどれも O_DIRECT で開ける（`fs/open.c` の `do_dentry_open()` が FMODE_CAN_ODIRECT を立てる）。ホストタスクのユーザーのバッファはカーネルが管理しないホストのメモリで、直接の入出力はページを固定できず read / write が -EFAULT になる（e2fsck と resize2fs はブロックデバイスを O_DIRECT で開く）。これまでは ydkd が O_DIRECT を外していたので、F_GETFL に出ず、ディレクトリを O_DIRECT で開いても EINVAL にならず、パイプの F_SETFL の O_DIRECT（パケットの形）も消えていた |
| 0023 | `__cond_resched()` で、保留中の割り込み（タイマーの tick、I/O の完了）を届ける（`arch/lkl/kernel/irq.c` の `lkl_cond_resched_irqs`）。LKL ではタスクが CPU を持っている間に来た割り込みは、CPU を返すときか割り込みを許し直すときまで届かず、PREEMPT_NONE なので、cond_resched() を挟んで別のタスクを待ち続けるカーネルのコードが CPU を持ったまま回り続けた（stress-ng の cgroup の直後の chattr で、`shrink_dcache_parent()` が別のタスクが片付け中の dentry を待って止まった） |
| 0024 | hostfs: ホストに hostfs のファイルをそのまま写させる。任意のホスト操作 `map(fd, section)`（`struct lkl_hostfs_ops` の `map`。開いているホストのファイルを読むだけ（書き込み時コピーと実行は可）で写すホストのオブジェクトを返す）と、`host_file(HOST_FILE_MAP, fd, buf)`（0017。呼んだタスクが読める形で開いている hostfs の通常のファイルについて、その i ノードのホストのファイルで `map` を呼ぶ）。自分で写すホスト（ydkd）は、写すときにファイル全体を LKL のページキャッシュを通して 1 ページずつ読んでいたので、数 GB のモデル（safetensors）のヘッダーを見るだけの mmap でも全体を読んだ。ホストのファイルを写せば、触ったページだけが読まれる。hostfs の書き込みはすぐホストのファイルに届く（`hostfs_write_end()`）ので写像に見える（念のため写す前にページキャッシュを書き出す）。i ノードのホストのファイルは、より強いアクセスで開き直すと置き換わるので、i ノードの open_mutex を持って呼ぶ。boot テストの `host_file` は、知らない操作の番号を 6 にし、`HOST_FILE_MAP` が悪い fd で -EBADF になることを見る |
| 0025 | 動いているプログラムを書くために開くのを、また ETXTBSY で断る（exec の間と、プロセスの実行ファイルである間）。LKL の元の 6.12 にある 2a010c412853（"fs: don't block i_writecount during exec"、6.11）がこれをやめていたが、mold リンカーは出力を上書きできるかを ETXTBSY で見ていて、そのファイルで動いているプロセスが落ちた。上流は 3b832035387f（"Revert "fs: don't block i_writecount during exec""。stable にも）で戻したので、その持ち込み。上流に載せ直せば要らなくなる |
| 0026 | アプリケーションが行う execve を、カーネルの execve と同じ結果にする。下の「0026 の中身」 |
| 0027 | 任意のホスト操作 `mem_commit(addr, size)` を足し、LKL のメモリを使う分だけホストにコミットさせる（MMU なしで `page_alloc` があるとき）。`page_alloc` は `mem=` の番地を予約するだけでよく、カーネルは起動の時に `mem_min=` とページの管理の表（`mem=` の約 1.6%）をコミットし、残りは memblock で reserved にしておく。deferrable のワーカーが、`si_mem_available()`（空きと、捨てられるページキャッシュと slab）が全体の 1/8 か 64MB を切ると、64MB ずつコミットして `free_reserved_area()` でページの割り当てに渡す（free_initmem と同じ）。ページキャッシュは使えるメモリに数えるので、ファイルの読み書きでは増えない。OOM の通知（0013 のキャッシュを捨てる通知より先）でもその場で 1 段足す。ワーカーより速く増えたものと、その order の空きの塊が無い確保（MMU なしではコンパクションが無い）のため。返しはしない（空いたページの物理メモリを返すのは 0038。コミットは残す）。`mem_commit` が無いか MMU があれば今まで通り。これまでは起動の時に `mem=` を全部取り、ページキャッシュがすぐ埋め、memfd と ramfs（GUI のアプリの共有メモリ）が増えると回収で回り続けて LKL ごと固まった |
| 0028 | PE で `CONFIG_MODULES` のとき、EXPORT_SYMBOL の ksymtab のエントリを C で置く（`include/linux/export.h` の `__KSYMTAB_IN_C`。`arch/lkl/Makefile` が `-D__DISABLE_EXPORTS` の代わりに付ける）。COFF の GNU as はエクスポートの asm（`.previous` と `"aMS",%progbits`）を読めず、modpost は ELF でないと飛ばされて `.vmlinux.export.c` が作られないので、PE のビルドはエクスポートを全部消していた。エントリは `___ksymtab+名前`（GPL は `___ksymtab_gpl+名前`）、名前と名前空間は `__ksymtab_strings` に置き、vmlinux.lds の `SORT(___ksymtab+*)` が名前順に並べる。PE では `scripts/Makefile.modpost` が空の `.vmlinux.export.c` を作る。外部モジュール（`make M=`）は vmlinux が PE でも ELF なので、modpost をいつも通り動かし（モジュールとカーネルの `Module.symvers` を読む。`Module.symvers` は yadokari の `tools/build/lkl-symvers.py` が作る）、`CONFIG_MODULES` なら modpost もビルドする（`mk_elfconfig` の `empty.o` はモジュールの形でコンパイルする）。`CONFIG_MODULES` が無ければ今まで通り |
| 0029 | x86-64 のホストでモジュールを読む（`arch/lkl/kernel/module.c`）。モジュールはカーネルと同じ呼び出し規約と構造体の並びの ELF なので、再配置は x86-64 のもの: `apply_relocate_add()` は `R_X86_64_64`、`32`、`32S`、`PC32`、`PLT32`、`PC64`（32 ビットのものはあふれを確かめる）。`elf_check_arch()` は `EM_X86_64` を受け入れる（LKL は ELF のプログラムを読まないので、使うのはモジュールのローダーだけ）。MMU なしの execmem はカーネルのメモリを渡すが、ホストが実行できる形で写すとは限らず、カーネルのイメージから 32 ビットの PC 相対で届くとも限らないので、任意のホスト操作 `module_alloc(size)` / `module_free(addr)` で取る（`mm/execmem.c` はビルドしない。無ければモジュールは読めない）。`current` のために `_current_thread_info` をエクスポートする。確かめたのは yadokari の `tests/kmod` |
| 0030 | モジュールのファイルを読む写しを、アーキテクチャが別の所から取れるようにする（`CONFIG_ARCH_HAS_MODULE_IMAGE_ALLOC` と `module_image_alloc()` / `module_image_free()`。`kernel/module/main.c`）。LKL はホストのメモリ（`mem_alloc`）から取る。ローダーはファイル全体を vmalloc に読む（finit_module は `kernel_read_file()`、init_module は `__vmalloc()`）が、MMU なしの vmalloc はページの割り当ての連続した確保で、コンパクションも無いので、ページキャッシュで空きが細切れになると 150KB のモジュールでも order 6 の確保で -ENOMEM になった（コンパイルの後の insmod、modprobe）。高い order の確保では OOM の通知（0013 と 0027）も呼ばれない。`init_module_from_file()` は写しを先に取り、`kernel_read_file()` に渡す（渡された所に読み、大きさを見直す）。PE の弱いシンボルは壊れやすい（yadokari の `pe-weak-fixup.py`）ので `__weak` ではなく設定で選ぶ |
| 0031 | 上流の Linux の 52d15521eb75（"sched/deadline: Don't count nr_running for dl_server proxy tasks"。6.17）の持ち込み。CFS のタスクを動かす deadline サーバー（fair_server）は、キューに入ると、動かすタスクとは別に `rq->nr_running` に 1 を足していたので、走れるタスクが 1 つのときも 2 と数えた。LKL では `single_task_running()` が偽になり、`lkl_cpu_put()` が idle_host_task から idle のタスクに切り替え、idle のタスクが idle_host_task に戻すのを、何もしていない間に毎秒数万回繰り返した（サーバーの持ち時間が残っている間。0032 で idle_host_task が空いている時間を使ったことにならなくなると、持ち時間が尽きずにいつもそうなった）。上流に載せ直せば要らなくなる |
| 0032 | LKL の CPU が空いている間の時間を steal time にする（`CONFIG_PARAVIRT_TIME_ACCOUNTING` の steal の時計。`arch/lkl/include/asm/paravirt.h` と `arch/lkl/kernel/cpu.c`）。ホストスレッドがカーネルのコードを走らせていない間も、スケジューラは current のタスクを持ち続ける（syscall の終わったホストタスクは、ほかに走れるタスクが無ければ `lkl_cpu_put()` が切り替えずにそのまま、idle のタスクの後は idle_host_task）。tick はその間も動いて current に毎回数え、スケジューラも空いた時間を丸ごとその実行時間に足していたので、host0 のスレッドの idle_host_task が、空いている間ずっと CPU を使っているように見えた（起動から 12.4 秒のうち 12.0 秒）。ホストの中で待っているホストタスクが current のまま残るときも同じで、/proc/stat の CPU はいつも埋まっていた。CPU を返した時刻を覚え、取られる（syscall か割り込み）までの時間を steal の時計に足す。スケジューラはタスクの時計からそれを除き、tick は current の system の時間でなく steal に数える。0031 が要る。boot テストの `host_task_steal`（カーネルの外で 300ms 回ったホストタスクの utime + stime と、/proc/stat の CPU の busy が 10 刻み未満、steal が 20 刻み以上） |
| 0033 | カーネルの外にいるホストタスクの様子をホストに聞く（`CONFIG_ARCH_HAS_OUTSIDE_TASKS`）。syscall が終わったホストタスクは、ホストスレッドがまたカーネルに入るまで `thread_sched_jb()` で TASK_UNINTERRUPTIBLE で待っていたので、自分のコードを動かしているスレッドも、ホストが自分で扱う futex で眠るスレッドも、/proc で D になり、負荷に数えられた（何もしないデスクトップで loadavg が 49）。syscall の後で current のまま残ったタスクと、CPU が空いている間の idle_host_task は、逆に走っていると数えられた。TASK_IDLE（負荷に数えない）で待たせ、カーネルの外にいることを thread_info の `outside` に覚える。`arch_task_state_index()` は /proc/<pid>/stat と status の状態を、任意のホスト操作 `task_state(pid)`（1 なら走っている、無ければ眠っている）で R か S にする。`arch_nr_running_outside()` は、負荷と /proc/stat、/proc/loadavg の走っているタスクに、ホストの中で走っているホストタスク（任意のホスト操作 `task_nr_running()`）と、カーネルに入るために CPU を待っているホストスレッドを足し、idle_host_task とカーネルの外で current のまま残ったタスクを引く。boot テストの `host_task_outside` |
| 0034 | ホストタスクの CPU 時間とメモリをホストに聞く（`CONFIG_ARCH_HAS_TASK_HOST_STATS`）。ホストタスクのコードはホストで動き、アプリケーションのメモリもホストが持つので、カーネルはどちらも知らない。CPU 時間は 0012 の `host_task_cputime()` でアプリケーションが最後に知らせた値（syscall のときに最大 100ms ごと。syscall を出さないコードは数えない）で、メモリはホストタスクが共有するカーネルのメモリの写像だったので、top のどのプロセスも VIRT、RES、SHR が 0 だった。任意のホスト操作 `task_cputime(pid, group, utime, stime)` は、ホストが測ったホストタスクかそのプロセスの CPU 時間で、`arch_task_host_cputime()` が `thread_group_cputime()` と `task_cputime_adjusted()`（/proc/<pid>/stat、getrusage、times）のスケジューラの時間に替える。終わったタスクの時間は、終わる前に知らされたもの（0012）のまま。任意のホスト操作 `task_mem(pid, mem)` は、ホストが測ったプロセスのメモリ（`struct lkl_task_mem`）で、`arch_task_host_mem()` が /proc/<pid>/stat の vsize と rss、statm、status のメモリの写像の値に替える。status には MMU のあるカーネルの欄（VmSize、VmRSS、RssAnon など。ツールが読む）を出す。boot テストの `host_task_stats` |
| 0035 | LKL のホスト側のライブラリ（`tools/lkl/lib`）: virtio-blk の要求を、ディスクごとのホストのスレッドで処理する。これまではキューを鳴らした所でその場で処理していたので、ホストがイメージを読み書きし、FlushFileBuffers で HDD に書き出すまで、カーネルが CPU を持ったまま待ち、どのタスクも止まった（HDD のイメージで、Firefox の起動で最大 0.5 秒、fsync で 0.8 秒）。鳴らすと任意の `virtio_dev_ops` の `notify()` がスレッドを起こすだけにし、スレッドがキューを処理して割り込みで終わりを知らせる。スレッドは 1 つなので、要求の順（FLUSH の前の書き込み）は前と同じ。環境変数 `LKL_VIRTIO_BLK_SYNC=1` で前の形に戻る。リングを 2 つのスレッドで触るので、`arch/lkl` の `__smp_mb()` を本物のフェンスにし（SMP でないと `mb()` はコンパイラの壁だけで、`virt_mb()` が avail->idx の書き込みと avail_event の読み込みを並べないと、両方が相手を見落として通知が失われ、そのディスクが止まったままになる）、`virtio_process_queue()` も avail_event を書いた後にフェンスを置く。割り込みの状態の立てと ACK は不可分にし、ACK は知らせたビットだけを消す |
| 0036 | `CONFIG_LKL_DRM_NODE`: ioctl をアプリケーションが答える DRM の render node。MMU も GPU も無いので DRM の本体は動かせないが、自分で GPU を使えるホストのアプリケーション（yadokari は D3D12）は、libdrm から DRM のデバイスに見えれば Mesa の GBM と EGL に render node を出せる。char device 226:128 と、platform device「vgem」の下のクラス drm の renderD128 を作る（libdrm が読む `/sys/dev/char/226:128/device/{drm,subsystem,uevent}` と、uevent の `DEVNAME=dri/renderD128`）。開くことはでき、ioctl はカーネルでは ENOTTY（アプリケーションが手前で答える。yadokari は `src/runtime/drm.c`） |
| 0037 | binder を MMU なしで使えるようにする（`ANDROID_BINDER_IPC` を `MMU \|\| LKL` に）。MMU が無いと binder のアロケーターはページをプロセスに差し込めず（`vm_insert_page()` が失敗する）、LKL のホストタスクには mm も無い。プロセスのメモリを持つアプリケーションが写像を受け持つ: mmap の代わりに `BINDER_HOST_MAP` で写した場所を知らせ（`BINDER_HOST_UNMAP` が munmap）、受け取ったバッファ（BR_TRANSACTION、BR_TRANSACTION_SEC_CTX、BR_REPLY の data.ptr.buffer）を、プロセスが読む前に `BINDER_HOST_READ_BUFFER` で写像に写す。使えるのは mmap と同じくデバイスを開いたプロセスだけ（fork の子は親のバッファを読めない）。ページはカーネルの中だけにあり、差し込みは確保だけ、shrinker は外さずに返し、`binder_alloc_init()` は mm を取らない。fd を手放すときに写像を閉じる（vma がファイルを持たないので）。MMU があるときは何も変わらない。yadokari の側は `src/runtime/binder.c` と `src/ydkproc/marshal.c` |
| 0038 | 空いたページの物理メモリをホストに返す（`CONFIG_PAGE_REPORTING` の free page reporting。`arch/lkl/mm/bootmem.c`）。ページキャッシュはコミットしたメモリをすぐ埋め、後で空いた分（捨てたキャッシュ、消したか切り詰めたファイル）も、ホストのプロセスが終わるまで LKL が持ったままだった。LKL の上で多くのプログラムを動かすホスト（Android のシステム）では、ほとんどが空きかきれいなキャッシュでも、ほぼ全部が常駐したままになる。任意のホスト操作 `mem_discard(addr, size)` があれば free page reporting に登録し、空いたままの塊をホストに知らせる。ホストはその物理メモリを自分のシステムに返す（ゲストが知らせたページをハイパーバイザーが返すのと同じ）。範囲はコミットしたまま使え、カーネルがまた使うときの中身は決まらない。呼ぶのはカーネルのワーカーで、ホストは LKL を待たない。知らせる塊の既定の大きさ（`pageblock_order`。huge page が無ければ `MAX_PAGE_ORDER`）は、コンパクションの無い所ではほとんど空かず、ゾーンに low watermark を超えてその塊が 32 個空くまで知らせ始めないので、64KB（Windows の割り当ての単位）の塊で知らせる。`mem_discard` が無いか MMU があれば今まで通り。yadokari の側は `src/boot/boot.c` の `mem_discard`（.ydk.conf の `memory-return = true` のときだけ渡す）と、`tools/build/lkl.config` の `CONFIG_PAGE_REPORTING=y`。まだ試していない |
| 0039 | `CONFIG_LKL_KVM_NODE`: ioctl をアプリケーションが答える KVM のデバイス。LKL にハードウェアの仮想化は無いので KVM は動かせないが、自分でハイパーバイザーを使えるホストのアプリケーション（yadokari は Windows ハイパーバイザー プラットフォーム）は、デバイスと fd が KVM のものに見えれば QEMU と libvirt に `/dev/kvm` を出せる。misc デバイス「kvm」（10:232、KVM の minor）を登録し、`KVM_CREATE_VM` で無名のファイル「kvm-vm」を、その上の `KVM_CREATE_VCPU` で「kvm-vcpu:<id>」を返す（KVM と同じく close-on-exec）。/proc/<pid>/fd の名前と、dup、fork、close-on-exec の扱いが KVM と同じになる。ほかの ioctl はカーネルでは ENOTTY（アプリケーションが手前で答え、vCPU の kvm_run も自分で写す。yadokari は `src/runtime/kvm.c`）。`/dev/kvm` のノードを作るかはアプリケーションが決める（LKL には devtmpfs が無い） |
| 0040 | MMU の無い tmpfs（ramfs）のマウントの根を tmpfs と同じにする（`mm/shmem.c`。カーネル本体だがユーザーの OK を得た）: 権限の既定を 1777 に（ramfs は 0755）、`uid=` と `gid=` を根の持ち主に（ramfs は無視する）。Waydroid がコンテナの /dev に作る tmpfs に、root でない hwcomposer が /dev/input を作れなかった。systemd がユーザーの /run/user/<uid> を uid= と gid= でマウントし、root の持ち物になってユーザーの systemd が落ちていた。ramfs の fs_context の操作を包み、`mode=` は ramfs に渡す（既定の後に読まれて勝つ） |
| 0041 | x86 のホストでは `HAVE_EFFICIENT_UNALIGNED_ACCESS` を選ぶ（`arch/lkl/Kconfig`。arch/x86 と同じ）。LKL はホストの CPU で動くので、並びのずれた読み書きもホストと同じく速い。無いと BPF の検証器がパケットの読みを NET_IP_ALIGN で確かめ、x86 なら通るプログラムを「misaligned packet access」で断っていた。Android の bpfloader は断られた必須のプログラムでやめるので、netd のマップが 1 つもできず、アプリを消すと system_server が落ちていた（無いマップへの `IBpfMap.forEach`） |
| 0042 | hostfs を速くする（`fs/hostfs/hostfs_kern.c`）。(1) 64KB 以上の read は、ページキャッシュを通さずホストのファイルから呼んだ人のバッファへ直接読む（`hostfs_read_iter()`。先に範囲の dirty なページを書き出す）。(2) それより小さい read に先読みを足す（`hostfs_readahead()`。ホストの 1 回の読み込みで 512KB まで）。(3) フォルダの dentry を使い終わっても残し、パスの途中のフォルダ（`LOOKUP_PARENT`）は約 0.5 秒ホストに聞かない。ホストの操作はいつもフルパスで行うので、最後の名前は毎回ホストに聞けば、途中が古くても答えは正しい。期限が切れたらホストのものと比べ、無くなったか別のものになったときだけ無効にする。ファイルと「無い」は残さない。フォルダはホストのハンドルを開いたままにしない（残すと Windows が上のフォルダの名前を変えられない）。**使用中の dentry に `d_revalidate` で 0 を返さないこと**: 前の版は期限だけで 0 を返し、hostfs の上のマウントが外れ（フォルダを / にすると /proc と /dev が消えた）、開いているファイルが「(deleted)」になり、hostfs の上の overlayfs が ESTALE を返した（nvidia-smi の「Stale file handle」。2026-12-17）。試験は `tests/hostfs-cache-check.ps1` |
| 0043 | ホスト操作 `sched_clock`（任意）を足し、`sched_clock()` をそれで読む（`arch/lkl/kernel/time.c`）。単調に増える ns の時計で、カーネルが動き出す前を起点にする。無ければこれまでどおり `time()`。`sched_clock()` は syscall 1 回で何回か読まれる（スケジューラの切り替えと、0032 の steal time の時計）。`time()` は時刻（ydkd では GetSystemTimePreciseAsFileTime、約 50 サイクル）なので重く、ホストが時刻を戻すと一緒に戻っていた。ydkd は invariant TSC があれば TSC から作る（約 20 サイクル） |
| 0044 | LKL の CPU を複数にする（`CONFIG_SMP`。x86-64 のホストだけ）。CPU の数は起動オプションの `lkl_cpus=`（既定 1 で前と同じ動き）。ホストスレッドはそれぞれ CPU を 1 つまで持ち、持っている CPU をスレッドローカルの `lkl_cpu_slot` に覚え、`current` と `smp_processor_id()` をそこから引く（Windows では clang のネイティブの TLS）。`cpu.c` の CPU の構造は CPU ごと。IPI は相手の CPU に印を付け、持ち主が割り込みを有効にするか CPU を返すときに、空いていれば CPU ごとの kick スレッドが CPU を取って処理する。セカンダリ CPU は `__cpu_up()` のホストスレッドで idle のタスクを動かし、tick（ホストのタイマー）、idle_host_task、`abs_prev` は CPU ごと。空いている CPU を取った tick は user mode とし、tree RCU に静止状態を知らせる。デバイスの割り込みは CPU 0。新しいホストタスクは作った CPU で走り出してから、順番に次の CPU（ホーム CPU）に移って固定され、syscall はその CPU で動く。アトミック操作とバリアは x86-64 のもの、キャッシュラインは 64 バイト（汎用の 32 では CPU ごとのデータが同じラインに乗り、2 つにしても速くならなかった）。boot テストは環境変数 `LKL_BOOT_EXTRA` の起動オプションを足す（`lkl_cpus=2` など）。yadokari は `.ydk.conf` の `cpus` で渡す。経過は yadokari の internal/smp-plan.md |
| 0045 | 0027 のメモリを足す仕組みで、ページキャッシュでも足す（`arch/lkl/mm/bootmem.c`）。空きが目安の半分を切り、ページキャッシュがメモリの半分を超えたら（キャッシュを捨てて場所を作る手前）、256MB ずつ `mem=` まで足す。前はページキャッシュを空けられるメモリに数えたので `mem_min=` から増えず、毎回 1.5GB のモデルと辞書を読む翻訳エンジンが、毎回ディスクから読み直していた。ホストはコミットの残りが少なければ断る |
| 0046 | 処理方法を共有するタスク（CLONE_SIGHAND で CLONE_THREAD なし。CLONE_VM と CLONE_SIGHAND の clone の子）の execve で、処理方法を自分だけのものにする（`arch/lkl/kernel/exec.c` の `exec_unshare_sighand`、`fs/exec.c` の `unshare_sighand` と同じ）。ホストタスクの execve はアプリケーションが行い（0026）、ハンドラを rt_sigaction で既定に戻すが、`unshare(CLONE_SIGHAND)` は共有中の表を断るので、戻すと相手のプロセスのハンドラまで既定に戻り、相手が次のシグナルで死んでいた。execve がもう失敗しない所で呼ぶ `LKL_EXEC_CREDS_DONE`（ハンドラを戻す前）で切り離す |
| 0047 | モジュールのためのエクスポート。arch/lkl のヘッダのインライン関数とマクロが使う `lkl_ops`、`memory_start`（`__pa()`）、`empty_zero_page`（`ZERO_PAGE()`）、`arch_local_save_flags()` と `arch_local_irq_restore()`（`local_irq_save()` など）、Windows のホストでは 4KB を超えるフレームのスタックの確かめ（`___chkstk_ms`。libgcc）をエクスポートする。0028 の `__KSYMTAB_IN_C` をカーネルのオブジェクトだけ（`KBUILD_CFLAGS_KERNEL`）にする: モジュールにも効いていて、モジュールのエクスポートが modpost の読まない C の ksymtab になり、別のモジュールから使えなかった（OpenZFS の zfs.ko から spl.ko）。モジュールは ELF なので、ふつうの `.export_symbol` のままにする |
| 0048 | x86-64 のホストで、CPU の機能を `<asm/cpufeature.h>` で答える（`boot_cpu_has()`、`cpu_feature_enabled()`、`static_cpu_has_bug()`、`X86_FEATURE_*`。番号と名前は x86 と同じ）。`setup_arch()` で CPUID から `boot_cpu_data.x86_capability` を埋める（`arch/lkl/kernel/cpufeature.c`）。LKL はホストのユーザーモードで動くので、カーネルモード専用の XSAVES は立てず、AVX と AVX-512 は XCR0 でホストが状態を有効にしているときだけ立てる。x86 の SIMD のコードを持つ外部モジュール（OpenZFS など）が使う。外部モジュールの Kbuild には yadokari の `extmod.mk` が `CONFIG_X86` と `CONFIG_X86_64` を見せる |
| 0049 | モジュールに GOT を持たせる。モジュールは `-fpie` と hidden で、カーネルと自分を RIP 相対で指すが、ソースが default の可視性をはっきり付けたシンボル（OpenZFS のユーザーランドと共通の宣言）は、アドレスを取る所で GOT を通る（`R_X86_64_GOTPCREL`、`GOTPCRELX`、`REX_GOTPCRELX`）。arm64 や riscv の PLT や GOT と同じく、モジュールのリンカースクリプト（`asm/module.lds.h`）が空の `.got` 節を置き、`module_frob_arch_sections()` が GOT の再配置の数だけ欄を取り、`apply_relocate_add()` が欄にアドレスを入れて再配置をそこへ向ける。欄はモジュールのメモリの中にあり、モジュールと一緒に解放される |
| 0050 | syscall のユーザーメモリの読み書きをホストに任せられるようにする（ホスト操作 `user_copy`）。ydkproc は syscall の引数を形を知って写すが、引数の形をドライバしか知らない ioctl（外部モジュール。OpenZFS の `/dev/zfs` は `zfs_cmd_t` の中にさらにバッファのポインタがある）は写せず ENOTTY にしていた。そういう ioctl は ydkproc の番地のまま渡し、その間だけ `raw_copy_{from,to}_user()`、`__get_user_fn()`、`__put_user_fn()`、`__clear_user()` が `user_copy` を通る（ydkd が ydkproc のメモリを ReadProcessMemory / WriteProcessMemory で読み書きする）。それ以外は前と同じくその場の memcpy で、`UACCESS_MEMCPY` の代わりに arch/lkl が用意する |
| 0051 | トレーサーに、止まっているホストタスクのレジスタとメモリを見せる（gdb）。前はレジスタが syscall の停止の報告にしか無く、ほかの停止（シグナル、グループの停止、PTRACE_EVENT）では 0 が読め、gdb は 32 ビットのプログラムと取り違えた。止まっている間のレジスタと FP（FXSAVE）は、新しいホスト操作 `ptrace_state` でアプリ（ydkproc が持つ CONTEXT）から読み書きする。PTRACE_SINGLESTEP（ブレークポイントを越えるのに要る。前は `arch_has_single_step()` が無く -EIO）は `TIF_SINGLESTEP` を立て、`host_task_ptrace()` が `LKL_PTRACE_STEP` で知らせ、アプリが TF を立てて 1 命令の後にトラップを報告する。デバッグレジスタの POKEUSR は何もせず 0 を返していたのを、DR7 で有効にする書き込みだけ -EIO にする（ハードウェアのウォッチポイントは無いと分かる。何も有効にしない書き込みは、gdb が新しいスレッドごとにするので通す）。`LKL_PTRACE_SET_AUXV` は `/proc/<pid>/auxv`（PIE の読み込み先）、`LKL_PTRACE_MEM` は `/proc/<pid>/mem` の fd でそのプロセスのメモリを `ptrace_access` で読み書きする（MMU なしの `mem_rw()` はいつも EIO。権限は `mem_open()` が確かめてある） |
### 0006 の中身

ホスト操作 `struct lkl_hostsock_ops`（任意）と、それを使う AF_INET / AF_INET6 のソケットファミリーを足す
（`arch/lkl/kernel/hostsock.c`）。

- ホストが操作を与えると、late_initcall で PF_INET / PF_INET6 をカーネルの TCP/IP から引き継ぎ、ソケット 1 つを
  ホストのノンブロッキングのソケット 1 つで表す（TCP/IP スタック自体は残るので、ループバックや netlink、sysctl は
  そのまま）。fd と fork での共有、O_NONBLOCK、poll / select / epoll（EPOLLET も）、SO_RCVTIMEO / SO_SNDTIMEO、
  getsockopt(SOL_SOCKET)、SIGPIPE はカーネルが受け持つ。ホストの操作は待たない: 待つときはソケットを arm し、
  ホストが用意できたら割り込みを起こし、その処理が待ち行列を起こす。アドレス、オプション、フラグ、errno は Linux の
  形で渡し、ホストが直す
- ユーザーのバッファが 1 つ（send / recv / read / write、iovec が 1 つの sendmsg / recvmsg）なら、カーネルの
  バッファに写さずにそのままホストに渡す。MMU なしの kvmalloc は連続した kmalloc なので、呼ぶたびに最大 64KB
  （order 3〜4）を確保すると、ページキャッシュで細切れになったメモリでは失敗する。写しが要るとき（iovec が複数、
  カーネルのバッファ）は、ストリームは 16KB ずつ
- カーネルの網へはカーネルの TCP/IP で行く。まだ使っていない TCP / UDP のソケットが、カーネルの中のネットワーク
  （コンテナの bridge。ゲートウェイを通らない経路の先と、親のデバイスの無い仮想のインターフェース（TUN、WireGuard、
  bridge、veth）のゲートウェイを通る経路の先。VPN が 0.0.0.0/1 などを TUN の向こうのゲートウェイに向けるもの。経路は
  ソケットの mark、結び付けたインターフェース、持ち主で引くので、ポリシールーティングにも従う。`net = true` の eth0
  （virtio-net。親のデバイスがある）の既定の経路はホストのまま）の番地に connect するとき、カーネル自身の番地（loopback 以外の
  インターフェースの番地。TUN の番地、コンテナのブリッジの 172.17.0.1 など）に bind か connect するとき、まだ
  使っていない UDP のソケットがカーネルの網へ初めて sendto するときは、カーネルの TCP/IP のソケットに替える
  （Docker の `-p` の docker-proxy、stress-ng の tun）。カーネルの loopback 以外のインターフェースに `SO_BINDTODEVICE`
  （`SO_BINDTOIFINDEX`）した TCP / UDP のソケット（つないでいないもの。ホストで bind 済みなら同じ番地に bind し直す）と、
  カーネルのインターフェースの IPv6 のリンクローカルの番地に bind するソケットも替える（LXC と Waydroid の dnsmasq の
  DHCP）。替えるときは、ホストに付けた SOL_IP / SOL_IPV6 の int のオプション（IP_PKTINFO など）と SO_BROADCAST を
  引き継ぐ。ホストの番地はカーネルの loopback に載っていて、ホストに残す。
  UDP-Lite（IPPROTO_UDPLITE）はいつもカーネルの TCP/IP で作る（Windows に UDP-Lite は無い。届くのはカーネルの中
  だけ）
- インターフェース・経路・ARP の ioctl（SIOCGIFADDR、SIOCGIFNETMASK、SIOCSIFADDR、SIOCADDRT など）は、
  AF_INET は `inet_ioctl()`、AF_INET6 は `inet6_ioctl()` に渡す（カーネル自身のソケットと同じ）。ほかは
  dev_ioctl() に回る
- IP_TOS と IPV6_TCLASS は、ホストが断っても成功にする（Windows は管理者にしか許さない。Linux は誰でもよい。dnsmasq は
  DHCP のソケットに IP_TOS を付け、失敗すると起動しない）
- SOCK_RAW はカーネルの TCP/IP で作る（ホストは raw を使わせない）。届くのはカーネルのネットワーク（lo、net = true の eth0、
  ブリッジ、トンネル）だけ。iptables（raw のソケットの netfilter のソケットオプションだけを使う）や、カーネルの
  インターフェースの DHCP のデーモンにはこれで足りる。ping は先に ICMP のデータグラムのソケットを使うので、ホストに届く。
  busybox の ping は root だと raw を先に使うので、net = true でなければ外に届かない
- TCP / UDP を `ip_unprivileged_port_start` より下のポートに bind するときは、ネットワークの名前空間の user 名前空間
  での CAP_NET_BIND_SERVICE を求める（無ければ EACCES。`__inet_bind()` / `__inet6_bind()` と同じ）。アドレスが
  ソケットの種類のもので長さが足りるときだけ調べる。ICMP のソケットの bind は識別子なので調べない
- TCP の作法に合わせる。MSG_OOB の受け取りで、ホストが EAGAIN（緊急データが無い）を返したら、待たずに EINVAL
  （`tcp_recv_urg()` は待たない）。MSG_ERRQUEUE は、ホストにエラーのキューが無いので、空のキューと同じく待たずに
  EAGAIN。自分の shutdown をホストは準備のできた知らせにしないので、`sk_shutdown` に覚え、`tcp_poll()` /
  `datagram_poll()` と同じく RCV_SHUTDOWN なら EPOLLIN・EPOLLRDNORM・EPOLLRDHUP、両方なら EPOLLHUP を返し、待っている
  タスクを起こす。読む側を閉じたストリームの受け取りはファイルの終わり（0）
- 長さ 0 の受け取り: ストリームはすぐ 0 を返す（Linux の TCP は、受け取ったデータが無ければ来るまで待つか EAGAIN。違う所）。データグラムはバッファ無しでホストに渡し、送り元の番地と制御データだけを
  返す（pasta は iovec 無しの `MSG_PEEK` で、次のデータグラムの送り元と IP_PKTINFO を見る）
- IP_PKTINFO / IPV6_RECVPKTINFO: setsockopt を覚え、受け取ったデータグラムの宛先の番地をホストの操作 `recv_dst` で聞いて、
  `in_pktinfo`（ipi_ifindex は 0）か `in6_pktinfo`（IPv4 の番地は v4-mapped）の制御データにする。`recv_dst` は
  `recv_ttl` の前に置く（0007 の文脈を変えない）

### 0026 の中身

アプリケーションはホストタスクのプログラムを自分で読み込むので、その execve は `fs/exec.c` を通らない。カーネルに
しかできない段を syscall にする（`arch/lkl/kernel/exec.c`）。

- `host_task_exec_creds(filename, fd, flags)`: 資格情報の計算（setuid / setgid、ファイルの capability、nosuid、
  no_new_privs、権限の無いトレーサー）と確定。filename が NULL なら fd のファイル（`fget_raw()` なので O_PATH の fd
  も）で計算する（fexecve の名前は `/proc/self/fd/N` しか無く、/proc の無い所ではたどれない。nvidia-cdi-hook）。
  fd -1 なら `host_task_exec_file()` で持たせたプログラムで計算する。確定するときに、前の資格情報の写し（と、secure
  な exec が消す pdeath_signal）を thread_info に持つ。アプリケーションは、新しいプログラムを動かす用意がまだ失敗
  しうるので、失敗したら `LKL_EXEC_CREDS_REVERT` で写しを確定し直し、もう失敗しない所で `LKL_EXEC_CREDS_DONE` で
  捨てる（前は、setuid root のプログラムへの execve を後から失敗させると、元のプログラムが root のまま続けられた）。
  呼んだタスクの fs_struct（root と作業ディレクトリ）をほかのプロセスのタスクが共有していれば（CLONE_FS の子）、
  `check_unsafe_exec()` と同じく `LSM_UNSAFE_SHARE` を立てる。プロセスのスレッドは数えない。`fs->in_exec` は立てない
  （ほかのスレッドはアプリケーションが execve の後半で終わらせるので、それまではほかのスレッドが CLONE_FS の子を
  作れる）
- プロセスごとの mm と dumpable: `kernel_thread()` は CLONE_VM を必ず足すので、全部のプロセスが init の mm を 1 つ
  共有していた。dumpable は mm にあるので、どれか 1 つのプロセスが uid を変えると全部が dumpable でなくなり、一般
  ユーザーは `unshare(CLONE_NEWUSER)` の後に自分の /proc/self/uid_map を書けず（`unshare -r`、bubblewrap、Firefox と
  Chromium のサンドボックス）、自分のプロセスを ptrace できなかった。`clone_host_task()` は新しいプロセス
  （CLONE_THREAD も、CLONE_VM が要る CLONE_SIGHAND も無いもの）に、fork と同じく元のタスクの mm の写しを持たせる
  （MMU が無いので写す写像は無い）。スレッドは共有する。memcg の持ち主（`mm->owner`）もプロセスごとになり、コンテナの
  メモリの上限がページキャッシュも数える（Linux と同じ）。OOM killer は、相手と mm を共有するプロセスだけを殺す。
  `host_task_exec_creds()` は `begin_new_exec()` と `would_dump()` と同じく、新しい資格情報を確定する前の資格情報で
  dumpable を決め、読めないプログラムかインタプリタなら dumpable にしない。`LKL_EXEC_CREDS_REVERT` で前の値に戻す。
  `LKL_EXEC_CREDS_DONE` で `mm->user_ns` を呼んだ側のユーザー名前空間にする（`begin_new_exec()` が新しい mm に付けるのと
  同じ）。ptrace と、dumpable でないプロセスの /proc の持ち主は、この名前空間の権限で決まる。前は execve で変えず、rootless の
  コンテナの runc が、dumpable でない子の `/proc/<pid>/ns/mnt` を開けなかった（Podman の pasta / slirp4netns の形）。
  読めないプログラムかインタプリタなら、`would_dump()` と同じく、ファイルの持ち主と組を写している親の名前空間まで上る
  （creds の段で thread_info の `exec_user_ns` に覚え、DONE で付ける）
- `host_task_exec_file(op, …)`: execve の実行ファイルをカーネルが持つ。`LKL_EXEC_FILE_OPEN` は execveat と同じく
  `do_open_execat()` で開き（そのため `fs/exec.c` の `do_open_execat()` を static でなくする）、execve の残りの間、
  呼んだタスクの thread_info に持つ（スクリプトとそのインタプリタは置き換わる）。`LKL_EXEC_FILE_INTERP` は ELF の
  インタプリタ（PT_INTERP）を同じく開いてプログラムと一緒に持つ（`load_elf_binary()` の `open_exec()` と同じく実行の
  権限だけで開ける）。`LKL_EXEC_FILE_READ` はカーネルが動かすプログラムを読むのと同じく読む（ほかのスレッドが実行
  だけ許されたファイルを読める fd を作らない）。`LKL_EXEC_FILE_FD` と `LKL_EXEC_FILE_INTERP_FD` は読み込むための fd を
  作り（ほかのタスクが fd の表を使わなくなってから。インタプリタはそこで手放す）、`LKL_EXEC_FILE_PATH` は
  /proc/<pid>/exe と同じパスを返す。持っている間は、execve と同じく書くために開けない（ETXTBSY。0025）ので、手放す
  ときは `do_close_execat()` と同じく `allow_write_access()` してから `fput()` する。`LKL_EXEC_CREDS_DONE` は
  `begin_new_exec()` のこの段と同じく、持たせたプログラムをプロセスの実行ファイルにし（`replace_mm_exe_file()`）、
  PF_FORKNOEXEC を落とし（exec した子への setpgid() が -EACCES になる）、self_exec_id を進める。
  `LKL_EXEC_CREDS_REVERT`、次のプログラム、タスクの終わりで閉じる。fork は mm を写す（`dup_mm_exe_file()`）ので、
  子は親の実行ファイルを受け継ぐ。前は /proc/<pid>/exe が無く、実行だけ許されたプログラムやインタプリタは動かず、
  fd で動かしたプログラムは /proc の無い所でたどれなかった
- `host_task_exec_leader()`: リーダーでないスレッドが exec したとき、ほかのスレッドが終わった後に、そのスレッドが
  前のリーダー（ゾンビ）の tid を引き継ぐ（`de_thread()` の後半と同じ: `exchange_tids`、TGID / PGID / SID の
  `transfer_pid`、親の子の一覧の置き換え、前のリーダーの `release_task`）。前はリーダーがゾンビのまま残り、新しい
  プログラムが tid ≠ pid で動き続け、`/proc/self` がゾンビのリーダーを指して `ns/*`、`fd/N`、`exe`、`cwd`、`root`、
  `mountinfo` が ENOENT だった（Go のラッパーから exec した runc が cgroup の名前空間を作れない）。ほかのスレッドが
  残っているか、リーダーがまだゾンビでなければ -EBUSY（アプリケーションが終わらせてやり直す）、スレッドグループが
  終わるところなら -EAGAIN。boot テストの `host_task_exec_leader`

### 前の番号

49 本を 27 本にまとめて番号を振り直した。internal/history の記録と、yadokari のコミットのメッセージは前の番号を使う。
0042 は外したもの（一般ユーザーが作ったユーザー名前空間から netfilter と tc を変えさせないもの。互換性を優先した。
[docs/security.md](../../docs/security.md)）で、今のパッチには無い。

| 前 | 今 | 前 | 今 | 前 | 今 | 前 | 今 |
|---|---|---|---|---|---|---|---|
| 0001 | 0001 | 0014 | 0006 | 0027 | 0017 | 0040 | 0006 |
| 0002 | 0002 | 0015 | 0011 | 0028 | 0018 | 0041 | 0006 |
| 0003 | 0003 | 0016 | 0012 | 0029 | 0019 | 0042 | （無い） |
| 0004 | 0001 | 0017 | 0012 | 0030 | 0020 | 0043 | 0026 |
| 0005 | 0004 | 0018 | 0006 | 0031 | 0021 | 0044 | 0024 |
| 0006 | 0005 | 0019 | 0013 | 0032 | 0026 | 0045 | 0020 |
| 0007 | 0006 | 0020 | 0006 | 0033 | 0026 | 0046 | 0026 |
| 0008 | 0015 | 0021 | 0013 | 0034 | 0026 | 0047 | 0025（`arch/lkl` の分は 0026） |
| 0009 | 0007 | 0022 | 0014 | 0035 | 0022 | 0048 | 0026 |
| 0010 | 0008 | 0023 | 0007 | 0036 | 0006 | 0049 | 0027 |
| 0011 | 0009 | 0024 | 0015 | 0037 | 0023 | 0050 | 0026 |
| 0012 | 0026 | 0025 | 0016 | 0038 | 0006 | | |
| 0013 | 0010 | 0026 | 0010 | 0039 | 0006 | | |

## 変更する場所

変更は `arch/lkl` と `tools/lkl`（boot テストの `tools/lkl/tests/boot.c` と、0014 と 0035 のホスト側のライブラリ）が中心。
ほかの場所への小さな変更は次のとおり。

| 場所 | パッチ |
|---|---|
| `net/ipv4/af_inet.c`、`net/ipv6/af_inet6.c` | 0006 |
| `fs/hostfs` | 0007、0021、0024 |
| `fs/ramfs`、`include/linux/ramfs.h` | 0010、0017 |
| `fs/proc`、`include/linux/proc_fs.h` | 0011、0033、0034（`fs/proc/array.c`） |
| `kernel/sched`（`deadline.c`、`loadavg.c`、`core.c` の `nr_running()`、`cputime.c`）、`include/linux/sched/stat.h`、`include/linux/sched/cputime.h` | 0031（`deadline.c`）、0033、0034 |
| `fs/open.c`、`include/linux/fs.h` | 0022 |
| `fs/exec.c`、`include/linux/fs.h` | 0025、0026（`include/linux/fs.h` は 0026 だけ） |
| `fs/binfmt_elf.c`、`fs/binfmt_elf_fdpic.c`、`fs/binfmt_misc.c`、`kernel/fork.c` | 0025 |
| `mm`（`oom_kill.c`、`memfd.c`、`shmem.c`）、`include/linux/shmem_fs.h` | 0010、0013 |
| `ipc/shm.c` | 0016 |
| `lib/strncpy_from_user.c`、`lib/strnlen_user.c` | 0015 |
| `kernel/signal.c`、`include/linux/sched/signal.h`、`arch/Kconfig` | 0018（`arch/Kconfig` は 0030、0033、0034 も） |
| `kernel/module/main.c`、`include/linux/moduleloader.h` | 0030 |
| `kernel/sched`（`features.h`、`core.c`） | 0019、0023 |
| `kernel/time/posix-cpu-timers.c` | 0012 |
| `include/linux/export.h`、`Makefile`、`scripts/Makefile.modpost`、`scripts/mod/Makefile` | 0028 |
| `mm/Makefile` | 0029 |
| `drivers/android`、`include/uapi/linux/android/binder.h` | 0037 |

## 直し方

`tools/build/lkl-build.sh` は作業木をいつも `LKL_COMMIT` + 全パッチの状態に戻すので、試しの変更もパッチにしてから
ビルドする。直すときは、`LKL_COMMIT` から作ったブランチにパッチを `git am` して、パッチ 1 つにつき 1 コミットの形で
直し、`git format-patch` で作り直す。

```bash
git worktree add -b work ../lkl-work "$(cat <yadokari>/LKL_COMMIT)"   # LKL のソースの木で
cd ../lkl-work && git am <yadokari>/patches/lkl/*.patch
# 直して、直すパッチのコミットに git commit --fixup=<そのコミット>、git rebase -i --autosquash
rm <yadokari>/patches/lkl/0*.patch   # 題が変わると名前も変わり、古いファイルが残って二重に当たる
git format-patch -o <yadokari>/patches/lkl "$(cat <yadokari>/LKL_COMMIT)"
```

新しいものは末尾に番号を足す。並べ替えたりまとめたりしたときは、全部を当てた後の木が前と同じか
（`git rev-parse HEAD^{tree}`）で確かめる。

`scripts/checkpatch.pl --no-tree` の指摘は、どのパッチにもある Signed-off-by が無いことと Co-Authored-By の書式、
新しいファイルの MAINTAINERS の確かめ、0025 と 0031 の上流のコミットの番号（浅い木に無い）のほかに、次のもの。

| パッチ | 指摘 |
|---|---|
| 0006、0014 | 100 桁を超える行 |
| 0011、0014、0024 | メッセージの 75 字を超える行 |
| 0012 | ファイルの末尾に改行が無い行 |
| 0016 | 流れを変えるマクロ、`S_IRUGO` |
| 0024 | ENOSYS |
| 0026 | `S_IXGRP` |
| 0027 | `BUG()` |
| 0028 | `export.h` のマクロの定義が EXPORT_SYMBOL の位置の規則に当たる（誤検出） |

## 上流に出すとき

1. 上流の最新に載せ直してから出す。0021、0025、0031 は上流の Linux からの持ち込みなので、載せ直せば要らなくなる
   ```bash
   git fetch origin master && git rebase origin/master
   ```
2. **Signed-off-by は自分で付ける**（DCO の宣言なので代わりには付けていない）
   ```bash
   git rebase --signoff origin/master
   ```
3. コミットメッセージ末尾の `Co-Authored-By: Claude ...` は、checkpatch が書式の警告を出す
   （`Co-authored-by:` が好ましい形）。AI の支援の書き方は上流の方針に合わせて直す
4. まとめた 0006 と 0026 は大きいので、出すときは上流の求めに合わせて分け直す
5. 上流は GitHub の pull request で受け付けている。CI (`.github/workflows/ci.yml`) で
   Linux / Windows / FreeBSD などのビルドと `make -C tools/lkl run-tests` が走る
