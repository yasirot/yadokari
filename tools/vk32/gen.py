#!/usr/bin/env python3
"""
32 ビットの Linux のプログラムの Vulkan を、yadokari の ydkproc の中の 64 ビットの Vulkan のドライバー
(Windows の DLL。Mesa の dzn) につなぐブリッジのコードを、Vulkan の定義 (vk.xml) から作る (internal/vk32.md)。

  python3 gen.py <vk.xml> <出力のフォルダ> [-v]

作るもの:
  vk32_stubs.c  32 ビットの側 (Linux の i386 の .so)。コマンドごとに、引数の並び (cdecl のスタック) を指して
                vk32_enter (tools/vk32/icd.c) に渡すだけの asm の関数と、名前から関数を引く表
  vk32_gen.h    64 ビットの側 (ydkproc。src/runtime/vk32.c が読む)。構造体ごとの 32 ビットと 64 ビットの並び
                (メンバーの種類、位置、数の決め方) の表と、コマンドごとに型の付いた呼び出し
  vk32_check.c  並びの確かめ。gcc -m32 と x86_64-w64-mingw32-gcc で通れば、表の位置と大きさは C の並びと同じ

32 ビットと 64 ビットで違うのは、ポインタと size_t の幅 (4 と 8)、構造体の中の 64 ビットの値のアライメント (i386 は 4、
x64 は 8)、ディスパッチできるハンドル (ポインタ)。ディスパッチできないハンドルは、どちらでも 64 ビットの値。
64 ビットの側は Windows の x64 (LLP64) で、Vulkan の型ではほかに違いが無い。並びが同じで、中にポインタも
ディスパッチできるハンドルも無い構造体 (plain) は、変換せずにポインタを広げるだけにする
"""
import sys
import os
import re
import zlib
import xml.etree.ElementTree as ET

VKXML, OUT = sys.argv[1], sys.argv[2]
VERBOSE = "-v" in sys.argv
root = ET.parse(VKXML).getroot()

def api_ok(e):
    a = e.get("api")
    return a is None or "vulkan" in a.split(",")

# --- 型 ---------------------------------------------------------------------------------------
SCALARS = {
    "void": (0, 1), "char": (1, 1), "float": (4, 4), "double": (8, 8),
    "uint8_t": (1, 1), "int8_t": (1, 1), "uint16_t": (2, 2), "int16_t": (2, 2),
    "uint32_t": (4, 4), "int32_t": (4, 4), "uint64_t": (8, 8), "int64_t": (8, 8),
    "int": (4, 4), "size_t": (0, 0),  # size_t は scalar_layout で別に扱う
}
types = {}
aliases = {}
for t in root.find("types"):
    if t.tag != "type" or not api_ok(t):
        continue
    nm = t.find("name")
    if nm is None:
        nm = t.find("proto/name")  # 新しい vk.xml の funcpointer
    name = t.get("name") or (nm.text if nm is not None else None)
    if not name:
        continue
    if t.get("alias"):
        aliases[name] = t.get("alias")
        continue
    types[name] = t

def resolve(n):
    while n in aliases:
        n = aliases[n]
    return n

def category(n):
    n = resolve(n)
    if n in SCALARS:
        return "scalar"
    t = types.get(n)
    if t is None:
        return "unknown"
    return t.get("category") or "external"

def basetype_of(n):
    t = types[resolve(n)]
    tt = t.find("type")
    if t.get("category") == "bitmask":
        return tt.text if tt is not None else "uint32_t"
    if t.get("category") == "basetype":
        return tt.text if tt is not None else None
    return None

def is_dispatchable(n):
    t = types.get(resolve(n))
    return t is not None and t.get("category") == "handle" and t.find("type") is not None and \
        t.find("type").text == "VK_DEFINE_HANDLE"

consts = {}
for en in root.findall("enums"):
    if en.get("name") == "API Constants":
        for e in en.findall("enum"):
            if e.get("value"):
                v = e.get("value").replace("U", "").replace("(", "").replace(")", "")
                try:
                    consts[e.get("name")] = int(v, 0)
                except ValueError:
                    pass
        for e in en.findall("enum"):
            if e.get("alias") and e.get("alias") in consts:
                consts[e.get("name")] = consts[e.get("alias")]

# sType の値
stype_value = {}
for en in root.findall("enums"):
    if en.get("name") == "VkStructureType":
        for e in en.findall("enum"):
            if e.get("value"):
                stype_value[e.get("name")] = int(e.get("value"))
