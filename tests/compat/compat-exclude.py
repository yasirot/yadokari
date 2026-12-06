#!/usr/bin/env python3
"""除外の一覧 (tests/compat/exclude.txt) の棚卸し。

  python tests/compat/compat-exclude.py gvisor:wsl-ns2:n22 go:wsl:n22d python:wsl:n22d stress:wsl:lkl6

引数は「試験:基準:側」。規則ごとに、基準で通って側で通らないもののうち当たる数 (効いている)、基準でも側でも通るもの
のうち当たる数 (もう通る) を数え、次の 2 つを別に出す:
  もう要らない  当たるものが全部通る (規則を外せる)
  当たらない    基準の結果のどれにも当たらない (名前が変わった・試験が無くなった)
タグ ([hostsock] など) ごとの件数も出す。
"""
import importlib.util
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location('compat_diff', os.path.join(HERE, 'compat-diff.py'))
cd = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cd)

TAG = re.compile(r'\[(\w+)\]')


def main():
    pairs = [a.split(':') for a in sys.argv[1:]]
    if not pairs or any(len(p) != 3 for p in pairs):
        print(__doc__)
        return 2
    rules = cd.load_exclude()
    stats = {i: [0, 0, 0] for i in range(len(rules))}  # 効いている、もう通る、基準で当たる全部
    seen = set()
    for t, base, side in pairs:
        w = cd.LOADERS[t](os.path.join(cd.B, t, base))
        l = cd.LOADERS[t](os.path.join(cd.B, t, side))
        if not w or not l:
            print('%s: %s か %s の結果が無い' % (t, base, side))
            continue
        seen.add(t)
        for k in w:
            for i, (tt, rx, _) in enumerate(rules):
                if tt != t or not rx.search(k):
                    continue
                stats[i][2] += 1
                if w[k] in cd.GOOD:
                    if l.get(k, 'MISSING') in cd.GOOD:
                        stats[i][1] += 1
                    else:
                        stats[i][0] += 1
                break  # compat-diff.py と同じく最初に当たった規則だけ
    tags = {}
    stale, dead = [], []
    print('-- 規則ごと (効いている / もう通る / 基準で当たる全部)')
    for i, (t, rx, why) in enumerate(rules):
        if t not in seen:
            continue
        hit, ok, allm = stats[i]
        m = TAG.search(why)
        tag = m.group(1) if m else '(タグ無し)'
        tg = tags.setdefault(tag, [0, 0, 0])
        tg[0] += 1
        tg[1] += hit
        tg[2] += ok
        mark = ''
        if allm == 0:
            dead.append((t, rx.pattern, why))
            mark = '  <- 当たらない'
        elif hit == 0:
            stale.append((t, rx.pattern, why, ok))
            mark = '  <- もう要らない'
        print('  %-7s %5d %5d %5d  %s%s' % (t, hit, ok, allm, rx.pattern[:90], mark))
    print('-- タグごと (規則の数、効いている件数、もう通る件数)')
    for tag in sorted(tags, key=lambda x: -tags[x][1]):
        n, hit, ok = tags[tag]
        print('  %-12s %4d %6d %6d' % (tag, n, hit, ok))
    print('-- もう要らない規則 (当たるものが全部通る): %d' % len(stale))
    for t, p, why, ok in stale:
        print('  %s %s  (通る %d 件)  # %s' % (t, p, ok, why[:80]))
    print('-- 当たらない規則: %d' % len(dead))
    for t, p, why in dead:
        print('  %s %s  # %s' % (t, p, why[:80]))
    return 0


if __name__ == '__main__':
    sys.exit(main())
