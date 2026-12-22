/*
 * /dev/kvm (LKL のパッチ 0039 の misc デバイス 10:232) の ioctl を、ydkproc が Windows ハイパーバイザー プラットフォーム
 * (WHP) で答える (internal/backlog.md の「/dev/kvm（WHP）」)。.ydk.conf の kvm = true のときだけ (ydkd が YDK_KVM=1 で
 * 知らせる。トークンを native_gpu の形にし、能力 hypervisorPlatform を足す。ydkd の sandbox.c)。
 *
 * - fd: /dev/kvm (システムの fd) は fstat の rdev で見分ける。VM の fd と vCPU の fd は、KVM_CREATE_VM と KVM_CREATE_VCPU
 *   をカーネルにも渡して作らせた無名のファイル ("kvm-vm"、"kvm-vcpu:<id>"。close-on-exec) で、fd → VM か vCPU の表で
 *   追う (close、dup、close_range。dxg.c と同じ)。WHP の区画は作ったプロセスのもので、fork の子には引き継がれない
 *   (Linux の KVM も、ほかの mm からの ioctl は EIO)。子は表の記録を使わず、WHP も呼ばない
 * - VM: KVM_CREATE_VM で WHvCreatePartition。区画の性質 (vCPU の数、ローカル APIC、CPUID の出口) は WHvSetupPartition
 *   の前にしか決められないので、最初の KVM_CREATE_VCPU で用意する。それまでのメモリのスロットは覚えておき、用意したときに
 *   写す
 * - irqchip: ローカル APIC はどちらの形でも WHP が持つ (区画の LocalApicEmulationMode)。PIC、IOAPIC、PIT は、KVM の split
 *   の形 (KVM_ENABLE_CAP の KVM_CAP_SPLIT_IRQCHIP。QEMU の -machine kernel-irqchip=split、libvirt の <ioapic driver='qemu'/>)
 *   では QEMU が、既定の形 (KVM_CREATE_IRQCHIP と KVM_CREATE_PIT2) では ydkproc が持つ (kvm_chip.c)。MSI と GSI の経路、
 *   ioeventfd、irqfd は kvm_irq.c
 * - メモリ: KVM_SET_USER_MEMORY_REGION の userspace_addr をそのまま WHvMapGpaRange に渡す (ゲストの RAM はこのプロセスの
 *   メモリなので写さない)。遅延コミット (sys.c) の予約だけのページにゲストが触ると WHP はメモリの出口で戻るので、
 *   ここでコミットして続ける (全部を先にコミットしない)。スロットの外は MMIO で、命令のエミュレーション (kvm_emu.c)
 * - vCPU: kvm_run は vCPU の fd の mmap を匿名の写像に替えたもの (sys.c の do_mmap_ が kvm_mmap_* を呼ぶ)。大きさは
 *   2 ページで、2 ページ目が I/O ポートのデータ (KVM の KVM_PIO_PAGE_OFFSET と同じ)。kvm_run の読み書きは uc_copy で
 *   (プログラムが外していても ydkproc は落ちない)。CPUID、MSR、XSAVE、ローカル APIC などのレジスタは kvm_cpu.c
 * - KVM_RUN: WHvRunVirtualProcessor を回す。シグナルは、走らせる前に sig_actionable を見て、走っている間は監視スレッド
 *   (signal.c) が kvm_cancel_thread で WHvCancelRunVirtualProcessor を呼ぶ。Canceled の出口でシグナルがあれば
 *   KVM_EXIT_INTR と -EINTR。I/O ポートと MMIO の出口は KVM と同じく、次の KVM_RUN で命令を終える
 * - ダーティページの記録 (KVM_MEM_LOG_DIRTY_PAGES) は WHP の TrackDirtyPages と WHvQueryGpaRangeDirtyBitmap
 * - hv-* (Hyper-V の enlightenment) は WHP の合成のプロセッサー機能に任せる (kvm_hv_bits)
 * - まだ無いもの: kvmclock、合体した MMIO、hv-* のうち WHP が答えないもの (reset、crash、VMBus のための SynIC の出口)
 */
#include "kvm_int.h"

struct whv_fns whv;

static int kvm_state = -1; /* -1: まだ見ていない、0: 使わない、1: 使う */

int kvm_on(void)
{
	int s = __atomic_load_n(&kvm_state, __ATOMIC_ACQUIRE);
	if (s < 0) {
		char v[4] = "";
		s = GetEnvironmentVariableA("YDK_KVM", v, sizeof v) == 1 && v[0] == '1';
		__atomic_store_n(&kvm_state, s, __ATOMIC_RELEASE);
	}
	return s;
}

/*
 * WinHvPlatform.dll を読む。取り込みで読む exe は閉じ込めた ydkproc で 0xc0000135 で落ち、devobj.dll は読めないことが
 * あった。System32 から cfgmgr32 → devobj → vid → winhvplatform の順に読むと通った (原因は分かっていない。
 * tests/kvm/whpprobe.c)。1 なら使える
 */