def ext_enum_value(e, num):
    v = 1000000000 + (int(e.get("extnumber") or num) - 1) * 1000 + int(e.get("offset"))
    return -v if e.get("dir") == "-" else v
for ext in root.find("extensions"):
    for req in ext.findall("require"):
        for e in req.findall("enum"):
            if e.get("extends") == "VkStructureType" and e.get("offset") is not None:
                stype_value[e.get("name")] = ext_enum_value(e, ext.get("number"))
for feat in root.findall("feature"):
    for req in feat.findall("require"):
        for e in req.findall("enum"):
            if e.get("extends") == "VkStructureType" and e.get("offset") is not None:
                stype_value[e.get("name")] = ext_enum_value(e, 0)
for _ in range(3):
    for feat in [*root.findall("feature"), *root.find("extensions")]:
        for req in feat.findall("require"):
            for e in req.findall("enum"):
                if e.get("extends") == "VkStructureType" and e.get("alias") in stype_value:
                    stype_value[e.get("name")] = stype_value[e.get("alias")]

# --- メンバーと引数 ---------------------------------------------------------------------------
class Decl:
    def __init__(self, e):
        self.name = e.find("name").text
        self.type = e.find("type").text
        # <comment> の中 ("memoryTypes[]" など) は数えない
        text = (e.text or "") + "".join((c.text or "") + (c.tail or "") for c in e if c.tag != "comment") + \
            "".join(c.tail or "" for c in e if c.tag == "comment")
        tail_after_type = e.find("type").tail or ""
        self.const = "const" in (e.text or "")
        self.ptr = tail_after_type.count("*")
        self.const2 = "const" in tail_after_type
        self.len = e.get("len") or e.get("altlen")
        self.values = e.get("values")
        after = text.split(self.name, 1)[1] if self.name in text else ""
        dims = []
        for d in re.findall(r"\[([^\]]*)\]", after):
            d = d.strip()
            dims.append(int(d) if d.isdigit() else consts.get(d))
        self.dims = dims
        m = re.match(r"\s*:\s*(\d+)", after)
        self.bitfield = int(m.group(1)) if m else 0

structs = {}
for n, t in types.items():
    if t.get("category") in ("struct", "union"):
        structs[n] = (t.get("category"), [Decl(m) for m in t.findall("member") if api_ok(m)])

layout_cache = {}
UNSUP = set()

def scalar_layout(n, abi):
    n = resolve(n)
    if n == "size_t":
        return (4, 4) if abi == 32 else (8, 8)
    if n in SCALARS:
        s, a = SCALARS[n]
        if abi == 32 and s == 8:
            a = 4
        return (s, a)
    cat = category(n)
    if cat == "enum":
        return (4, 4)
    if cat in ("bitmask", "basetype"):
        b = basetype_of(n)
        return scalar_layout(b, abi) if b else None
    if cat == "handle":
        if is_dispatchable(n):
            return (4, 4) if abi == 32 else (8, 8)
        return (8, 4) if abi == 32 else (8, 8)
    if cat == "funcpointer":
        return (4, 4) if abi == 32 else (8, 8)
    return None

def member_layout(d, abi):
    if d.ptr:
        return (4, 4) if abi == 32 else (8, 8)
    s = scalar_layout(d.type, abi)
    if s is None:
        n = resolve(d.type)
        if n not in structs:
            return None
        s = struct_layout(n, abi)
        if s is None:
            return None
    size, al = s[0], s[1]
    for dim in d.dims:
        if dim is None:
            return None
        size *= dim
    return (size, al)

def struct_layout(n, abi):
    key = (n, abi)
    if key in layout_cache:
        return layout_cache[key]
    layout_cache[key] = None
    kind, mem = structs[n]
    off = 0
    maxal = 1
    offs = []
    bits = 0  # ビットフィールドの詰め (uint32_t の中)
    for d in mem:
        ml = member_layout(d, abi)
        if ml is None:
            UNSUP.add(n)
            return None
        size, al = ml
        if d.bitfield:
            # Vulkan のビットフィールドは uint32_t の 24:8 の組だけ (VkAccelerationStructureInstanceKHR)
            if bits == 0:
                off = (off + 3) // 4 * 4
                offs.append(off)
                bits = 32
            else:
                offs.append(off)
            bits -= d.bitfield
            if bits <= 0:
                bits = 0
                off += 4
            maxal = max(maxal, 4)
            continue
        if kind == "union":
            offs.append(0)
            off = max(off, size)
        else:
            off = (off + al - 1) // al * al
            offs.append(off)
            off += size
        maxal = max(maxal, al)
    size = (off + maxal - 1) // maxal * maxal
    res = (size, maxal, offs)
    layout_cache[key] = res
    return res

