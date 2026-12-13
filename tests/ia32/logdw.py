#!/usr/bin/env python3
# chroot の中の Android のログ (liblog が /dev/socket/logdw に送るもの) を受けて標準エラーに出す (logd の代わり)。
#   python3 logdw.py /tmp/aroot/dev/socket/logdw &
import os, socket, struct, sys
path = sys.argv[1]
os.makedirs(os.path.dirname(path), exist_ok=True)
try:
    os.unlink(path)
except FileNotFoundError:
    pass
s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
s.bind(path)
os.chmod(path, 0o666)
P = "??VDIWEFS"
while True:
    d = s.recv(65536)
    # android_log_header_t: id (1)、tid (2)、時刻 (8)。続いて優先度 (1)、タグ\0、本文\0
    if len(d) < 12:
        continue
    body = d[11:]
    pri = body[0]
    rest = body[1:].split(b"\0")
    tag = rest[0].decode(errors="replace") if rest else ""
    msg = rest[1].decode(errors="replace") if len(rest) > 1 else ""
    sys.stderr.write("%s/%s: %s\n" % (P[pri] if pri < len(P) else "?", tag, msg))
    sys.stderr.flush()