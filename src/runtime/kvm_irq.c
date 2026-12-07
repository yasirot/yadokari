/*
 * /dev/kvm の割り込みの経路 (kvm.c から)。ローカル APIC は WHP が持つ。PIC と IOAPIC は、split の irqchip では QEMU、
 * KVM_CREATE_IRQCHIP では ydkproc (kvm_chip.c)。
 * - KVM_SET_GSI_ROUTING: GSI → MSI か、カーネルの PIC と IOAPIC のピン (IRQCHIP) の表。QEMU の IOAPIC は split では
 *   ピンごとに MSI の経路を作り、KVM_IRQ_LINE で鳴らす。KVM_CREATE_IRQCHIP では KVM の既定の表から始まる
 * - KVM_SIGNAL_MSI、KVM_IRQ_LINE(_STATUS): MSI を WHvRequestInterrupt でローカル APIC に入れる。レベルトリガーの EOI は
 *   WHP の ApicEoi の出口から、split では KVM_EXIT_IOAPIC_EOI、カーネルの IOAPIC ではその Remote IRR を下ろす (kvm.c)。
 *   線の高さは持ち主 (KVM_IRQ_LINE、PIT、irqfd) ごとに覚えて OR をとる (KVM の irq_source_id)
 * - KVM_IOEVENTFD: ゲストの I/O ポートと MMIO の書き込みで eventfd を鳴らす (kvm.c の io_exit と kvm_emu.c が
 *   kirq_ioeventfd を呼ぶ。合えば eventfd に 1 を書き、ユーザー空間には出ない)
 * - KVM_IRQFD: eventfd が鳴ったら GSI を入れる。KVM はカーネルの中で eventfd を待つが、ここでは同じプロセスの write(2)
 *   を ydkproc が見て (kvm_write_hook。sys.c)、その場で入れる。QEMU の virtio は自分のスレッドから event_notifier_set
 *   (write) で鳴らすので届く。ほかのプロセスが書いたもの (vhost) は届かない。resample (レベルの INTx) は無い
 */
#include "kvm_int.h"

/* irqfd: fd → VM と GSI。プロセスごと (fork の子は pid で見分けて使わない) */
struct kirqfd {
	int fd;
	u32 gsi;
	DWORD pid;
	struct kvm_vm *vm;
};
#define KIRQFD_MAX 256
static struct kirqfd irqfds[KIRQFD_MAX];
static u32 nirqfd;
static volatile int any_irqfd;
static SRWLOCK irqfd_lock = SRWLOCK_INIT;

/* MSI の番地とデータを WHP のローカル APIC に入れる (カーネルの IOAPIC の配送もこれ。kvm_chip.c) */
i64 kirq_msi(struct kvm_vm *vm, u32 addr_lo, u32 addr_hi, u32 data)
{
	(void)addr_hi;
	if (!vm->lapic)
		return -ENXIO_;
	u32 mode = (data >> 8) & 7;
	/* 0 Fixed、1 LowestPriority、4 NMI、5 INIT は WHP の型と同じ番号。SMI (2) と ExtINT (7) は入れない */
	if (mode != 0 && mode != 1 && mode != 4 && mode != 5)
		return 0;
	/* 0〜15 の vector は Fixed と LowestPriority では不正 (APIC はエラーにして捨てる)。WHP は受けないので渡さない */
	if (mode <= 1 && (data & 0xff) < 16)
		return 0;
	WHV_INTERRUPT_CONTROL ic;
	memset(&ic, 0, sizeof ic);
	ic.Type = mode;
	ic.DestinationMode = (addr_lo >> 2) & 1 ? WHvX64InterruptDestinationModeLogical
						: WHvX64InterruptDestinationModePhysical;
	ic.TriggerMode = (data >> 15) & 1 ? WHvX64InterruptTriggerModeLevel : WHvX64InterruptTriggerModeEdge;
	ic.Vector = data & 0xff;
	ic.Destination = (addr_lo >> 12) & 0xff;
	HRESULT hr = whv.RequestInterrupt(vm->part, &ic, sizeof ic);
	if (FAILED(hr)) {
		static int logged;
		if (logged < 4) {
			logged++;
			lkr_log("/dev/kvm: WHvRequestInterrupt に失敗しました (0x%lx、番地 0x%x、データ 0x%x)", (unsigned long)hr,
				addr_lo, data);
		}
		return 0; /* KVM も、届け先の無い割り込みは ioctl を失敗させない (届けた数が 0) */
	}
	return 1;
}

/* GSI の線の高さを変える。MSI の経路は 1 で鳴らし 0 では何もしない。IRQCHIP の経路はカーネルの PIC と IOAPIC の
 * ピン (kvm_chip.c)。KVM の kvm_set_irq と同じく、届けた数を足し、全部が隠れていたか重なっていれば -1 */
