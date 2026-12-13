#!/usr/bin/env python3
"""
src/tt.h の時刻の印をまとめる: tt-sum.py ディレクトリ [--skip 割合] [--trace 印 [回数] | --split 印 | --cpu]

ydkd と ydkproc が書き出した tt-*.bin を TSC の時刻で 1 本に並べ、隣り合う印の組 (前 → 後) ごとに、間の時間の
中央値、10% 点、90% 点と回数、合計に占める割合を出す。pthread の create + join や syscall の往復のように、同じ
並びをくり返す測りの内訳を見るためのもの。--skip は始めの温める分を捨てる割合 (既定 0.1)。
--trace はその印から 1 周を時刻つきで並べ、--split はその印で周に分けて速い 1/4 と遅い 1/4 を比べ、--cpu は印を付けた
ときのプロセッサの番号の分布を出す。印 1 つに 50 サイクルほどかかるので、syscall の往復のような短いものは大きくゆがむ
"""
import glob
import os
import struct
import sys

NAMES = {
    # ydkproc: syscall の往復 (runtime/sys.c、ydkproc/marshal.c、ydkproc/rpc.c)
    10: "proc: syscall の入口", 14: "proc: sys_call1 の始め", 15: "proc: switch の前", 16: "proc: marshal_one の始め",
    11: "proc: 要求を送る", 12: "proc: 応答を受けた", 13: "proc: syscall の出口",
    # ydkproc: clone (runtime/thread.c)
    20: "proc: clone の入口", 25: "proc: reap の後", 21: "proc: mem_commit_stack の後", 22: "proc: lk_thread_new の後",
    23: "proc: 子を起こす前", 24: "proc: 子を起こした", 60: "proc: 眠っている worker を起こす",
    61: "proc: 回っている worker に渡す", 62: "proc: Windows のスレッドを作る",
    30: "child: clone_body の始め", 31: "child: CPU 時間の起点の後", 32: "child: attach とマスクの後",
    33: "child: スタックの範囲の後", 34: "child: mem_stack_lazy の後", 35: "child: 監視スレッドの後",
    # ydkproc: スレッドの終わり (runtime/thread.c)
    40: "child: thread_exit の入口", 44: "child: 監視スレッドを止める前", 46: "child: LKL の exit の後",
    53: "child: 監視スレッドが手放した", 54: "child: スロットを閉じた", 47: "child: worker_park の始め",
    48: "child: worker_park で眠る前",
    # ydkd: syscall の往復と clone (ydkd/server.c)
    100: "ydkd: 要求を受けた", 101: "ydkd: LKL の syscall の前", 102: "ydkd: LKL の syscall の後",
    103: "ydkd: 応答を送る",
    110: "ydkd: clone の始め", 111: "ydkd: server_take の後", 112: "ydkd: server_launch の前",
    113: "ydkd: server_launch の後", 114: "ydkd: ハンドルの複製の後", 115: "ydkd: server_started の後",
    116: "ydkd: ptrace_report_child の後", 117: "ydkd: server_go の後",
    130: "ydkd: 眠っているプールを起こす", 131: "ydkd: 回っているプールに渡す", 132: "ydkd: プールのスレッドを作る",
    120: "srv: サーバースレッドの始め", 121: "srv: host_task_clone の後", 122: "srv: 用意の後 (ready の前)",
    123: "srv: go で起きた",
}

def load(d):
    evs = []
    freq = None
    for path in glob.glob(os.path.join(d, "tt-*.bin")):
        with open(path, "rb") as f:
            data = f.read()
        hdr = struct.unpack_from("<8Q", data, 0)
        qpf, n = struct.unpack_from("<2Q", data, 64)
        tsc0, qpc0, tsc1, qpc1 = hdr[4], hdr[5], hdr[6], hdr[7]
        if qpc1 > qpc0 and tsc1 > tsc0:
            fr = (tsc1 - tsc0) / ((qpc1 - qpc0) / qpf)
            freq = fr if freq is None else max(freq, fr)
        who = data[16:32].split(b"\0")[0].decode()
        off = 80
        for i in range(n):
            tsc, eid, tid = struct.unpack_from("<QII", data, off + i * 16)
            evs.append((tsc, eid & 0xffffff, tid, who, eid >> 24))
    evs.sort()
    return evs, freq


