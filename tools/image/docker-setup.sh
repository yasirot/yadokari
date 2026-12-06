#!/bin/sh
# LKL の中で Docker Engine (Ubuntu の docker.io) を入れて設定する。root で、rootfs (ubuntu.img などのコピー) の
# 中で動かす:
#   ydkd ubuntu-test.img /bin/sh /mnt/c/path/to/yadokari/tools/image/docker-setup.sh
# 起動は service docker start。/etc/ydk.conf の [boot] command に書くので、ydkd serve が起動時に動かす:
#   ydkd serve --name docker --net --disk docker.img:/var/lib/docker ^
#     --pipe docker_engine=/var/run/docker.sock ubuntu-test.img
#
# - ネットワークは既定の bridge (docker0)。コンテナから外へは iptables の MASQUERADE で eth0 (ydkd --net の
#   libslirp) を通る。-p は docker-proxy が初期の名前空間でポートを開く (hostsock なので Windows のポート)
# - Windows からは名前付きパイプ //./pipe/docker_engine だけ。TCP の口 (2375) は認証が無いので開けない
# - daemon.json に hosts は書かない。systemd (/etc/ydk.conf の [boot] systemd = true) の docker.service は
#   -H fd:// (docker.socket) で起動し、hosts と両方あると dockerd が起動しない。init.d の方は -H を渡す
# - cgroup は v2 (ydkd が起動時に /sys/fs/cgroup にマウントする) を cgroupfs のドライバで使う (systemd を PID 1 に
#   しても同じ)
set -e
export DEBIAN_FRONTEND=noninteractive
apt-get update -q
apt-get install -y -q --no-install-recommends docker.io iptables iproute2 procps ca-certificates curl

mkdir -p /etc/docker
cat > /etc/docker/daemon.json <<'EOF'
{
  "storage-driver": "overlay2",
  "exec-opts": ["native.cgroupdriver=cgroupfs"],
  "ip6tables": false
}
EOF

# service docker start / stop / status。Ubuntu 24.04 の docker.io は systemd のユニットしか持たないので、init.d の
# スクリプトを置く (systemd が PID 1 でなければ service は /etc/init.d を動かす)
cat > /etc/init.d/docker <<'EOF'
#!/bin/sh
### BEGIN INIT INFO
# Provides:          docker
# Required-Start:    $remote_fs $syslog
# Required-Stop:     $remote_fs $syslog
# Default-Start:     2 3 4 5
# Default-Stop:      0 1 6
# Short-Description: Docker Engine
### END INIT INFO
# yadokari の tools/image/docker-setup.sh が置いた
. /lib/lsb/init-functions
DOCKERD=/usr/bin/dockerd
PIDFILE=/var/run/docker-ssd.pid
case "$1" in
start)
	log_daemon_msg "Starting Docker" "dockerd"
	sysctl -q -w net.ipv4.ip_forward=1
	rm -f /var/run/docker.pid
	start-stop-daemon --start --background --no-close --make-pidfile --pidfile $PIDFILE \
		--exec $DOCKERD -- -H unix:///var/run/docker.sock >> /var/log/dockerd.log 2>&1
	log_end_msg $?
	;;
stop)
	log_daemon_msg "Stopping Docker" "dockerd"
	start-stop-daemon --stop --pidfile $PIDFILE --retry 10 --remove-pidfile
	log_end_msg $?
	;;
restart|force-reload)
	"$0" stop
	"$0" start
	;;
status)
	status_of_proc -p $PIDFILE $DOCKERD docker
	;;
*)
	echo "使い方: service docker {start|stop|restart|status}"
	exit 1
	;;
esac
EOF
chmod 755 /etc/init.d/docker

# ydkd が起動時に読む /etc/ydk.conf (internal/history/usability.md) に service docker start を書く
if [ ! -e /etc/ydk.conf ]; then
	printf '# yadokari の設定 (WSL の /etc/wsl.conf に当たるもの)\n[boot]\ncommand = service docker start\n' > /etc/ydk.conf
elif ! grep -q 'service docker start' /etc/ydk.conf; then
	echo "/etc/ydk.conf の [boot] command に service docker start を足してください" >&2
fi
# 前の形 (ydkd serve --boot /usr/local/sbin/ydk-dockerd) を使っている ydk.conf のために残す
cat > /usr/local/sbin/ydk-dockerd <<'EOF'
#!/bin/sh
exec service docker start
EOF
chmod 755 /usr/local/sbin/ydk-dockerd
echo "Docker を入れました: $(dockerd --version)"