i64 kirq_set_gsi(struct kvm_vm *vm, u32 gsi, int level, int src)
{
	struct kroute m[4];
	u32 n = 0;
	AcquireSRWLockShared(&vm->irq_lock);
	for (u32 i = 0; i < vm->nroutes && n < 4; i++)
		if (vm->routes[i].gsi == gsi)
			m[n++] = vm->routes[i];
	ReleaseSRWLockShared(&vm->irq_lock);
	i64 r = -1;
	for (u32 i = 0; i < n; i++) {
		i64 d;
		if (m[i].type == KVM_IRQ_ROUTING_MSI) {
			if (!level)
				continue;
			d = kirq_msi(vm, m[i].a, m[i].b, m[i].c);
			if (d < 0)
				return d;
		} else if (vm->kchip) {
			d = kchip_set_irq(vm, m[i].a, m[i].b, src, level);
		} else {
			continue;
		}
		if (d >= 0)
			r = d + (r < 0 ? 0 : r);
	}
	return r;
}

/* KVM_CREATE_IRQCHIP の後の経路 (KVM の default_routing): GSI 0〜15 は IOAPIC と PIC の同じ番号のピン、16〜23 は IOAPIC。
 * QEMU は KVM_SET_GSI_ROUTING で自分の表 (GSI 0 は IOAPIC の 2 番) に替える */
i64 kirq_default_routes(struct kvm_vm *vm)
{
	struct kroute *t = calloc(16 * 2 + 8, sizeof *t);
	if (!t)
		return -ENOMEM_;
	u32 n = 0;
	for (u32 g = 0; g < KVM_IOAPIC_PINS; g++) {
		t[n++] = (struct kroute){g, KVM_IRQ_ROUTING_IRQCHIP, KVM_IRQCHIP_IOAPIC, g, 0};
		if (g < 16)
			t[n++] = (struct kroute){g, KVM_IRQ_ROUTING_IRQCHIP, g < 8 ? KVM_IRQCHIP_PIC_MASTER : KVM_IRQCHIP_PIC_SLAVE,
						 g & 7, 0};
	}
	AcquireSRWLockExclusive(&vm->irq_lock);
	struct kroute *old = vm->routes;
	vm->routes = t;
	vm->nroutes = n;
	ReleaseSRWLockExclusive(&vm->irq_lock);
	free(old);
	return 0;
}

static i64 set_routing(struct kvm_vm *vm, i64 arg)
{
	struct {
		u32 nr, flags;
	} h;
	if (uc_copy(&h, (const void *)arg, sizeof h) < 0)
		return -EFAULT_;
	if (h.flags || h.nr > 4096)
		return -EINVAL_;
	struct {
		u32 gsi, type, flags, pad;
		u32 u[8];
	} e;
	_Static_assert(sizeof e == 48, "kvm_irq_routing_entry");
	struct kroute *t = h.nr ? calloc(h.nr, sizeof *t) : NULL;
	if (h.nr && !t)
		return -ENOMEM_;
	for (u32 i = 0; i < h.nr; i++) {
		if (uc_copy(&e, (const void *)(arg + 8 + (i64)i * 48), sizeof e) < 0) {
			free(t);
			return -EFAULT_;
		}
		if (e.gsi >= KVM_MAX_GSI || (e.type != KVM_IRQ_ROUTING_MSI && e.type != KVM_IRQ_ROUTING_IRQCHIP)) {
			free(t);
			return -EINVAL_;
		}
		/* IRQCHIP の経路はカーネルの PIC と IOAPIC のピン (split の irqchip では KVM も EINVAL) */
		if (e.type == KVM_IRQ_ROUTING_IRQCHIP &&
		    (!vm->kchip || e.u[0] > KVM_IRQCHIP_IOAPIC || e.u[1] >= (e.u[0] == KVM_IRQCHIP_IOAPIC ? KVM_IOAPIC_PINS : 8))) {
			free(t);
			return -EINVAL_;
		}
		t[i].gsi = e.gsi;
		t[i].type = e.type;
		t[i].a = e.u[0];
		t[i].b = e.u[1];
		t[i].c = e.u[2];
	}
	AcquireSRWLockExclusive(&vm->irq_lock);
	struct kroute *old = vm->routes;
	vm->routes = t;
	vm->nroutes = h.nr;
	ReleaseSRWLockExclusive(&vm->irq_lock);
	free(old);
	return 0;
}