def pct(v, p):
    return v[min(len(v) - 1, int(len(v) * p))]


def main():
    d = sys.argv[1]
    skip = float(sys.argv[sys.argv.index("--skip") + 1]) if "--skip" in sys.argv else 0.1
    evs, freq = load(d)
    if not evs:
        print("印がありません")
        return
    evs = evs[int(len(evs) * skip):]
    us = 1e6 / freq
    if "--split" in sys.argv:
        # --split 印: その印で 1 周に分け、速い 1/4 と遅い 1/4 の周で、組ごとの時間の平均を比べる (差の大きい順)
        start = int(sys.argv[sys.argv.index("--split") + 1])
        idx = [i for i, e in enumerate(evs) if e[1] == start]
        cycles = []
        for i0, i1 in zip(idx, idx[1:]):
            d = {}
            for a, b in zip(evs[i0:i1], evs[i0 + 1:i1 + 1]):
                d[(a[1], b[1])] = d.get((a[1], b[1]), 0) + (b[0] - a[0]) * us
            cycles.append(((evs[i1][0] - evs[i0][0]) * us, d))
        cycles.sort(key=lambda c: c[0])
        q = len(cycles) // 4
        fast, slow = cycles[:q], cycles[-q:]
        print(f"周 {len(cycles)}: 速い 1/4 の平均 {sum(c[0] for c in fast) / q:.1f}µs、遅い 1/4 の平均 {sum(c[0] for c in slow) / q:.1f}µs、"
              f"中央 {cycles[len(cycles) // 2][0]:.1f}µs")
        keys = set()
        for c in cycles:
            keys |= c[1].keys()
        rows = []
        for k in keys:
            f_ = sum(c[1].get(k, 0) for c in fast) / q
            s_ = sum(c[1].get(k, 0) for c in slow) / q
            rows.append((s_ - f_, f_, s_, k))
        rows.sort(reverse=True)
        print(f"{'前':<34} {'後':<34} {'速い':>7} {'遅い':>7} {'差':>7}")
        for dd, f_, s_, k in rows[:25]:
            print(f"{NAMES.get(k[0], k[0]):<34} {NAMES.get(k[1], k[1]):<34} {f_:7.2f} {s_:7.2f} {dd:7.2f}")
        return
    if "--cpu" in sys.argv:
        # --cpu: プロセスごとに、印を付けたときのプロセッサの番号の分布
        from collections import Counter
        for who in sorted(set(e[3] for e in evs)):
            c = Counter(e[4] for e in evs if e[3] == who)
            print(who, ", ".join(f"{k}:{v * 100 // sum(c.values())}%" for k, v in sorted(c.items())))
        return
    if "--trace" in sys.argv:
        # --trace 印 [回数]: その印の k 回目 (中ほど) から次の同じ印までを、時刻つきで並べる
        a = sys.argv[sys.argv.index("--trace") + 1:]
        start = int(a[0])
        idx = [i for i, e in enumerate(evs) if e[1] == start]
        for k in range(int(a[1]) if len(a) > 1 and a[1].isdigit() else 1):
            i0 = idx[len(idx) // 2 + k * 7]
            i1 = idx[idx.index(i0) + 1]
            t0 = evs[i0][0]
            print("---")
            for e in evs[i0:i1 + 1]:
                print(f"{(e[0] - t0) * us:8.2f}  {e[3]:<5} {e[2]:>6}  {NAMES.get(e[1], e[1])}")
        return

    pairs = {}
    for a, b in zip(evs, evs[1:]):
        pairs.setdefault((a[1], b[1]), []).append((b[0] - a[0]) * us)
    total = sum(sum(v) for v in pairs.values())
    print(f"TSC {freq / 1e9:.3f} GHz、印 {len(evs)} 個")
    print(f"{'前':<34} {'後':<34} {'回数':>7} {'中央':>7} {'10%':>7} {'90%':>7} {'割合':>6}")
    for k, v in sorted(pairs.items(), key=lambda kv: -sum(kv[1])):
        s = sum(v)
        if s / total < 0.003:
            continue
        v.sort()
        print(f"{NAMES.get(k[0], k[0]):<34} {NAMES.get(k[1], k[1]):<34} {len(v):>7} {pct(v, .5):7.2f} {pct(v, .1):7.2f} "
              f"{pct(v, .9):7.2f} {100 * s / total:5.1f}%")


main()
