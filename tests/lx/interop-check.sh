#!/bin/bash
# interop (src/lx/interop.c、src/ydkd/interop.c) の試験。ydkd の中で動かす (tests/lx/interop-check.ps1 が呼ぶ)。
#   bash interop-check.sh <hostfs の作業フォルダー (/mnt/x/...)>
# 作業フォルダーには interop-check.ps1 が args.ps1 (作業フォルダーと引数を 1 行ずつ出す) を置いておく
set -u
W=$1
S=/mnt/c/Windows/System32
CMD=$S/cmd.exe
PS=$S/WindowsPowerShell/v1.0/powershell.exe
bad=0
ok() { printf 'ok   %s\n' "$1"; }
ng() { printf 'NG   %s\n' "$1"; bad=$((bad + 1)); }
eq() { # 説明 得たもの 期待
	if [ "$2" = "$3" ]; then ok "$1"; else ng "$1: [$2] (期待 [$3])"; fi
}
# 固まったときに止める (timeout は SIGTERM を送る。それも試すことになる)
T="timeout 60"
# args.ps1 で、作業フォルダーと引数を受け取ったとおりに出す (改行は CRLF なので落とす)
args() { $T "$PS" -NoProfile -ExecutionPolicy Bypass -File "$(ydkpath -w "$W/args.ps1")" "$@" | tr -d '\r'; }

# 終了コードと標準出力
eq "標準出力" "$($T $CMD /c echo hello | tr -d '\r')" hello
$T $CMD /c exit 7; eq "終了コード 7" $? 7
$T $CMD /c exit 300; eq "終了コード 300 は下の 8 ビット (44)" $? 44
$T $CMD /c exit 0; eq "終了コード 0" $? 0
eq "シェルの && と ||" "$($T $CMD /c exit 1 && echo a || echo b)" b

# 標準エラーは標準出力と別に届く
o=$($T $CMD /c "echo out & echo err 1>&2" 2>/dev/null | tr -d '\r ')
eq "標準出力だけ (標準エラーは捨てた)" "$o" out
o=$($T $CMD /c "echo out & echo err 1>&2" 2>&1 >/dev/null | tr -d '\r ')
eq "標準エラーだけ" "$o" err

# 作業フォルダー: Windows から見えるところはそのまま、見えなければユーザーのフォルダー
mkdir -p "$W/日本 語"
eq "作業フォルダー (hostfs)" "$(cd "$W" && args | head -1)" "cwd=$(ydkpath -w "$W")"
eq "作業フォルダー (日本語と空白)" "$(cd "$W/日本 語" && args | head -1)" "cwd=$(ydkpath -w "$W/日本 語")"
o=$(cd /tmp && args | head -1)
case $o in cwd=?:\\Users\\*) ok "作業フォルダーが Windows から見えなければユーザーのフォルダー ($o)" ;; *) ng "作業フォルダー (/tmp): $o" ;; esac

