/*
 * /dev/kvm の命令のエミュレーション (kvm.c から): MMIO (スロットの外のメモリ) と、文字列と rep の I/O ポートの命令を、
 * WHP の命令のエミュレーター (WinHvEmulation.dll) で読み解く。
 *
 * エミュレーターはコールバックで I/O と MMIO の値をその場で求めるが、KVM では値はユーザー空間 (QEMU) が持っていて、
 * KVM_EXIT_IO / KVM_EXIT_MMIO で戻り、次の KVM_RUN で命令を終える。そこで、1 命令の中のアクセスを順に覚える:
 * - 書き込みは止めずに覚える。命令が終わったら (レジスタを書いてから) 次の KVM_RUN ごとに 1 つずつ出す (rep stos で
 *   VGA の画面のメモリを消すと何万回になる。KVM も 1 回ずつ出る)
 * - まだ値の無い読み出しに当たったらコールバックを失敗させ (エミュレーターはレジスタを書かずに止まる)、それまでの
 *   書き込みを出してから答えを聞きに出る。次の KVM_RUN で答えを入れて命令を頭からやり直し、覚えたアクセスには覚えた
 *   値で答える (書き込みは 2 度出さない)。レジスタの書き込みは命令が終わるまで溜める
 * rep の文字列の I/O ポートの命令はエミュレーターを使わず、KVM と同じく count 個をまとめて出す (sio_start)。
 *
 * スロットの中のメモリ (文字列の命令の相手など) はこのプロセスのメモリをそのまま読み書きする。ioeventfd に当たる
 * 書き込みは eventfd を鳴らして、出したものとして覚える
 */
#include "kvm_int.h"

typedef union {
	struct {
		u32 EmulationSuccessful : 1;
		u32 InternalEmulationFailure : 1;
		u32 IoPortCallbackFailed : 1;
		u32 MemoryCallbackFailed : 1;
		u32 TranslateGvaPageCallbackFailed : 1;
		u32 TranslateGvaPageCallbackGpaIsNotAligned : 1;
		u32 GetVirtualProcessorRegistersCallbackFailed : 1;
		u32 SetVirtualProcessorRegistersCallbackFailed : 1;
		u32 InterruptCausedIntercept : 1;
		u32 GuestCannotBeFaulted : 1;
		u32 Reserved : 22;
	};
	u32 AsUINT32;
} emu_status;

/* winhvemulation.h の WHV_EMULATOR_MEMORY_ACCESS_INFO と WHV_EMULATOR_IO_ACCESS_INFO (Direction は 1 が書き込み) */
typedef struct {
	u64 GpaAddress;
	u8 Direction, AccessSize;
	u8 Data[8];
} emu_mem;
typedef struct {
	u8 Direction;
	u16 Port, AccessSize;
	u32 Data;
} emu_io;

typedef struct {
	u32 Size, Reserved;
	HRESULT(WINAPI *Io)(void *, emu_io *);
	HRESULT(WINAPI *Mem)(void *, emu_mem *);
	HRESULT(WINAPI *Get)(void *, const WHV_REGISTER_NAME *, UINT32, WHV_REGISTER_VALUE *);
	HRESULT(WINAPI *Set)(void *, const WHV_REGISTER_NAME *, UINT32, const WHV_REGISTER_VALUE *);
	HRESULT(WINAPI *Translate)(void *, WHV_GUEST_VIRTUAL_ADDRESS, WHV_TRANSLATE_GVA_FLAGS,
				   WHV_TRANSLATE_GVA_RESULT_CODE *, WHV_GUEST_PHYSICAL_ADDRESS *);
} emu_callbacks;

static struct {
	HRESULT(WINAPI *Create)(const emu_callbacks *, void **);
	HRESULT(WINAPI *Destroy)(void *);
	HRESULT(WINAPI *TryIo)(void *, void *, const WHV_VP_EXIT_CONTEXT *, const WHV_X64_IO_PORT_ACCESS_CONTEXT *,
			       emu_status *);
	HRESULT(WINAPI *TryMmio)(void *, void *, const WHV_VP_EXIT_CONTEXT *, const WHV_MEMORY_ACCESS_CONTEXT *,
				 emu_status *);
} emu;

#define E_PENDING_ ((HRESULT)0x8000000AL)

