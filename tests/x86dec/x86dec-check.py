#!/usr/bin/env python3
"""x86dec の命令境界を objdump と突き合わせる (WSL2 上で実行)。

使い方: x86dec-check.py ELF...
各 ELF について、objdump -d が出す命令の先頭アドレスと、x86dec-check が出すものを比べる。
syscall 命令の位置が完全に一致するかも確かめる。
"""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = "/tmp/x86dec-check"
subprocess.run(["gcc", "-O2", "-o", BIN, os.path.join(HERE, "x86dec-check.c"),
                os.path.join(HERE, "..", "..", "src", "runtime", "x86dec.c")], check=True)

LINE = re.compile(r"^\s*([0-9a-f]+):\t(.*)$")
ok = True
for path in sys.argv[1:]:
    ref, ref_sc, ref_bad = set(), set(), set()
    # -z: ゼロの並びを "..." で読み飛ばさない (飛ばすと、その後で命令境界を取り直してしまう)
    out = subprocess.run(["objdump", "-d", "-z", "--no-show-raw-insn", path], capture_output=True,
                         text=True, check=True).stdout
    for line in out.splitlines():
        m = LINE.match(line)
        if not m:
            continue
        a = int(m.group(1), 16)
        ins = m.group(2).strip()
        # x86_sweep はゼロ埋めを命令として扱わないので、比較から外す
        if ins.startswith("add    %al,(%rax)") or ins.startswith("add    %al,(%eax)"):
            continue
        ref.add(a)
        if ins.startswith("syscall"):
            ref_sc.add(a)
        if "(bad)" in ins:
            ref_bad.add(a)

    mine, mine_sc, mine_bad = set(), set(), set()
    for line in subprocess.run([BIN, path], capture_output=True, text=True,
                               check=True).stdout.splitlines():
        parts = line.split()
        a = int(parts[0], 16)
        mine.add(a)
        if len(parts) > 1 and parts[1] == "S":
            mine_sc.add(a)
        if len(parts) > 1 and parts[1] == "BAD":
            mine_bad.add(a)

    only_ref = sorted(ref - mine)
    only_mine = sorted(mine - ref)
    sc_ok = ref_sc == mine_sc
    print(f"{path}: 命令 {len(ref)} 個 (objdump)、境界の不一致 objdumpのみ {len(only_ref)} / "
          f"x86decのみ {len(only_mine)}、syscall {len(ref_sc)} 個 "
          f"{'一致' if sc_ok else '不一致'}、デコード不能 {len(mine_bad)} (objdump の (bad) {len(ref_bad)})")
    if only_ref or only_mine or not sc_ok:
        ok = False
        for a in (only_ref[:5] + only_mine[:5]):
            sub = subprocess.run(["objdump", "-d", f"--start-address={a - 16}",
                                  f"--stop-address={a + 16}", path], capture_output=True,
                                 text=True).stdout.splitlines()
            print(f"  --- 0x{a:x} {'(objdumpのみ)' if a in only_ref else '(x86decのみ)'}")
            for s in sub[6:14]:
                print("   ", s)
sys.exit(0 if ok else 1)