# 引数: Windows の C の実行時ライブラリ (CommandLineToArgvW) が同じ値に戻せること
want=$(printf '[%s]\n' 'a b' '' 'q"x' 'back\' 'back\\' 'a\"b' '\\srv\share' 'tab	x' '日本語' '%PATH%' '^&|<>' "it's")
got=$(cd "$W" && args 'a b' '' 'q"x' 'back\' 'back\\' 'a\"b' '\\srv\share' 'tab	x' '日本語' '%PATH%' '^&|<>' "it's" | tail -n +2)
eq "引数 (空白、空、\"、\\、日本語、%、^&|<>)" "$got" "$want"

# 標準入力: 終わりが届く。大きくても欠けない
eq "標準入力の終わり" "$(printf 'abc\nxyz\n' | $T $S/findstr.exe b | tr -d '\r')" abc
eq "標準入力 20 万行" "$(seq 1 200000 | $T $S/findstr.exe /r '^' | wc -l)" 200000
eq "標準出力 20 万行" "$($T "$PS" -NoProfile -Command '1..200000' | wc -l)" 200000
eq "標準入力を読まないプログラム" "$(seq 1 200000 | $T $CMD /c exit 3; echo $?)" 3

# 標準出力を早く閉じる: SIGPIPE で中継が終わる (Windows のプロセスを待たない)
s=$(date +%s)
$T $S/PING.EXE -n 20 127.0.0.1 | head -1 >/dev/null
e=$(($(date +%s) - s))
[ $e -lt 10 ] && ok "読む側が先に終わっても待たない (${e} 秒)" || ng "読む側が先に終わったのに ${e} 秒待った"

# 孫が標準出力を持ち続けても、Windows のプロセスが終わったら戻る
s=$(date +%s)
$T $CMD /c "start /b $(ydkpath -w $S/PING.EXE) -n 15 127.0.0.1 >nul" >/dev/null
e=$(($(date +%s) - s))
[ $e -lt 10 ] && ok "孫が残っても戻る (${e} 秒)" || ng "孫が残ったら ${e} 秒待った"

# シグナル: SIGTERM と SIGHUP はジョブごと終わらせ (窓が無いとき)、中継も同じシグナルで終わる。SIGINT はジョブを
# 終わらせる (パイプのとき)。バックグラウンドのジョブは SIGINT を無視するので set -m で
set -m
for sig in TERM HUP INT; do
	s=$(date +%s)
	$S/PING.EXE -n 30 127.0.0.1 >/dev/null &
	p=$!
	sleep 2
	kill -$sig $p
	wait $p
	rc=$?
	e=$(($(date +%s) - s))
	n=$(kill -l $sig)
	[ $rc -eq $((128 + n)) ] && [ $e -lt 10 ] && ok "SIG$sig で終わる (rc $rc、${e} 秒)" || ng "SIG$sig: rc $rc、${e} 秒"
done
set +m
# 無視されているシグナルは無視のまま (nohup)
s=$(date +%s)
nohup $S/PING.EXE -n 4 127.0.0.1 >/dev/null 2>&1 &
p=$!
sleep 1
kill -HUP $p
wait $p
rc=$?
[ $rc -eq 0 ] && ok "nohup の SIGHUP は無視" || ng "nohup の SIGHUP: rc $rc"
# 標準入力が閉じているとき (ydk.exe の標準入力が NUL のセッションなど): 中継の signalfd が fd 0 に入って固まらない
set -m
s=$(date +%s)
$S/PING.EXE -n 30 127.0.0.1 >/dev/null <&- &
p=$!
(sleep 20; kill -9 $p 2>/dev/null) &
g=$!
sleep 2
kill -TERM $p
wait $p
rc=$?
kill $g 2>/dev/null
set +m
e=$(($(date +%s) - s))
[ $rc -eq 143 ] && [ $e -lt 10 ] && ok "標準入力が閉じていても SIGTERM で終わる (${e} 秒)" || ng "標準入力が閉じているとき: rc $rc、${e} 秒"

# 疑似端末 (script) の中: 疑似コンソール (ConPTY) で動かす。出力と終了コード、大きさ。
# 端末がカーソルの位置の問い合わせ (ESC[6n) に答えないとき (script の後ろが /dev/null) と、答えるとき (中継の問い合わせと
# 疑似コンソールの問い合わせに 1 つずつ)
SZ="stty cols 100 rows 30; $PS -NoProfile -Command '\$h=\$Host.UI.RawUI.WindowSize; \"size=\$(\$h.Width)x\$(\$h.Height)\"; exit 5'"
for answer in no yes; do
	s=$(date +%s)
	if [ $answer = no ]; then
		$T script -qec "$SZ" /dev/null </dev/null >"$W/pty.out"
		rc=$?
	else
		(sleep 0.5; printf '\033[3;1R'; sleep 1.5; printf '\033[3;1R'; sleep 5) | $T script -qec "$SZ" /dev/null >"$W/pty.out"
		rc=${PIPESTATUS[1]}
	fi
	o=$(tr -d '\r' <"$W/pty.out" | grep -ao 'size=[0-9x]*')
	e=$(($(date +%s) - s))
	# ESC[6n の数: 中継の問い合わせと、答えたときだけ疑似コンソール (カーソルの位置を引き継ぐ) の問い合わせ
	q=$(grep -ao $'\033\\[6n' "$W/pty.out" | wc -l)
	eq "疑似コンソール (端末が答える: $answer) の問い合わせの数" "$q" $([ $answer = yes ] && echo 2 || echo 1)
	eq "疑似コンソール (端末が答える: $answer) で端末の大きさが伝わる" "$o" size=100x30
	eq "疑似コンソール (端末が答える: $answer) の終了コード (${e} 秒)" "$rc" 5
done
# 対話のシェルのバックグラウンドのジョブ (標準入力と標準出力が端末): パイプで動き、止まらない (SIGTTOU、SIGTTIN)
o=$($T script -qec "bash --norc -ic '$S/PING.EXE -n 2 127.0.0.1 & wait \$!; echo bgrc=\$?'" /dev/null </dev/null | tr -d '\r')
case $o in *bgrc=0*) ok "バックグラウンドのジョブが終わる" ;; *) ng "バックグラウンドのジョブ: $(printf '%s' "$o" | tail -3)" ;; esac
# 制御端末でない端末 (setsid の下): ジョブ制御が効かないので前面とみなし、標準入力を渡す (コンソールの終わりは Ctrl-Z と Enter)
(sleep 1; printf 'abc\r'; sleep 1; printf '\032\r'; sleep 3) | $T script -qec "setsid -w $S/findstr.exe b" /dev/null >"$W/pty.out"
rc=${PIPESTATUS[1]}
# abc はコンソールのエコーと findstr の出力の 2 つ (疑似コンソールの出力なので、同じ行に制御の列が付く)
n=$(grep -ao abc "$W/pty.out" | wc -l)
[ $rc -eq 0 ] && [ "$n" -ge 2 ] && ok "制御端末でない端末から標準入力を読む" || ng "制御端末でない端末: rc $rc、abc の行 $n"

