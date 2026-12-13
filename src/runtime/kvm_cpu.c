/*
 * /dev/kvm の vCPU のレジスタのうち、汎用とセグメント以外 (kvm.c から): CPUID、MSR、XSAVE と XCR0、ローカル APIC、
 * 割り込みと例外の途中の状態 (KVM_GET/SET_VCPU_EVENTS)、MP の状態、デバッグレジスタ。
 *
 * - KVM_GET_SUPPORTED_CPUID: WHP のゲストに見える CPUID (WHvGetVirtualProcessorCpuidOutput。無い Windows ではホストの
 *   CPUID) から、答えられないもの (VMX、MCE、PMU、x2APIC、SGX、PT、AMX、CET、ほかの MSR の要るもの) を落とす。
 *   0x40000000 は KVM の印で、0x40000001 (kvmclock などの準仮想化) は何も出さない
 * - KVM_SET_CPUID2 の表は vCPU ごとに覚え、CPUID の出口 (区画を用意するときに出しうる葉を全部並べる。kvm.c の vm_setup)
 *   で答える。OSXSAVE、APIC、OSPKE、XSAVE の大きさのようにゲストの状態で変わるところは WHP の答えから取る
 * - MSR は WHP のレジスタに当てる。WHP が受けないもの (CPU や Windows の版による) は値を覚えるだけにする。Hyper-V の
 *   MSR (hv-*) も WHP の合成のレジスタに当てる。KVM_GET_SUPPORTED_HV_CPUID は WHP がゲストに見せる葉 (hv_cpuid)
 * - XSAVE: WHP の XSAVE の形 (compacted なら変換する) と KVM の 4096 バイトの標準の形
 */
#include "kvm_int.h"
#include <cpuid.h>

/* --- KVM_GET_SUPPORTED_CPUID ------------------------------------------------------- */
static struct kvm_cpuid_entry2_u *sup;
static u32 nsup, capsup;
static SRWLOCK sup_lock = SRWLOCK_INIT;
static volatile int sup_done;

struct cpuq {
	WHV_PARTITION_HANDLE p;
	int ok;
};

static void q_cpuid(struct cpuq *c, u32 leaf, u32 sub, u32 r[4])
{
	if (c->ok) {
		WHV_CPUID_OUTPUT o;
		if (SUCCEEDED(whv.GetVirtualProcessorCpuidOutput(c->p, 0, leaf, sub, &o))) {
			r[0] = o.Eax, r[1] = o.Ebx, r[2] = o.Ecx, r[3] = o.Edx;
			return;
		}
	}
	__cpuid_count(leaf, sub, r[0], r[1], r[2], r[3]);
}

/* 答えられない機能を落とす (KVM の kvm_set_cpu_caps に近い形で、MSR か状態を持てないもの) */
static void cpuid_fix(struct kvm_cpuid_entry2_u *e)
{
	switch (e->function) {
	case 1:
		/* ECX: DTES64、MONITOR、DS-CPL、VMX、SMX、EST、TM2、xTPR、PDCM、DCA、x2APIC、OSXSAVE (状態で変わる) */
		e->ecx &= ~((1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 14) |
			    (1u << 15) | (1u << 18) | (1u << 21) | (1u << 27));
		e->ecx |= 1u << 31; /* hypervisor */
		/* EDX: MCE、MCA、DS、ACPI、SS、TM、PBE */
		e->edx &= ~((1u << 7) | (1u << 14) | (1u << 21) | (1u << 22) | (1u << 27) | (1u << 29) | (1u << 31));
		break;
	case 6:
		e->eax &= 1u << 2; /* ARAT だけ */
		e->ebx = e->ecx = e->edx = 0;
		break;
	case 7:
		if (e->index == 0) {
			/* EBX: SGX、PQM、PQE、PT。ECX: OSPKE (状態で変わる)、WAITPKG、CET_SS、SGX_LC、PKS。
			 * EDX: ARCH_LBR、CET_IBT、AMX、ARCH_CAPABILITIES、CORE_CAPABILITIES (どれも MSR か状態が要る) */
			e->ebx &= ~((1u << 2) | (1u << 12) | (1u << 15) | (1u << 25));
			e->ecx &= ~((1u << 4) | (1u << 5) | (1u << 7) | (1u << 30) | (1u << 31));
			e->edx &= ~((1u << 19) | (1u << 20) | (1u << 22) | (1u << 24) | (1u << 25) | (1u << 29) | (1u << 30));
		} else if (e->index == 1) {
			e->eax &= ~((1u << 17) | (1u << 18) | (1u << 21)); /* FRED、LKGS、AMX-FP16 */
		}
		break;
	case 0xd:
		if (e->index == 0)
			e->eax &= ~((1u << 17) | (1u << 18)); /* AMX の XTILECFG と XTILEDATA (KVM_GET_XSAVE2 が要る) */
		else if (e->index == 1) {
			e->eax &= ~(1u << 4); /* XFD */
			e->ecx = e->edx = 0;  /* IA32_XSS の成分は出さない */
		}
		break;
	case 0x80000001:
		/* ECX: SVM、OSVW、IBS、SKINIT、WDT、LWP、PERFCTR_CORE、PERFCTR_NB、PERFCTR_LLC */
		e->ecx &= ~((1u << 2) | (1u << 9) | (1u << 10) | (1u << 12) | (1u << 13) | (1u << 15) | (1u << 23) |
			    (1u << 24) | (1u << 28));
		break;
	case 0x80000007:
		e->eax = e->ebx = e->ecx = 0;
		e->edx &= 1u << 8; /* 不変の TSC だけ */
		break;
	case 0x8000000a: /* SVM */
		e->eax = e->ebx = e->ecx = e->edx = 0;
		break;
	}
}

static void sup_add(u32 fn, u32 idx, u32 flags, const u32 r[4])
{
	if (nsup == capsup) {
		u32 nc = capsup ? capsup * 2 : 128;
		struct kvm_cpuid_entry2_u *n = realloc(sup, nc * sizeof *n);
		if (!n)
			return;
		sup = n;
		capsup = nc;
	}
	struct kvm_cpuid_entry2_u *e = &sup[nsup++];
	memset(e, 0, sizeof *e);
	e->function = fn;
	e->index = idx;
	e->flags = flags;
	if (r)
		e->eax = r[0], e->ebx = r[1], e->ecx = r[2], e->edx = r[3];
	cpuid_fix(e);
}

