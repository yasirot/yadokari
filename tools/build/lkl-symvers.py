#!/usr/bin/env python3
"""LKL の vmlinux (PE/COFF の ld -r) から Module.symvers を作る。

modpost は ELF しか読めないので、PE の vmlinux では Module.symvers を作らない。外部モジュールの modpost
(make M=...) は、未定義のシンボルがカーネルにあるかをこれで見る。EXPORT_SYMBOL のエントリは
patches/lkl/0028 が __ksymtab / __ksymtab_gpl に __ksymtab_<名前> として置き、名前空間の文字列は
__ksymtab_strings の __kstrtabns_<名前> にある。MODVERSIONS は使わないので CRC は 0。

    lkl-symvers.py vmlinux > Module.symvers
"""
import os
import re
import subprocess
import sys
import tempfile

PREFIX = os.environ.get("CROSS_COMPILE", "x86_64-w64-mingw32-")


def run(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True).stdout


def main():
    vmlinux = sys.argv[1]
    sections = {}
    for line in run(PREFIX + "objdump", "-h", vmlinux).splitlines():
        p = line.split()
        if len(p) > 2 and p[0].isdigit():
            sections[int(p[0]) + 1] = p[1]
    exports, nsoff = [], {}
    sym = re.compile(r"\[\s*\d+\]\(sec\s+(-?\d+)\).*0x([0-9a-f]+) (\S+)$")
    for line in run(PREFIX + "objdump", "-t", vmlinux).splitlines():
        m = sym.match(line)
        if not m:
            continue
        sec, val, name = sections.get(int(m.group(1))), int(m.group(2), 16), m.group(3)
        if sec in ("__ksymtab", "__ksymtab_gpl") and name.startswith("__ksymtab_"):
            exports.append((name[len("__ksymtab_"):], sec == "__ksymtab_gpl"))
        elif sec == "__ksymtab_strings" and name.startswith("__kstrtabns_"):
            nsoff[name[len("__kstrtabns_"):]] = val
    if not exports:
        sys.exit("lkl-symvers.py: %s に EXPORT_SYMBOL がありません (CONFIG_MODULES か)" % vmlinux)
    with tempfile.TemporaryDirectory() as d:
        raw = os.path.join(d, "strings")
        run(PREFIX + "objcopy", "-O", "binary", "--only-section=__ksymtab_strings", vmlinux, raw)
        strings = open(raw, "rb").read()
    out = []
    for name, gpl in sorted(exports):
        off = nsoff.get(name)
        ns = strings[off:strings.index(b"\0", off)].decode() if off is not None else ""
        out.append("0x00000000\t%s\tvmlinux\tEXPORT_SYMBOL%s\t%s\n" % (name, "_GPL" if gpl else "", ns))
    sys.stdout.write("".join(out))


if __name__ == "__main__":
    main()
