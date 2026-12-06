#!/usr/bin/env python3
# Android の packages.xml (ABX。Android 12 からのバイナリの XML) に残った 32 ビットの ABI を 64 ビットに直す
# (tools/waydroid/setup.sh の 7.)。yadokari では 32 ビットを外す (abilist32 を空にする) ので、PackageManager は
# 新しく調べ直せば 32 ビットを選ばないが、調べ直すのは最初の起動とアップデートのときだけで、それまでに覚えた ABI が
# 残る。WebView は 32 ビットを優先する (use32bitAbi) ので primaryCpuAbi=x86 のまま残り、ページを描くプロセス
# (WebView zygote) を 32 ビットの zygote に頼んで失敗した。
#   python3 pkgabi.py packages.xml...   (Android を止めてから。直したものがあればその数を出す)
# 直し方は PackageManager が abilist32 の無いときに出すものと同じ: 主の ABI が 32 ビットで 2 つ目が 64 ビットなら
# 主を 64 ビットに、2 つ目の ABI (32 ビット) は消す。読んで書き戻したものが元と同じバイト列にならなければ何もしない
import os
import struct
import sys

MAGIC = b'ABX\x00'
ATTRIBUTE = 15
(T_NULL, T_STRING, T_INTERNED, T_HEX, T_B64, T_INT, T_INTHEX, T_LONG, T_LONGHEX, T_FLOAT, T_DOUBLE, T_TRUE,
 T_FALSE) = range(1, 14)
ABI32 = {b'x86', b'armeabi', b'armeabi-v7a'}
ABI64 = {b'x86_64', b'arm64-v8a'}


def parse(b):
    """ABX → [(event, type, attr_name, value)]。文字列はバイト列のまま (modified UTF-8 を解かない)"""
    if b[:4] != MAGIC:
        raise ValueError('ABX ではありません')
    p, strs, ev = 4, [], []

    def u16():
        nonlocal p
        v = struct.unpack_from('>H', b, p)[0]
        p += 2
        return v

    def raw(n):
        nonlocal p
        if p + n > len(b):
            raise ValueError('途中で終わっています')
        v = b[p:p + n]
        p += n
        return v

    def interned():
        i = u16()
        if i == 0xffff:
            v = raw(u16())
            strs.append(v)
            return v
        return strs[i]

    while p < len(b):
        t = b[p]
        p += 1
        e, ty = t & 15, t >> 4
        name = None
        if e == ATTRIBUTE:
            name = interned()
        if ty == T_STRING:
            v = raw(u16())
        elif ty == T_INTERNED:
            v = interned()
        elif ty in (T_HEX, T_B64) and e == ATTRIBUTE:
            v = raw(u16())
        elif ty in (T_INT, T_INTHEX, T_FLOAT) and e == ATTRIBUTE:
            v = raw(4)
        elif ty in (T_LONG, T_LONGHEX, T_DOUBLE) and e == ATTRIBUTE:
            v = raw(8)
        elif ty in (T_NULL, T_TRUE, T_FALSE):
            v = None
        else:
            raise ValueError('知らない型 0x%02x (位置 %d)' % (t, p - 1))
        ev.append((e, ty, name, v))
    return ev


def write(ev):
    out, refs = bytearray(MAGIC), {}

    def interned(s):
        if s in refs:
            out.extend(struct.pack('>H', refs[s]))
        else:
            out.extend(struct.pack('>H', 0xffff) + struct.pack('>H', len(s)) + s)
            refs[s] = len(refs)

    for e, ty, name, v in ev:
        out.append(ty << 4 | e)
        if e == ATTRIBUTE:
            interned(name)
        if ty == T_INTERNED:
            interned(v)
        elif ty in (T_STRING, T_HEX, T_B64):
            out.extend(struct.pack('>H', len(v)) + v)
        elif v is not None:
            out.extend(v)
    return bytes(out)


def fix(ev):
    """要素ごとの属性の並びを見て直す。直した要素の数"""
    n, i = 0, 0
    while i < len(ev):
        if ev[i][0] != 2:  # START_TAG
            i += 1
            continue
        j = i + 1
        while j < len(ev) and ev[j][0] == ATTRIBUTE:
            j += 1
        attrs = {a[2]: k for k, a in enumerate(ev[i + 1:j], i + 1) if a[1] in (T_STRING, T_INTERNED)}
        pk, sk = attrs.get(b'primaryCpuAbi'), attrs.get(b'secondaryCpuAbi')
        pv = ev[pk][3] if pk else None
        sv = ev[sk][3] if sk else None
        drop = None
        if pv in ABI32 and sv in ABI64:
            ev[pk] = (ATTRIBUTE, T_STRING, b'primaryCpuAbi', sv)
            drop = sk
        elif pv in ABI64 and sv in ABI32:
            drop = sk
        if drop:
            del ev[drop]
            j -= 1
            n += 1
        i = j
    return n


def main():
    total = 0
    for path in sys.argv[1:]:
        b = open(path, 'rb').read()
        ev = parse(b)
        if write(ev) != b:
            print('%s: 読んで書き戻すと元と同じになりません。変えません' % path)
            continue
        n = fix(ev)
        if n:
            tmp = path + '.yadokari-new'
            with open(tmp, 'wb') as f:
                f.write(write(ev))
            st = os.stat(path)
            os.chown(tmp, st.st_uid, st.st_gid)
            os.chmod(tmp, st.st_mode & 0o7777)
            os.replace(tmp, path)
            print('%s: %d 個のパッケージの ABI を 64 ビットに直しました' % (path, n))
        total += n
    return 0


if __name__ == '__main__':
    sys.exit(main())
