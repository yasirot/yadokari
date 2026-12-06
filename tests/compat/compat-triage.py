#!/usr/bin/env python3
"""gVisor の syscall テストで、WSL2 で通って LKL で通らないケースの最初のエラーを集める (Phase 5a の仕分け)。

  python tests/compat/compat-triage.py [テスト名の正規表現] [--side lkl] [--top 40]

build/compat/gvisor/<側>/log/<テスト>.log の gtest の出力から、ケースごとに最初の失敗のメッセージ
(ファイル:行 と次の数行) を取り、テストごとにまとめて表示する。build/compat/gvisor/triage-<側>.txt にも書く。
"""
import os
import re
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
G = os.path.join(ROOT, 'build', 'compat', 'gvisor')


def results(side):
    r = {}
    d = os.path.join(G, side, 'done')
    if not os.path.isdir(d):
        return r
    for fn in os.listdir(d):
        with open(os.path.join(d, fn), encoding='utf-8', errors='replace') as f:
            for line in f:
                p = line.split()
                if len(p) == 2:
                    r[p[0]] = p[1]
    return r


def failures(log):
    """ケース名 -> 最初の失敗のメッセージ (数行)"""
    out = {}
    cur, buf = None, []
    with open(log, encoding='utf-8', errors='replace') as f:
        for line in f:
            line = line.rstrip('\n')
            m = re.match(r'^\[ RUN      \] (\S+)', line)
            if m:
                cur, buf = m.group(1), []
                continue
            if cur is None:
                continue
            if re.match(r'^\[  (FAILED  |     OK |SKIPPED )\] ', line):
                if cur not in out and buf:
                    out[cur] = buf
                cur = None
                continue
            if len(buf) < 6 and (buf or re.search(r'(Failure|Error|error:|Check failed|terminate|Abort|signal)', line)):
                buf.append(line.strip()[:200])
        if cur is not None and cur not in out:
            out[cur] = buf or ['(結果の行が無いまま終わった)']
    return out


def main():
    args = sys.argv[1:]
    side, top, rx = 'lkl', 40, '.'
    i = 0
    while i < len(args):
        if args[i] == '--side':
            side = args[i + 1]
            i += 2
        elif args[i] == '--top':
            top = int(args[i + 1])
            i += 2
        else:
            rx = args[i]
            i += 1
    w, l = results('wsl'), results(side)
    bad = sorted(k for k in w if w[k] == 'PASS' and l.get(k) != 'PASS' and re.search(rx, k))
    bytest = {}
    for k in bad:
        t, case = k.split('/', 1)
        bytest.setdefault(t, []).append(case)
    lines = []
    for t in sorted(bytest, key=lambda t: -len(bytest[t])):
        cases = bytest[t]
        log = os.path.join(G, side, 'log', t + '.log')
        fl = failures(log) if os.path.exists(log) else {}
        lines.append('=== %s (%d 件)' % (t, len(cases)))
        groups = {}
        for c in cases:
            msg = fl.get(c, ['(%s。ログに無い)' % l.get(t + '/' + c, 'MISSING')])
            key = re.sub(r'\d+', 'N', ' | '.join(msg[:3]))
            groups.setdefault(key, []).append((c, msg))
        for key in sorted(groups, key=lambda k: -len(groups[k]))[:top]:
            g = groups[key]
            lines.append('  [%d] %s  例: %s' % (len(g), g[0][0], ' | '.join(g[0][1][:4])))
    text = '\n'.join(lines)
    print(text)
    with open(os.path.join(G, 'triage-%s.txt' % side), 'w', encoding='utf-8') as f:
        f.write(text + '\n')


if __name__ == '__main__':
    main()
