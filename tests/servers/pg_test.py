"""Windows から LKL の上の PostgreSQL につなぐ確認 (Phase 3。tests/servers/phase3-servers.ps1 が動かす)。
ワイヤープロトコル v3 (trust 認証、簡易問い合わせ) だけの最小のクライアント (psql が要らないように)。
使い方: python pg_test.py ポート"""
import socket, struct, sys, threading, time

fails = 0
def check(cond, text):
    global fails
    print(("ok   " if cond else "NG   ") + text, flush=True)
    fails += 0 if cond else 1

def recvn(s, n):
    d = b""
    while len(d) < n:
        c = s.recv(n - len(d))
        if not c:
            raise EOFError
        d += c
    return d

def msg(s):
    t = recvn(s, 1)
    n = struct.unpack("!i", recvn(s, 4))[0]
    return t, recvn(s, n - 4)

def connect(port, user="postgres", db="postgres"):
    s = socket.create_connection(("127.0.0.1", port))
    body = struct.pack("!i", 196608) + b"user\0" + user.encode() + b"\0database\0" + db.encode() + b"\0\0"
    s.sendall(struct.pack("!i", len(body) + 4) + body)
    while True:
        t, p = msg(s)
        if t == b"R" and struct.unpack("!i", p[:4])[0] != 0:
            raise RuntimeError("trust 以外の認証")
        if t == b"E":
            raise RuntimeError(p)
        if t == b"Z":
            return s

def query(s, sql):
    q = sql.encode() + b"\0"
    s.sendall(b"Q" + struct.pack("!i", len(q) + 4) + q)
    rows, err = [], None
    while True:
        t, p = msg(s)
        if t == b"D":
            n = struct.unpack("!h", p[:2])[0]
            off, row = 2, []
            for _ in range(n):
                l = struct.unpack("!i", p[off:off + 4])[0]
                off += 4
                row.append(None if l < 0 else p[off:off + l].decode())
                off += max(l, 0)
            rows.append(row)
        elif t == b"E":
            err = p
        elif t == b"Z":
            if err:
                raise RuntimeError(err)
            return rows

port = int(sys.argv[1]) if len(sys.argv) > 1 else 5432
s = connect(port)
v = query(s, "select version()")[0][0]
check(v.startswith("PostgreSQL 16"), "pg: つながる (%s)" % v[:40])
query(s, "drop table if exists t")
query(s, "create table t (id serial primary key, name text, v int)")
query(s, "insert into t (name, v) select 'row' || g, g from generate_series(1, 10000) g")
check(query(s, "select count(*), sum(v) from t")[0] == ["10000", "50005000"], "pg: 10000 行の insert と集計")
check(query(s, "select name from t where id = 4242")[0] == ["row4242"], "pg: 索引で引く")
n = 300
t0 = time.time()
for i in range(n):
    query(s, "select v from t where id = %d" % (i + 1))
check(True, "pg: select x%d (%.2f ms/回)" % (n, (time.time() - t0) * 1000 / n))

# 同時に複数のつながり (バックエンドのプロセスごとに共有メモリを使う)
conns = [connect(port) for _ in range(4)]
for i, c in enumerate(conns):
    query(c, "begin")
    query(c, "update t set v = v + 1 where id = %d" % (i + 1))
for c in conns:
    query(c, "commit")
check(query(s, "select v from t where id <= 4 order by id") == [["2"], ["3"], ["4"], ["5"]], "pg: 4 つのつながりで更新")
for c in conns:
    c.close()

# 行ロックを待つ (バックエンドどうしがセマフォ = 共有メモリの上の futex で待つ)
a, b = connect(port), connect(port)
query(a, "begin")
query(a, "update t set v = 100 where id = 10")
res = {}
def other():
    t0 = time.time()
    query(b, "update t set v = v + 1 where id = 10")
    res["waited"] = time.time() - t0
th = threading.Thread(target=other)
th.start()
time.sleep(1.0)
waiting = th.is_alive()
query(a, "commit")
th.join(10)
check(waiting and res.get("waited", 0) > 0.9 and query(a, "select v from t where id = 10") == [["101"]],
      "pg: 行ロックを待ち、commit で進む (%.2f 秒)" % res.get("waited", -1))

# デッドロックの検出 (deadlock_timeout の後、片方がエラー)
query(a, "begin")
query(b, "begin")
query(a, "update t set v = 1 where id = 20")
query(b, "update t set v = 1 where id = 21")
errs = []
def x(c, i):
    try:
        query(c, "update t set v = 2 where id = %d" % i)
    except RuntimeError as e:
        errs.append(e)
t1 = threading.Thread(target=x, args=(a, 21))
t2 = threading.Thread(target=x, args=(b, 20))
t1.start()
time.sleep(0.2)
t2.start()
t1.join(15)
t2.join(15)
check(len(errs) == 1 and b"40P01" in errs[0].args[0], "pg: デッドロックを検出する")
query(a, "rollback")
query(b, "rollback")
print("pg: NG %d" % fails)
sys.exit(fails)
