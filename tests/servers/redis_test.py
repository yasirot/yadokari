"""Windows から LKL の上の redis につなぐ確認 (Phase 3。tests/servers/phase3-servers.ps1 が動かす)。
RESP を直接話す (redis-cli が要らないように)。使い方: python redis_test.py ポート"""
import socket, sys, time

fails = 0
def check(cond, text):
    global fails
    print(("ok   " if cond else "NG   ") + text, flush=True)
    fails += 0 if cond else 1

buf = b""
def readline(s):
    global buf
    while b"\r\n" not in buf:
        d = s.recv(65536)
        if not d:
            raise EOFError
        buf += d
    line, buf = buf.split(b"\r\n", 1)
    return line

def readn(s, n):
    global buf
    while len(buf) < n + 2:
        buf += s.recv(65536)
    d, buf = buf[:n], buf[n + 2:]
    return d

def read(s):
    l = readline(s)
    t, rest = l[:1], l[1:]
    if t in (b"+", b"-"):
        return rest.decode()
    if t == b":":
        return int(rest)
    if t == b"$":
        n = int(rest)
        return None if n < 0 else readn(s, n)
    if t == b"*":
        return [read(s) for _ in range(int(rest))]

def cmd(s, *args):
    out = b"*%d\r\n" % len(args)
    for a in args:
        a = a if isinstance(a, bytes) else str(a).encode()
        out += b"$%d\r\n%s\r\n" % (len(a), a)
    s.sendall(out)
    return read(s)

port = int(sys.argv[1]) if len(sys.argv) > 1 else 6379
s = socket.create_connection(("127.0.0.1", port))
check(cmd(s, "PING") == "PONG", "redis: PING")
cmd(s, "SET", "greeting", "hello from windows")
check(cmd(s, "GET", "greeting") == b"hello from windows", "redis: SET / GET")
big = bytes(range(256)) * 4096
cmd(s, "SET", "big", big)
check(cmd(s, "GET", "big") == big, "redis: 1MB の値")
n = 2000
t0 = time.time()
for i in range(n):
    cmd(s, "SET", "k%d" % i, i)
dt = time.time() - t0
check(cmd(s, "GET", "k1999") == b"1999", "redis: SET x%d (%.0f µs/回)" % (n, dt * 1e6 / n))
info = cmd(s, "INFO", "server").decode()
check("multiplexing_api:epoll" in info, "redis: epoll で動いている")
before = cmd(s, "LASTSAVE")
check(cmd(s, "BGSAVE").startswith("Background saving started"), "redis: BGSAVE (fork)")
ok = False
for _ in range(50):
    time.sleep(0.1)
    p = cmd(s, "INFO", "persistence").decode()
    if "rdb_bgsave_in_progress:0" in p and "rdb_last_bgsave_status:ok" in p and cmd(s, "LASTSAVE") >= before:
        ok = True
        break
check(ok, "redis: BGSAVE が終わる")
# 別のつながりで PUBLISH / SUBSCRIBE
sub = socket.create_connection(("127.0.0.1", port))
cmd(sub, "SUBSCRIBE", "ch")
cmd(s, "PUBLISH", "ch", "msg1")
check(read(sub) == [b"message", b"ch", b"msg1"], "redis: PUBLISH / SUBSCRIBE")
print("redis: NG %d" % fails)
sys.exit(fails)