static int whp_load(void)
{
	static volatile int done; /* 0: まだ、1: 読めた、-1: 読めない */
	static SRWLOCK lock = SRWLOCK_INIT;
	int d = __atomic_load_n(&done, __ATOMIC_ACQUIRE);
	if (d)
		return d > 0;
	AcquireSRWLockExclusive(&lock);
	if (!done) {
		static const char *const dlls[] = {"cfgmgr32.dll", "devobj.dll", "vid.dll", "winhvplatform.dll"};
		HMODULE m = NULL;
		int ok = 1;
		for (unsigned i = 0; ok && i < sizeof dlls / sizeof dlls[0]; i++)
			if (!(m = LoadLibraryExA(dlls[i], NULL, LOAD_LIBRARY_SEARCH_SYSTEM32))) {
				lkr_log("/dev/kvm: %s を読み込めません (err %lu)", dlls[i], GetLastError());
				ok = 0;
			}
#define F(n)                                                                                                         \
	if (ok && !(whv.n = (__typeof__(whv.n))(void *)GetProcAddress(m, "WHv" #n))) {                               \
		lkr_log("/dev/kvm: WHv" #n " がありません");                                                          \
		ok = 0;                                                                                              \
	}
/* 無くても動くもの (使うところで NULL を見る) */
#define FO(n)                                                                                                        \
	if (ok)                                                                                                      \
		whv.n = (__typeof__(whv.n))(void *)GetProcAddress(m, "WHv" #n);
		F(GetCapability) F(CreatePartition) F(SetupPartition) F(DeletePartition) F(SetPartitionProperty)
		F(MapGpaRange) F(UnmapGpaRange) F(TranslateGva) F(CreateVirtualProcessor) F(DeleteVirtualProcessor)
		F(RunVirtualProcessor) F(CancelRunVirtualProcessor) F(GetVirtualProcessorRegisters)
		F(SetVirtualProcessorRegisters) F(RequestInterrupt)
		FO(GetVirtualProcessorXsaveState) FO(SetVirtualProcessorXsaveState)
		FO(GetVirtualProcessorInterruptControllerState2) FO(SetVirtualProcessorInterruptControllerState2)
		FO(GetVirtualProcessorCpuidOutput) FO(QueryGpaRangeDirtyBitmap)
#undef F
#undef FO
		__atomic_store_n(&done, ok ? 1 : -1, __ATOMIC_RELEASE);
	}
	ReleaseSRWLockExclusive(&lock);
	return done > 0;
}

/* WHP がローカル APIC を持てるか (split の irqchip に要る)。whp_load の後で */
int kvm_lapic_ok(void)
{
	static volatile int s; /* 0: まだ、1: ある、-1: 無い */
	int r = __atomic_load_n(&s, __ATOMIC_ACQUIRE);
	if (!r) {
		WHV_CAPABILITY cap;
		memset(&cap, 0, sizeof cap);
		UINT32 n = 0;
		r = SUCCEEDED(whv.GetCapability(WHvCapabilityCodeFeatures, &cap, sizeof cap, &n)) &&
				    cap.Features.LocalApicEmulation && whv.GetVirtualProcessorInterruptControllerState2 &&
				    whv.SetVirtualProcessorInterruptControllerState2
			    ? 1
			    : -1;
		if (r < 0)
			lkr_log("/dev/kvm: WHP がローカル APIC を持てないので、irqchip を出しません");
		__atomic_store_n(&s, r, __ATOMIC_RELEASE);
	}
	return r > 0;
}

/*
 * hv-* (Hyper-V の enlightenment): WHP の区画に「合成のプロセッサー機能」を付けると、Hyper-V の MSR (GUEST_OS_ID、
 * HYPERCALL、VP_INDEX、参照時計と TSC のページ、SynIC、合成タイマー、APIC の MSR など) と hypercall (TLB の消去、IPI) を
 * ハイパーバイザーが出口なしで答える (tests/kvm/hvprobe.c)。区画の性質は最初の vCPU の前に決めるが、QEMU が hv-* を
 * 知らせるのは vCPU を作った後の KVM_SET_CPUID2 なので、ローカル APIC を WHP が持つ区画には使える機能を全部付け、ゲストが
 * 見る CPUID の葉 (0x40000000〜。出口で KVM_SET_CPUID2 の表から答える) で QEMU が頼んだものだけ出す。入れ子の VMX
 * (EnlightenedVmcs) は付けない。KVM_GET_SUPPORTED_HV_CPUID と hv の MSR は kvm_cpu.c。whp_load の後で
 */
u64 kvm_hv_bits(void)
{
	static volatile int done;
	static u64 bits;
	if (!__atomic_load_n(&done, __ATOMIC_ACQUIRE)) {
		WHV_SYNTHETIC_PROCESSOR_FEATURES_BANKS b;
		memset(&b, 0, sizeof b);
		UINT32 n = 0;
		u64 r = 0;
		if (kvm_lapic_ok() && whv.GetVirtualProcessorCpuidOutput &&
		    SUCCEEDED(whv.GetCapability(WHvCapabilityCodeSyntheticProcessorFeaturesBanks, &b, sizeof b, &n)) &&
		    b.BanksCount >= 1) {
			WHV_SYNTHETIC_PROCESSOR_FEATURES f = b.Bank0;
			f.EnlightenedVmcs = 0;
			f.NestedDebugCtl = 0;
			/* 少なくとも Hyper-V であることと hypercall が要る */
			if (f.HypervisorPresent && f.Hv1 && f.AccessHypercallRegs)
				r = f.AsUINT64;
		}
		bits = r;
		__atomic_store_n(&done, 1, __ATOMIC_RELEASE);
	}
	return bits;
}

/* HRESULT → errno */
i64 hr_errno(HRESULT hr)
{
	switch ((u32)hr) {
	case 0x80070005: /* E_ACCESSDENIED */
		return -EACCES_;
	case 0x8007000E: /* E_OUTOFMEMORY */
	case 0x80070008: /* ERROR_NOT_ENOUGH_MEMORY */
		return -ENOMEM_;
	case 0x80070057: /* E_INVALIDARG */
		return -EINVAL_;
	}
	return -EIO_;
}

/* --- VM と vCPU ------------------------------------------------------------------ */
enum { KO_NONE, KO_VM, KO_VCPU };
static struct kfd {
	u8 type;
	DWORD pid;
	void *obj;
} kfds[KVM_MAX_FD];
/* kfds と refs、VM と vCPU を消すとき (排他)。監視スレッドの kvm_cancel_thread は共有で持つ */
static SRWLOCK k_lock = SRWLOCK_INIT;
static volatile int k_used; /* 表に何か入れたことがある (fd の操作の速い経路) */

static void vm_free(struct kvm_vm *vm)
{
	kirq_vm_free(vm); /* 先に irqfd を表から抜く (write(2) の見張りが消えた区画に割り込みを入れないように) */
	kchip_free(vm);   /* PIT と PIC のスレッドを止める (区画に割り込みを入れ、vCPU を取り消すので) */
	whv.DeletePartition(vm->part);
	free(vm->vcpu);
	free(vm);
}

/* k_lock (排他) の下で。0 になったら消す */
static void obj_unref_locked(int type, void *obj)
{
	if (type == KO_VM) {
		struct kvm_vm *vm = obj;
		if (--vm->refs == 0)
			vm_free(vm);
	} else if (type == KO_VCPU) {
		struct kvm_vcpu *v = obj;
		if (--v->refs == 0) {
			struct kvm_vm *vm = v->vm;
			/* ロックの順は k_lock → vm->lock */
			AcquireSRWLockExclusive(&vm->lock);
			whv.DeleteVirtualProcessor(vm->part, v->id);
			vm->vcpu[v->id] = NULL;
			ReleaseSRWLockExclusive(&vm->lock);
			kemu_vcpu_free(v);
			kcpu_vcpu_free(v);
			free(v);
			if (--vm->refs == 0)
				vm_free(vm);
		}
	}
}

static void obj_unref(int type, void *obj)
{
	AcquireSRWLockExclusive(&k_lock);
	obj_unref_locked(type, obj);
	ReleaseSRWLockExclusive(&k_lock);
}

/* kvm_ioctl の外 (mmap) で参照を返す: 最後の参照なら WHP を呼ぶので、例外の受け手を探せるようにする */
static void obj_unref_seh(int type, void *obj)
{
	void *sb = kstack_seh_enter();
	obj_unref(type, obj);
	kstack_seh_leave(sb);
}

/* fd の記録を取る (参照を 1 つ足して返す。呼んだ側が obj_unref する)。このプロセスのものでなければ KO_NONE で *foreign */
static int kfd_get(i64 fd, void **obj, int *foreign)
{
	*foreign = 0;
	if (fd < 0 || fd >= KVM_MAX_FD || !__atomic_load_n(&k_used, __ATOMIC_RELAXED))
		return KO_NONE;
	int type = KO_NONE;
	AcquireSRWLockExclusive(&k_lock);
	struct kfd *k = &kfds[fd];
	if (k->type != KO_NONE) {
		if (k->pid != GetCurrentProcessId()) {
			*foreign = 1;
		} else {
			type = k->type;
			*obj = k->obj;
			if (type == KO_VM)
				((struct kvm_vm *)k->obj)->refs++;
			else
				((struct kvm_vcpu *)k->obj)->refs++;
		}
	}
	ReleaseSRWLockExclusive(&k_lock);
	return type;
}

/* fd に記録を入れる (obj の参照は呼んだ側のものを 1 つ移す) */
static void kfd_set(i64 fd, int type, void *obj)
{
	if (fd < 0 || fd >= KVM_MAX_FD) {
		obj_unref(type, obj);
		return;
	}
	AcquireSRWLockExclusive(&k_lock);
	struct kfd old = kfds[fd];
	kfds[fd].type = (u8)type;
	kfds[fd].pid = GetCurrentProcessId();
	kfds[fd].obj = obj;
	__atomic_store_n(&k_used, 1, __ATOMIC_RELAXED);
	if (old.type != KO_NONE && old.pid == GetCurrentProcessId())
		obj_unref_locked(old.type, old.obj);
	ReleaseSRWLockExclusive(&k_lock);
}

static void kvm_fd_op_(u64 nr, const i64 *a, i64 r);

/* close、dup、dup2、dup3、fcntl(F_DUPFD)、close_range (x86-64 の番号。dxg.c の dxg_fd_op と同じ)。最後の fd を閉じると
 * WHvDeleteVirtualProcessor と WHvDeletePartition を呼ぶので、kvm_ioctl と同じく例外の受け手を探せるようにする */
void kvm_fd_op(u64 nr, const i64 *a, i64 r)
{
	if (!__atomic_load_n(&k_used, __ATOMIC_RELAXED) || r < 0)
		return;
	void *sb = kstack_seh_enter();
	kvm_fd_op_(nr, a, r);
	kstack_seh_leave(sb);
}

/* fork の子: k_lock は、親のほかのスレッド (KVM_RUN の vCPU) が持ったまま複製されたかもしれないので作り直す。表は残す
 * (親の VM と vCPU の fd は EIO にする。pid で見分ける) */
void kvm_after_fork(void)
{
	InitializeSRWLock(&k_lock);
	kirq_after_fork();
}

static void kvm_fd_op_(u64 nr, const i64 *a, i64 r)
{
	DWORD me = GetCurrentProcessId();
	i64 from = -1, lo = -1, hi = -1;
	switch (nr) {
	case 3:
		lo = hi = a[0];
		break;
	case 32:
	case 33:
	case 292:
		if (r == a[0])
			return;
		from = a[0], lo = hi = r;
		break;
	case 72:
		if (a[1] != 0 && a[1] != 1030)
			return;
		from = a[0], lo = hi = r;
		break;
	case 436: /* close_range: CLOSE_RANGE_CLOEXEC (4) は閉じない */
		if (a[2] & 4)
			return;
		lo = a[0], hi = (u64)a[1] >= KVM_MAX_FD ? KVM_MAX_FD - 1 : a[1];
		break;
	default:
		return;
	}
	if (lo < 0 || lo >= KVM_MAX_FD || hi < lo)
		return;
	AcquireSRWLockExclusive(&k_lock);
	for (i64 fd = lo; fd <= hi; fd++) {
		struct kfd old = kfds[fd];
		kfds[fd].type = KO_NONE;
		kfds[fd].obj = NULL;
		if (old.type != KO_NONE && old.pid == me)
			obj_unref_locked(old.type, old.obj);
	}
	if (from >= 0 && from < KVM_MAX_FD && kfds[from].type != KO_NONE) {
		kfds[lo] = kfds[from];
		if (kfds[from].pid == me) {
			if (kfds[lo].type == KO_VM)
				((struct kvm_vm *)kfds[lo].obj)->refs++;
			else
				((struct kvm_vcpu *)kfds[lo].obj)->refs++;
		}
	}
	ReleaseSRWLockExclusive(&k_lock);
}

/* /dev/kvm (10:232 の char device) か */
static int is_kvm_dev(i64 fd)
{
	struct lkl_stat st;
	if (LK4(__lkl__NR_newfstatat, fd, "", &st, LKL_AT_EMPTY_PATH) < 0)
		return 0;
	return (st.st_mode & 0170000) == 0020000 && ((st.st_rdev >> 8) & 0xfff) == 10 && (st.st_rdev & 0xff) == 232;
}

u32 kvm_max_vcpus(void)
{
	int n = ncpu_count();
	return n < 1 ? 1 : n > 240 ? 240 : (u32)n;
}

static i64 check_extension(i64 cap)
{
	switch (cap) {
	/* KVM_CAP_READONLY_MEM: 読むだけのスロットへの書き込みは、WHP のメモリの出口から命令のエミュレーターで
	 * KVM_EXIT_MMIO にする (mem_exit。pflash の OVMF) */
	case KVM_CAP_READONLY_MEM:
	case KVM_CAP_USER_MEMORY:
	case KVM_CAP_SET_TSS_ADDR:
	case KVM_CAP_EXT_CPUID:
	case KVM_CAP_MP_STATE:
	case KVM_CAP_SYNC_MMU:
	case KVM_CAP_DESTROY_MEMORY_REGION_WORKS:
	case KVM_CAP_JOIN_MEMORY_REGIONS_WORKS:
	case KVM_CAP_SET_IDENTITY_MAP_ADDR:
	case KVM_CAP_INTERNAL_ERROR_DATA:
	case KVM_CAP_VCPU_EVENTS:
	case KVM_CAP_DEBUGREGS:
	case KVM_CAP_X86_ROBUST_SINGLESTEP:
	case KVM_CAP_XSAVE:
	case KVM_CAP_XCRS:
	case KVM_CAP_IMMEDIATE_EXIT:
	case KVM_CAP_IOEVENTFD:
	case KVM_CAP_IOEVENTFD_ANY_LENGTH:
	case KVM_CAP_ADJUST_CLOCK:
		return 1;
	/* MCE のバンクの数。QEMU は CPUID の MCE と MCA を必ず足して、KVM_X86_SETUP_MCE と MCi の MSR を送る (kvm_cpu.c) */
	case KVM_CAP_MCE:
		return KVM_MCE_BANKS;
	/* 割り込み: ローカル APIC を WHP が持てるときだけ (split の irqchip と、PIC、IOAPIC、PIT を持つ既定の irqchip) */
	case KVM_CAP_IRQCHIP:
	case KVM_CAP_SPLIT_IRQCHIP:
	case KVM_CAP_IRQFD:
	case KVM_CAP_SIGNAL_MSI:
	case KVM_CAP_IRQ_INJECT_STATUS:
	case KVM_CAP_PIT:
	case KVM_CAP_PIT2:
	case KVM_CAP_PIT_STATE2:
	case KVM_CAP_REINJECT_CONTROL:
		return whp_load() && kvm_lapic_ok();
	case KVM_CAP_IRQ_ROUTING:
		return whp_load() && kvm_lapic_ok() ? KVM_MAX_GSI : 0;
	/* hv-* (kvm_hv_bits)。VP_INDEX は WHP の VP の番号のまま (書けるのは同じ値だけ。kvm_cpu.c) */
	case KVM_CAP_HYPERV:
	case KVM_CAP_HYPERV_VAPIC:
	case KVM_CAP_HYPERV_SPIN:
	case KVM_CAP_HYPERV_TIME:
	case KVM_CAP_HYPERV_SYNIC:
	case KVM_CAP_HYPERV_SYNIC2:
	case KVM_CAP_HYPERV_VP_INDEX:
	case KVM_CAP_HYPERV_TLBFLUSH:
	case KVM_CAP_HYPERV_SEND_IPI:
	case KVM_CAP_HYPERV_CPUID:
		return whp_load() && kvm_hv_bits() != 0;
	case KVM_CAP_NR_VCPUS:
	case KVM_CAP_MAX_VCPUS:
	case KVM_CAP_MAX_VCPU_ID:
		return kvm_max_vcpus();
	case KVM_CAP_NR_MEMSLOTS:
		return KVM_SLOTS;
	}
	return 0;
}

static u8 logged[256 / 8];

/* KVM は、/dev/kvm と vCPU の知らない ioctl は EINVAL、VM は ENOTTY */
static i64 unknown(const char *what, u64 cmd, i64 err)
{
	u32 nr = (u32)(cmd & 0xff);
	if (!(logged[nr >> 3] & (1 << (nr & 7)))) {
		logged[nr >> 3] |= (u8)(1 << (nr & 7));
		lkr_log("/dev/kvm: 答えない %s の ioctl 0x%llx", what, (unsigned long long)cmd);
	}
	return err;
}

/* --- システムの fd ------------------------------------------------------------- */
static i64 create_vm(i64 fd, i64 type)
{
	if (type != 0)
		return -EINVAL_;
	if (!whp_load())
		return -ENODEV_;
	struct kvm_vm *vm = calloc(1, sizeof *vm);
	if (!vm)
		return -ENOMEM_;
	vm->nvp = kvm_max_vcpus();
	vm->vcpu = calloc(vm->nvp, sizeof *vm->vcpu);
	HRESULT hr = vm->vcpu ? whv.CreatePartition(&vm->part) : E_OUTOFMEMORY;
	if (FAILED(hr)) {
		lkr_log("/dev/kvm: WHvCreatePartition に失敗しました (0x%lx)", (unsigned long)hr);
		free(vm->vcpu);
		free(vm);
		return hr_errno(hr);
	}
	InitializeSRWLock(&vm->lock);
	InitializeSRWLock(&vm->irq_lock);
	vm->pid = GetCurrentProcessId();
	vm->refs = 1;
	/* fd はカーネルに作らせる (無名のファイル "kvm-vm"、close-on-exec) */
	i64 r = LK3(__lkl__NR_ioctl, fd, KVM_CREATE_VM, 0);
	if (r < 0) {
		vm_free(vm);
		return r;
	}
	kfd_set(r, KO_VM, vm);
	return r;
}

static i64 sys_ioctl(i64 fd, u64 cmd, i64 arg)
{
	switch ((u32)cmd) {
	case KVM_GET_API_VERSION:
		return KVM_API_VERSION;
	case KVM_CREATE_VM:
		return create_vm(fd, arg);
	case KVM_CHECK_EXTENSION:
		return check_extension(arg);
	case KVM_GET_VCPU_MMAP_SIZE:
		return RUN_PAGES * PAGE_SZ;
	case KVM_GET_SUPPORTED_CPUID:
		return whp_load() ? kcpu_supported_cpuid(arg) : -ENODEV_;
	case KVM_GET_MSR_INDEX_LIST:
		return kcpu_msr_index_list(arg);
	case KVM_X86_GET_MCE_CAP_SUPPORTED: {
		/* MCG_CAP: バンクの数、MCG_CTL_P、MCG_SER_P (KVM と同じ) */
		u64 cap = KVM_MCE_BANKS | (1ull << 8) | (1ull << 24);
		return uc_copy((void *)arg, &cap, sizeof cap) < 0 ? -EFAULT_ : 0;
	}
	}
	return unknown("/dev/kvm", cmd, -EINVAL_);
}

/* --- VM の fd -------------------------------------------------------------------- */
static WHV_MAP_GPA_RANGE_FLAGS slot_flags(const struct kslot *s)
{
	WHV_MAP_GPA_RANGE_FLAGS f = (s->flags & KVM_MEM_READONLY)
					    ? WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagExecute
					    : WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute;
	/* KVM_MEM_LOG_DIRTY_PAGES (VGA の画面のメモリ、ライブマイグレーション): WHP にゲストの書き込みを記録させる */
	if (s->flags & KVM_MEM_LOG_DIRTY_PAGES)
		f |= WHvMapGpaRangeFlagTrackDirtyPages;
	return f;
}

/* vm->lock (排他) の下で */
static i64 slot_map(struct kvm_vm *vm, struct kslot *s)
{
	if (!vm->setup || s->mapped)
		return 0;
	HRESULT hr = whv.MapGpaRange(vm->part, (void *)s->hva, s->gpa, s->size, slot_flags(s));
	if (FAILED(hr)) {
		lkr_log("/dev/kvm: WHvMapGpaRange (GPA 0x%llx、0x%llx バイト、番地 0x%llx) に失敗しました (0x%lx)",
			(unsigned long long)s->gpa, (unsigned long long)s->size, (unsigned long long)s->hva, (unsigned long)hr);
		return -EFAULT_;
	}
	s->mapped = 1;
	return 0;
}

static void slot_unmap(struct kvm_vm *vm, struct kslot *s)
{
	if (s->mapped)
		whv.UnmapGpaRange(vm->part, s->gpa, s->size);
	s->mapped = 0;
}

/* GPA → このプロセスの番地 (写したスロットの中。無ければ 0)。*ro は読むだけのスロット */
u64 kvm_gpa_to_hva(struct kvm_vm *vm, u64 gpa, int write, int *ro)
{
	(void)write;
	u64 hva = 0;
	*ro = 0;
	AcquireSRWLockShared(&vm->lock);
	for (int i = 0; i < KVM_SLOTS; i++) {
		struct kslot *s = &vm->slots[i];
		if (s->used && s->mapped && gpa >= s->gpa && gpa - s->gpa < s->size) {
			hva = s->hva + (gpa - s->gpa);
			*ro = (s->flags & KVM_MEM_READONLY) != 0;
			break;
		}
	}
	ReleaseSRWLockShared(&vm->lock);
	return hva;
}

static i64 set_memory_region(struct kvm_vm *vm, i64 arg)
{
	struct {
		u32 slot, flags;
		u64 guest_phys_addr, memory_size, userspace_addr;
	} m;
	if (uc_copy(&m, (const void *)arg, sizeof m) < 0)
		return -EFAULT_;
	/* 上の 16 ビットはアドレス空間 (SMM)。無い */
	if ((m.slot >> 16) || (m.slot & 0xffff) >= KVM_SLOTS)
		return -EINVAL_;
	if (m.flags & ~(KVM_MEM_READONLY | KVM_MEM_LOG_DIRTY_PAGES))
		return -EINVAL_;
	if ((m.flags & KVM_MEM_LOG_DIRTY_PAGES) && !whv.QueryGpaRangeDirtyBitmap)
		return -EINVAL_;
	if ((m.guest_phys_addr | m.memory_size | m.userspace_addr) & (PAGE_SZ - 1))
		return -EINVAL_;
	if (m.memory_size && (m.userspace_addr + m.memory_size < m.userspace_addr ||
			      m.userspace_addr + m.memory_size > 0x7ffffffff000ull ||
			      m.guest_phys_addr + m.memory_size < m.guest_phys_addr))
		return -EINVAL_;
	i64 r = 0;
	AcquireSRWLockExclusive(&vm->lock);
	struct kslot *s = &vm->slots[m.slot];
	if (!m.memory_size) {
		/* 消す */
		if (s->used)
			slot_unmap(vm, s);
		memset(s, 0, sizeof *s);
		goto out;
	}
	/* ほかのスロットと重なるか */
	for (int i = 0; i < KVM_SLOTS; i++) {
		struct kslot *o = &vm->slots[i];
		if (i != (int)m.slot && o->used && m.guest_phys_addr < o->gpa + o->size &&
		    o->gpa < m.guest_phys_addr + m.memory_size) {
			r = -EEXIST_;
			goto out;
		}
	}
	if (s->used) {
		/* 大きさと番地は変えられない (KVM と同じ)。GPA を動かすか、flags を変える */
		if (s->size != m.memory_size || s->hva != m.userspace_addr) {
			r = -EINVAL_;
			goto out;
		}
		if (s->gpa == m.guest_phys_addr && s->flags == m.flags)
			goto out;
		slot_unmap(vm, s);
	}
	s->used = 1;
	s->gpa = m.guest_phys_addr;
	s->size = m.memory_size;
	s->hva = m.userspace_addr;
	s->flags = m.flags;
	r = slot_map(vm, s);
	if (r < 0)
		memset(s, 0, sizeof *s);
out:
	ReleaseSRWLockExclusive(&vm->lock);
	return r;
}

/* 区画の性質を決めて WHvSetupPartition し、覚えておいたスロットを写す (vm->lock の排他の下で) */
static i64 vm_setup(struct kvm_vm *vm)
{
	if (vm->setup)
		return 0;
	WHV_PARTITION_PROPERTY p;
	memset(&p, 0, sizeof p);
	p.ProcessorCount = vm->nvp;
	HRESULT hr = whv.SetPartitionProperty(vm->part, WHvPartitionPropertyCodeProcessorCount, &p, sizeof p);
	if (SUCCEEDED(hr) && vm->lapic) {
		/* ローカル APIC は WHP が持つ (xAPIC。x2APIC は CPUID で出さない。kvm_cpu.c) */
		memset(&p, 0, sizeof p);
		p.LocalApicEmulationMode = WHvX64LocalApicEmulationModeXApic;
		hr = whv.SetPartitionProperty(vm->part, WHvPartitionPropertyCodeLocalApicEmulationMode, &p, sizeof p);
		if (FAILED(hr))
			lkr_log("/dev/kvm: ローカル APIC を WHP に持たせられません (0x%lx)", (unsigned long)hr);
	}
	if (SUCCEEDED(hr) && vm->lapic && kvm_hv_bits()) {
		/* hv-* (上の kvm_hv_bits)。付けられなくても VM は動かす (QEMU の hv-* が効かないだけ) */
		WHV_SYNTHETIC_PROCESSOR_FEATURES_BANKS b;
		memset(&b, 0, sizeof b);
		b.BanksCount = 1;
		b.AsUINT64[0] = kvm_hv_bits();
		HRESULT h2 = whv.SetPartitionProperty(vm->part, WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks, &b,
						      sizeof b);
		if (SUCCEEDED(h2))
			vm->hv = 1;
		else
			lkr_log("/dev/kvm: パーティションに合成のプロセッサー機能 (hv-*) を付けられません (0x%lx)", (unsigned long)h2);
	}
	if (SUCCEEDED(hr)) {
		/* CPUID は KVM_SET_CPUID2 の表で答える。どの葉で出口にするかは用意の前に決めるので、出しうる葉を全部並べる */
		u32 list[256];
		u32 n = kcpu_cpuid_exit_list(list, 256, 0);
		memset(&p, 0, sizeof p);
		p.ExtendedVmExits.X64CpuidExit = 1;
		HRESULT h2 = whv.SetPartitionProperty(vm->part, WHvPartitionPropertyCodeExtendedVmExits, &p, sizeof p);
		if (SUCCEEDED(h2) && n) {
			h2 = whv.SetPartitionProperty(vm->part, WHvPartitionPropertyCodeCpuidExitList, list, n * sizeof(u32));
			if (FAILED(h2)) {
				lkr_log("/dev/kvm: CPUID の出口の一覧 (%u 個) を受けないので、短い一覧にします (0x%lx)", n,
					(unsigned long)h2);
				n = kcpu_cpuid_exit_list(list, 256, 1);
				h2 = whv.SetPartitionProperty(vm->part, WHvPartitionPropertyCodeCpuidExitList, list,
							      n * sizeof(u32));
			}
		}
		if (FAILED(h2))
			lkr_log("/dev/kvm: CPUID の出口を受けられません (%u 個、0x%lx)。WHP の CPUID のままにします", n,
				(unsigned long)h2);
		else
			vm->cpuid_exits = 1;
	}
	if (SUCCEEDED(hr))
		hr = whv.SetupPartition(vm->part);
	if (FAILED(hr)) {
		lkr_log("/dev/kvm: パーティションを用意できません (vCPU %u 個、0x%lx)", vm->nvp, (unsigned long)hr);
		return hr_errno(hr);
	}
	vm->setup = 1;
	for (int i = 0; i < KVM_SLOTS; i++)
		if (vm->slots[i].used && slot_map(vm, &vm->slots[i]) < 0)
			memset(&vm->slots[i], 0, sizeof vm->slots[i]); /* 写せないスロットは無かったことにする */
	return 0;
}

static i64 create_vcpu(struct kvm_vm *vm, i64 fd, i64 id)
{
	if (id < 0 || (u64)id >= vm->nvp)
		return -EINVAL_;
	struct kvm_vcpu *v = calloc(1, sizeof *v);
	if (!v)
		return -ENOMEM_;
	i64 r;
	AcquireSRWLockExclusive(&vm->lock);
	if (vm->vcpu[id]) {
		r = -EEXIST_;
		goto fail;
	}
	if ((r = vm_setup(vm)) < 0)
		goto fail;
	HRESULT hr = whv.CreateVirtualProcessor(vm->part, (UINT32)id, 0);
	if (FAILED(hr)) {
		lkr_log("/dev/kvm: WHvCreateVirtualProcessor (%lld) に失敗しました (0x%lx)", (long long)id, (unsigned long)hr);
		r = hr_errno(hr);
		goto fail;
	}
	/* fd はカーネルに作らせる (無名のファイル "kvm-vcpu:<id>"、close-on-exec) */
	r = LK3(__lkl__NR_ioctl, fd, KVM_CREATE_VCPU, id);
	if (r < 0) {
		whv.DeleteVirtualProcessor(vm->part, (UINT32)id);
		goto fail;
	}
	v->pid = GetCurrentProcessId();
	v->vm = vm;
	v->id = (u32)id;
	v->refs = 1;
	/* KVM の vCPU は、0 番 (BSP) と、ローカル APIC の無い VM のものは動ける状態で始まる */
	v->mp_state = KVM_MP_STATE_RUNNABLE;
	vm->vcpu[id] = v;
	ReleaseSRWLockExclusive(&vm->lock);
	AcquireSRWLockExclusive(&k_lock);
	vm->refs++; /* vCPU が VM を持つ */
	ReleaseSRWLockExclusive(&k_lock);
	kfd_set(r, KO_VCPU, v);
	return r;
fail:
	ReleaseSRWLockExclusive(&vm->lock);
	free(v);
	return r;
}

static i64 enable_cap(struct kvm_vm *vm, i64 arg)
{
	struct {
		u32 cap, flags;
		u64 args[4];
		u8 pad[64];
	} c;
	_Static_assert(sizeof c == 104, "kvm_enable_cap");
	if (uc_copy(&c, (const void *)arg, sizeof c) < 0)
		return -EFAULT_;
	if (c.flags)
		return -EINVAL_;
	switch (c.cap) {
	case KVM_CAP_SPLIT_IRQCHIP: {
		/* args[0] は IOAPIC のピンの数 (QEMU は 24)。vCPU を作る前だけ */
		if (!kvm_lapic_ok() || c.args[0] > 256)
			return -EINVAL_;
		i64 r = 0;
		AcquireSRWLockExclusive(&vm->lock);
		if (vm->lapic)
			r = -EEXIST_; /* KVM_CREATE_IRQCHIP の後 (KVM と同じ) */
		else if (vm->setup)
			r = -EINVAL_;
		else
			vm->lapic = 1;
		ReleaseSRWLockExclusive(&vm->lock);
		return r;
	}
	case KVM_CAP_MAX_VCPU_ID:
		return c.args[0] <= vm->nvp ? 0 : -EINVAL_;
	}
	return -EINVAL_;
}

/* KVM_GET_DIRTY_LOG: スロットのページごとの書かれたかの印 (1 ページ 1 ビット、64 ビットずつ) を返し、印を消す */
static i64 get_dirty_log(struct kvm_vm *vm, i64 arg)
{
	struct {
		u32 slot, pad;
		u64 bitmap;
	} d;
	_Static_assert(sizeof d == 16, "kvm_dirty_log");
	if (uc_copy(&d, (const void *)arg, sizeof d) < 0)
		return -EFAULT_;
	if ((d.slot >> 16) || (d.slot & 0xffff) >= KVM_SLOTS)
		return -EINVAL_;
	AcquireSRWLockShared(&vm->lock);
	struct kslot s = vm->slots[d.slot];
	ReleaseSRWLockShared(&vm->lock);
	if (!s.used || !(s.flags & KVM_MEM_LOG_DIRTY_PAGES))
		return -ENOENT_;
	u64 pages = s.size / PAGE_SZ, bytes = (pages + 63) / 64 * 8;
	u64 *bm = calloc(1, bytes ? bytes : 8);
	if (!bm)
		return -ENOMEM_;
	i64 r = 0;
	if (s.mapped) {
		/* 写していない (区画を用意する前の) スロットは書かれていない */
		HRESULT hr = whv.QueryGpaRangeDirtyBitmap(vm->part, s.gpa, s.size, bm, (UINT32)bytes);
		if (FAILED(hr)) {
			static int logged;
			if (!logged++)
				lkr_log("/dev/kvm: WHvQueryGpaRangeDirtyBitmap に失敗しました (0x%lx)。全部を書かれたことにします",
					(unsigned long)hr);
			memset(bm, 0xff, bytes);
			if (pages % 64)
				bm[pages / 64] = (1ull << (pages % 64)) - 1;
		}
	}
	if (uc_copy((void *)d.bitmap, bm, bytes) < 0)
		r = -EFAULT_;
	free(bm);
	return r;
}

static LARGE_INTEGER clock_base;

/* KVM_GET_CLOCK と KVM_SET_CLOCK (kvmclock の時計。CPUID で kvmclock を出さないので、QEMU は使わない) */
static i64 vm_clock(int set, i64 arg)
{
	struct {
		u64 clock;
		u32 flags, pad0;
		u64 realtime, host_tsc;
		u32 pad[4];
	} d;
	_Static_assert(sizeof d == 48, "kvm_clock_data");
	LARGE_INTEGER now, f;
	QueryPerformanceCounter(&now);
	QueryPerformanceFrequency(&f);
	if (set) {
		if (uc_copy(&d, (const void *)arg, sizeof d) < 0)
			return -EFAULT_;
		clock_base.QuadPart = now.QuadPart - (i64)(d.clock / 1000000000ull * (u64)f.QuadPart +
							   d.clock % 1000000000ull * (u64)f.QuadPart / 1000000000ull);
		return 0;
	}
	if (!clock_base.QuadPart)
		clock_base = now;
	u64 t = (u64)(now.QuadPart - clock_base.QuadPart);
	memset(&d, 0, sizeof d);
	d.clock = t / (u64)f.QuadPart * 1000000000ull + t % (u64)f.QuadPart * 1000000000ull / (u64)f.QuadPart;
	return uc_copy((void *)arg, &d, sizeof d) < 0 ? -EFAULT_ : 0;
}

static i64 vm_ioctl(struct kvm_vm *vm, i64 fd, u64 cmd, i64 arg)
{
	switch ((u32)cmd) {
	case KVM_CHECK_EXTENSION:
		return check_extension(arg);
	case KVM_CREATE_VCPU:
		return create_vcpu(vm, fd, arg);
	case KVM_SET_USER_MEMORY_REGION:
		return set_memory_region(vm, arg);
	case KVM_SET_TSS_ADDR:
	case KVM_SET_IDENTITY_MAP_ADDR:
		return 0; /* VMX の実モードのための番地。WHP は自分で持つ */
	case KVM_ENABLE_CAP:
		return enable_cap(vm, arg);
	case KVM_CREATE_IRQCHIP:
		/* PIC と IOAPIC を ydkproc が持つ (kvm_chip.c)。ローカル APIC は WHP */
		return kchip_create(vm);
	case KVM_GET_DIRTY_LOG:
		return get_dirty_log(vm, arg);
	case KVM_GET_CLOCK:
		return vm_clock(0, arg);
	case KVM_SET_CLOCK:
		return vm_clock(1, arg);
	}
	int handled = 0;
	i64 r = kirq_vm_ioctl(vm, (u32)cmd, arg, &handled);
	if (handled)
		return r;
	r = kchip_vm_ioctl(vm, (u32)cmd, arg, &handled);
	if (handled)
		return r;
	return unknown("VM", cmd, -ENOTTY_);
}

/* --- vCPU の fd ------------------------------------------------------------------ */
static const WHV_REGISTER_NAME reg_names[18] = {
	WHvX64RegisterRax, WHvX64RegisterRbx, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRsi,
	WHvX64RegisterRdi, WHvX64RegisterRsp, WHvX64RegisterRbp, WHvX64RegisterR8,  WHvX64RegisterR9,
	WHvX64RegisterR10, WHvX64RegisterR11, WHvX64RegisterR12, WHvX64RegisterR13, WHvX64RegisterR14,
	WHvX64RegisterR15, WHvX64RegisterRip, WHvX64RegisterRflags,
};

/* kvm_sregs の順 (cs, ds, es, fs, gs, ss, tr, ldt, gdt, idt, cr0, cr2, cr3, cr4, cr8, efer) */
static const WHV_REGISTER_NAME sreg_names[16] = {
	WHvX64RegisterCs,   WHvX64RegisterDs,   WHvX64RegisterEs,  WHvX64RegisterFs,   WHvX64RegisterGs,
	WHvX64RegisterSs,   WHvX64RegisterTr,   WHvX64RegisterLdtr, WHvX64RegisterGdtr, WHvX64RegisterIdtr,
	WHvX64RegisterCr0,  WHvX64RegisterCr2,  WHvX64RegisterCr3, WHvX64RegisterCr4,  WHvX64RegisterCr8,
	WHvX64RegisterEfer,
};

struct kvm_segment_u {
	u64 base;
	u32 limit;
	u16 selector;
	u8 type, present, dpl, db, s, l, g, avl, unusable, padding;
};
struct kvm_dtable_u {
	u64 base;
	u16 limit, padding[3];
};
struct kvm_sregs_u {
	struct kvm_segment_u cs, ds, es, fs, gs, ss, tr, ldt;
	struct kvm_dtable_u gdt, idt;
	u64 cr0, cr2, cr3, cr4, cr8, efer, apic_base;
	u64 interrupt_bitmap[4];
};
_Static_assert(sizeof(struct kvm_segment_u) == 24, "kvm_segment");
_Static_assert(sizeof(struct kvm_sregs_u) == 0x138, "kvm_sregs");

static void seg_get(struct kvm_segment_u *k, const WHV_X64_SEGMENT_REGISTER *w)
{
	memset(k, 0, sizeof *k);
	k->base = w->Base;
	k->limit = w->Limit;
	k->selector = w->Selector;
	k->type = w->SegmentType;
	k->s = w->NonSystemSegment;
	k->dpl = w->DescriptorPrivilegeLevel;
	k->present = w->Present;
	k->avl = w->Available;
	k->l = w->Long;
	k->db = w->Default;
	k->g = w->Granularity;
	k->unusable = !w->Present;
}

static void seg_set(WHV_X64_SEGMENT_REGISTER *w, const struct kvm_segment_u *k)
{
	memset(w, 0, sizeof *w);
	w->Base = k->base;
	w->Limit = k->limit;
	w->Selector = k->selector;
	w->SegmentType = k->type & 15;
	w->NonSystemSegment = k->s & 1;
	w->DescriptorPrivilegeLevel = k->dpl & 3;
	w->Present = (k->present && !k->unusable) & 1;
	w->Available = k->avl & 1;
	w->Long = k->l & 1;
	w->Default = k->db & 1;
	w->Granularity = k->g & 1;
}

static i64 get_regs(struct kvm_vcpu *v, i64 arg)
{
	WHV_REGISTER_VALUE val[18];
	HRESULT hr = whv.GetVirtualProcessorRegisters(v->vm->part, v->id, reg_names, 18, val);
	if (FAILED(hr))
		return hr_errno(hr);
	u64 r[18];
	for (int i = 0; i < 18; i++)
		r[i] = val[i].Reg64;
	return uc_copy((void *)arg, r, sizeof r) < 0 ? -EFAULT_ : 0;
}

static i64 set_regs(struct kvm_vcpu *v, i64 arg)
{
	u64 r[18];
	if (uc_copy(r, (const void *)arg, sizeof r) < 0)
		return -EFAULT_;
	WHV_REGISTER_VALUE val[18];
	memset(val, 0, sizeof val);
	for (int i = 0; i < 18; i++)
		val[i].Reg64 = r[i];
	HRESULT hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, reg_names, 18, val);
	return FAILED(hr) ? hr_errno(hr) : 0;
}

static i64 get_sregs(struct kvm_vcpu *v, i64 arg)
{
	WHV_REGISTER_VALUE val[18];
	memset(val, 0, sizeof val);
	HRESULT hr = whv.GetVirtualProcessorRegisters(v->vm->part, v->id, sreg_names, 16, val);
	if (FAILED(hr))
		return hr_errno(hr);
	/* APIC_BASE と入れる途中の割り込みは別に読む (どれかが読めなくても、ほかのレジスタと APIC_BASE を 0 にしない。
	 * QEMU は受けた apic_base を KVM_SET_SREGS で書き戻すので、0 を返すとゲストのローカル APIC が切れる) */
	WHV_REGISTER_NAME pn = WHvRegisterPendingInterruption, an = WHvX64RegisterApicBase;
	if (FAILED(whv.GetVirtualProcessorRegisters(v->vm->part, v->id, &pn, 1, &val[16])))
		val[16].Reg64 = 0;
	if (FAILED(whv.GetVirtualProcessorRegisters(v->vm->part, v->id, &an, 1, &val[17]))) {
		/* ローカル APIC の無い区画: KVM_SET_SREGS で受けた値 (無ければ KVM の既定) */
		val[17].Reg64 = v->apic_base ? v->apic_base : 0xfee00000ull | 0x800 | (v->id == 0 ? 0x100 : 0);
	}
	struct kvm_sregs_u s;
	memset(&s, 0, sizeof s);
	struct kvm_segment_u *segs[8] = {&s.cs, &s.ds, &s.es, &s.fs, &s.gs, &s.ss, &s.tr, &s.ldt};
	for (int i = 0; i < 8; i++)
		seg_get(segs[i], &val[i].Segment);
	s.gdt.base = val[8].Table.Base, s.gdt.limit = val[8].Table.Limit;
	s.idt.base = val[9].Table.Base, s.idt.limit = val[9].Table.Limit;
	s.cr0 = val[10].Reg64, s.cr2 = val[11].Reg64, s.cr3 = val[12].Reg64, s.cr4 = val[13].Reg64;
	s.cr8 = val[14].Reg64, s.efer = val[15].Reg64, s.apic_base = val[17].Reg64;
	/* interrupt_bitmap: 入れる途中の外部の割り込み (irqchip のある VM で KVM が出すもの) */
	WHV_X64_PENDING_INTERRUPTION_REGISTER pi = val[16].PendingInterruption;
	if (pi.InterruptionPending && pi.InterruptionType == WHvX64PendingInterrupt)
		s.interrupt_bitmap[(pi.InterruptionVector & 0xff) / 64] |= 1ull << (pi.InterruptionVector % 64);
	return uc_copy((void *)arg, &s, sizeof s) < 0 ? -EFAULT_ : 0;
}

static i64 set_sregs(struct kvm_vcpu *v, i64 arg)
{
	struct kvm_sregs_u s;
	if (uc_copy(&s, (const void *)arg, sizeof s) < 0)
		return -EFAULT_;
	WHV_REGISTER_VALUE val[17];
	WHV_REGISTER_NAME names[17];
	memcpy(names, sreg_names, sizeof sreg_names);
	memset(val, 0, sizeof val);
	const struct kvm_segment_u *segs[8] = {&s.cs, &s.ds, &s.es, &s.fs, &s.gs, &s.ss, &s.tr, &s.ldt};
	for (int i = 0; i < 8; i++)
		seg_set(&val[i].Segment, segs[i]);
	val[8].Table.Base = s.gdt.base, val[8].Table.Limit = s.gdt.limit;
	val[9].Table.Base = s.idt.base, val[9].Table.Limit = s.idt.limit;
	val[10].Reg64 = s.cr0, val[11].Reg64 = s.cr2, val[12].Reg64 = s.cr3, val[13].Reg64 = s.cr4;
	val[14].Reg64 = s.cr8, val[15].Reg64 = s.efer;
	u32 n = 16;
	/* interrupt_bitmap に立っているものは、外部の割り込みとして入れる */
	for (int i = 0; i < 256; i++)
		if (s.interrupt_bitmap[i / 64] & (1ull << (i % 64))) {
			names[n] = WHvRegisterPendingInterruption;
			val[n].PendingInterruption.InterruptionPending = 1;
			val[n].PendingInterruption.InterruptionType = WHvX64PendingInterrupt;
			val[n].PendingInterruption.InterruptionVector = (UINT32)i;
			n++;
			break;
		}
	HRESULT hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, names, n, val);
	if (FAILED(hr))
		return hr_errno(hr);
	/* APIC_BASE は変わったときだけ書く (ローカル APIC が無い区画では書けないかもしれない) */
	WHV_REGISTER_NAME an = WHvX64RegisterApicBase;
	WHV_REGISTER_VALUE av;
	v->apic_base = s.apic_base;
	if (SUCCEEDED(whv.GetVirtualProcessorRegisters(v->vm->part, v->id, &an, 1, &av)) && av.Reg64 != s.apic_base) {
		av.Reg64 = s.apic_base;
		hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, &an, 1, &av);
		if (FAILED(hr))
			return hr_errno(hr);
	}
	return 0;
}

/* kvm_run の頭と出口の共用体を書く */
void run_put(struct kvm_vcpu *v, u32 reason, const void *exit, u32 n)
{
	if (!v->run)
		return;
	struct run_head *h = (struct run_head *)v->run;
	uc_copy(&h->exit_reason, &reason, sizeof reason);
	if (exit && n)
		uc_copy((void *)(v->run + RUN_EXIT_OFF), exit, n);
}

void run_internal(struct kvm_vcpu *v, u32 sub, u64 d0)
{
	struct {
		u32 suberror, ndata;
		u64 data[2];
	} e = {sub, 1, {d0, 0}};
	run_put(v, KVM_EXIT_INTERNAL_ERROR, &e, sizeof e);
}

/* 前の KVM_RUN で出口にした I/O ポートの命令を終える: IN は値を rax に入れ (4 バイト未満は下だけ替える、4 バイトは
 * 0 で広げる)、どちらも rip を次の命令にする */
static i64 io_complete(struct kvm_vcpu *v)
{
	int in = v->io_pending == 1;
	v->io_pending = 0;
	WHV_REGISTER_NAME n[2] = {WHvX64RegisterRip, WHvX64RegisterRax};
	WHV_REGISTER_VALUE val[2];
	memset(val, 0, sizeof val);
	val[0].Reg64 = v->io_next_rip;
	if (in) {
		u32 data = 0;
		if (v->run && uc_copy(&data, (const void *)(v->run + PIO_OFF), v->io_size) < 0)
			return -EFAULT_;
		HRESULT hr = whv.GetVirtualProcessorRegisters(v->vm->part, v->id, &n[1], 1, &val[1]);
		if (FAILED(hr))
			return hr_errno(hr);
		u64 mask = v->io_size == 1 ? 0xff : v->io_size == 2 ? 0xffff : 0xffffffffull;
		val[1].Reg64 = v->io_size < 4 ? (val[1].Reg64 & ~mask) | (data & mask) : (u64)data;
	}
	HRESULT hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, n, in ? 2 : 1, val);
	return FAILED(hr) ? hr_errno(hr) : 0;
}