static i64 ioeventfd(struct kvm_vm *vm, i64 arg)
{
	struct {
		u64 datamatch, addr;
		u32 len;
		int fd;
		u32 flags;
		u8 pad[36];
	} a;
	_Static_assert(sizeof a == 64, "kvm_ioeventfd");
	if (uc_copy(&a, (const void *)arg, sizeof a) < 0)
		return -EFAULT_;
	if (a.flags & ~(KVM_IOEVENTFD_FLAG_DATAMATCH | KVM_IOEVENTFD_FLAG_PIO | KVM_IOEVENTFD_FLAG_DEASSIGN))
		return -EINVAL_;
	if (a.len != 0 && a.len != 1 && a.len != 2 && a.len != 4 && a.len != 8)
		return -EINVAL_;
	if (!a.len && (a.flags & KVM_IOEVENTFD_FLAG_DATAMATCH))
		return -EINVAL_;
	u32 kind = a.flags & (KVM_IOEVENTFD_FLAG_DATAMATCH | KVM_IOEVENTFD_FLAG_PIO);
	i64 r = 0;
	AcquireSRWLockExclusive(&vm->irq_lock);
	u32 i;
	for (i = 0; i < vm->nioev; i++) {
		struct kioev *o = &vm->ioev[i];
		if (o->addr == a.addr && o->len == a.len && o->flags == kind &&
		    (!(kind & KVM_IOEVENTFD_FLAG_DATAMATCH) || o->datamatch == a.datamatch))
			break;
	}
	if (a.flags & KVM_IOEVENTFD_FLAG_DEASSIGN) {
		if (i == vm->nioev || vm->ioev[i].fd != a.fd)
			r = -ENOENT_;
		else
			vm->ioev[i] = vm->ioev[--vm->nioev];
	} else if (i < vm->nioev) {
		r = -EEXIST_;
	} else {
		if (!(vm->nioev & 31)) {
			struct kioev *n = realloc(vm->ioev, (vm->nioev + 32) * sizeof *n);
			if (!n) {
				r = -ENOMEM_;
				goto out;
			}
			vm->ioev = n;
		}
		struct kioev *o = &vm->ioev[vm->nioev++];
		o->addr = a.addr;
		o->len = a.len;
		o->flags = kind;
		o->datamatch = a.datamatch;
		o->fd = a.fd;
	}
out:
	ReleaseSRWLockExclusive(&vm->irq_lock);
	return r;
}

/* ゲストの書き込みが ioeventfd に当たれば eventfd に 1 を書いて 1 */
int kirq_ioeventfd(struct kvm_vm *vm, int pio, u64 addr, u32 len, u64 data)
{
	if (!__atomic_load_n(&vm->nioev, __ATOMIC_RELAXED))
		return 0;
	int fd = -1;
	u64 mask = len >= 8 ? ~0ull : (1ull << (len * 8)) - 1;
	AcquireSRWLockShared(&vm->irq_lock);
	for (u32 i = 0; i < vm->nioev; i++) {
		struct kioev *o = &vm->ioev[i];
		if (!(o->flags & KVM_IOEVENTFD_FLAG_PIO) != !pio || o->addr != addr || (o->len && o->len != len))
			continue;
		if ((o->flags & KVM_IOEVENTFD_FLAG_DATAMATCH) && (o->datamatch & mask) != (data & mask))
			continue;
		fd = o->fd;
		break;
	}
	ReleaseSRWLockShared(&vm->irq_lock);
	if (fd < 0)
		return 0;
	u64 one = 1;
	LK3(__lkl__NR_write, fd, &one, 8);
	return 1;
}

static i64 irqfd(struct kvm_vm *vm, i64 arg)
{
	struct {
		u32 fd, gsi, flags, resamplefd;
		u8 pad[16];
	} a;
	_Static_assert(sizeof a == 32, "kvm_irqfd");
	if (uc_copy(&a, (const void *)arg, sizeof a) < 0)
		return -EFAULT_;
	if (a.flags & ~1u) /* KVM_IRQFD_FLAG_DEASSIGN だけ。RESAMPLE は無い */
		return -EINVAL_;
	if (a.gsi >= KVM_MAX_GSI)
		return -EINVAL_;
	DWORD me = GetCurrentProcessId();
	i64 r = 0;
	AcquireSRWLockExclusive(&irqfd_lock);
	if (a.flags & 1) {
		for (u32 i = 0; i < nirqfd; i++)
			if (irqfds[i].pid == me && irqfds[i].vm == vm && irqfds[i].fd == (int)a.fd && irqfds[i].gsi == a.gsi) {
				irqfds[i] = irqfds[--nirqfd];
				break;
			}
	} else {
		u32 i;
		for (i = 0; i < nirqfd; i++)
			if (irqfds[i].pid == me && irqfds[i].fd == (int)a.fd)
				break;
		if (i < nirqfd)
			r = -EBUSY_; /* KVM も、同じ eventfd を 2 度は使えない */
		else if (nirqfd == KIRQFD_MAX)
			r = -ENOSPC_;
		else
			irqfds[nirqfd++] = (struct kirqfd){(int)a.fd, a.gsi, me, vm};
	}
	__atomic_store_n(&any_irqfd, nirqfd != 0, __ATOMIC_RELAXED);
	ReleaseSRWLockExclusive(&irqfd_lock);
	return r;
}