def has_bitfield(n):
    return any(d.bitfield for d in structs[resolve(n)][1])

def plain(n):
    """32 ビットと 64 ビットで並びが同じで、中にポインタもディスパッチできるハンドルも無い"""
    n = resolve(n)
    if n not in structs:
        return scalar_layout(n, 32) == scalar_layout(n, 64) and not (category(n) == "handle" and is_dispatchable(n)) \
            and category(n) != "funcpointer" and n != "size_t"
    a, b = struct_layout(n, 32), struct_layout(n, 64)
    if a is None or b is None or a != b:
        return False
    for d in structs[n][1]:
        if d.ptr or d.name == "pNext" or not plain(d.type):
            return False
    return True

# --- メンバーの種類 (src/runtime/vk32.c の VK32_K_* と同じ) ------------------------------------
K_COPY, K_DHANDLE, K_SIZE, K_PNEXT, K_PTR_RAW, K_PTR_STRUCT, K_PTR_STRS, K_PTR_DHANDLES, K_INLINE, K_UNSUP, \
    K_PTR_SIZE = range(11)

struct_ids = {}
struct_list = []
def sid(n):
    n = resolve(n)
    if n not in struct_ids:
        struct_ids[n] = len(struct_list)
        struct_list.append(n)
    return struct_ids[n]

def count_ref(d, mem):
    """len が同じ構造体のほかのメンバーなら、その添字。-1 は 1 個、-2 は NUL で終わる、-3 は分からない"""
    if not d.len:
        return -1
    first = d.len.split(",")[0]
    if first == "null-terminated":
        return -2
    for i, m in enumerate(mem):
        if m.name == first:
            return i
    return -3

def member_desc(d, mem):
    """(種類, a, b)。a は構造体の番号、b は数 (INLINE は配列の数、ポインタは count_ref)"""
    n = resolve(d.type)
    if n in structs and (struct_layout(n, 32) is None or struct_layout(n, 64) is None):
        return (K_UNSUP, 0, 0)
    if d.name == "pNext" and d.ptr == 1:
        return (K_PNEXT, 0, 0)
    if d.ptr == 0:
        cnt = 1
        for x in d.dims:
            cnt *= x
        if n in structs and not plain(n):
            return (K_INLINE, sid(n), cnt)
        if category(n) == "handle" and is_dispatchable(n):
            return (K_DHANDLE, 0, cnt)
        if n == "size_t":
            return (K_SIZE, 0, cnt)
        if category(n) == "funcpointer":
            return (K_UNSUP, 0, 0)
        return (K_COPY, 0, 0)
    cnt = count_ref(d, mem)
    if d.ptr == 2:
        if n == "char":
            return (K_PTR_STRS, 0, cnt)
        return (K_UNSUP, 0, 0)
    if n == "size_t":
        return (K_PTR_SIZE, 0, cnt)
    if category(n) == "handle" and is_dispatchable(n):
        return (K_PTR_DHANDLES, 0, cnt)
    if n not in structs or plain(n):
        return (K_PTR_RAW, 0, cnt)
    return (K_PTR_STRUCT, sid(n), cnt)

# --- コマンド ---------------------------------------------------------------------------------
cmds = {}
cmd_alias = {}
for c in root.find("commands"):
    if not api_ok(c):
        continue
    if c.get("alias"):
        cmd_alias[c.get("name")] = c.get("alias")
        continue
    proto = c.find("proto")
    cmds[proto.find("name").text] = (proto.find("type").text, [Decl(p) for p in c.findall("param") if api_ok(p)])

# 入れるコマンド: Vulkan 1.0〜1.3 (新しい vk.xml は VK_BASE_VERSION_1_0 などにも分けている)
wanted = []
for feat in root.findall("feature"):
    fn = feat.get("name")
    if not api_ok(feat) or "VERSION" not in fn or fn[-4:] not in ("_1_0", "_1_1", "_1_2", "_1_3"):
        continue
    for req in feat.findall("require"):
        for c in req.findall("command"):
            if c.get("name") not in wanted:
                wanted.append(c.get("name"))

# Android の Vulkan のローダーとドライバーの間の拡張 (窓のバッファ)。中身は 64 ビットの側で手で書く
for ext in root.find("extensions"):
    if ext.get("name") == "VK_ANDROID_native_buffer":
        for req in ext.findall("require"):
            for c in req.findall("command"):
                wanted.append(c.get("name"))