static int emu_load(void)
{
	static volatile int done;
	static SRWLOCK lock = SRWLOCK_INIT;
	int d = __atomic_load_n(&done, __ATOMIC_ACQUIRE);
	if (d)
		return d > 0;
	AcquireSRWLockExclusive(&lock);
	if (!done) {
		HMODULE m = LoadLibraryExA("winhvemulation.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
		int ok = m != NULL;
		if (!m)
			lkr_log("/dev/kvm: winhvemulation.dll を読み込めません (err %lu)", GetLastError());
#define F(n, s)                                                                                                      \
	if (ok && !(emu.n = (__typeof__(emu.n))(void *)GetProcAddress(m, s))) {                                      \
		lkr_log("/dev/kvm: " s " がありません");                                                              \
		ok = 0;                                                                                              \
	}
		F(Create, "WHvEmulatorCreateEmulator")
		F(Destroy, "WHvEmulatorDestroyEmulator")
		F(TryIo, "WHvEmulatorTryIoEmulation")
		F(TryMmio, "WHvEmulatorTryMmioEmulation")
#undef F
		__atomic_store_n(&done, ok ? 1 : -1, __ATOMIC_RELEASE);
	}
	ReleaseSRWLockExclusive(&lock);
	return done > 0;
}

/* 1 命令の中の n 番目のアクセス。覚えたものは覚えた値で答える (やり直し)。新しいものは覚える: 書き込みは続けさせ
 * (後でユーザー空間に出す)、読み出しは止める (答えを聞きに出る) */
static HRESULT acc_step(struct kvm_vcpu *v, int pio, u64 addr, u32 size, int write, u8 *data)
{
	struct kemu *e = &v->emu;
	if (size == 0 || size > 8)
		return E_FAIL;
	if (e->ncur < e->nacc) {
		struct kacc *a = &e->acc[e->ncur];
		if (a->addr != addr || a->size != size || a->write != !!write || a->pio != !!pio) {
			lkr_log("/dev/kvm: 命令のやり直しでアクセスが変わりました (%s 0x%llx/%u → 0x%llx/%u)", pio ? "port" : "GPA",
				(unsigned long long)a->addr, a->size, (unsigned long long)addr, size);
			return E_FAIL;
		}
		if (!write && !a->done)
			return E_PENDING_; /* 答えを待っている読み出し (ここまでは来ないはず) */
		e->ncur++;
		if (!write)
			memcpy(data, a->data, size);
		return S_OK;
	}
	if (e->fresh_read)
		return E_PENDING_;
	if (e->nacc == e->cap) {
		u32 nc = e->cap ? e->cap * 2 : 64;
		struct kacc *n = nc <= KEMU_MAX_ACC ? realloc(e->acc, (u64)nc * sizeof *n) : NULL;
		if (!n)
			return E_FAIL;
		e->acc = n;
		e->cap = nc;
	}
	struct kacc *a = &e->acc[e->nacc++];
	memset(a, 0, sizeof *a);
	a->addr = addr;
	a->size = (u8)size;
	a->write = !!write;
	a->pio = !!pio;
	e->ncur++;
	/* カーネルの PIC、PIT、IOAPIC (kvm_chip.c): その場で答え、出したものとして覚える。やり直しでは覚えた値を使う
	 * (読み出しには PIT の読み順など副作用があるので、装置は 1 度しか呼ばない) */
	if (v->vm->kchip) {
		u8 d[8];
		memcpy(d, data, size);
		if (pio ? kchip_pio(v->vm, (u32)addr, size, write, d) : kchip_mmio(v->vm, addr, size, write, d)) {
			memcpy(a->data, d, size);
			a->done = 1;
			if (!write)
				memcpy(data, d, size);
			return S_OK;
		}
	}
	if (!write) {
		e->fresh_read = 1;
		return E_PENDING_;
	}
	memcpy(a->data, data, size);
	u64 val = 0;
	memcpy(&val, data, size);
	if (kirq_ioeventfd(v->vm, pio, addr, size, val))
		a->done = 1;
	return S_OK;
}

static HRESULT WINAPI cb_io(void *ctx, emu_io *io)
{
	u8 d[4];
	memcpy(d, &io->Data, 4);
	HRESULT hr = acc_step(ctx, 1, io->Port, io->AccessSize, io->Direction, d);
	if (SUCCEEDED(hr) && !io->Direction) {
		u32 x = 0;
		memcpy(&x, d, io->AccessSize <= 4 ? io->AccessSize : 4);
		io->Data = x;
	}
	return hr;
}

static HRESULT WINAPI cb_mem(void *ctx, emu_mem *m)
{
	struct kvm_vcpu *v = ctx;
	int ro;
	u64 hva = kvm_gpa_to_hva(v->vm, m->GpaAddress, m->Direction, &ro);
	if (hva && !(ro && m->Direction)) {
		/* スロットの中: このプロセスのメモリ (遅延コミットのページならコミットしてから) */
		for (int i = 0; i < 2; i++) {
			i64 r = m->Direction ? uc_copy((void *)hva, m->Data, m->AccessSize)
					     : uc_copy(m->Data, (const void *)hva, m->AccessSize);
			if (r >= 0)
				return S_OK;
			if (!mem_lazy_fault(hva, m->Direction ? 1 : 0))
				break;
		}
		return E_FAIL;
	}
	return acc_step(v, 0, m->GpaAddress, m->AccessSize, m->Direction, m->Data);
}

static HRESULT WINAPI cb_get(void *ctx, const WHV_REGISTER_NAME *n, UINT32 cnt, WHV_REGISTER_VALUE *val)
{
	struct kvm_vcpu *v = ctx;
	HRESULT hr = whv.GetVirtualProcessorRegisters(v->vm->part, v->id, n, cnt, val);
	if (FAILED(hr))
		return hr;
	/* 溜めた書き込みがあればそれを見せる */
	struct kemu *e = &v->emu;
	for (UINT32 i = 0; i < cnt; i++)
		for (u32 j = 0; j < e->nset; j++)
			if (e->setn[j] == n[i])
				val[i] = e->setv[j];
	return S_OK;
}

static HRESULT WINAPI cb_set(void *ctx, const WHV_REGISTER_NAME *n, UINT32 cnt, const WHV_REGISTER_VALUE *val)
{
	struct kemu *e = &((struct kvm_vcpu *)ctx)->emu;
	for (UINT32 i = 0; i < cnt; i++) {
		u32 j;
		for (j = 0; j < e->nset; j++)
			if (e->setn[j] == n[i])
				break;
		if (j == e->nset) {
			if (e->nset == KEMU_MAX_SET) {
				e->set_overflow = 1;
				return E_FAIL;
			}
			e->nset++;
		}
		e->setn[j] = n[i];
		e->setv[j] = val[i];
	}
	return S_OK;
}

static HRESULT WINAPI cb_translate(void *ctx, WHV_GUEST_VIRTUAL_ADDRESS gva, WHV_TRANSLATE_GVA_FLAGS flags,
				   WHV_TRANSLATE_GVA_RESULT_CODE *res, WHV_GUEST_PHYSICAL_ADDRESS *gpa)
{
	struct kvm_vcpu *v = ctx;
	WHV_TRANSLATE_GVA_RESULT r;
	memset(&r, 0, sizeof r);
	HRESULT hr = whv.TranslateGva(v->vm->part, v->id, gva, flags, &r, gpa);
	if (SUCCEEDED(hr))
		*res = r.ResultCode;
	return hr;
}

static const emu_callbacks callbacks = {sizeof(emu_callbacks), 0, cb_io, cb_mem, cb_get, cb_set, cb_translate};

/* 出口にするアクセスを kvm_run に書く */
static void acc_exit(struct kvm_vcpu *v, const struct kacc *a)
{
	if (a->pio) {
		struct {
			u8 direction, size;
			u16 port;
			u32 count;
			u64 data_offset;
		} e = {a->write ? KVM_EXIT_IO_OUT : KVM_EXIT_IO_IN, a->size, (u16)a->addr, 1, PIO_OFF};
		if (a->write && v->run)
			uc_copy((void *)(v->run + PIO_OFF), a->data, a->size);
		run_put(v, KVM_EXIT_IO, &e, sizeof e);
	} else {
		struct {
			u64 phys_addr;
			u8 data[8];
			u32 len;
			u8 is_write, pad[3];
		} e;
		memset(&e, 0, sizeof e);
		e.phys_addr = a->addr;
		if (a->write)
			memcpy(e.data, a->data, a->size);
		e.len = a->size;
		e.is_write = a->write;
		run_put(v, KVM_EXIT_MMIO, &e, sizeof e);
	}
}

static u8 fail_logged;

/* 次にユーザー空間に出すアクセス: まだ出していない書き込みを順に出し、答えの無い読み出しに来たら答えを聞きに出る。
 * 全部出し終えて命令も終わっていれば 0 (ゲストを続ける) */
static int emu_next(struct kvm_vcpu *v)
{
	struct kemu *e = &v->emu;
	while (e->nout < e->nacc) {
		struct kacc *a = &e->acc[e->nout];
		if (a->done) {
			e->nout++;
			continue;
		}
		if (a->write) {
			a->done = 1;
			e->nout++;
		} else {
			e->awaiting = (int)e->nout;
		}
		acc_exit(v, a);
		e->active = 1;
		return 1;
	}
	e->active = 0;
	return 0;
}

/* 覚えた出口から命令を (やり直して) エミュレートする。1: ユーザー空間に出る、0: 続ける */
static int emu_run(struct kvm_vcpu *v, i64 *err)
{
	struct kemu *e = &v->emu;
	e->ncur = 0;
	e->fresh_read = 0;
	e->nset = 0;
	e->set_overflow = 0;
	emu_status st;
	st.AsUINT32 = 0;
	HRESULT hr = e->kind == 1 ? emu.TryMmio(v->emulator, v, &e->ex.VpContext, &e->ex.MemoryAccess, &st)
				  : emu.TryIo(v->emulator, v, &e->ex.VpContext, &e->ex.IoPortAccess, &st);
	if (SUCCEEDED(hr) && st.EmulationSuccessful) {
		/* 命令は終わった。レジスタを書いてから、残りの書き込みを順に出す (rep stos で画面のメモリを消すなど) */
		e->done = 1;
		if (e->nset) {
			hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, e->setn, e->nset, e->setv);
			if (FAILED(hr)) {
				e->active = 0;
				*err = hr_errno(hr);
				return 1;
			}
		}
		return emu_next(v);
	}
	if (e->fresh_read && (SUCCEEDED(hr) || hr == E_PENDING_ || st.IoPortCallbackFailed || st.MemoryCallbackFailed)) {
		/* 値の要る読み出し: その前の書き込みを出してから、答えを聞きに出る。次の KVM_RUN でやり直す。コールバックの
		 * 失敗は状態か HRESULT のどちらかで返ってくる */
		e->done = 0;
		return emu_next(v);
	}
	e->active = 0;
	if (!fail_logged++) {
		const u8 *b = e->kind == 1 ? e->ex.MemoryAccess.InstructionBytes : e->ex.IoPortAccess.InstructionBytes;
		lkr_log("/dev/kvm: 命令をエミュレートできません (0x%lx、状態 0x%x、rip 0x%llx、%02x %02x %02x %02x %02x %02x)",
			(unsigned long)hr, st.AsUINT32, (unsigned long long)e->ex.VpContext.Rip, b[0], b[1], b[2], b[3], b[4],
			b[5]);
	}
	run_internal(v, KVM_INTERNAL_ERROR_EMULATION, e->kind == 1 ? e->ex.MemoryAccess.Gpa : e->ex.IoPortAccess.PortNumber);
	return 1;
}