static u8 exit_logged[8];

/* I/O ポートの出口: kvm_run に書いて 1 (ユーザー空間に戻る)。文字列と rep の命令はエミュレーター (kvm_emu.c)。
 * ioeventfd に当たる OUT は eventfd に書いて、命令を終えて 0 (続ける) */
static int io_exit(struct kvm_vcpu *v, const WHV_RUN_VP_EXIT_CONTEXT *ex, i64 *err)
{
	const WHV_X64_IO_PORT_ACCESS_CONTEXT *io = &ex->IoPortAccess;
	u32 size = io->AccessInfo.AccessSize;
	if (io->AccessInfo.StringOp || io->AccessInfo.RepPrefix)
		return kemu_io(v, ex, err);
	if (size != 1 && size != 2 && size != 4) {
		run_internal(v, KVM_INTERNAL_ERROR_EMULATION, 0);
		return 1;
	}
	u64 next = ex->VpContext.Rip + ex->VpContext.InstructionLength;
	/* カーネルの PIC と PIT (kvm_chip.c) か、ioeventfd に当たる OUT は、ここで終えて続ける */
	u8 d[4];
	memcpy(d, &io->Rax, 4);
	int in_chip = v->vm->kchip && kchip_pio(v->vm, io->PortNumber, size, io->AccessInfo.IsWrite, d);
	if (in_chip || (io->AccessInfo.IsWrite && kirq_ioeventfd(v->vm, 1, io->PortNumber, size, io->Rax))) {
		WHV_REGISTER_NAME n[2] = {WHvX64RegisterRip, WHvX64RegisterRax};
		WHV_REGISTER_VALUE val[2];
		memset(val, 0, sizeof val);
		val[0].Reg64 = next;
		int k = 1;
		if (in_chip && !io->AccessInfo.IsWrite) {
			/* IN: 4 バイト未満は rax の下だけ替える、4 バイトは 0 で広げる (io_complete と同じ) */
			u32 data = 0;
			memcpy(&data, d, size);
			u64 mask = size == 1 ? 0xff : size == 2 ? 0xffff : 0xffffffffull;
			val[1].Reg64 = size < 4 ? (io->Rax & ~mask) | (data & mask) : (u64)data;
			k = 2;
		}
		HRESULT hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, n, k, val);
		if (FAILED(hr)) {
			*err = hr_errno(hr);
			return 1;
		}
		return 0;
	}
	struct {
		u8 direction, size;
		u16 port;
		u32 count;
		u64 data_offset;
	} e = {io->AccessInfo.IsWrite ? KVM_EXIT_IO_OUT : KVM_EXIT_IO_IN, (u8)size, io->PortNumber, 1, PIO_OFF};
	if (io->AccessInfo.IsWrite && v->run)
		uc_copy((void *)(v->run + PIO_OFF), &io->Rax, size);
	run_put(v, KVM_EXIT_IO, &e, sizeof e);
	v->io_pending = io->AccessInfo.IsWrite ? 2 : 1;
	v->io_size = (u8)size;
	v->io_next_rip = next;
	return 1;
}