/* write(2) (sys.c): irqfd の eventfd に 8 バイト書いたら GSI を鳴らす。eventfd にも書く (QEMU が読むことはないが、
 * 数えるだけで害はない) ので 0 を返して、普通の write も続けさせる */
int kvm_write_hook(i64 fd, i64 buf, i64 len)
{
	if (!__atomic_load_n(&any_irqfd, __ATOMIC_RELAXED) || len != 8)
		return 0;
	DWORD me = GetCurrentProcessId();
	(void)buf;
	/* VM の後始末 (kirq_vm_free) は irqfd_lock の排他で表から抜くので、共有で持っている間は VM は消えない */
	AcquireSRWLockShared(&irqfd_lock);
	for (u32 i = 0; i < nirqfd; i++)
		if (irqfds[i].fd == (int)fd && irqfds[i].pid == me) {
			static volatile int nlog;
			if (lkr_verbose && nlog < 3) {
				nlog++;
				lkr_log("/dev/kvm: irqfd (fd %lld) への write で GSI %u を入れます", (long long)fd, irqfds[i].gsi);
			}
			/* KVM の irqfd と同じく、上げてすぐ下げる (IRQCHIP の経路のエッジ。MSI は上げたときだけ鳴る) */
			void *sb = kstack_seh_enter();
			kirq_set_gsi(irqfds[i].vm, irqfds[i].gsi, 1, KSRC_IRQFD);
			if (irqfds[i].vm->kchip)
				kirq_set_gsi(irqfds[i].vm, irqfds[i].gsi, 0, KSRC_IRQFD);
			kstack_seh_leave(sb);
			break;
		}
	ReleaseSRWLockShared(&irqfd_lock);
	return 0;
}

/* fork の子: irqfd_lock は親のほかのスレッドが持ったまま複製されたかもしれないので作り直す。表は pid で見分ける */
void kirq_after_fork(void)
{
	InitializeSRWLock(&irqfd_lock);
}

void kirq_vm_free(struct kvm_vm *vm)
{
	AcquireSRWLockExclusive(&irqfd_lock);
	for (u32 i = 0; i < nirqfd;)
		if (irqfds[i].vm == vm)
			irqfds[i] = irqfds[--nirqfd];
		else
			i++;
	__atomic_store_n(&any_irqfd, nirqfd != 0, __ATOMIC_RELAXED);
	ReleaseSRWLockExclusive(&irqfd_lock);
	/* チップのスレッド (kvm_chip.c の PIT) はまだ経路を読むかもしれないので、ロックの下で外す */
	AcquireSRWLockExclusive(&vm->irq_lock);
	free(vm->routes);
	free(vm->ioev);
	vm->routes = NULL;
	vm->ioev = NULL;
	vm->nroutes = vm->nioev = 0;
	ReleaseSRWLockExclusive(&vm->irq_lock);
}

i64 kirq_vm_ioctl(struct kvm_vm *vm, u32 cmd, i64 arg, int *handled)
{
	*handled = 1;
	switch (cmd) {
	case KVM_SET_GSI_ROUTING:
		return vm->lapic ? set_routing(vm, arg) : -EINVAL_;
	case KVM_IRQ_LINE:
	case KVM_IRQ_LINE_STATUS: {
		struct {
			u32 irq, level;
		} l;
		if (uc_copy(&l, (const void *)arg, sizeof l) < 0)
			return -EFAULT_;
		if (!vm->lapic)
			return -ENXIO_;
		/* KVM_IRQ_LINE_STATUS は irq の場所に状態 (届けた数、隠れていたか重なっていれば -1) を返す */
		int st = (int)kirq_set_gsi(vm, l.irq, l.level != 0, KSRC_USER);
		if (cmd == KVM_IRQ_LINE_STATUS && uc_copy((void *)arg, &st, sizeof st) < 0)
			return -EFAULT_;
		return 0;
	}
	case KVM_SIGNAL_MSI: {
		struct {
			u32 address_lo, address_hi, data, flags, devid;
			u8 pad[12];
		} m;
		_Static_assert(sizeof m == 32, "kvm_msi");
		if (uc_copy(&m, (const void *)arg, sizeof m) < 0)
			return -EFAULT_;
		return kirq_msi(vm, m.address_lo, m.address_hi, m.data);
	}
	case KVM_IOEVENTFD:
		return ioeventfd(vm, arg);
	case KVM_IRQFD:
		return vm->lapic ? irqfd(vm, arg) : -EINVAL_;
	}
	*handled = 0;
	return 0;
}
