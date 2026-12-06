#!/bin/bash
# Linux のプロセスから Windows の 127.0.0.1:3390 (RDP の中継) につなぐ。broker が断れば、すぐ閉じられる (recv が 0)
for u in root nobody; do
	setpriv --reuid=$(id -u $u) --regid=$(id -g $u) --clear-groups python3 - "$u" <<'EOF'
import socket, sys, time
t = time.time()
try:
    s = socket.create_connection(("127.0.0.1", 3390), 5)
    s.settimeout(10)
    s.send(bytes.fromhex("030000130ee000000000000100080003000000"))
    d = s.recv(100)
    print(sys.argv[1], "recv", len(d), "bytes after %.1fs" % (time.time() - t))
except Exception as e:
    print(sys.argv[1], "error", e, "after %.1fs" % (time.time() - t))
EOF
done