/* 1 個の vCPU の区画を作って WHP の CPUID を読む (区画の性質で答えが変わるので、split の VM と同じくローカル APIC を
 * 持たせる) */
static void build_supported(void)
{
	struct cpuq c;
	memset(&c, 0, sizeof c);
	if (whv.GetVirtualProcessorCpuidOutput && SUCCEEDED(whv.CreatePartition(&c.p))) {
		WHV_PARTITION_PROPERTY p;
		memset(&p, 0, sizeof p);
		p.ProcessorCount = 1;
		HRESULT hr = whv.SetPartitionProperty(c.p, WHvPartitionPropertyCodeProcessorCount, &p, sizeof p);
		if (SUCCEEDED(hr) && kvm_lapic_ok()) {
			memset(&p, 0, sizeof p);
			p.LocalApicEmulationMode = WHvX64LocalApicEmulationModeXApic;
			whv.SetPartitionProperty(c.p, WHvPartitionPropertyCodeLocalApicEmulationMode, &p, sizeof p);
		}
		if (SUCCEEDED(hr))
			hr = whv.SetupPartition(c.p);
		if (SUCCEEDED(hr))
			hr = whv.CreateVirtualProcessor(c.p, 0, 0);
		c.ok = SUCCEEDED(hr);
		if (!c.ok)
			lkr_log("/dev/kvm: CPUID を読むパーティションを作れません (0x%lx)。ホストの CPUID から作ります", (unsigned long)hr);
	}
	u32 r[4];
	q_cpuid(&c, 0, 0, r);
	u32 maxb = r[0] > 0x24 ? 0x24 : r[0];
	for (u32 leaf = 0; leaf <= maxb; leaf++) {
		switch (leaf) {
		case 4:
		case 0xb:
		case 0x1f:
			for (u32 sub = 0; sub < 16; sub++) {
				q_cpuid(&c, leaf, sub, r);
				sup_add(leaf, sub, KVM_CPUID_FLAG_SIGNIFCANT_INDEX, r);
				if (leaf == 4 ? !(r[0] & 0x1f) : !((r[2] >> 8) & 0xff))
					break;
			}
			break;
		case 7: {
			q_cpuid(&c, 7, 0, r);
			u32 m = r[0] > 2 ? 2 : r[0];
			for (u32 sub = 0; sub <= m; sub++) {
				q_cpuid(&c, 7, sub, r);
				sup_add(7, sub, KVM_CPUID_FLAG_SIGNIFCANT_INDEX, r);
			}
			break;
		}
		case 0xd: {
			q_cpuid(&c, 0xd, 0, r);
			sup_add(0xd, 0, KVM_CPUID_FLAG_SIGNIFCANT_INDEX, r);
			u64 xcr0 = (r[0] | (u64)r[3] << 32) & ~(3ull << 17);
			q_cpuid(&c, 0xd, 1, r);
			sup_add(0xd, 1, KVM_CPUID_FLAG_SIGNIFCANT_INDEX, r);
			for (u32 i = 2; i < 63; i++)
				if ((xcr0 >> i) & 1) {
					q_cpuid(&c, 0xd, i, r);
					sup_add(0xd, i, KVM_CPUID_FLAG_SIGNIFCANT_INDEX, r);
				}
			break;
		}
		/* PMU、キャッシュの QoS、SGX、PT、TLB、AMX、PMU の拡張など: 出さない (0 の葉) */
		case 0xa:
		case 0xf:
		case 0x10:
		case 0x12:
		case 0x14:
		case 0x18:
		case 0x1b:
		case 0x1d:
		case 0x1e:
		case 0x20:
		case 0x23:
		case 0x24:
			sup_add(leaf, 0, leaf == 0xa ? 0 : KVM_CPUID_FLAG_SIGNIFCANT_INDEX, NULL);
			break;
		default:
			q_cpuid(&c, leaf, 0, r);
			sup_add(leaf, 0, 0, r);
		}
	}
	/* KVM の印 ("KVMKVMKVM")。準仮想化の機能 (0x40000001) は出さない */
	u32 kvmsig[4] = {0x40000001, 0x4b4d564b, 0x564b4d56, 0x4d};
	sup_add(0x40000000, 0, 0, kvmsig);
	sup_add(0x40000001, 0, 0, NULL);
	q_cpuid(&c, 0x80000000, 0, r);
	if (r[0] >= 0x80000000) {
		u32 maxe = r[0] > 0x80000028 ? 0x80000028 : r[0];
		for (u32 leaf = 0x80000000; leaf <= maxe; leaf++) {
			if (leaf == 0x8000001d) {
				for (u32 sub = 0; sub < 16; sub++) {
					q_cpuid(&c, leaf, sub, r);
					sup_add(leaf, sub, KVM_CPUID_FLAG_SIGNIFCANT_INDEX, r);
					if (!(r[0] & 0x1f))
						break;
				}
			} else if (leaf == 0x80000020 || leaf == 0x80000026) {
				sup_add(leaf, 0, KVM_CPUID_FLAG_SIGNIFCANT_INDEX, NULL);
			} else {
				q_cpuid(&c, leaf, 0, r);
				sup_add(leaf, 0, 0, r);
			}
		}
	}
	if (c.p) {
		if (c.ok)
			whv.DeleteVirtualProcessor(c.p, 0);
		whv.DeletePartition(c.p);
	}
	if (lkr_verbose)
		lkr_log("/dev/kvm: KVM_GET_SUPPORTED_CPUID は %u 項目 (WHP から %s)", nsup, c.ok ? "読んだ" : "読めず、ホストの CPUID");
}

static int sup_ready(void)
{
	if (!__atomic_load_n(&sup_done, __ATOMIC_ACQUIRE)) {
		AcquireSRWLockExclusive(&sup_lock);
		if (!sup_done) {
			build_supported();
			__atomic_store_n(&sup_done, 1, __ATOMIC_RELEASE);
		}
		ReleaseSRWLockExclusive(&sup_lock);
	}
	return nsup != 0;
}

i64 kcpu_supported_cpuid(i64 arg)
{
	u32 nent;
	if (uc_copy(&nent, (const void *)arg, sizeof nent) < 0)
		return -EFAULT_;
	if (!sup_ready())
		return -ENOMEM_;
	if (nent < nsup)
		return -E2BIG_;
	if (uc_copy((void *)(arg + 8), sup, (u64)nsup * sizeof *sup) < 0 || uc_copy((void *)arg, &nsup, sizeof nsup) < 0)
		return -EFAULT_;
	return 0;
}

