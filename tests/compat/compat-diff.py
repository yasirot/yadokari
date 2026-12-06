#!/usr/bin/env python3
"""Phase 5 の結果を WSL2 (基準) と LKL で比べる。

  python tests/compat/compat-diff.py [試験...] [--base wsl] [--side lkl] [--show 200]

試験は gvisor python go stress (省けば、結果のあるもの全部)。build/compat/<試験>/<側>/ を読み、
WSL2 で通って LKL で通らないもの (直す対象) を一覧にする。build/compat/<試験>/diff-<側>.txt にも書く。
除外の一覧 tests/compat/exclude.txt (「試験 名前の正規表現 # 理由」) に当たるものは別に数える。
"""
import json
import os
import re
import sys
import xml.etree.ElementTree as ET

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
B = os.path.join(ROOT, 'build', 'compat')
GOOD = {'PASS'}
# 悪い順 (同じ名前が2回出たら悪いほうを取る)
RANK = {'PASS': 0, 'SKIP': 1, 'FAIL': 2, 'ERROR': 3, 'TIMEOUT': 4, 'CRASH': 5, 'HANG': 6, 'MISSING': 7}


def put(d, k, v):
    if k not in d or RANK.get(v, 9) > RANK.get(d[k], 9):
        d[k] = v


def load_gvisor(d):
    r = {}
    done = os.path.join(d, 'done')
    files = [os.path.join(done, f) for f in os.listdir(done)] if os.path.isdir(done) else []
    for fn in files:
        with open(fn, encoding='utf-8', errors='replace') as f:
            for line in f:
                p = line.split()
                if len(p) == 2:
                    put(r, p[0], p[1])
    return r


PY_MOD = re.compile(r'\] (test[\w.]+) (passed|failed|skipped|crashed|timed out|env changed|resource denied|'
                    r'interrupted|ran no tests|uncaught exception|refleak)')


def load_python(d):
    r = {}
    log = os.path.join(d, 'python.log')
    if os.path.exists(log):
        with open(log, encoding='utf-8', errors='replace') as f:
            for line in f:
                m = PY_MOD.search(line)
                if not m:
                    continue
                st = {'passed': 'PASS', 'failed': 'FAIL', 'skipped': 'SKIP', 'resource denied': 'SKIP',
                      'crashed': 'CRASH', 'timed out': 'TIMEOUT', 'env changed': 'PASS',
                      'ran no tests': 'SKIP'}.get(m.group(2), 'ERROR')
                put(r, 'module/' + m.group(1), st)
    xml = os.path.join(d, 'python.xml')
    if os.path.exists(xml):
        try:
            tree = ET.parse(xml)
        except ET.ParseError:
            tree = None
        if tree is not None:
            for tc in tree.iter('testcase'):
                name = 'case/%s.%s' % (tc.get('classname', ''), tc.get('name', ''))
                st = 'PASS'
                for ch in tc:
                    if ch.tag in ('failure',):
                        st = 'FAIL'
                    elif ch.tag == 'error':
                        st = 'ERROR'
                    elif ch.tag == 'skipped':
                        st = 'SKIP'
                put(r, name, st)
    return r


def load_go(d):
    r = {}
    fn = os.path.join(d, 'go.json')
    if not os.path.exists(fn):
        return r
    running = {}
    with open(fn, encoding='utf-8', errors='replace') as f:
        for line in f:
            if not line.startswith('{'):
                continue
            try:
                e = json.loads(line)
            except ValueError:
                continue
            a, pkg, t = e.get('Action'), e.get('Package', ''), e.get('Test')
            if t:
                # サブテストの名前にポインタの値が入るもの (errors.TestAs の 0xc00006c168 など) は回ごとに変わる
                t = re.sub(r'0x[0-9a-f]{6,}', '0x?', t)
            key = ('test/%s.%s' % (pkg, t)) if t else ('pkg/' + pkg)
            if a == 'run':
                running[key] = 1
            elif a in ('pass', 'fail', 'skip'):
                running.pop(key, None)
                put(r, key, {'pass': 'PASS', 'fail': 'FAIL', 'skip': 'SKIP'}[a])
    for k in running:  # 始まって終わらなかった (落ちた・時間切れ)
        put(r, k, 'CRASH')
    return r


