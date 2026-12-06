# Phase 3 の確認: 常駐の ydkd (ydkd serve) で nginx、redis、PostgreSQL を動かし、Windows からつなぐ。
# rootfs にサーバーが入っていること (tools/image/fetch-servers.sh の後で tools/image/mkrootfs.sh)。Python が要る。
# PostgreSQL のデータ (/var/lib/postgresql/16/main) が無ければ initdb する (1分ほどかかる)。
# 終了コードは NG の数。
param(
	[string]$Img = "$PSScriptRoot\..\..\build\rootfs.img",
	[string]$Name = "phase3test"
)
$ErrorActionPreference = 'Continue'
$bin = "$PSScriptRoot\..\..\build\host"
$ydk = "$bin\ydk.exe"
$tests = "$PSScriptRoot\..\..\tests\servers"
$tmp = [System.IO.Path]::GetTempPath()
$script:fails = 0
function Check($cond, $text) {
	if ($cond) { "ok   $text" } else { "NG   $text"; $script:fails++ }
}
# パイプラインの入力があれば ydk.exe の標準入力に渡す (関数の中では $input で受ける)
function L { $input | & $ydk -n $Name @args }

# 1. 常駐の ydkd
$log = Join-Path $tmp "ydkd-$Name.log"
$srv = Start-Process "$bin\ydkd.exe" -ArgumentList 'serve', '--name', $Name, '--log', "`"$log`"", "`"$Img`"" -NoNewWindow -PassThru
for ($i = 0; $i -lt 50 -and -not (Test-Path "\\.\pipe\ydkd-$Name"); $i++) { Start-Sleep -Milliseconds 100 }
$r = L uname -sm
Check ($r -eq 'Linux x86_64') "ydkd serve に ydk.exe でつながる ($r)"

# 2. nginx (worker 2 つ、sendfile、IPv6、LKL の中から外への proxy)
Get-Content "$tests\nginx-test.conf" | L sh -c "tr -d '\r' > /tmp/nginx-test.conf"
L sh -c 'mkdir -p /tmp/www && echo nginx-on-lkl > /tmp/www/index.html && dd if=/dev/urandom of=/tmp/www/big.bin bs=1M count=4 2>/dev/null && md5sum /tmp/www/big.bin > /tmp/www/big.md5'
L nginx -c /tmp/nginx-test.conf
Check ($LASTEXITCODE -eq 0) "nginx: 起動 (デーモン、master と worker 2 つ)"
Start-Sleep -Milliseconds 500
Check ((curl.exe -s http://127.0.0.1:18080/) -eq 'nginx-on-lkl') "nginx: Windows の curl から GET"
Check ((curl.exe -s -g 'http://[::1]:18080/') -eq 'nginx-on-lkl') "nginx: IPv6 (::1)"
$big = Join-Path $tmp 'lkl-big.bin'
curl.exe -s -o $big http://127.0.0.1:18080/big.bin
$md5 = (Get-FileHash $big -Algorithm MD5).Hash.ToLower()
$want = ((L cat /tmp/www/big.md5) -split ' ')[0]
Check ($md5 -eq $want) "nginx: 4MB のファイル (sendfile) が壊れずに届く"
Check ((curl.exe -s http://127.0.0.1:18080/proxy/) -eq 'nginx-on-lkl') "nginx: proxy_pass (LKL の中から connect)"
$urls = 1..100 | ForEach-Object { 'http://127.0.0.1:18080/' }
$t0 = Get-Date
$codes = curl.exe -s -o NUL -w '%{http_code}\n' @urls
$dt = ((Get-Date) - $t0).TotalMilliseconds / 100
Check (($codes | Where-Object { $_ -eq '200' }).Count -eq 100) ("nginx: keep-alive で 100 回 ({0:N1} ms/回)" -f $dt)
$jobs = 1..8 | ForEach-Object { Start-Job { param($n) (1..20 | ForEach-Object { curl.exe -s http://127.0.0.1:18080/ }) -join ',' } -ArgumentList $_ }
$res = $jobs | Wait-Job -Timeout 60 | Receive-Job
Check (($res | Where-Object { $_ -eq ((1..20 | ForEach-Object { 'nginx-on-lkl' }) -join ',') }).Count -eq 8) "nginx: 8 つ同時に 20 回ずつ"
L nginx -c /tmp/nginx-test.conf -s quit

# 3. redis
L redis-server --port 16379 --bind 127.0.0.1 --daemonize yes --dir /tmp --logfile /tmp/redis-test.log --save '""'
Check ($LASTEXITCODE -eq 0) "redis: 起動 (デーモン)"
Start-Sleep -Milliseconds 500
python "$tests\redis_test.py" 16379
$script:fails += $LASTEXITCODE
L redis-cli -p 16379 shutdown nosave | Out-Null

# 4. PostgreSQL (postgres ユーザーで)
L test -f /var/lib/postgresql/16/main/PG_VERSION
if ($LASTEXITCODE -ne 0) {
	"(initdb ...)"
	L -u postgres initdb -D /var/lib/postgresql/16/main --no-locale -E UTF8 --auth=trust | Out-Null
	Check ($LASTEXITCODE -eq 0) "pg: initdb"
}
L -u postgres pg_ctl -D /var/lib/postgresql/16/main -l /tmp/pg-test.log -o '-c listen_addresses=127.0.0.1 -c port=15432 -c jit=off' -w -t 120 start | Out-Null
Check ($LASTEXITCODE -eq 0) "pg: pg_ctl start"
python "$tests\pg_test.py" 15432
$script:fails += $LASTEXITCODE
$r = L -u postgres psql -p 15432 -tA -c 'select count(*) from t'
Check ($r -eq '10000') "pg: LKL の中の psql (Unix ソケット) ($r)"
L -u postgres pg_ctl -D /var/lib/postgresql/16/main -m fast -w stop | Out-Null
Check ($LASTEXITCODE -eq 0) "pg: pg_ctl stop"

# 5. 止める
L --shutdown | Out-Null
$stopped = $srv.WaitForExit(15000)
Check $stopped "ydkd: ydk --shutdown で止まる"
if (-not $stopped) { $srv.Kill() }
"`nNG $script:fails"
exit $script:fails