/* CPUID の出口にする葉 (区画を用意する前に決める)。KVM_GET_SUPPORTED_CPUID の葉と、Hyper-V と KVM の印の葉 */
u32 kcpu_cpuid_exit_list(u32 *list, u32 max, int small)
{
	static const u32 few[] = {0, 1, 6, 7, 0xa, 0xb, 0xd, 0x1f, 0x40000000, 0x40000001, 0x80000000, 0x80000001,
				  0x80000007, 0x80000008};
	u32 n = 0;
	if (small || !sup_ready()) {
		for (u32 i = 0; i < sizeof few / sizeof few[0] && n < max; i++)
			list[n++] = few[i];
		return n;
	}
	for (u32 i = 0; i < nsup && n < max; i++) {
		u32 f = sup[i].function, j;
		for (j = 0; j < n && list[j] != f; j++)
			;
		if (j == n)
			list[n++] = f;
	}
	for (u32 f = 0x40000002; f <= 0x4000000b && n < max; f++)
		list[n++] = f;
	if (n + 2 <= max) {
		list[n++] = 0x40000100;
		list[n++] = 0x40000101;
	}
	return n;
}

/* --- CPUID の出口 ----------------------------------------------------------------- */
static const struct kvm_cpuid_entry2_u *cpuid_find(const struct kvm_vcpu *v, u32 fn, u32 idx)
{
	for (u32 i = 0; i < v->ncpuid; i++) {
		const struct kvm_cpuid_entry2_u *e = &v->cpuid[i];
		if (e->function == fn && (!(e->flags & KVM_CPUID_FLAG_SIGNIFCANT_INDEX) || e->index == idx))
			return e;
	}
	return NULL;
}

/* KVM の kvm_cpuid と同じく: 表に無い葉は 0。Intel では範囲を超えた葉は基本の最後の葉 */
static void cpuid_lookup(const struct kvm_vcpu *v, u32 fn, u32 idx, u32 r[4])
{
	const struct kvm_cpuid_entry2_u *e = cpuid_find(v, fn, idx);
	if (!e) {
		const struct kvm_cpuid_entry2_u *b0 = cpuid_find(v, 0, 0);
		u32 base = fn & 0xc0000000u;
		if (fn >= 0x40000000 && fn < 0x40000100)
			base = 0x40000000;
		const struct kvm_cpuid_entry2_u *bm = cpuid_find(v, base, 0);
		int intel = b0 && b0->ebx == 0x756e6547; /* "Genu" */
		if (intel && base != 0x40000000 && (!bm || fn > bm->eax) && b0)
			e = cpuid_find(v, b0->eax, idx);
	}
	if (e)
		r[0] = e->eax, r[1] = e->ebx, r[2] = e->ecx, r[3] = e->edx;
	else
		r[0] = r[1] = r[2] = r[3] = 0;
}

void kcpu_cpuid_exit(struct kvm_vcpu *v, const WHV_RUN_VP_EXIT_CONTEXT *ex)
{
	const WHV_X64_CPUID_ACCESS_CONTEXT *c = &ex->CpuidAccess;
	u32 fn = (u32)c->Rax, idx = (u32)c->Rcx;
	u32 d[4] = {(u32)c->DefaultResultRax, (u32)c->DefaultResultRbx, (u32)c->DefaultResultRcx,
		    (u32)c->DefaultResultRdx};
	u32 r[4] = {d[0], d[1], d[2], d[3]};
	if (v->ncpuid) {
		cpuid_lookup(v, fn, idx, r);
		/* ゲストの状態で変わるところは WHP の答えから */
		if (fn == 1) {
			r[2] = (r[2] & ~(1u << 27)) | (d[2] & (1u << 27)); /* OSXSAVE */
			if (v->vm->lapic)
				r[3] = (r[3] & ~(1u << 9)) | (d[3] & (1u << 9)); /* APIC (APIC_BASE の有効) */
		} else if (fn == 7 && idx == 0) {
			r[2] = (r[2] & ~(1u << 4)) | (d[2] & (1u << 4)); /* OSPKE */
		} else if (fn == 0xd && idx <= 1) {
			r[1] = d[1]; /* 今の XCR0 (と XSS) での XSAVE の大きさ */
		}
	}
	WHV_REGISTER_NAME n[5] = {WHvX64RegisterRip, WHvX64RegisterRax, WHvX64RegisterRbx, WHvX64RegisterRcx,
				  WHvX64RegisterRdx};
	WHV_REGISTER_VALUE val[5];
	memset(val, 0, sizeof val);
	val[0].Reg64 = ex->VpContext.Rip + ex->VpContext.InstructionLength;
	for (int i = 0; i < 4; i++)
		val[1 + i].Reg64 = r[i];
	whv.SetVirtualProcessorRegisters(v->vm->part, v->id, n, 5, val);
}

static i64 set_cpuid2(struct kvm_vcpu *v, i64 arg)
{
	u32 nent;
	if (uc_copy(&nent, (const void *)arg, sizeof nent) < 0)
		return -EFAULT_;
	if (nent > 256)
		return -E2BIG_;
	struct kvm_cpuid_entry2_u *t = nent ? malloc((u64)nent * sizeof *t) : NULL;
	if (nent && !t)
		return -ENOMEM_;
	if (nent && uc_copy(t, (const void *)(arg + 8), (u64)nent * sizeof *t) < 0) {
		free(t);
		return -EFAULT_;
	}
	free(v->cpuid);
	v->cpuid = t;
	v->ncpuid = nent;
	if (!v->vm->cpuid_exits && nent) {
		static int logged;
		if (!logged++)
			lkr_log("/dev/kvm: CPUID の出口が無いので、KVM_SET_CPUID2 の表はゲストに見えません");
	}
	return 0;
}

static i64 get_cpuid2(struct kvm_vcpu *v, i64 arg)
{
	u32 nent;
	if (uc_copy(&nent, (const void *)arg, sizeof nent) < 0)
		return -EFAULT_;
	if (nent < v->ncpuid) {
		uc_copy((void *)arg, &v->ncpuid, sizeof v->ncpuid);
		return -E2BIG_;
	}
	if ((v->ncpuid && uc_copy((void *)(arg + 8), v->cpuid, (u64)v->ncpuid * sizeof *v->cpuid) < 0) ||
	    uc_copy((void *)arg, &v->ncpuid, sizeof v->ncpuid) < 0)
		return -EFAULT_;
	return 0;
}