def load_stress(d):
    r = {}
    fn = os.path.join(d, 'results.txt')
    if os.path.exists(fn):
        with open(fn, encoding='utf-8', errors='replace') as f:
            for line in f:
                p = line.split()
                if len(p) >= 2:
                    put(r, p[0], p[1])
    return r


LOADERS = {'gvisor': load_gvisor, 'python': load_python, 'go': load_go, 'stress': load_stress}


def group_of(t, k):
    """まとめる単位: gvisor はバイナリ、python はモジュール、go はパッケージ、stress はストレッサー"""
    if t == 'gvisor':
        return k.split('/')[0]
    if t == 'stress':
        return k  # 名前に / は無い (1つのストレッサーが1件)
    rest = k.split('/', 1)[1] if '/' in k else k
    if t == 'python':
        # module/test_os、case/.test.test_os.FileTests.test_x (python.xml の name は test. から始まり classname は無い)
        parts = [p for p in rest.split('.') if p]
        if len(parts) > 1 and parts[0] == 'test':
            parts = parts[1:]
        return parts[0] if parts else '(名前なし)'
    return rest.rsplit('.', 1)[0] if k.startswith('test/') else rest


def load_exclude():
    ex = []
    fn = os.path.join(ROOT, 'tests', 'compat', 'exclude.txt')
    if os.path.exists(fn):
        with open(fn, encoding='utf-8') as f:
            for line in f:
                line = line.rstrip('\n')
                if not line.strip() or line.lstrip().startswith('#'):
                    continue
                body, _, why = line.partition(' # ')
                p = body.split(None, 1)
                if len(p) == 2:
                    ex.append((p[0], re.compile(p[1].strip()), why.strip()))
    return ex


def main():
    args = sys.argv[1:]
    base, side, show = 'wsl', 'lkl', 200
    tests = []
    i = 0
    while i < len(args):
        a = args[i]
        if a in ('--base', '--side', '--show'):
            v = args[i + 1]
            i += 2
            if a == '--base':
                base = v
            elif a == '--side':
                side = v
            else:
                show = int(v)
            continue
        tests.append(a)
        i += 1
    if not tests:
        tests = [t for t in LOADERS if os.path.isdir(os.path.join(B, t, base))]
    ex = load_exclude()
    for t in tests:
        w = LOADERS[t](os.path.join(B, t, base))
        l = LOADERS[t](os.path.join(B, t, side))
        bad, excluded, fixed = [], [], []
        for k in sorted(w):
            if w[k] not in GOOD:
                if k in l and l[k] in GOOD:
                    fixed.append(k)
                continue
            st = l.get(k, 'MISSING')
            if st in GOOD:
                continue
            why = next((why for (tt, rx, why) in ex if tt == t and rx.search(k)), None)
            (excluded if why is not None else bad).append((k, st, why))
        lines = []
        cnt = lambda d: ' '.join('%s=%d' % (s, sum(1 for v in d.values() if v == s)) for s in RANK if any(v == s for v in d.values()))
        lines.append('== %s: %s %d 件 (%s) / %s %d 件 (%s)' % (t, base, len(w), cnt(w), side, len(l), cnt(l)))
        lines.append('%s で通って %s で通らない: %d 件 (除外の一覧に当たるもの %d 件)。%s だけで通る: %d 件' %
                     (base, side, len(bad), len(excluded), side, len(fixed)))
        groups = {}
        for k, st, _ in bad:
            groups.setdefault(group_of(t, k), []).append(st)
        lines.append('-- まとめ (グループ: 件数 状態)')
        for g in sorted(groups, key=lambda g: -len(groups[g])):
            sts = groups[g]
            lines.append('  %-45s %4d  %s' % (g, len(sts), ' '.join('%s=%d' % (s, sts.count(s)) for s in sorted(set(sts)))))
        lines.append('-- 一覧')
        for k, st, _ in bad[:show]:
            lines.append('  %-8s %s' % (st, k))
        if len(bad) > show:
            lines.append('  ... ほか %d 件' % (len(bad) - show))
        if excluded:
            lines.append('-- 除外 (tests/compat/exclude.txt)')
            for k, st, why in excluded[:show]:
                lines.append('  %-8s %s  # %s' % (st, k, why))
        text = '\n'.join(lines)
        print(text)
        os.makedirs(os.path.join(B, t), exist_ok=True)
        with open(os.path.join(B, t, 'diff-%s.txt' % side), 'w', encoding='utf-8') as f:
            f.write(text + '\n')


if __name__ == '__main__':
    main()
