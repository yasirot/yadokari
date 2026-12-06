#!/bin/bash
# Docker を空の状態から: containerd と dockerd を起動し、busybox を pull して bridge のコンテナで外に出る
# 注意: /var/lib/docker と /var/lib/containerd を消す。試験用のイメージ (build\ubuntu-test.img など) だけで使う
pkill dockerd; pkill containerd; sleep 3
rm -rf /var/lib/docker /var/lib/containerd /run/containerd /run/docker /var/run/docker.sock
setsid -f sh -c "containerd >/var/log/containerd.log 2>&1"
for i in $(seq 30); do grep -q "successfully booted" /var/log/containerd.log 2>/dev/null && break; sleep 1; done
setsid -f sh -c "dockerd >/var/log/dockerd.log 2>&1"
for i in $(seq 90); do docker info >/dev/null 2>&1 && break; sleep 1; done
docker info 2>&1 | grep -E "Server Version|Storage Driver" || { echo "dockerd が起動しない"; grep -vE "level=info" /var/log/dockerd.log | head -5; exit 1; }
timeout 180 docker pull -q busybox
timeout 90 docker run --rm busybox sh -c 'ls /bin | wc -l; ip route | head -1; wget -qO- -T 10 http://example.com | head -c 30; echo'
echo "rc=$?"