/* --- MSR ------------------------------------------------------------------------- */
/* KVM_GET_MSR_INDEX_LIST。QEMU はこれで has_msr_star などを決め、決めたものを KVM_SET_MSRS で必ず送る */
static const u32 msr_list[] = {
	0x174,      0x175,      0x176,      /* SYSENTER_CS/ESP/EIP */
	0xc0000081, 0xc0000082, 0xc0000083, 0xc0000084, 0xc0000102, 0xc0000103, /* STAR..FMASK、KERNEL_GS_BASE、TSC_AUX */
	0x10,       0x277,      0x1a0,      0x3b,       0x6e0, /* TSC、PAT、MISC_ENABLE、TSC_ADJUST、TSC_DEADLINE */
};

/* hv-* があるときに足す MSR (QEMU の has_msr_hv_vpindex、runtime、synic。合成タイマー、クラッシュ、リセット、周波数は
 * WHP のレジスタが無いか、WHP が答えないので出さない) */
static const u32 msr_list_hv[] = {0x40000002, 0x40000010, 0x40000080};

i64 kcpu_msr_index_list(i64 arg)
{
	u32 list[sizeof msr_list / sizeof msr_list[0] + sizeof msr_list_hv / sizeof msr_list_hv[0]];
	u32 n, have = sizeof msr_list / sizeof msr_list[0];
	memcpy(list, msr_list, sizeof msr_list);
	if (kvm_hv_bits()) {
		memcpy(list + have, msr_list_hv, sizeof msr_list_hv);
		have += sizeof msr_list_hv / sizeof msr_list_hv[0];
	}
	if (uc_copy(&n, (const void *)arg, sizeof n) < 0)
		return -EFAULT_;
	if (uc_copy((void *)arg, &have, sizeof have) < 0)
		return -EFAULT_;
	if (n < have)
		return -E2BIG_;
	return uc_copy((void *)(arg + 4), list, have * sizeof list[0]) < 0 ? -EFAULT_ : 0;
}

/* MSR → WHP のレジスタ。受けられない MSR なら 0 */
static int msr_reg(u32 i, WHV_REGISTER_NAME *n)
{
	switch (i) {
	case 0x10: *n = WHvX64RegisterTsc; return 1;
	case 0x1b: *n = WHvX64RegisterApicBase; return 1;
	case 0x3b: *n = WHvX64RegisterTscAdjust; return 1;
	case 0x48: *n = WHvX64RegisterSpecCtrl; return 1;
	case 0x174: *n = WHvX64RegisterSysenterCs; return 1;
	case 0x175: *n = WHvX64RegisterSysenterEsp; return 1;
	case 0x176: *n = WHvX64RegisterSysenterEip; return 1;
	case 0x1a0: *n = WHvX64RegisterMsrIa32MiscEnable; return 1;
	case 0x277: *n = WHvX64RegisterPat; return 1;
	case 0xfe: *n = WHvX64RegisterMsrMtrrCap; return 1;
	case 0x2ff: *n = WHvX64RegisterMsrMtrrDefType; return 1;
	case 0x250: *n = WHvX64RegisterMsrMtrrFix64k00000; return 1;
	case 0x258: *n = WHvX64RegisterMsrMtrrFix16k80000; return 1;
	case 0x259: *n = WHvX64RegisterMsrMtrrFix16kA0000; return 1;
	case 0x6e0: *n = WHvX64RegisterTscDeadline; return 1;
	case 0xda0: *n = WHvX64RegisterXss; return 1;
	case 0xc0000080: *n = WHvX64RegisterEfer; return 1;
	case 0xc0000081: *n = WHvX64RegisterStar; return 1;
	case 0xc0000082: *n = WHvX64RegisterLstar; return 1;
	case 0xc0000083: *n = WHvX64RegisterCstar; return 1;
	case 0xc0000084: *n = WHvX64RegisterSfmask; return 1;
	case 0xc0000102: *n = WHvX64RegisterKernelGsBase; return 1;
	case 0xc0000103: *n = WHvX64RegisterTscAux; return 1;
	/* Hyper-V (hv-*。合成のプロセッサー機能を付けた区画で) */
	case 0x40000000: *n = WHvRegisterGuestOsId; return 1;
	case 0x40000001: *n = WHvX64RegisterHypercall; return 1;
	case 0x40000010: *n = WHvRegisterVpRuntime; return 1;
	case 0x40000021: *n = WHvRegisterReferenceTsc; return 1;
	case 0x40000073: *n = WHvRegisterVpAssistPage; return 1;
	case 0x40000080: *n = WHvRegisterScontrol; return 1;
	case 0x40000081: *n = WHvRegisterSversion; return 1;
	case 0x40000082: *n = WHvRegisterSiefp; return 1;
	case 0x40000083: *n = WHvRegisterSimp; return 1;
	case 0x40000084: *n = WHvRegisterEom; return 1;
	}
	if (i >= 0x40000090 && i <= 0x4000009f) { /* SINT0〜15 */
		*n = (WHV_REGISTER_NAME)(WHvRegisterSint0 + (i - 0x40000090));
		return 1;
	}
	if (i >= 0x200 && i < 0x220) {
		*n = (WHV_REGISTER_NAME)((i & 1 ? WHvX64RegisterMsrMtrrPhysMask0 : WHvX64RegisterMsrMtrrPhysBase0) +
					 (i - 0x200) / 2);
		return 1;
	}
	if (i >= 0x268 && i <= 0x26f) {
		*n = (WHV_REGISTER_NAME)(WHvX64RegisterMsrMtrrFix4kC0000 + (i - 0x268));
		return 1;
	}
	return 0;
}

static u64 *shadow_slot(struct kvm_vcpu *v, u32 index, int add)
{
	for (u32 i = 0; i < v->nshadow; i++)
		if (v->shadow[i].index == index)
			return &v->shadow[i].value;
	if (!add || v->nshadow == KVM_SHADOW_MSRS)
		return NULL;
	v->shadow[v->nshadow].index = index;
	v->shadow[v->nshadow].value = 0;
	return &v->shadow[v->nshadow++].value;
}

