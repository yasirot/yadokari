#!/usr/bin/env python3
# 同じ listen に n 回つないで受け付ける (分けたときは受け付けを broker が行う)
import socket, sys
n = int(sys.argv[1]) if len(sys.argv) > 1 else 200
l = socket.socket()
l.bind(("127.0.0.1", 0))
l.listen(16)
p = l.getsockname()[1]
ok = 0
for i in range(n):
    c = socket.create_connection(("127.0.0.1", p))
    a, _ = l.accept()
    c.send(b"x")
    if a.recv(1) == b"x":
        ok += 1
    a.close()
    c.close()
print("accepted", ok, "of", n)