/*
 * メモリの出口: スロットの中で、遅延コミットの予約だけのページならコミットして 0 (続ける)。ほかの持ち方 (ファイルの
 * ビューなど) は読んで触ってみる。同じページで続けて戻るなら、ホストのメモリが無いので -EFAULT (KVM も、写せない
 * userspace_addr は KVM_RUN が EFAULT)。スロットの外 (MMIO) と読むだけのスロットへの書き込みは命令のエミュレーション
 * (kvm_emu.c)
 */
static int mem_exit(struct kvm_vcpu *v, const WHV_RUN_VP_EXIT_CONTEXT *ex, i64 *err)
{
	u64 gpa = ex->MemoryAccess.Gpa;
	u32 type = ex->MemoryAccess.AccessInfo.AccessType; /* 0 読み、1 書き、2 実行 */
	int ro;
	u64 hva = kvm_gpa_to_hva(v->vm, gpa, type == 1, &ro);
	if (!hva || (ro && type == 1))
		return kemu_mmio(v, ex, err);
	u64 pg = PAGE_DOWN(gpa);
	if (pg == v->last_gpa) {
		if (++v->last_gpa_n > 3) {
			lkr_log("/dev/kvm: GPA 0x%llx (番地 0x%llx) のメモリを用意できません", (unsigned long long)gpa,
				(unsigned long long)hva);
			v->last_gpa = ~0ull;
			*err = -EFAULT_;
			return 1;
		}
	} else {
		v->last_gpa = pg;
		v->last_gpa_n = 0;
	}
	if (mem_lazy_fault(hva, type == 1 ? 1 : type == 2 ? 8 : 0)) {
		if (lkr_verbose && !exit_logged[3]++)
			lkr_log("/dev/kvm: ゲストが触った遅延コミットのページをコミットしました (GPA 0x%llx)", (unsigned long long)gpa);
		return 0;
	}
	u8 b;
	if (uc_copy(&b, (const void *)hva, 1) < 0) {
		*err = -EFAULT_;
		return 1;
	}
	return 0;
}

