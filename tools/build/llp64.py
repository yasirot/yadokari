#!/usr/bin/env python3
"""LKLのホスト側ソースとヘッダを LLP64 (mingw) 用に書き換える。

LKLカーネル (lkl.o) は LP64 でビルドしてあり、API の long は 8 バイト。
mingw の long は 4 バイトなので、ホスト側で書かれた `long` を `long long` に置き換えると
x64 上ではカーネルとバイナリ互換になる。

- `long long` / `long double` はそのまま
- `unsigned long` → `unsigned long long`、`long int` → `long long int`
- 書式文字列の %ld / %lu / %lx は %lld / %llu / %llx に

使い方: llp64.py ファイル...   (その場で書き換える)
"""
import re
import sys

KW = re.compile(r"\blong\b(\s+(?:long|double)\b)?")
FMT = re.compile(r"%([-+ #0]*\d*(?:\.\d+)?)l([dioux])")


def fix_kw(m):
    return m.group(0) if m.group(1) else "long long"


def convert(text):
    out = []
    # 文字列リテラルと、それ以外を分けて処理する
    pos = 0
    for m in re.finditer(r'"(?:\\.|[^"\\\n])*"', text):
        out.append(KW.sub(fix_kw, text[pos:m.start()]))
        out.append(FMT.sub(r"%\1ll\2", m.group(0)))
        pos = m.end()
    out.append(KW.sub(fix_kw, text[pos:]))
    return "".join(out)


for path in sys.argv[1:]:
    with open(path, encoding="utf-8", errors="surrogateescape") as f:
        src = f.read()
    dst = convert(src)
    if dst != src:
        with open(path, "w", encoding="utf-8", errors="surrogateescape") as f:
            f.write(dst)