def cmd_real(n):
    while n in cmd_alias:
        n = cmd_alias[n]
    return n

# 64 ビットの側で手で書くもの (vk32.c の vk32_hand_*)。32 ビットの側で手で書くもの (icd.c)
HAND64 = {"vkMapMemory", "vkUnmapMemory", "vkCreateDevice", "vkAllocateMemory", "vkCreateImage", "vkDestroyImage",
          "vkEnumerateDeviceExtensionProperties", "vkGetSwapchainGrallocUsageANDROID", "vkGetSwapchainGrallocUsage2ANDROID",
          "vkAcquireImageANDROID", "vkQueueSignalReleaseImageANDROID"}
HAND32 = {"vkGetInstanceProcAddr": "vk32_gipa", "vkGetDeviceProcAddr": "vk32_gdpa"}

def stack_size(p):
    """i386 の cdecl のスタックでの大きさ"""
    if p.ptr or p.dims:
        return 4
    n = resolve(p.type)
    if n in structs:
        return (struct_layout(n, 32)[0] + 3) // 4 * 4
    return 8 if scalar_layout(n, 32)[0] == 8 else 4

def param_ok(p):
    n = resolve(p.type)
    if p.ptr == 0 and not p.dims:
        return plain(n) if n in structs else scalar_layout(n, 32) is not None
    if n in structs:
        return struct_layout(n, 32) is not None and struct_layout(n, 64) is not None
    return True

gen_cmds = [w for w in wanted if cmd_real(w) in cmds and all(param_ok(p) for p in cmds[cmd_real(w)][1])]
skipped = [w for w in wanted if w not in gen_cmds]

for w in gen_cmds:
    for p in cmds[cmd_real(w)][1]:
        n = resolve(p.type)
        if p.ptr and n in structs and not plain(n):
            sid(n)
# pNext に来うる構造体 (sType を持つもの) を全部
for n, (kind, mem) in structs.items():
    if mem and mem[0].name == "sType" and mem[0].values and struct_layout(n, 32) and struct_layout(n, 64):
        sid(n)
i = 0
while i < len(struct_list):
    n = struct_list[i]
    for d in structs[n][1]:
        member_desc(d, structs[n][1])
    i += 1

# 32 ビットの側と 64 ビットの側の表が同じかの印 (コマンドの番号の並び)。32 ビットの側 (HAL / ICD) は初めにこれを渡し、
# 違えば 64 ビットの側が断る (別々にビルドしたものを混ぜると、違うコマンドを呼んでしまう)。最上位のビットは前の形と分ける印
VK32_ABI = (zlib.crc32("\n".join(gen_cmds).encode()) | 0x80000000) & 0xffffffff

# --- 64 ビットの側 ----------------------------------------------------------------------------
out = ["/* tools/vk32/gen.py が vk.xml から作ったもの。直さない */",
       "enum { VK32_NSTRUCT = %d, VK32_NCMD = %d };" % (len(struct_list), len(gen_cmds)),
       "#define VK32_ABI 0x%08xu" % VK32_ABI]
for ci, w in enumerate(gen_cmds):
    out.append("#define VK32_ID_%s %d" % (w, ci))
for si, n in enumerate(struct_list):
    out.append("#define VK32_SID_%s %d" % (n, si))
out.append("static const struct vk32_member vk32_members[] = {")
first = []
idx = 0
for n in struct_list:
    kind, mem = structs[n]
    l32, l64 = struct_layout(n, 32), struct_layout(n, 64)
    first.append(idx)
    for i, d in enumerate(mem):
        k, a, b = member_desc(d, mem)
        if d.bitfield:
            k = K_COPY
            # 同じ uint32_t に入る次のビットフィールドは飛ばす (前と同じ位置)
            if i and mem[i - 1].bitfield and l32[2][i - 1] == l32[2][i]:
                k = -1
        out.append("\t{%d, %d, %d, %d, %d, %d, %d, %d}, /* %s.%s */" %
                   (k, l32[2][i], l64[2][i], 4 if d.bitfield else member_layout(d, 32)[0],
                    4 if d.bitfield else member_layout(d, 64)[0], a, b, 1 if d.const else 0, n, d.name))
        idx += 1