static int emu_start(struct kvm_vcpu *v, int kind, const WHV_RUN_VP_EXIT_CONTEXT *ex, i64 *err)
{
	if (!v->emulator) {
		HRESULT hr = emu_load() ? emu.Create(&callbacks, &v->emulator) : E_FAIL;
		if (FAILED(hr)) {
			v->emulator = NULL;
			if (!fail_logged++)
				lkr_log("/dev/kvm: 命令のエミュレーターを作れません (0x%lx)", (unsigned long)hr);
			run_internal(v, KVM_INTERNAL_ERROR_EMULATION, 0);
			return 1;
		}
	}
	struct kemu *e = &v->emu;
	e->kind = kind;
	memcpy(&e->ex, ex, sizeof *ex);
	e->nacc = 0;
	e->nout = 0;
	e->awaiting = -1;
	e->done = 0;
	e->active = 0;
	if (e->cap > 4096) { /* 長い rep の後は小さくしておく */
		free(e->acc);
		e->acc = NULL;
		e->cap = 0;
	}
	return emu_run(v, err);
}

int kemu_mmio(struct kvm_vcpu *v, const WHV_RUN_VP_EXIT_CONTEXT *ex, i64 *err)
{
	return emu_start(v, 1, ex, err);
}

/*
 * 文字列の I/O ポートの命令 (INS、OUTS。rep も) を KVM と同じ形で: ゲストのメモリの 1 ページの中の count 個を 1 回の
 * KVM_EXIT_IO で出し、次の KVM_RUN (ksio_complete) で INS の値をメモリに書き、rsi / rdi と rcx を進める。rcx が残れば
 * rip はそのままで、ゲストがもう一度実行して次の出口になる。エミュレーターは rep の繰り返しを 1 回の呼び出しで全部
 * 回すので、1 要素ずつやり直す形では長い rep insb (Linux の fw_cfg) を扱えない。扱えない形 (DS と ES 以外の
 * セグメント、ページをまたぐ要素、スロットの外のメモリ、ページの変換の失敗) は -1 (エミュレーターに任せる)
 */