/* KVM_RUN の入口: KVM_INTERRUPT と KVM_NMI で預かったものを入れ、割り込みの窓を待つなら知らせを頼む */
static i64 inject(struct kvm_vcpu *v, const struct run_head *h)
{
	WHV_REGISTER_NAME n[3];
	WHV_REGISTER_VALUE val[3];
	u32 k = 0;
	memset(val, 0, sizeof val);
	int want_window = h->request_interrupt_window;
	if (v->ext_pending) {
		if (v->vm->lapic) {
			/* PIC の割り込み (ExtINT)。HLT で WHP の中で待っているゲストは PendingEvent だけでは起きないので、
			 * 割り込みの窓の知らせを頼み、窓の出口で入れる (ext_inject。QEMU の WHPX と同じ) */
			want_window = 1;
		} else {
			n[k] = WHvRegisterPendingInterruption;
			val[k].PendingInterruption.InterruptionPending = 1;
			val[k].PendingInterruption.InterruptionType = WHvX64PendingInterrupt;
			val[k].PendingInterruption.InterruptionVector = v->ext_vector;
			k++;
			v->ext_pending = 0;
		}
	}
	if (v->nmi_pending) {
		if (v->vm->lapic) {
			WHV_INTERRUPT_CONTROL ic;
			memset(&ic, 0, sizeof ic);
			ic.Type = WHvX64InterruptTypeNmi;
			ic.DestinationMode = WHvX64InterruptDestinationModePhysical;
			ic.Destination = v->id;
			whv.RequestInterrupt(v->vm->part, &ic, sizeof ic);
		} else if (!k) {
			n[k] = WHvRegisterPendingInterruption;
			val[k].PendingInterruption.InterruptionPending = 1;
			val[k].PendingInterruption.InterruptionType = WHvX64PendingNmi;
			val[k].PendingInterruption.InterruptionVector = 2;
			k++;
		}
		v->nmi_pending = 0;
	}
	if (want_window) {
		n[k] = WHvX64RegisterDeliverabilityNotifications;
		val[k].DeliverabilityNotifications.InterruptNotification = 1;
		k++;
	}
	if (!k)
		return 0;
	HRESULT hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, n, k, val);
	return FAILED(hr) ? hr_errno(hr) : 0;
}