/* KVM_GET_MSRS / KVM_SET_MSRS: 頭から処理し、扱えない MSR で止めて、処理した数を返す (KVM と同じ) */
static i64 msrs(struct kvm_vcpu *v, i64 arg, int set)
{
	struct {
		u32 n, pad;
	} h;
	if (uc_copy(&h, (const void *)arg, sizeof h) < 0)
		return -EFAULT_;
	if (h.n >= 256)
		return -E2BIG_;
	struct kmsr_entry {
		u32 index, reserved;
		u64 data;
	} *e = malloc(256 * sizeof *e);
	if (!e)
		return -ENOMEM_;
	if (h.n && uc_copy(e, (const void *)(arg + 8), (u64)h.n * sizeof e[0]) < 0) {
		free(e);
		return -EFAULT_;
	}
	u32 k;
	for (k = 0; k < h.n; k++) {
		WHV_REGISTER_NAME n;
		u32 idx = e[k].index;
		/* MCG_STATUS、MCG_CTL、MCi_CTL/STATUS/ADDR/MISC: QEMU のための値だけ */
		u64 *mce = idx == 0x17a ? &v->mcg_status
			   : idx == 0x17b ? &v->mcg_ctl
			   : idx >= 0x400 && idx < 0x400 + KVM_MCE_BANKS * 4 && v->mcg_cap &&
					   (idx - 0x400) / 4 < (v->mcg_cap & 0xff)
				  ? &v->mce_banks[idx - 0x400]
				  : NULL;
		if (mce && v->mcg_cap) {
			if (set)
				*mce = e[k].data;
			else
				e[k].data = *mce;
			continue;
		}
		/* kvmclock の MSR (古い 0x11、0x12 と新しい 0x4b564d00、01): QEMU 8.2 は CPUID によらず送る。ゲストには kvmclock を
		 * 見せないので、値を覚えるだけ */
		if (idx == 0x11 || idx == 0x12 || idx == 0x4b564d00 || idx == 0x4b564d01) {
			u64 *s = shadow_slot(v, idx, set);
			if (set && s)
				*s = e[k].data;
			else if (!set)
				e[k].data = s ? *s : 0;
			if (set && !s)
				break;
			continue;
		}
		/* hv の VP_INDEX: WHP の VP の番号のまま。書けるのは同じ値だけ (QEMU の vp_index は普通 vCPU の番号) */
		if (idx == 0x40000002 && v->vm->hv) {
			if (!set)
				e[k].data = v->id;
			else if (e[k].data != v->id)
				break;
			continue;
		}
		if (!msr_reg(idx, &n))
			break;
		WHV_REGISTER_VALUE val;
		memset(&val, 0, sizeof val);
		if (set) {
			val.Reg64 = e[k].data;
			if (idx == 0x1b)
				v->apic_base = e[k].data;
			if (FAILED(whv.SetVirtualProcessorRegisters(v->vm->part, v->id, &n, 1, &val))) {
				u64 *s = shadow_slot(v, e[k].index, 1);
				if (!s)
					break;
				*s = e[k].data;
			}
		} else {
			if (SUCCEEDED(whv.GetVirtualProcessorRegisters(v->vm->part, v->id, &n, 1, &val))) {
				e[k].data = val.Reg64;
			} else {
				u64 *s = shadow_slot(v, e[k].index, 0);
				e[k].data = s ? *s : 0;
			}
		}
	}
	i64 r = k;
	if (!set && k && uc_copy((void *)(arg + 8), e, (u64)k * sizeof e[0]) < 0)
		r = -EFAULT_;
	if (k < h.n) {
		static u8 logged;
		if (logged < 8) {
			logged++;
			lkr_log("/dev/kvm: KVM_%s_MSRS: MSR 0x%x は扱えません", set ? "SET" : "GET", e[k].index);
		}
	}
	free(e);
	return r;
}

/* --- XSAVE ----------------------------------------------------------------------- */
#define XBUF 16384

/* 成分 i の大きさ、標準の形の位置、compacted で 64 バイトにそろえるか、スーパーバイザーの成分か (ホストの CPUID。
 * ゲストと同じ)。スーパーバイザーの成分 (CET など) は標準の形に置き場所が無い (位置が 0) */
static u32 xcomp_info(u32 i, u32 *off, int *align, int *sup)
{
	u32 a, b, c, d;
	__cpuid_count(0xd, i, a, b, c, d);
	*off = b;
	*align = (c >> 1) & 1;
	*sup = (c & 1) || b < 576;
	return a;
}

static i64 get_xsave(struct kvm_vcpu *v, i64 arg)
{
	if (!whv.GetVirtualProcessorXsaveState)
		return -EINVAL_;
	u8 *w = calloc(1, XBUF), *out = calloc(1, 4096);
	i64 r = -ENOMEM_;
	if (!w || !out)
		goto out;
	UINT32 n = 0;
	HRESULT hr = whv.GetVirtualProcessorXsaveState(v->vm->part, v->id, w, XBUF, &n);
	if (FAILED(hr) || n < 576) {
		r = FAILED(hr) ? hr_errno(hr) : -EIO_;
		goto out;
	}
	u64 bv, comp;
	memcpy(&bv, w + 512, 8);
	memcpy(&comp, w + 520, 8);
	if (comp >> 63) {
		/* compacted: 成分を標準の位置へ */
		memcpy(out, w, 512);
		u32 off = 576;
		u64 kept = bv & 3;
		for (u32 i = 2; i < 63; i++) {
			if (!((comp >> i) & 1))
				continue;
			u32 so;
			int al, sup;
			u32 sz = xcomp_info(i, &so, &al, &sup);
			if (al)
				off = (off + 63) & ~63u;
			if (!sup && ((bv >> i) & 1) && so + sz <= 4096 && off + sz <= n) {
				memcpy(out + so, w + off, sz);
				kept |= 1ull << i;
			}
			off += sz;
		}
		memcpy(out + 512, &kept, 8);
	} else {
		memcpy(out, w, n < 4096 ? n : 4096);
	}
	/* x87 が初期の状態 (XSTATE_BV の bit 0 が 0) なら、領域の中身でなく初期の値 (FCW 0x37f) を見せる (KVM と同じ) */
	u64 obv;
	memcpy(&obv, out + 512, 8);
	if (!(obv & 1)) {
		memset(out, 0, 24); /* FCW〜FDP (MXCSR は 24 バイト目から。SSE の成分) */
		u16 fcw = 0x37f;
		memcpy(out, &fcw, 2);
	}
	r = uc_copy((void *)arg, out, 4096) < 0 ? -EFAULT_ : 0;
out:
	free(w);
	free(out);
	return r;
}