static int sio_start(struct kvm_vcpu *v, const WHV_RUN_VP_EXIT_CONTEXT *ex)
{
	const WHV_X64_IO_PORT_ACCESS_CONTEXT *io = &ex->IoPortAccess;
	u32 size = io->AccessInfo.AccessSize;
	if (size != 1 && size != 2 && size != 4)
		return -1;
	/* カーネルの PIC と PIT のポートはエミュレーターで 1 つずつ (acc_step が装置に答えさせる) */
	if (v->vm->kchip && kchip_port(v->vm, io->PortNumber))
		return -1;
	int lng = ex->VpContext.ExecutionState.EferLma && ex->VpContext.Cs.Long;
	int aovr = 0, seg = 0;
	for (u32 i = 0; i < io->InstructionByteCount && i < 15; i++) {
		u8 b = io->InstructionBytes[i];
		if (b == 0x67)
			aovr = 1;
		else if (b == 0x26 || b == 0x2e || b == 0x36 || b == 0x3e || b == 0x64 || b == 0x65)
			seg = b;
		else if (b == 0x66 || b == 0xf2 || b == 0xf3 || (lng && (b & 0xf0) == 0x40))
			;
		else
			break;
	}
	int in = !io->AccessInfo.IsWrite;
	/* INS は ES:rdi (上書きできない)、OUTS は DS:rsi (ES か DS の上書きだけ扱う) */
	const WHV_X64_SEGMENT_REGISTER *sr = in || seg == 0x26 ? &io->Es : &io->Ds;
	if (!in && seg && seg != 0x26 && seg != 0x3e)
		return -1;
	u32 asz = lng ? (aovr ? 4 : 8) : ex->VpContext.Cs.Default ? (aovr ? 2 : 4) : (aovr ? 4 : 2);
	u64 amask = asz == 8 ? ~0ull : asz == 4 ? 0xffffffffull : 0xffffull;
	int rep = io->AccessInfo.RepPrefix;
	u64 reg = in ? io->Rdi : io->Rsi;
	u64 count = rep ? (io->Rcx & amask) : 1;
	int df = (ex->VpContext.Rflags >> 10) & 1;
	u64 next = ex->VpContext.Rip + ex->VpContext.InstructionLength;
	if (!count) {
		WHV_REGISTER_NAME n = WHvX64RegisterRip;
		WHV_REGISTER_VALUE val;
		memset(&val, 0, sizeof val);
		val.Reg64 = next;
		whv.SetVirtualProcessorRegisters(v->vm->part, v->id, &n, 1, &val);
		return 0;
	}
	u64 la = (lng ? 0 : sr->Base) + (reg & amask);
	if (!lng)
		la &= 0xffffffffull;
	/* 1 ページの中に収める (要素がページをまたぐならエミュレーターへ) */
	u64 off = la & 0xfff;
	u64 room = df ? off / size + 1 : (0x1000 - off) / size;
	if (!room || (off + size > 0x1000))
		return -1;
	u64 n = count < room ? count : room;
	if (n > 4096 / size)
		n = 4096 / size;
	WHV_TRANSLATE_GVA_RESULT tr;
	WHV_GUEST_PHYSICAL_ADDRESS gpa = 0;
	memset(&tr, 0, sizeof tr);
	HRESULT hr = whv.TranslateGva(v->vm->part, v->id, la,
				      in ? WHvTranslateGvaFlagValidateWrite : WHvTranslateGvaFlagValidateRead, &tr, &gpa);
	if (FAILED(hr) || tr.ResultCode != WHvTranslateGvaResultSuccess)
		return -1;
	u64 lo = df ? gpa - (n - 1) * size : gpa;
	int ro;
	u64 hva = kvm_gpa_to_hva(v->vm, lo, in, &ro);
	if (!hva || (ro && in) || kvm_gpa_to_hva(v->vm, lo + n * size - 1, in, &ro) != hva + n * size - 1)
		return -1;
	struct ksio *s = &v->sio;
	s->in = in;
	s->size = (u8)size;
	s->n = (u32)n;
	s->df = df;
	s->hva = df ? hva + (n - 1) * size : hva; /* 最初の要素 */
	s->idx = in ? WHvX64RegisterRdi : WHvX64RegisterRsi;
	u64 moved = df ? reg - n * size : reg + n * size;
	s->idx_new = (reg & ~amask) | (moved & amask);
	s->rep = rep;
	s->rcx_new = (io->Rcx & ~amask) | ((count - n) & amask);
	s->rip_new = rep && count > n ? ex->VpContext.Rip : next;
	if (!in && v->run) {
		/* OUTS: ゲストのメモリの要素を実行の順に並べる */
		u8 buf[4096];
		for (u64 i = 0; i < n; i++) {
			u64 a = df ? s->hva - i * size : s->hva + i * size;
			if (uc_copy(buf + i * size, (const void *)a, size) < 0 &&
			    !(mem_lazy_fault(a, 0) && uc_copy(buf + i * size, (const void *)a, size) >= 0))
				return -1;
		}
		uc_copy((void *)(v->run + PIO_OFF), buf, n * size);
	}
	struct {
		u8 direction, size;
		u16 port;
		u32 count;
		u64 data_offset;
	} e = {in ? KVM_EXIT_IO_IN : KVM_EXIT_IO_OUT, (u8)size, io->PortNumber, (u32)n, PIO_OFF};
	run_put(v, KVM_EXIT_IO, &e, sizeof e);
	s->active = 1;
	return 1;
}