/* 割り込みの窓の出口で、預かった PIC の割り込みを入れる。QEMU も窓を待っていれば (もう 1 つ割り込みがある)、ゲストが
 * これを受け取った後の窓を待ち直す。0 なら続ける */
static i64 ext_inject(struct kvm_vcpu *v, int user_window)
{
	WHV_REGISTER_NAME n[3] = {WHvRegisterPendingEvent, WHvRegisterInternalActivityState,
				  WHvX64RegisterDeliverabilityNotifications};
	WHV_REGISTER_VALUE val[3];
	memset(val, 0, sizeof val);
	/* HLT で止まっているゲストは、PendingEvent だけでは WHP が起こさない (ISOLINUX がタイマーを待ったまま止まった)。
	 * 止まっているなら起こす (割り込みは HLT の次の命令から入る。実機と同じ) */
	HRESULT hr = whv.GetVirtualProcessorRegisters(v->vm->part, v->id, &n[1], 1, &val[1]);
	if (FAILED(hr))
		return hr_errno(hr);
	u32 k = 1;
	val[0].ExtIntEvent.EventPending = 1;
	val[0].ExtIntEvent.EventType = WHvX64PendingEventExtInt;
	val[0].ExtIntEvent.Vector = v->ext_vector;
	if (val[1].InternalActivity.HaltSuspend) {
		val[1].InternalActivity.HaltSuspend = 0;
		k = 2;
	}
	if (user_window) {
		n[k] = WHvX64RegisterDeliverabilityNotifications;
		memset(&val[k], 0, sizeof val[k]);
		val[k].DeliverabilityNotifications.InterruptNotification = 1;
		k++;
	}
	v->ext_pending = 0;
	hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, n, k, val);
	return FAILED(hr) ? hr_errno(hr) : 0;
}

