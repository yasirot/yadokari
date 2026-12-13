#!/usr/bin/env python3
"""i386 の syscall の番号から x86-64 の番号への表 (src/runtime/sys32tab.h) を作る。

使い方: gen-sys32.py <Linux のソース>/arch/x86/entry/syscalls > src/runtime/sys32tab.h

i386 の名前と同じ名前が x86-64 (common か 64) にあり、i386 の側に compat の入口が無く、ia32 / time32 / old の
入口でもないものだけを表に入れる (引数を 32 ビットから広げるだけでよいもの)。ほかは 0 で、sys32.c が個別に扱う。
*32 の名前 (getuid32 など、32 ビットの uid の版) は 32 を外した名前に当てる (x86-64 の uid は 32 ビット)。
"""
import re
import sys

d = sys.argv[1]


def read(name):
    rows = []
    for line in open(f"{d}/{name}"):
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        f = line.split()
        rows.append(f)
    return rows


x64 = {}
for f in read("syscall_64.tbl"):
    nr, abi, name = int(f[0]), f[1], f[2]
    if abi in ("common", "64") and len(f) >= 4:
        x64[name] = nr

ALIAS = {
    "lchown32": "lchown", "getuid32": "getuid", "getgid32": "getgid", "geteuid32": "geteuid",
    "getegid32": "getegid", "setreuid32": "setreuid", "setregid32": "setregid", "getgroups32": "getgroups",
    "setgroups32": "setgroups", "fchown32": "fchown", "setresuid32": "setresuid", "getresuid32": "getresuid",
    "setresgid32": "setresgid", "getresgid32": "getresgid", "chown32": "chown", "setuid32": "setuid",
    "setgid32": "setgid", "setfsuid32": "setfsuid", "setfsgid32": "setfsgid", "sendfile64": "sendfile",
    # 64 ビットの時刻の版 (y2038)。構造体は x86-64 と同じ
    "clock_gettime64": "clock_gettime", "clock_settime64": "clock_settime", "clock_adjtime64": "clock_adjtime",
    "clock_getres_time64": "clock_getres", "clock_nanosleep_time64": "clock_nanosleep",
    "timer_gettime64": "timer_gettime", "timer_settime64": "timer_settime", "timerfd_gettime64": "timerfd_gettime",
    "timerfd_settime64": "timerfd_settime", "utimensat_time64": "utimensat", "mq_timedsend_time64": "mq_timedsend",
    "mq_timedreceive_time64": "mq_timedreceive", "semtimedop_time64": "semtimedop", "futex_time64": "futex",
    "sched_rr_get_interval_time64": "sched_rr_get_interval",
}
# i386 の名前が x86-64 と同じでも、引数の形が違うもの (16 ビットの uid、古い構造体など)。sys32.c が扱うか ENOSYS
DIFFERENT = {
    "lchown", "chown", "fchown", "getuid", "getgid", "geteuid", "getegid", "setuid", "setgid", "setreuid",
    "setregid", "getgroups", "setgroups", "setfsuid", "setfsgid", "setresuid", "getresuid", "setresgid",
    "getresgid", "uname", "mmap", "select", "readdir", "socketcall", "ipc", "sigreturn", "vm86", "vm86old",
    "olduname", "oldolduname", "set_thread_area", "get_thread_area", "modify_ldt", "personality",
}

rows = read("syscall_32.tbl")
top = max(int(f[0]) for f in rows) + 1
tab = [0] * top
names = [""] * top
for f in rows:
    nr, name = int(f[0]), f[2]
    names[nr] = name
    entry = f[3] if len(f) >= 4 else ""
    compat = f[4] if len(f) >= 5 and f[4] != "-" else ""
    if not entry or compat or re.search(r"ia32|time32|_old|old|32$", entry) and name not in ALIAS:
        continue
    if name in DIFFERENT:
        continue
    tgt = ALIAS.get(name, name)
    if tgt in x64:
        tab[nr] = x64[tgt] + 1  # 0 は「表に無い」なので 1 足す

print("/* tools/gen-sys32.py が arch/x86/entry/syscalls/syscall_{32,64}.tbl から作った表。手で直さない */")
print(f"#define SYS32_MAX {top}")
print("/* i386 の番号 → x86-64 の番号 + 1 (0 は sys32.c が個別に扱うもの) */")
print("static const unsigned short sys32_x64[SYS32_MAX] = {")
for nr in range(top):
    if tab[nr]:
        print(f"\t[{nr}] = {tab[nr]}, /* {names[nr]} */")
print("};")
print("/* i386 の名前 (ログ) */")
print("static const char *const sys32_name[SYS32_MAX] = {")
for nr in range(top):
    if names[nr]:
        print(f'\t[{nr}] = "{names[nr]}",')
print("};")
