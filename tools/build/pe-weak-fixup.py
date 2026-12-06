#!/usr/bin/env python3
"""lkl.o の弱いシンボル(PE/COFF の weak external)の壊れを直す。

LKL は Windows 向けに、カーネル全体を `ld -r` で1つの再配置可能オブジェクト(vmlinux)に
まとめ、`objcopy -G lkl_*` で公開シンボルを絞って lkl.o にする。この2段階で弱いシンボルが
壊れる (binutils 2.41 / 2.47 で確認)。

ld -r (vmlinux の時点):
  1. weak external の既定シンボル番号 (tagndx) を、結合後の番号に付け替えない
  2. 通常の参照が weak external より先に現れると、強い未定義として出力する
     (syscall テーブルが sys_ni.o より先なので sys_futex などが未定義になる)
  3. 弱い関数への再配置の加数に、既定の本体が「元のオブジェクト内で」あったオフセットが残る
     (弱い関数が強い定義に解決済みでも残る)
objcopy -G (lkl.o の時点):
  4. weak external の記録が、補助レコードの値をセクション番号とする「ローカル定義」に化ける
     (例: arch_cpu_idle_exit が .debug_line+0x1f25 に定義されたことになる)

結果として、弱い関数の呼び出しが 0 番地や無関係な場所に飛ぶ。

対処: 壊れる前の vmlinux から、弱い関数 X (既定の本体 `.weak.X.<接尾辞>` を持つもの) の
正しい行き先を求める。強い定義 (大域) があればそれ、無ければ既定の本体。objcopy は
セクション内オフセットを変えないので、(セクション名, オフセット) はそのまま lkl.o で使える。
lkl.o では
  - X の大域定義を正しい行き先に追加する
  - それ以外の X の記録 (化けた定義、未定義、weak external) をすべて通常の外部参照にする
  - X への再配置の加数を 0 にする (弱い関数の正しい加数は 0)。弱いデータ (init/version.c の init_uts_ns など)
    は加数が構造体のメンバーの位置で正しいので触らない (0 にすると /proc/sys/kernel/hostname などが全部
    先頭の sysname を指していた)

あわせて、最終リンクを妨げるセクションも直す(下の説明を参照)。

使い方: pe-weak-fixup.py lkl.o vmlinux 出力.o [objcopy]
"""
import os
import struct
import subprocess
import sys

lklo, vmlinux, dst = sys.argv[1], sys.argv[2], sys.argv[3]
objcopy = sys.argv[4] if len(sys.argv) > 4 else "x86_64-w64-mingw32-objcopy"

STYP_MASK = 0xE0  # CNT_CODE | CNT_INITIALIZED_DATA | CNT_UNINITIALIZED_DATA


class Coff:
    def __init__(self, path, writable=False):
        with open(path, "rb") as f:
            self.d = bytearray(f.read()) if writable else f.read()
        d = self.d
        self.nsec, = struct.unpack_from("<H", d, 2)
        self.symptr, self.nsyms = struct.unpack_from("<II", d, 8)
        self.opthdr, = struct.unpack_from("<H", d, 16)
        self.strtab = self.symptr + self.nsyms * 18

    def _str(self, off):
        off += self.strtab
        return self.d[off:self.d.index(b"\0", off)].decode()

    def sections(self):
        """[(番号(1始まり), 名前, ヘッダ位置)]"""
        out = []
        for s in range(self.nsec):
            h = 20 + self.opthdr + s * 40
            nm = self.d[h:h + 8].rstrip(b"\0").decode()
            if nm.startswith("/"):
                nm = self._str(int(nm[1:]))
            out.append((s + 1, nm, h))
        return out

    def symbols(self):
        """(番号, 名前, 値, セクション番号, 型, 記憶域クラス, 記録位置)"""
        i = 0
        d = self.d
        while i < self.nsyms:
            p = self.symptr + i * 18
            if d[p:p + 4] == b"\0\0\0\0":
                name = self._str(struct.unpack_from("<I", d, p + 4)[0])
            else:
                name = d[p:p + 8].rstrip(b"\0").decode()
            val, sec, ty = struct.unpack_from("<IhH", d, p + 8)
            scl, naux = d[p + 16], d[p + 17]
            yield i, name, val, sec, ty, scl, p
            i += 1 + naux


# --- vmlinux から弱い関数の正しい行き先を求める --------------------------------
vm = Coff(vmlinux)
vm_secname = {n: nm for n, nm, _ in vm.sections()}
# セクションがコードか (IMAGE_SCN_CNT_CODE)。弱いデータ (init_uts_ns など) の再配置の加数は構造体のメンバーの
# 位置で、ld -r の後も正しいので 0 にしない
vm_code = {nm: bool(struct.unpack_from("<I", vm.d, h + 36)[0] & 0x20) for n, nm, h in vm.sections()}
defaults = {}
strong = {}
for _, name, val, sec, ty, scl, _ in vm.symbols():
    if sec <= 0:
        continue
    if name.startswith(".weak."):
        # ".weak.<名前>.<接尾辞>"。関数名に '.' は入らないので最初の '.' で切る
        defaults.setdefault(name[len(".weak."):].split(".", 1)[0], (vm_secname[sec], val))
    elif scl == 2:
        strong.setdefault(name, (vm_secname[sec], val))
del vm

