# 予約だけの区画 (memfd、共有の匿名メモリ) の動きを WSL2 と比べる: 穴は 0、write が写像に、写像の書き込みが read に、
# 2 つ目のビュー、fork、ほかのプロセスの写像、縮めて広げる、mprotect。全部 ok なら WSL2 と同じ
#   python3 memfdsem.py
import os, mmap, sys
R = []
def ok(name, cond): R.append("%s=%s" % (name, "ok" if cond else "NG"))
SZ = 8 << 20
fd = os.memfd_create("t"); os.ftruncate(fd, SZ)
m = mmap.mmap(fd, SZ, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
ok("hole0", m[5 << 20] == 0 and m[:16] == b"\0" * 16)
os.pwrite(fd, b"hello", 3 << 20)                      # write() into a hole shows in mapping
ok("write2map", m[3 << 20:(3 << 20) + 5] == b"hello")
m[6 << 20:(6 << 20) + 3] = b"abc"                      # mapping write shows in read()
ok("map2read", os.pread(fd, 3, 6 << 20) == b"abc")
m2 = mmap.mmap(fd, SZ, mmap.MAP_SHARED, mmap.PROT_READ)  # second view sees both
ok("view2", m2[6 << 20:(6 << 20) + 3] == b"abc" and m2[3 << 20:(3 << 20) + 5] == b"hello")
pid = os.fork()
if pid == 0:
    m[7 << 20] = 0x5a                                 # child writes untouched page
    os._exit(0 if m[6 << 20] == ord("a") else 3)
_, st = os.waitpid(pid, 0)
ok("fork", os.WEXITSTATUS(st) == 0 and m[7 << 20] == 0x5a)
# another process maps via /proc/self/fd
pid = os.fork()
if pid == 0:
    f2 = os.open("/proc/%d/fd/%d" % (os.getppid(), fd), os.O_RDWR)
    m3 = mmap.mmap(f2, SZ, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
    m3[1 << 20] = 0x33
    os._exit(0 if m3[6 << 20] == ord("a") else 4)
_, st = os.waitpid(pid, 0)
ok("otherproc", os.WEXITSTATUS(st) == 0 and m[1 << 20] == 0x33)
m.flush()
os.ftruncate(fd, 4 << 20); os.ftruncate(fd, SZ)        # shrink then grow: tail zero
ok("truncgrow", os.pread(fd, 3, 6 << 20) == b"\0\0\0")
m4 = mmap.mmap(fd, 16 << 20 if False else SZ, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
ok("m4", m4[3 << 20:(3 << 20) + 5] == b"hello")
# anonymous shared + fork
a = mmap.mmap(-1, 32 << 20, mmap.MAP_SHARED | mmap.MAP_ANONYMOUS)
pid = os.fork()
if pid == 0:
    a[20 << 20] = 7; os._exit(0)
os.waitpid(pid, 0)
ok("anon", a[20 << 20] == 7 and a[25 << 20] == 0)


# mprotect on untouched lazy pages, then access
import ctypes
libc = ctypes.CDLL(None, use_errno=True)
fd5 = os.memfd_create("p"); os.ftruncate(fd5, 4 << 20)
p = libc.mmap(None, 4 << 20, 3, 1, fd5, 0)
libc.mmap.restype = ctypes.c_void_p
p = ctypes.c_void_p(libc.mmap(None, ctypes.c_size_t(4 << 20), 3, 1, fd5, ctypes.c_long(0))).value
r1 = libc.mprotect(ctypes.c_void_p(p + (1 << 20)), ctypes.c_size_t(1 << 20), 1)
r2 = libc.mprotect(ctypes.c_void_p(p + (1 << 20)), ctypes.c_size_t(1 << 20), 3)
ctypes.memmove(p + (1 << 20) + 10, b"zz", 2)
ok("mprotect", r1 == 0 and r2 == 0 and os.pread(fd5, 2, (1 << 20) + 10) == b"zz")
print(" ".join(R))