static i64 vcpu_run(struct kvm_vcpu *v, i64 arg)
{
	if (arg)
		return -EINVAL_;
	if (__atomic_exchange_n(&v->running, 1, __ATOMIC_ACQUIRE))
		return -EBUSY_;
	struct lthread *t = lkr_cur;
	i64 r = 0;
	int have_ex = 0, window = 0;
	struct run_head h;
	memset(&h, 0, sizeof h);
	WHV_RUN_VP_EXIT_CONTEXT ex;
	memset(&ex, 0, sizeof ex);
	if (v->run && uc_copy(&h, (const void *)v->run, sizeof h) < 0) {
		r = -EFAULT_;
		goto out;
	}
	if (v->io_pending && (r = io_complete(v)) < 0)
		goto out;
	if (v->sio.active && (r = ksio_complete(v)) < 0)
		goto out;
	if (v->emu.active) {
		/* 前の出口の MMIO か I/O の答えを入れて、命令を頭からやり直す。また出口になればそのまま戻る */
		memcpy(&ex, &v->emu.ex, sizeof ex);
		have_ex = 1;
		if (kemu_resume(v, &r))
			goto done;
	}
	if (h.immediate_exit) {
		run_put(v, KVM_EXIT_INTR, NULL, 0);
		r = -EINTR_;
		goto out;
	}
	if ((r = inject(v, &h)) < 0)
		goto out;
	for (;;) {
		/* 監視スレッド (signal.c) は in_kvm を見て WHvCancelRunVirtualProcessor を呼ぶ。立ててからシグナルを見る */
		__atomic_store_n(&t->in_kvm, v, __ATOMIC_SEQ_CST);
		if (sig_actionable()) {
			__atomic_store_n(&t->in_kvm, NULL, __ATOMIC_SEQ_CST);
			run_put(v, KVM_EXIT_INTR, NULL, 0);
			r = -EINTR_;
			break;
		}
		/* カーネルの PIC の出力は 0 番の vCPU の ExtINT: 上がっていれば割り込みの窓を頼む (kvm_chip.c) */
		if (v->vm->kchip && v->id == 0 && (r = kchip_pre_run(v)) < 0) {
			__atomic_store_n(&t->in_kvm, NULL, __ATOMIC_SEQ_CST);
			break;
		}
		HRESULT hr = whv.RunVirtualProcessor(v->vm->part, v->id, &ex, sizeof ex);
		__atomic_store_n(&t->in_kvm, NULL, __ATOMIC_SEQ_CST);
		if (FAILED(hr)) {
			lkr_log("/dev/kvm: WHvRunVirtualProcessor に失敗しました (0x%lx)", (unsigned long)hr);
			r = hr_errno(hr);
			break;
		}
		have_ex = 1;
		if (ex.ExitReason != WHvRunVpExitReasonMemoryAccess)
			v->last_gpa = ~0ull;
		switch (ex.ExitReason) {
		case WHvRunVpExitReasonCanceled:
			continue; /* シグナルならループの頭で KVM_EXIT_INTR */
		case WHvRunVpExitReasonMemoryAccess:
			if (!mem_exit(v, &ex, &r))
				continue;
			goto done;
		case WHvRunVpExitReasonX64IoPortAccess:
			if (!io_exit(v, &ex, &r))
				continue;
			goto done;
		case WHvRunVpExitReasonX64Cpuid:
			kcpu_cpuid_exit(v, &ex);
			continue;
		case WHvRunVpExitReasonX64InterruptWindow:
			if (v->vm->kchip) {
				/* カーネルの PIC: INTA で番号を読んで ExtINT を入れる */
				int vec = v->pic_window ? kchip_window(v) : -1;
				if (vec >= 0) {
					v->ext_vector = (u8)vec;
					v->ext_pending = 1;
					if ((r = ext_inject(v, 0)) < 0)
						goto done;
				}
				continue;
			}
			if (v->ext_pending && v->vm->lapic) {
				if ((r = ext_inject(v, h.request_interrupt_window)) < 0)
					goto done;
				continue;
			}
			/* KVM_RUN の request_interrupt_window: PIC の割り込みを入れられる */
			window = 1;
			run_put(v, KVM_EXIT_IRQ_WINDOW_OPEN, NULL, 0);
			goto done;
		case WHvRunVpExitReasonX64ApicEoi: {
			/* レベルトリガーの割り込みの EOI。IOAPIC が Remote IRR を下ろす (カーネルのものはここで、split では QEMU) */
			u8 vec = (u8)ex.ApicEoi.InterruptVector;
			if (v->vm->kchip) {
				kchip_eoi(v->vm, vec);
				continue;
			}
			run_put(v, KVM_EXIT_IOAPIC_EOI, &vec, 1);
			goto done;
		}
		case WHvRunVpExitReasonX64Halt:
			if (v->vm->lapic)
				continue; /* ローカル APIC のある区画では WHP の中で待つ (この出口は来ないはず) */
			run_put(v, KVM_EXIT_HLT, NULL, 0);
			goto done;
		case WHvRunVpExitReasonUnrecoverableException:
			run_put(v, KVM_EXIT_SHUTDOWN, NULL, 0); /* トリプルフォルト */
			goto done;
		case WHvRunVpExitReasonInvalidVpRegisterValue: {
			struct {
				u64 reason;
				u32 cpu;
			} e = {ex.ExitReason, v->id};
			run_put(v, KVM_EXIT_FAIL_ENTRY, &e, sizeof e);
			goto done;
		}
		default:
			if (!exit_logged[2]++)
				lkr_log("/dev/kvm: 扱わない WHP の出口 0x%x (rip 0x%llx)", ex.ExitReason,
					(unsigned long long)ex.VpContext.Rip);
			run_internal(v, KVM_INTERNAL_ERROR_UNEXPECTED_EXIT_REASON, ex.ExitReason);
			goto done;
		}
	}
done:
	if (v->run && have_ex) {
		/* KVM が出口ごとに書くもの: 割り込みを入れられるか、if_flag、cr8。走らせずに戻ったときは前のまま */
		u8 f[2];
		f[1] = (ex.VpContext.Rflags >> 9) & 1;
		f[0] = window || (f[1] && !ex.VpContext.ExecutionState.InterruptShadow &&
				  !ex.VpContext.ExecutionState.InterruptionPending && !v->ext_pending);
		u64 cr8 = ex.VpContext.Cr8;
		struct run_head *hp = (struct run_head *)v->run;
		uc_copy(&hp->ready_for_interrupt_injection, f, 2);
		uc_copy(&hp->cr8, &cr8, sizeof cr8);
	}
out:
	if (v->run) {
		/* apic_base も KVM は出口ごとに書く。QEMU は戻るたびにこれを自分の APIC の状態に写し、次の KVM_SET_SREGS で
		 * 書き戻す (書かずに 0 のままだと、ゲストのローカル APIC が切れて Linux は「APIC disabled by BIOS」になった) */
		u64 base = v->apic_base ? v->apic_base : 0xfee00800ull | (v->id == 0 ? 0x100 : 0);
		if (v->vm->lapic) {
			WHV_REGISTER_NAME an = WHvX64RegisterApicBase;
			WHV_REGISTER_VALUE av;
			if (SUCCEEDED(whv.GetVirtualProcessorRegisters(v->vm->part, v->id, &an, 1, &av)))
				base = av.Reg64;
		}
		struct run_head *hp = (struct run_head *)v->run;
		uc_copy(&hp->apic_base, &base, sizeof base);
	}
	__atomic_store_n(&v->running, 0, __ATOMIC_RELEASE);
	return r;
}