target = {}
n_strong = 0
for name, loc in defaults.items():
    if name in strong:
        target[name] = strong[name]
        n_strong += 1
    else:
        target[name] = loc

# --- lkl.o: セクション属性の修正と大域シンボルの追加 ------------------------------
lo = Coff(lklo)
lo_sections = lo.sections()
count = {}
for _, nm, _ in lo_sections:
    count[nm] = count.get(nm, 0) + 1

args = []
flagless = []
for _, nm, h in lo_sections:
    size, = struct.unpack_from("<I", lo.d, h + 16)
    chars, = struct.unpack_from("<I", lo.d, h + 36)
    # フラグの無い空セクション (__ex_table、.notes など) は最終リンクでアドレス 0 に置かれ、
    # .text からの REL32 参照が届かなくなるので属性を付ける
    if size == 0 and (chars & STYP_MASK) == 0:
        flagless.append(nm)
        args.append(f"--set-section-flags={nm}=alloc,load,readonly,data")
    # SEH 用の巻き戻し情報 (.pdata/.xdata) はリンカスクリプトで捨てた .exit.text も指していて
    # 最終リンクで解決できない。カーネルのコードを SEH で巻き戻すことはない
    # (例外は VEH で先に処理する) ので取り除く。デバッガのスタック表示は粗くなる。
    if nm.startswith((".pdata", ".xdata")):
        args.append(f"--remove-section={nm}")
del lo

# 大域シンボルは元の名前だとホスト側の名前 (trap_init など) とぶつかるので、
# 接頭辞を付けた名前で定義し、参照側も同じ名前に付け替える
PREFIX = "__lklweak_"
for name in sorted(target):
    secname, val = target[name]
    if count.get(secname, 0) != 1:
        sys.exit(f"{name} の行き先セクション {secname} が lkl.o で一意に決まりません")
    args.append(f"--redefine-sym={name}={PREFIX}{name}")
    kind = "function" if vm_code.get(secname, True) else "object"
    args.append(f"--add-symbol={PREFIX}{name}={secname}:0x{val:x},global,{kind}")

# --- 先に lkl.o 上で X の記録を通常の外部参照にし、再配置の加数を 0 にする -----------
# 化けた記録は .xdata などのセクションに「定義」されていることがある。objcopy でそのセクションを
# 消すと記録も再配置も一緒に消え、呼び出しの変位が 0 (次の命令への call) で残ってしまう。
# そのため objcopy より前に未定義へ付け替えておく。
REL_SIZE = {1: 8, 2: 4, 3: 4, 4: 4, 5: 4, 6: 4, 7: 4, 8: 4, 9: 4, 0xB: 4}
out = Coff(lklo, writable=True)
d = out.d
redirected = set()
func_syms = set()  # 加数を 0 にするもの (弱い関数だけ。弱いデータは加数がメンバーの位置)
for i, name, val, sec, ty, scl, p in out.symbols():
    if name not in target:
        continue
    struct.pack_into("<IhH", d, p + 8, 0, 0, ty)  # 値0・未定義
    d[p + 16] = 2                                  # IMAGE_SYM_CLASS_EXTERNAL
    redirected.add(i)
    if vm_code.get(target[name][0], True):
        func_syms.add(i)

zeroed = 0
for _, _, h in out.sections():
    rawptr, relptr = struct.unpack_from("<II", d, h + 20)
    nrel, = struct.unpack_from("<H", d, h + 32)
    flags, = struct.unpack_from("<I", d, h + 36)
    first = 0
    if flags & 0x01000000:  # IMAGE_SCN_LNK_NRELOC_OVFL
        nrel, = struct.unpack_from("<I", d, relptr)
        first = 1
    for r in range(first, nrel):
        va, symidx, typ = struct.unpack_from("<IIH", d, relptr + r * 10)
        if symidx not in func_syms or typ not in REL_SIZE:
            continue
        fmt = "<q" if REL_SIZE[typ] == 8 else "<i"
        if struct.unpack_from(fmt, d, rawptr + va)[0] != 0:
            struct.pack_into(fmt, d, rawptr + va, 0)
            zeroed += 1

tmp = dst + ".tmp"
with open(tmp, "wb") as f:
    f.write(d)
del out, d

# 引数はファイルで渡す (弱いシンボルが多いと、Windows のコマンド行の上限 32767 文字を超えて CreateProcess が
# WinError 206 で失敗する)。objcopy は @ファイル を読む。空白や引用符を含む名前は無いが、念のため引用する
argfile = dst + ".args"
with open(argfile, "w", encoding="utf-8") as f:
    for a in args:
        f.write('"' + a.replace("\\", "\\\\").replace('"', '\\"') + '"\n')
subprocess.run([objcopy, "@" + argfile, tmp, dst], check=True)
os.remove(argfile)
os.remove(tmp)

added = set()
for _, name, _, sec, _, scl, _ in Coff(dst).symbols():
    if name.startswith(PREFIX) and scl == 2 and sec > 0:
        added.add(name[len(PREFIX):])
missing = sorted(set(target) - added)
print(f"弱い関数 {len(target)} 個 (強い定義へ {n_strong}、既定の本体へ "
      f"{len(target) - n_strong}): 記録の付け替え {len(redirected)} 個、加数を0に {zeroed} 個")
if flagless:
    print("属性を付けた空セクション:", " ".join(flagless))
if missing:
    sys.exit(f"大域定義の追加に失敗しました: {' '.join(missing[:10])}")