/* KVM_RUN の入口: 前の文字列の I/O を終える */
i64 ksio_complete(struct kvm_vcpu *v)
{
	struct ksio *s = &v->sio;
	s->active = 0;
	if (s->in && v->run) {
		u8 buf[4096];
		if (uc_copy(buf, (const void *)(v->run + PIO_OFF), (u64)s->n * s->size) < 0)
			return -EFAULT_;
		for (u32 i = 0; i < s->n; i++) {
			u64 a = s->df ? s->hva - (u64)i * s->size : s->hva + (u64)i * s->size;
			if (uc_copy((void *)a, buf + i * s->size, s->size) < 0 &&
			    !(mem_lazy_fault(a, 1) && uc_copy((void *)a, buf + i * s->size, s->size) >= 0))
				return -EFAULT_;
		}
	}
	WHV_REGISTER_NAME n[3] = {s->idx, WHvX64RegisterRip, WHvX64RegisterRcx};
	WHV_REGISTER_VALUE val[3];
	memset(val, 0, sizeof val);
	val[0].Reg64 = s->idx_new;
	val[1].Reg64 = s->rip_new;
	val[2].Reg64 = s->rcx_new;
	HRESULT hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, n, s->rep ? 3 : 2, val);
	return FAILED(hr) ? hr_errno(hr) : 0;
}