# Windows の PATH を PATH の最後に足す (WSL の appendWindowsPath)。interop-check.ps1 は Windows の PATH の頭に、
# 作業フォルダーの pathdir を 2 通り (" で囲む、\ で終わる)、無いフォルダー nope、展開していない %YDK_NOPE% を足しておく
eq "Windows の PATH から cmd.exe が見つかる" "$(cmd.exe /c exit 3; echo $?)" 3
n=$(printf '%s' ":$PATH:" | grep -o ":$W/pathdir:" | wc -l)
eq "Windows の PATH の同じフォルダーは 1 つ (\" で囲む、\\ で終わる)" "$n" 1
case ":$PATH:" in *":$W/nope:"* | *%*) ng "無いフォルダーと %..% は足さない: $PATH" ;; *) ok "無いフォルダーと %..% は足さない" ;; esac
case ":$PATH:" in *":/usr/lib/wsl/lib:"*"/mnt/"*) ok "Linux の PATH の後ろに足す" ;; *) ng "足す位置: $PATH" ;; esac
n=$(bash -lc 'printf "%s" ":$PATH:"' | grep -o ":$W/pathdir:" | wc -l)
eq "ログインシェルでも 1 つ (/etc/profile.d/ydk-wsl-path.sh)" "$n" 1

# アプリ実行エイリアス (WindowsApps の 0 バイトの、読めない .exe。server.c の app_alias)。interop-check.ps1 が alias.txt に
# パスと種類 (pwsh か winget) を書く。pwsh は Store のパッケージのアプリで、ジョブに入れられない (interop.c の interop_spawn)
{ read -r AL; read -r AK; } <"$W/alias.txt"
if [ -z "$AL" ]; then
	echo "skip アプリ実行エイリアス (pwsh.exe も winget.exe も無い)"
elif [ "$AK" = winget ]; then
	$T "$AL" --version >/dev/null; eq "アプリ実行エイリアス (winget.exe --version)" $? 0
else
	$T "$AL" -NoProfile -Command 'exit 9'; eq "アプリ実行エイリアス (pwsh.exe) の終了コード" $? 9
	eq "アプリ実行エイリアスの標準入出力" "$(echo hello | $T "$AL" -NoProfile -Command '$input | % { "got:$_" }' | tr -d '\r')" got:hello
	set -m
	s=$(date +%s)
	"$AL" -NoProfile -Command 'Start-Sleep 30' &
	p=$!
	(sleep 25; kill -9 $p 2>/dev/null) &
	g=$!
	sleep 4
	kill -TERM $p
	wait $p
	rc=$?
	kill $g 2>/dev/null
	set +m
	e=$(($(date +%s) - s))
	[ $rc -eq 143 ] && [ $e -lt 15 ] && ok "ジョブに入れられないもの (パッケージのアプリ) も SIGTERM で終わる (${e} 秒)" || ng "パッケージのアプリの SIGTERM: rc $rc、${e} 秒"
fi
if [ -n "$AL" ] && command -v setpriv >/dev/null; then
	setpriv --reuid=65534 --regid=65534 --clear-groups "$AL" --version >/dev/null 2>&1
	eq "実行の権限の無いユーザーはエイリアスを動かせない (126)" $? 126
fi

# WSLENV (Linux から Windows へ。WSL2 と同じ形): /p と /l はパスを変換、/u は渡さない、/w は渡す、無いものと空のものは
# 渡さない、WSLENV そのものも渡す。Windows から見えないパスはそのまま (WSL2 は \\wsl.localhost\...)。名前は大文字小文字を
# 区別せずに ydkd の値を置き換える (username と USERNAME)
WE="A/p:B/p:C/p:D/l:E:F:G/w:H/u:I/up:UNSET:username"
o=$(A="$W" B=/tmp C=rel/dir D="$W::$W/pathdir" E= F='plain text' G=x H=y I=z username=zz WSLENV="$WE" \
	$T $CMD /c set | tr -d '\r' | grep -iE '^(A|B|C|D|E|F|G|H|I|UNSET|USERNAME|WSLENV)=' | LC_ALL=C sort)
want=$(printf '%s\n' "A=$(ydkpath -w "$W")" B=/tmp 'C=rel\dir' "D=$(ydkpath -w "$W");$(ydkpath -w "$W/pathdir")" 'F=plain text' G=x \
	"WSLENV=$WE" username=zz | LC_ALL=C sort)
eq "WSLENV (Linux から Windows へ)" "$o" "$want"
o=$(unset WSLENV; F=plain $T $CMD /c set | tr -d '\r' | grep -cE '^F=')
eq "WSLENV が無ければ渡さない" "$o" 0

# 動かせないもの
printf 'MZ not a program' > "$W/bad.exe"
chmod +x "$W/bad.exe"
o=$("$W/bad.exe" 2>&1)
rc=$?
# Windows のエラーは版によって 193 か 216
case $o in *"Windows のエラー"*) [ $rc -eq 126 ] && ok "MZ だが .exe でない (rc 126: $o)" || ng "MZ だが .exe でない: rc $rc" ;; *) ng "MZ だが .exe でない: $o" ;; esac
/usr/lib/ydk/interop /bin/ls 2>/dev/null
eq "Windows から見えない .exe は 126" $? 126

[ $bad -eq 0 ] && echo "全部 ok" || echo "失敗 $bad"
exit $bad