static i64 vcpu_ioctl(struct kvm_vcpu *v, u64 cmd, i64 arg)
{
	switch ((u32)cmd) {
	case KVM_RUN:
		return vcpu_run(v, arg);
	case KVM_GET_REGS:
		return get_regs(v, arg);
	case KVM_SET_REGS:
		return set_regs(v, arg);
	case KVM_GET_SREGS:
		return get_sregs(v, arg);
	case KVM_SET_SREGS:
		return set_sregs(v, arg);
	case KVM_CHECK_EXTENSION:
		return check_extension(arg);
	case KVM_INTERRUPT: {
		/* 外部の割り込み (split では PIC の ExtINT)。次の KVM_RUN で入れる */
		u32 irq;
		if (uc_copy(&irq, (const void *)arg, sizeof irq) < 0)
			return -EFAULT_;
		if (irq >= 256)
			return -EINVAL_;
		if (v->vm->kchip)
			return -ENXIO_; /* PIC はカーネルにある (KVM と同じ) */
		if (v->ext_pending)
			return -EEXIST_;
		v->ext_vector = (u8)irq;
		v->ext_pending = 1;
		return 0;
	}
	case KVM_NMI:
		v->nmi_pending = 1;
		return 0;
	case KVM_TPR_ACCESS_REPORTING:
	case KVM_SET_VAPIC_ADDR:
		/* QEMU の kvm-apic の vapic (古い Windows の TPR の書き換え)。知らせないので使われない */
		return 0;
	}
	int handled = 0;
	i64 r = kcpu_vcpu_ioctl(v, (u32)cmd, arg, &handled);
	if (handled)
		return r;
	return unknown("vCPU", cmd, -EINVAL_);
}

/* --- 入口 ------------------------------------------------------------------------ */
static int kvm_ioctl_(i64 fd, u64 cmd, i64 arg, i64 *ret)
{
	void *obj = NULL;
	int foreign;
	int type = kfd_get(fd, &obj, &foreign);
	if (foreign) {
		*ret = -EIO_; /* fork の親の VM と vCPU (Linux の KVM も、ほかの mm からは EIO) */
		return 1;
	}
	if (type == KO_VM) {
		*ret = vm_ioctl(obj, fd, cmd, arg);
		obj_unref(type, obj);
		return 1;
	}
	if (type == KO_VCPU) {
		*ret = vcpu_ioctl(obj, cmd, arg);
		obj_unref(type, obj);
		return 1;
	}
	if (!is_kvm_dev(fd))
		return 0;
	*ret = sys_ioctl(fd, cmd, arg);
	return 1;
}

int kvm_ioctl(i64 fd, u64 cmd, i64 arg, i64 *ret)
{
	if (((cmd >> 8) & 0xff) != 0xAE || !kvm_on())
		return 0;
	/* WHP は中で C++ の例外を投げて自分で受ける (ゲストが予約だけのページに触ったときなど)。処理用のスタックの上でも
	 * 受け手を探せるようにする (trap.c) */
	void *sb = kstack_seh_enter();
	int r = kvm_ioctl_(fd, cmd, arg, ret);
	kstack_seh_leave(sb);
	return r;
}

/* mmap(vCPU の fd): 1 なら匿名の写像に替える (sys.c の do_mmap_)。0 は関係なし、負はエラー */
int kvm_mmap_check(i64 fd, i64 off, u64 len)
{
	void *obj = NULL;
	int foreign;
	int type = kfd_get(fd, &obj, &foreign);
	if (foreign)
		return -EIO_;
	if (type == KO_NONE)
		return 0;
	obj_unref_seh(type, obj);
	if (type != KO_VCPU)
		return -ENODEV_;
	/* kvm_run と I/O ポートのデータだけ (合体した MMIO とダーティリングのページは無い) */
	if (off != 0 || len > RUN_PAGES * PAGE_SZ)
		return -EINVAL_;
	return 1;
}

/* 写した番地を kvm_run にする (後から写し直したら新しいほう) */
void kvm_mmap_done(i64 fd, u64 addr)
{
	void *obj = NULL;
	int foreign;
	if (kfd_get(fd, &obj, &foreign) == KO_VCPU) {
		((struct kvm_vcpu *)obj)->run = addr;
		obj_unref_seh(KO_VCPU, obj);
	}
}

/* 監視スレッド (signal.c): t が KVM_RUN の中なら止めて 1 */
int kvm_cancel_thread(struct lthread *t)
{
	int r = 0;
	AcquireSRWLockShared(&k_lock);
	struct kvm_vcpu *v = __atomic_load_n(&t->in_kvm, __ATOMIC_SEQ_CST);
	/* in_kvm を立てたスレッドは vCPU の参照を持っているので、k_lock の下では消えない */
	if (v) {
		whv.CancelRunVirtualProcessor(v->vm->part, v->id, 0);
		r = 1;
	}
	ReleaseSRWLockShared(&k_lock);
	return r;
}