first.append(idx)
out.append("\t{0}};")
out.append("static const struct vk32_struct vk32_structs[] = {")
for i, n in enumerate(struct_list):
    kind, mem = structs[n]
    st = -1  # sType の無い構造体 (VkApplicationInfo の sType は 0)
    if mem and mem[0].name == "sType" and mem[0].values:
        st = stype_value.get(mem[0].values.split(",")[0], -1)
    out.append("\t{%d, %d, %d, %d, %d, %d, \"%s\"}," % (struct_layout(n, 32)[0], struct_layout(n, 64)[0], first[i],
                                                     first[i + 1] - first[i], st, 1 if kind == "union" else 0, n))
out.append("};")

def count_args(p, params, offs):
    """引数の数の決め方: (数, 数を読む 32 ビットの番地)"""
    if not p.len:
        return ("1", "0")
    f = p.len.split(",")[0]
    if f == "null-terminated":
        return ("-2", "0")
    if "->" in f:
        a, m = f.split("->")
        for qi, q in enumerate(params):
            if q.name == a:
                sn = resolve(q.type)
                mi = [x.name for x in structs[sn][1]].index(m)
                return ("vk32_u32_at(*(const u32 *)(a + %d) + %d)" % (offs[qi], struct_layout(sn, 32)[2][mi]), "0")
    for qi, q in enumerate(params):
        if q.name == f:
            if q.ptr:
                return ("0", "*(const u32 *)(a + %d)" % offs[qi])
            return ("*(const u32 *)(a + %d)" % offs[qi], "0")
    return ("-3", "0")

out.append("static void vk32_call_cmd(unsigned id, const u8 *a, u64 *ret, struct vk32_call *k)")
out.append("{")
out.append("\tswitch (id) {")
for ci, w in enumerate(gen_cmds):
    r = cmd_real(w)
    ret, params = cmds[r]
    out.append("\tcase %d: /* %s */" % (ci, w))
    if w in HAND64:
        out.append("\t\t*ret = vk32_hand_%s(k, a);" % w)
        out.append("\t\tbreak;")
        continue
    offs = []
    o = 0
    for p in params:
        offs.append(o)
        o += stack_size(p)
    # 64 ビットの側は Vulkan のヘッダを使わない。Windows の x64 の呼び出しでは、整数とポインタはどれも 8 バイトの枠
    # (rcx、rdx、r8、r9、スタック)、float と double は同じ位置の xmm なので、型は u64 / float / double で足りる
    args = []
    atypes = []
    for pi, p in enumerate(params):
        n = resolve(p.type)
        off = offs[pi]
        if p.ptr == 0 and not p.dims:
            if n in structs:
                raise SystemExit("値で渡す構造体は扱っていない: %s %s" % (w, p.name))
            if n in ("float", "double"):
                atypes.append(n)
                args.append("*(const %s *)(a + %d)" % (n, off))
            elif category(n) == "handle" and is_dispatchable(n):
                atypes.append("u64")
                args.append("vk32_h64(*(const u32 *)(a + %d))" % off)
            elif stack_size(p) == 8:
                atypes.append("u64")
                args.append("*(const u64 *)(a + %d)" % off)
            else:
                # 32 ビットの値。受け手は下位の 32 ビットだけを見る
                atypes.append("u64")
                args.append("(u64)*(const u32 *)(a + %d)" % off)
            continue
        atypes.append("u64")
        if p.name == "pAllocator":
            args.append("0")  # 32 ビットの関数を 64 ビットの側から呼べないので、割り当てのコールバックは渡さない
            continue
        if p.dims:
            args.append("(u64)*(const u32 *)(a + %d)" % off)
            continue
        k, s, _ = member_desc(p, params)
        cnt, cntp = count_args(p, params, offs)
        args.append("vk32_arg(k, %d, %d, %d, *(const u32 *)(a + %d), %s, %s)" % (k, s, 0 if p.const else 1, off, cnt, cntp))
    out.append("\t\t{")
    for i, x in enumerate(args):
        out.append("\t\t%s a%d = %s;" % (atypes[i], i, x))
    call = "((u64 (*)(%s))k->fn)(%s)" % (", ".join(atypes) or "void", ", ".join("a%d" % i for i in range(len(args))))
    if ret == "void":
        out.append("\t\t%s;" % call)
    elif ret in ("VkResult", "VkBool32", "uint32_t", "int32_t"):
        out.append("\t\t*ret = (u32)%s;" % call)
    else:
        out.append("\t\t*ret = %s;" % call)
    out.append("\t\t}")
    out.append("\t\tbreak;")
out.append("\t}")
out.append("}")
out.append("static const char *const vk32_cmd_names[] = {")
for w in gen_cmds:
    out.append("\t\"%s\"," % cmd_real(w))
