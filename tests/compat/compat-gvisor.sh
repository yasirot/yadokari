#!/bin/bash
# gVisor の syscall テスト (test/syscalls/linux) をビルドし、build/compat/gvisor.tar にまとめる (Phase 5a)。
# WSL2 の root で動かす (bazel が要る。tests/compat/compat-gvisor.sh を tr -d '\r' で流す):
#   wsl -d <ディストリ> -u root -- bash -c 'export YDK_REPO=/mnt/c/path/to/yadokari; tr -d "\r" < $YDK_REPO/tests/compat/compat-gvisor.sh | bash'
# (YDK_REPO はリポジトリの WSL から見たパス。標準入力で流すので、スクリプトの場所からは求められない)
# tar の中は /opt/compat/gvisor/ 以下。テストは bin/、補助のプログラムは runfiles/_main/... (RUNFILES_DIR で渡す)。
# 試験は tests/compat/gvisor-run.sh。
set -e
SRC=${GVISOR_SRC:-/root/p5/gvisor}
OUT=${OUT:-${YDK_REPO:?YDK_REPO にリポジトリのパスを入れる (例 /mnt/c/path/to/yadokari)}/build/compat/gvisor.tar}
if [ ! -d "$SRC" ]; then
	git clone --depth 1 https://github.com/google/gvisor.git "$SRC"
fi
cd "$SRC"
# sticky.cc は Ubuntu の _FORTIFY_SOURCE で openat の引数の数がエラーになる
bazel build -c opt --keep_going \
	--per_file_copt=test/syscalls/linux/sticky.cc@-U_FORTIFY_SOURCE \
	//test/syscalls/linux:all //test/syscalls/linux/rseq:all //test/cmd/test_app || true
# bazel-bin には最後のビルドの出力しか残らないので、ビルドは1回にまとめる。test_app (Go) は別の構成の
# ディレクトリに置かれることがあるので bazel-out から探す
app=$(find -L bazel-out/ -path '*/test/cmd/test_app/test_app_/test_app' -type f 2>/dev/null | head -1)

stage=$(mktemp -d)
d=$stage/opt/compat/gvisor
mkdir -p $d/bin $d/runfiles/_main/test/syscalls/linux/rseq $d/runfiles/_main/test/cmd/test_app
bb=bazel-bin/test/syscalls/linux
for f in $bb/*_test; do
	[ -f "$f" ] && [ -x "$f" ] && cp -L "$f" $d/bin/
done
for h in exec_assert_closed_workload exec_basic_workload exec_check_creds exec_etxtbsy_workload \
	exec_proc_exe_workload exec_state_workload exit_script priority_execve sigaltstack_check; do
	cp -L $bb/$h $d/runfiles/_main/test/syscalls/linux/ || echo "無い: $h"
done
cp -L $bb/rseq/rseq $d/runfiles/_main/test/syscalls/linux/rseq/ || echo "無い: rseq"
cp -L "$app" $d/runfiles/_main/test/cmd/test_app/test_app || echo "無い: test_app"
git log -1 --format='%H %cd' > $d/VERSION
mkdir -p "$(dirname "$OUT")"
tar -C $stage -cf "$OUT" opt
rm -rf $stage
echo "できた: $OUT ($(tar -tf "$OUT" | grep -c '_test$') 本)"
