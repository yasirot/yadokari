# 作ってすぐ写す 64MB の memfd (ART の JIT の置き場の形) を n 個写して 1 ページずつ触り、10 秒待つ。その間の Windows の
# コミットの増えを外から測る (直す前は 1 個 64MB、直した後はほぼ触った分だけ)
#   python3 memfdfresh.py [n]
import os, mmap, time, sys
n = int(sys.argv[1]) if len(sys.argv) > 1 else 1
ms = []
for i in range(n):
    fd = os.memfd_create("jit-cache")
    os.ftruncate(fd, 64 << 20)
    m = mmap.mmap(fd, 64 << 20, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
    m[100] = 1
    ms.append((fd, m))
print("mapped", n); sys.stdout.flush()
time.sleep(10)
print("check", ms[0][1][100], os.pread(ms[0][0], 1, 100))