int kemu_io(struct kvm_vcpu *v, const WHV_RUN_VP_EXIT_CONTEXT *ex, i64 *err)
{
	int r = sio_start(v, ex);
	if (r >= 0)
		return r;
	return emu_start(v, 2, ex, err);
}

/* KVM_RUN の入口: 出した書き込みの次を出すか、読み出しの答え (kvm_run の値) を入れて命令をやり直す */
int kemu_resume(struct kvm_vcpu *v, i64 *err)
{
	struct kemu *e = &v->emu;
	if (e->awaiting < 0)
		return emu_next(v) || (e->done ? 0 : emu_run(v, err)); /* 書き込みを出した後 */
	struct kacc *a = &e->acc[e->awaiting];
	e->awaiting = -1;
	if (v->run) {
		u64 src = a->pio ? v->run + PIO_OFF : v->run + RUN_EXIT_OFF + 8; /* io のデータか mmio.data */
		if (uc_copy(a->data, (const void *)src, a->size) < 0) {
			e->active = 0;
			*err = -EFAULT_;
			return 1;
		}
	}
	a->done = 1;
	e->nout++;
	return emu_run(v, err);
}

void kemu_vcpu_free(struct kvm_vcpu *v)
{
	if (v->emulator)
		emu.Destroy(v->emulator);
	v->emulator = NULL;
	free(v->emu.acc);
	v->emu.acc = NULL;
	v->emu.cap = v->emu.nacc = 0;
}
