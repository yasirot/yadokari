# i386 の python3 で、スレッド、subprocess、ソケット、hashlib、mmap、select、fork、シグナルなどを一度に使う (tests/ia32/py32.sh)
import hashlib, json, mmap, os, select, signal, socket, struct, subprocess, sys, threading, time, zlib, sqlite3, ctypes

print("arch", struct.calcsize("P") * 8, os.uname().machine)
print("sha256", hashlib.sha256(b"yadokari").hexdigest()[:16])
print("zlib", len(zlib.compress(b"x" * 100000)))

res = []
def work(n):
    res.append(sum(range(n)))
ts = [threading.Thread(target=work, args=(100000 * (i + 1),)) for i in range(8)]
[t.start() for t in ts]
[t.join() for t in ts]
print("threads", sorted(res)[:2], len(res))

a, b = socket.socketpair()
a.sendall(b"ping")
r, _, _ = select.select([b], [], [], 1)
print("socketpair", b.recv(4), len(r))

s = socket.socket()
s.bind(("127.0.0.1", 0)); s.listen(1)
c = socket.create_connection(s.getsockname())
conn, _ = s.accept()
c.sendall(b"tcp ok"); print(conn.recv(10).decode())

m = mmap.mmap(-1, 1 << 20)
m[100:105] = b"hello"; print("mmap", m[100:105])

got = []
signal.signal(signal.SIGUSR1, lambda s, f: got.append(s))
os.kill(os.getpid(), signal.SIGUSR1)
time.sleep(0.05)
print("signal", got)

out = subprocess.run(["/bin/echo", "subprocess ok"], capture_output=True, text=True).stdout.strip()
print(out)
pid = os.fork()
if pid == 0:
    os._exit(9)
print("fork", os.waitpid(pid, 0)[1] >> 8)

db = sqlite3.connect(":memory:")
db.execute("create table t(x)"); db.executemany("insert into t values (?)", [(i,) for i in range(1000)])
print("sqlite", db.execute("select sum(x) from t").fetchone()[0])
libc = ctypes.CDLL("libc.so.6")
print("ctypes getpid", libc.getpid() == os.getpid())
print("time", time.monotonic() > 0, json.dumps({"ok": True}))
st = os.stat("/etc/passwd"); print("stat", st.st_size > 0, st.st_mtime > 1e9)
print("listdir", len(os.listdir("/usr/bin")) > 10)
print("done")