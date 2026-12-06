"""PyTorch の GPU の計算を CPU と比べる (internal/usage.md)。PyTorch の入ったコンテナの中などで:
    docker exec -i <コンテナ> python3 - < tests/linux/torchcheck.py
値は「CPU との差の最大 / CPU の値の最大」。転送と位置の表は 0、fp32 は 1e-4 前後、fp16 / bf16 は 1e-2 より小さければ正しい"""
import torch
import torch.nn.functional as F

torch.manual_seed(0)


def rel(name, ref, got):
    if ref.is_complex():
        ref, got = ref.to(torch.complex128), got.cpu().to(torch.complex128)
    else:
        ref, got = ref.double(), got.cpu().double()
    print(f"{name:36s} {((ref - got).abs().max() / ref.abs().max()).item():.2e}", flush=True)


print(torch.__version__, torch.version.cuda, torch.backends.cudnn.version(), torch.cuda.get_device_name())

# 転送 (ふつう、ピン留めのメモリと非同期、小さなもの)
a = torch.randn(2048, 2048)
rel('転送', a, a.cuda())
p = torch.randn(4096, 4096).pin_memory()
g = p.to('cuda', non_blocking=True)
torch.cuda.synchronize()
rel('pinned -> gpu', p, g)
h = torch.empty_like(p).pin_memory()
h.copy_(g, non_blocking=True)
torch.cuda.synchronize()
rel('gpu -> pinned', p, h)
for v in (1.0, 2.0, 3.0):
    p.fill_(v)
    g = p.to('cuda', non_blocking=True)
    torch.cuda.synchronize()
    print(f"  pinned に {v} を書いて送る -> GPU で {g.mean().item()}", flush=True)
small = torch.arange(1, 65, dtype=torch.float32)
rel('list -> cuda', small, torch.tensor(list(range(1, 65)), dtype=torch.float32, device='cuda'))
s = torch.cuda.Stream()
with torch.cuda.stream(s):
    g = small.to('cuda', non_blocking=True) * 2
s.synchronize()
rel('small non_blocking on stream', small * 2, g)

# 行列の積
b = torch.randn(2048, 2048)
rel('matmul fp32', a @ b, a.cuda() @ b.cuda())
rel('matmul bf16', a.bfloat16().float() @ b.bfloat16().float(), a.cuda().bfloat16() @ b.cuda().bfloat16())
rel('matmul fp16', a.half().float() @ b.half().float(), a.cuda().half() @ b.cuda().half())

# 畳み込み (cuDNN。conv3d は 3D の VAE の形)
x = torch.randn(1, 64, 64, 64)
w = torch.randn(64, 64, 3, 3)
ref = F.conv2d(x, w, padding=1)
rel('conv2d fp32', ref, F.conv2d(x.cuda(), w.cuda(), padding=1))
rel('conv2d fp16', ref, F.conv2d(x.cuda().half(), w.cuda().half(), padding=1))
x = torch.randn(1, 96, 2, 128, 128)
w = torch.randn(96, 96, 3, 3, 3) * 0.05
ref = F.conv3d(x, w, padding=1)
for dt in (torch.float32, torch.bfloat16, torch.float16):
    rel(f'conv3d {dt}', ref, F.conv3d(x.cuda().to(dt), w.cuda().to(dt), padding=1))

# attention (小さなもの、VAE の 1 ヘッドの大きなもの)
q, k, v = (torch.randn(1, 8, 1024, 64) for _ in range(3))
ref = F.scaled_dot_product_attention(q, k, v)
rel('attention 8x1024x64 fp16', ref, F.scaled_dot_product_attention(*(t.cuda().half() for t in (q, k, v))))
q, k, v = (torch.randn(1, 1, 16384, 384) for _ in range(3))
ref = F.scaled_dot_product_attention(q, k, v)
for dt in (torch.float32, torch.bfloat16, torch.float16):
    rel(f'attention 16384x384 {dt}', ref, F.scaled_dot_product_attention(*(t.cuda().to(dt) for t in (q, k, v))))

# 拡大と正規化
x = torch.randn(1, 96, 64, 64)
rel('interpolate nearest-exact', F.interpolate(x, scale_factor=2.0, mode='nearest-exact'),
    F.interpolate(x.cuda(), scale_factor=2.0, mode='nearest-exact'))
rel('group_norm bf16', F.group_norm(x, 32), F.group_norm(x.cuda().bfloat16(), 32))

# 位置の表と RoPE
for dt in (torch.float32, torch.float64):
    pos = torch.arange(4096, dtype=dt)
    freq = 1.0 / (10000 ** (torch.arange(0, 128, 2, dtype=dt) / 128))
    ang = torch.outer(pos, freq)
    rel(f'arange+outer {dt}', ang, torch.outer(torch.arange(4096, dtype=dt, device='cuda'), freq.cuda()))
    rel(f'sin {dt}', ang.sin(), ang.cuda().sin())
x = torch.randn(1, 16, 4096, 64, 2)
f = torch.polar(torch.ones(4096, 64), torch.randn(4096, 64))
rel('complex rope', torch.view_as_real(torch.view_as_complex(x) * f),
    torch.view_as_real(torch.view_as_complex(x.cuda()) * f.cuda()))

# 4GiB を超える割り当て
big = torch.ones(1 << 30, device='cuda')
print('4GiB の合計', big.sum().item(), '(1073741824 のはず)')