static i64 set_xsave(struct kvm_vcpu *v, i64 arg)
{
	if (!whv.GetVirtualProcessorXsaveState || !whv.SetVirtualProcessorXsaveState)
		return -EINVAL_;
	u8 *w = calloc(1, XBUF), *in = calloc(1, 4096);
	i64 r = -ENOMEM_;
	if (!w || !in)
		goto out;
	r = -EFAULT_;
	if (uc_copy(in, (const void *)arg, 4096) < 0)
		goto out;
	/* 今の WHP の形 (大きさと XCOMP_BV) を見てから書く */
	UINT32 n = 0;
	HRESULT hr = whv.GetVirtualProcessorXsaveState(v->vm->part, v->id, w, XBUF, &n);
	if (FAILED(hr) || n < 576) {
		r = FAILED(hr) ? hr_errno(hr) : -EIO_;
		goto out;
	}
	u64 bv, comp, wbv;
	memcpy(&bv, in + 512, 8);
	memcpy(&comp, w + 520, 8);
	memcpy(&wbv, w + 512, 8);
	if (comp >> 63) {
		memcpy(w, in, 512);
		u64 nbv = bv & ((comp & ~(1ull << 63)) | 3);
		u32 off = 576;
		for (u32 i = 2; i < 63; i++) {
			if (!((comp >> i) & 1))
				continue;
			u32 so;
			int al, sup;
			u32 sz = xcomp_info(i, &so, &al, &sup);
			if (al)
				off = (off + 63) & ~63u;
			if (off + sz > n)
				break;
			if (sup) {
				/* スーパーバイザーの成分は KVM_SET_XSAVE に無い。WHP のものを残す */
				nbv = (nbv & ~(1ull << i)) | (wbv & (1ull << i));
			} else if (((bv >> i) & 1) && so + sz <= 4096) {
				memcpy(w + off, in + so, sz);
			} else {
				memset(w + off, 0, sz);
			}
			off += sz;
		}
		memcpy(w + 512, &nbv, 8);
		memset(w + 528, 0, 48);
	} else {
		memcpy(w, in, n < 4096 ? n : 4096);
	}
	hr = whv.SetVirtualProcessorXsaveState(v->vm->part, v->id, w, n);
	r = FAILED(hr) ? hr_errno(hr) : 0;
	if (FAILED(hr)) {
		static int logged;
		if (!logged++)
			lkr_log("/dev/kvm: WHvSetVirtualProcessorXsaveState に失敗しました (0x%lx、%u バイト、XCOMP_BV 0x%llx)",
				(unsigned long)hr, n, (unsigned long long)comp);
	}
out:
	free(w);
	free(in);
	return r;
}

static i64 xcrs(struct kvm_vcpu *v, i64 arg, int set)
{
	struct {
		u32 nr, flags;
		struct {
			u32 xcr, reserved;
			u64 value;
		} x[16];
		u64 pad[16];
	} c;
	_Static_assert(sizeof c == 392, "kvm_xcrs");
	WHV_REGISTER_NAME n = WHvX64RegisterXCr0;
	WHV_REGISTER_VALUE val;
	memset(&val, 0, sizeof val);
	if (set) {
		if (uc_copy(&c, (const void *)arg, sizeof c) < 0)
			return -EFAULT_;
		if (c.nr > 16)
			return -EINVAL_;
		for (u32 i = 0; i < c.nr; i++) {
			if (c.x[i].xcr != 0)
				return -EINVAL_;
			val.Reg64 = c.x[i].value;
			HRESULT hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, &n, 1, &val);
			if (FAILED(hr))
				return hr_errno(hr);
		}
		return 0;
	}
	HRESULT hr = whv.GetVirtualProcessorRegisters(v->vm->part, v->id, &n, 1, &val);
	if (FAILED(hr))
		return hr_errno(hr);
	memset(&c, 0, sizeof c);
	c.nr = 1;
	c.x[0].value = val.Reg64;
	return uc_copy((void *)arg, &c, sizeof c) < 0 ? -EFAULT_ : 0;
}

/* --- ローカル APIC (split の irqchip。kvm_lapic_state は APIC のページの頭の 1KB) ------------------- */
static i64 lapic(struct kvm_vcpu *v, i64 arg, int set)
{
	if (!v->vm->lapic)
		return -ENXIO_;
	u8 *buf = calloc(1, 4096);
	if (!buf)
		return -ENOMEM_;
	UINT32 n = 0;
	i64 r;
	HRESULT hr = whv.GetVirtualProcessorInterruptControllerState2(v->vm->part, v->id, buf, 4096, &n);
	if (FAILED(hr))
		r = hr_errno(hr);
	else if (!set)
		r = uc_copy((void *)arg, buf, 1024) < 0 ? -EFAULT_ : 0;
	else {
		/* 版のレジスタ (0x30。読むだけ) は WHP のものを残す。KVM は自分で入れ直すので、QEMU は 0 のまま送ってくる。
		 * WHP はそれをそのまま使い、版 0 の APIC (外付けの 82489DX) に見えたゲストの Linux はローカル APIC を使わなかった */
		u32 ver;
		memcpy(&ver, buf + 0x30, 4);
		if (uc_copy(buf, (const void *)arg, 1024) < 0) {
			r = -EFAULT_;
		} else {
			memcpy(buf + 0x30, &ver, 4);
			hr = whv.SetVirtualProcessorInterruptControllerState2(v->vm->part, v->id, buf, n ? n : 4096);
			r = FAILED(hr) ? hr_errno(hr) : 0;
		}
	}
	free(buf);
	return r;
}