out.append("};")
os.makedirs(OUT, exist_ok=True)
open(os.path.join(OUT, "vk32_gen.h"), "w", newline="\n", encoding="utf-8").write("\n".join(out) + "\n")

# --- 32 ビットの側 ----------------------------------------------------------------------------
lib = ["/* tools/vk32/gen.py が vk.xml から作ったもの。直さない */",
       "#define VK_NO_PROTOTYPES",
       "#include <vulkan/vulkan.h>",
       "#define VK32_ABI 0x%08xu" % VK32_ABI,
       "int strcmp(const char *, const char *);",
       "PFN_vkVoidFunction VKAPI_CALL vk32_gipa(VkInstance, const char *);",
       "PFN_vkVoidFunction VKAPI_CALL vk32_gdpa(VkDevice, const char *);",
       "/* s_* : eax にコマンドの番号を入れ、vk32_enter_asm (icd.c) へ。引数はスタックの 4(%esp) から */"]
for ci, w in enumerate(gen_cmds):
    if w in HAND32:
        continue
    lib.append("__asm__(\".text\\n.p2align 4\\n.type s_%s,@function\\ns_%s:\\n  mov $%d, %%eax\\n  jmp vk32_enter_asm\\n\");"
               % (w, w, ci))
    lib.append("void s_%s(void);" % w)
lib.append("static const struct { const char *name; PFN_vkVoidFunction fn; } vk32_fns[] = {")
for w in gen_cmds:
    lib.append("\t{\"%s\", (PFN_vkVoidFunction)%s}," % (w, HAND32.get(w, "s_" + w)))
# 拡張の名前の別名 (vkGetPhysicalDeviceProperties2KHR など。Android のローダーは KHR の名前で引く)
for a, t in sorted(cmd_alias.items()):
    if t in gen_cmds and a not in gen_cmds:
        lib.append("\t{\"%s\", (PFN_vkVoidFunction)%s}," % (a, HAND32.get(t, "s_" + t)))
lib.append("};")
lib.append("PFN_vkVoidFunction vk32_lookup(const char *name)\n{\n"
           "\tfor (unsigned i = 0; i < sizeof vk32_fns / sizeof vk32_fns[0]; i++)\n"
           "\t\tif (!strcmp(vk32_fns[i].name, name))\n\t\t\treturn vk32_fns[i].fn;\n\treturn 0;\n}")
open(os.path.join(OUT, "vk32_stubs.c"), "w", newline="\n", encoding="utf-8").write("\n".join(lib) + "\n")

# --- 並びの確かめ -----------------------------------------------------------------------------
# vulkan_core.h にある構造体だけ (プラットフォームのものと beta はヘッダが要る)
hdr = os.path.join(os.path.dirname(VKXML), "..", "..", "..", "include", "vulkan", "vulkan_core.h")
core = open(hdr, encoding="utf-8").read() if os.path.exists(hdr) else ""
chk = ["/* tools/vk32/gen.py が作ったもの。gcc -m32 -c と x86_64-w64-mingw32-gcc -c で通ること */",
       "#include <stddef.h>", "#include <vulkan/vulkan_core.h>",
       "#if defined(__i386__)", "#define L(a, b) a", "#elif defined(__x86_64__)", "#define L(a, b) b", "#endif",
       "#define C(c) _Static_assert(c, #c)"]
nchk = 0
for n in struct_list:
    if "} %s;" % n not in core:
        continue
    kind, mem = structs[n]
    l32, l64 = struct_layout(n, 32), struct_layout(n, 64)
    chk.append("C(sizeof(%s) == L(%d, %d));" % (n, l32[0], l64[0]))
    for i, d in enumerate(mem):
        if not d.bitfield:
            chk.append("C(offsetof(%s, %s) == L(%d, %d));" % (n, d.name, l32[2][i], l64[2][i]))
    nchk += 1
open(os.path.join(OUT, "vk32_check.c"), "w", newline="\n", encoding="utf-8").write("\n".join(chk) + "\n")

print("コマンド %d 個 (飛ばした %d 個)、構造体 %d 個 (並びを計算できない %d 個、確かめる %d 個)" %
      (len(gen_cmds), len(skipped), len(struct_list), len(UNSUP), nchk))
if skipped:
    print("飛ばしたコマンド:", " ".join(skipped))
if VERBOSE:
    print("並びを計算できない構造体:", " ".join(sorted(UNSUP)))
