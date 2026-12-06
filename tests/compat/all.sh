#!/bin/bash
# Phase 5 の試験を順に動かす (LKL の中と WSL2 の chroot のどちらでも)。
#   all.sh 側の名前 (lkl / wsl) [試験...]     試験: gvisor python go stress (省けば全部)
# 結果はリポジトリの build/compat/<試験>/<側の名前>/
SIDE=${1:?lkl か wsl}
shift
TESTS=${*:-gvisor python go stress}
T=$(cd "$(dirname "$0")" && pwd)
B=$(cd "$T/../.." && pwd)/build/compat
J=${JOBS:-4}
for t in $TESTS; do
	echo "== $t ($SIDE) $(date '+%F %T')"
	case $t in
	gvisor) bash $T/gvisor-run.sh $B/gvisor/$SIDE . $J ;;
	python) bash $T/python-run.sh $B/python/$SIDE $J ;;
	go) bash $T/go-run.sh $B/go/$SIDE ;;
	stress) bash $T/stress-run.sh $B/stress/$SIDE ;;
	esac
done
echo "== 終わり $(date '+%F %T')"