/* --- KVM_GET/SET_VCPU_EVENTS ------------------------------------------------------- */
struct kvm_vcpu_events_u {
	struct {
		u8 injected, nr, has_error_code, pending;
		u32 error_code;
	} exception;
	struct {
		u8 injected, nr, soft, shadow;
	} interrupt;
	struct {
		u8 injected, pending, masked, pad;
	} nmi;
	u32 sipi_vector, flags;
	struct {
		u8 smm, pending, smm_inside_nmi, latched_init;
	} smi;
	u8 triple_fault_pending;
	u8 reserved[26];
	u8 exception_has_payload;
	u64 exception_payload;
};
_Static_assert(sizeof(struct kvm_vcpu_events_u) == 64, "kvm_vcpu_events");
#define KVM_VCPUEVENT_VALID_NMI_PENDING 1u
#define KVM_VCPUEVENT_VALID_SIPI_VECTOR 2u
#define KVM_VCPUEVENT_VALID_SHADOW 4u

static i64 events(struct kvm_vcpu *v, i64 arg, int set)
{
	WHV_REGISTER_NAME n[2] = {WHvRegisterPendingInterruption, WHvRegisterInterruptState};
	WHV_REGISTER_VALUE val[2];
	memset(val, 0, sizeof val);
	struct kvm_vcpu_events_u e;
	if (!set) {
		HRESULT hr = whv.GetVirtualProcessorRegisters(v->vm->part, v->id, n, 2, val);
		if (FAILED(hr))
			return hr_errno(hr);
		memset(&e, 0, sizeof e);
		WHV_X64_PENDING_INTERRUPTION_REGISTER pi = val[0].PendingInterruption;
		if (pi.InterruptionPending) {
			switch (pi.InterruptionType) {
			case WHvX64PendingInterrupt:
				e.interrupt.injected = 1;
				e.interrupt.nr = (u8)pi.InterruptionVector;
				break;
			case WHvX64PendingNmi:
				e.nmi.injected = 1;
				break;
			case 4: /* ソフトウェア割り込み (INT n) */
				e.interrupt.injected = 1;
				e.interrupt.soft = 1;
				e.interrupt.nr = (u8)pi.InterruptionVector;
				break;
			default: /* 例外 (3、5、6) */
				e.exception.injected = 1;
				e.exception.nr = (u8)pi.InterruptionVector;
				e.exception.has_error_code = pi.DeliverErrorCode;
				e.exception.error_code = pi.ErrorCode;
			}
		}
		e.interrupt.shadow = val[1].InterruptState.InterruptShadow ? 1 : 0;
		e.nmi.masked = val[1].InterruptState.NmiMasked;
		e.nmi.pending = (u8)v->nmi_pending;
		e.flags = KVM_VCPUEVENT_VALID_NMI_PENDING | KVM_VCPUEVENT_VALID_SHADOW;
		return uc_copy((void *)arg, &e, sizeof e) < 0 ? -EFAULT_ : 0;
	}
	if (uc_copy(&e, (const void *)arg, sizeof e) < 0)
		return -EFAULT_;
	/* 入れる途中のものは 1 つ (例外 > NMI > 割り込み) */
	WHV_X64_PENDING_INTERRUPTION_REGISTER pi;
	pi.AsUINT64 = 0;
	if (e.exception.injected) {
		pi.InterruptionPending = 1;
		pi.InterruptionType = WHvX64PendingException;
		pi.InterruptionVector = e.exception.nr;
		pi.DeliverErrorCode = e.exception.has_error_code & 1;
		pi.ErrorCode = e.exception.error_code;
	} else if (e.nmi.injected) {
		pi.InterruptionPending = 1;
		pi.InterruptionType = WHvX64PendingNmi;
		pi.InterruptionVector = 2;
	} else if (e.interrupt.injected) {
		pi.InterruptionPending = 1;
		pi.InterruptionType = e.interrupt.soft ? 4 : WHvX64PendingInterrupt;
		pi.InterruptionVector = e.interrupt.nr;
	}
	val[0].PendingInterruption = pi;
	val[1].InterruptState.InterruptShadow = (e.flags & KVM_VCPUEVENT_VALID_SHADOW) && e.interrupt.shadow ? 1 : 0;
	val[1].InterruptState.NmiMasked = e.nmi.masked & 1;
	if (e.flags & KVM_VCPUEVENT_VALID_NMI_PENDING)
		v->nmi_pending = e.nmi.pending != 0;
	HRESULT hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, n, 2, val);
	return FAILED(hr) ? hr_errno(hr) : 0;
}

/* --- MP の状態 --------------------------------------------------------------------- */
static i64 mp_state(struct kvm_vcpu *v, i64 arg, int set)
{
	u32 s;
	WHV_REGISTER_NAME n = WHvRegisterInternalActivityState;
	WHV_REGISTER_VALUE val;
	memset(&val, 0, sizeof val);
	if (!set) {
		if (v->vm->lapic) {
			HRESULT hr = whv.GetVirtualProcessorRegisters(v->vm->part, v->id, &n, 1, &val);
			if (FAILED(hr))
				return hr_errno(hr);
			s = val.InternalActivity.StartupSuspend ? KVM_MP_STATE_UNINITIALIZED
			    : val.InternalActivity.HaltSuspend  ? KVM_MP_STATE_HALTED
								: KVM_MP_STATE_RUNNABLE;
		} else {
			s = (u32)v->mp_state;
		}
		return uc_copy((void *)arg, &s, sizeof s) < 0 ? -EFAULT_ : 0;
	}
	if (uc_copy(&s, (const void *)arg, sizeof s) < 0)
		return -EFAULT_;
	if (s > KVM_MP_STATE_SIPI_RECEIVED)
		return -EINVAL_;
	if (!v->vm->lapic) {
		v->mp_state = (int)s;
		return 0;
	}
	/* AP は INIT と SIPI を待つ (StartupSuspend)。SIPI はゲストの BSP がローカル APIC で送り、WHP が起こす */
	val.InternalActivity.StartupSuspend = s == KVM_MP_STATE_UNINITIALIZED || s == KVM_MP_STATE_INIT_RECEIVED;
	val.InternalActivity.HaltSuspend = s == KVM_MP_STATE_HALTED;
	HRESULT hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, &n, 1, &val);
	return FAILED(hr) ? hr_errno(hr) : 0;
}

/* --- デバッグレジスタ ---------------------------------------------------------------- */
static i64 debugregs(struct kvm_vcpu *v, i64 arg, int set)
{
	static const WHV_REGISTER_NAME n[6] = {WHvX64RegisterDr0, WHvX64RegisterDr1, WHvX64RegisterDr2,
					       WHvX64RegisterDr3, WHvX64RegisterDr6, WHvX64RegisterDr7};
	struct {
		u64 db[4], dr6, dr7, flags, reserved[9];
	} d;
	_Static_assert(sizeof d == 128, "kvm_debugregs");
	WHV_REGISTER_VALUE val[6];
	memset(val, 0, sizeof val);
	if (set) {
		if (uc_copy(&d, (const void *)arg, sizeof d) < 0)
			return -EFAULT_;
		for (int i = 0; i < 4; i++)
			val[i].Reg64 = d.db[i];
		val[4].Reg64 = d.dr6;
		val[5].Reg64 = d.dr7;
		HRESULT hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, n, 6, val);
		return FAILED(hr) ? hr_errno(hr) : 0;
	}
	HRESULT hr = whv.GetVirtualProcessorRegisters(v->vm->part, v->id, n, 6, val);
	if (FAILED(hr))
		return hr_errno(hr);
	memset(&d, 0, sizeof d);
	for (int i = 0; i < 4; i++)
		d.db[i] = val[i].Reg64;
	d.dr6 = val[4].Reg64;
	d.dr7 = val[5].Reg64;
	return uc_copy((void *)arg, &d, sizeof d) < 0 ? -EFAULT_ : 0;
}

/*
 * KVM_GET_SUPPORTED_HV_CPUID: Hyper-V の CPUID の葉 (0x40000000〜0x40000006、入れ子の 0x4000000A、デバッガーの
 * 0x40000080〜82)。合成のプロセッサー機能を付けたこの区画で WHP がゲストに見せる値をそのまま返す (WHP が答えるものだけが
 * 立っている)。QEMU はここから hv-* を使えるか決め、使うものだけを KVM_SET_CPUID2 で頼む。入れ子の VMX は出さない
 */
static i64 hv_cpuid(struct kvm_vcpu *v, i64 arg)
{
	static const u32 leaves[] = {0x40000000, 0x40000001, 0x40000002, 0x40000003, 0x40000004, 0x40000005,
				     0x40000006, 0x4000000a, 0x40000080, 0x40000081, 0x40000082};
	const u32 nl = sizeof leaves / sizeof leaves[0];
	if (!v->vm->hv)
		return -ENOTTY_;
	u32 nent;
	if (uc_copy(&nent, (const void *)arg, sizeof nent) < 0)
		return -EFAULT_;
	if (nent < nl)
		return -E2BIG_;
	struct kvm_cpuid_entry2_u e[sizeof leaves / sizeof leaves[0]];
	memset(e, 0, sizeof e);
	for (u32 i = 0; i < nl; i++) {
		e[i].function = leaves[i];
		WHV_CPUID_OUTPUT o;
		if (leaves[i] < 0x4000000a &&
		    SUCCEEDED(whv.GetVirtualProcessorCpuidOutput(v->vm->part, v->id, leaves[i], 0, &o)))
			e[i].eax = o.Eax, e[i].ebx = o.Ebx, e[i].ecx = o.Ecx, e[i].edx = o.Edx;
		if (leaves[i] == 0x40000004)
			e[i].eax &= ~(1u << 14); /* HV_ENLIGHTENED_VMCS_RECOMMENDED */
	}
	if (uc_copy((void *)(arg + 8), e, sizeof e) < 0 || uc_copy((void *)arg, &nl, sizeof nl) < 0)
		return -EFAULT_;
	return 0;
}

i64 kcpu_vcpu_ioctl(struct kvm_vcpu *v, u32 cmd, i64 arg, int *handled)
{
	*handled = 1;
	switch (cmd) {
	case KVM_SET_CPUID2:
		return set_cpuid2(v, arg);
	case KVM_GET_CPUID2:
		return get_cpuid2(v, arg);
	case KVM_GET_MSRS:
		return msrs(v, arg, 0);
	case KVM_SET_MSRS:
		return msrs(v, arg, 1);
	case KVM_GET_XSAVE:
		return get_xsave(v, arg);
	case KVM_SET_XSAVE:
		return set_xsave(v, arg);
	case KVM_GET_XCRS:
		return xcrs(v, arg, 0);
	case KVM_SET_XCRS:
		return xcrs(v, arg, 1);
	case KVM_GET_LAPIC:
		return lapic(v, arg, 0);
	case KVM_SET_LAPIC:
		return lapic(v, arg, 1);
	case KVM_GET_VCPU_EVENTS:
		return events(v, arg, 0);
	case KVM_SET_VCPU_EVENTS:
		return events(v, arg, 1);
	case KVM_GET_MP_STATE:
		return mp_state(v, arg, 0);
	case KVM_SET_MP_STATE:
		return mp_state(v, arg, 1);
	case KVM_GET_DEBUGREGS:
		return debugregs(v, arg, 0);
	case KVM_SET_DEBUGREGS:
		return debugregs(v, arg, 1);
	case KVM_X86_SETUP_MCE: {
		u64 cap;
		if (uc_copy(&cap, (const void *)arg, sizeof cap) < 0)
			return -EFAULT_;
		u32 banks = cap & 0xff;
		if (!banks || banks > KVM_MCE_BANKS || (cap & ~(0xffull | (1ull << 8) | (1ull << 24))))
			return -EINVAL_;
		v->mcg_cap = cap;
		v->mcg_ctl = (cap & (1ull << 8)) ? ~0ull : 0;
		for (u32 i = 0; i < banks; i++)
			v->mce_banks[i * 4] = ~0ull; /* MCi_CTL は全部 1 (KVM と同じ) */
		return 0;
	}
	case KVM_GET_SUPPORTED_HV_CPUID:
		return hv_cpuid(v, arg);
	case KVM_ENABLE_CAP: {
		/* vCPU の能力: hv-synic (SynIC は合成のプロセッサー機能で WHP が持つ)。ほかは無い */
		struct {
			u32 cap, flags;
			u64 args[4];
			u8 pad[64];
		} c;
		if (uc_copy(&c, (const void *)arg, sizeof c) < 0)
			return -EFAULT_;
		if (c.flags)
			return -EINVAL_;
		if ((c.cap == KVM_CAP_HYPERV_SYNIC || c.cap == KVM_CAP_HYPERV_SYNIC2) && v->vm->hv)
			return 0;
		return -EINVAL_;
	}
	}
	*handled = 0;
	return 0;
}

void kcpu_vcpu_free(struct kvm_vcpu *v)
{
	free(v->cpuid);
	v->cpuid = NULL;
	v->ncpuid = 0;
}
