/*
 * /dev/kvm の hv-* (Hyper-V の enlightenment) の下調べ: WHP の区画に「合成のプロセッサー機能」
 * (WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks) を付けると、ゲストに Hyper-V の CPUID の葉と MSR を
 * ハイパーバイザーが答えるかを見る。付けた区画と付けない区画で同じゲストを動かして比べる。
 *
 *   clang -O2 -fuse-ld=lld -o hvprobe.exe tests/kvm/hvprobe.c -lwinhvplatform
 *   hvprobe
 *
 * ゲスト (実モード、0x1000 から): CPUID の 0x40000000、0x40000001、0x40000003、0x40000004 の eax〜edx を I/O ポート 0x10 に
 * 出し、MSR の VP_INDEX (0x40000002) と TIME_REF_COUNT (0x40000020) を読み、GUEST_OS_ID (0x40000000) を書いて読み戻し、
 * もう一度 TIME_REF_COUNT を読む。WHP が答えない MSR は出口 (X64MsrExit) にして、読みは 0 を返す。
 * ローカル APIC は yadokari と同じく WHP (xAPIC)
 */
#include <windows.h>
#include <winhvplatform.h>
#include <stdio.h>
#include <string.h>

static const unsigned char code[] = {
#define CPUID_LEAF(b0, b1, b2, b3)                                                                                   \
	0x66, 0xb8, b0, b1, b2, b3, /* mov eax,leaf */                                                               \
		0x0f, 0xa2,         /* cpuid */                                                                      \
		0x66, 0xe7, 0x10,   /* out 0x10,eax */                                                               \
		0x66, 0x89, 0xd8,   /* mov eax,ebx */                                                                \
		0x66, 0xe7, 0x10, 0x66, 0x89, 0xc8, /* mov eax,ecx */                                                \
		0x66, 0xe7, 0x10, 0x66, 0x89, 0xd0, /* mov eax,edx */                                                \
		0x66, 0xe7, 0x10
	CPUID_LEAF(0x00, 0x00, 0x00, 0x40),
	CPUID_LEAF(0x01, 0x00, 0x00, 0x40),
	CPUID_LEAF(0x03, 0x00, 0x00, 0x40),
	CPUID_LEAF(0x04, 0x00, 0x00, 0x40),
	0x66, 0xb9, 0x02, 0x00, 0x00, 0x40, /* mov ecx,0x40000002 (VP_INDEX) */
	0x0f, 0x32,                         /* rdmsr */
	0x66, 0xe7, 0x10,
	0x66, 0xb9, 0x20, 0x00, 0x00, 0x40, /* mov ecx,0x40000020 (TIME_REF_COUNT) */
	0x0f, 0x32, 0x66, 0xe7, 0x10,
	0x66, 0xb9, 0x00, 0x00, 0x00, 0x40, /* mov ecx,0x40000000 (GUEST_OS_ID) */
	0x66, 0xb8, 0x78, 0x56, 0x34, 0x12, /* mov eax,0x12345678 */
	0x66, 0xba, 0x00, 0x00, 0x00, 0x81, /* mov edx,0x81000000 */
	0x0f, 0x30,                         /* wrmsr */
	0x66, 0x31, 0xc0,                   /* xor eax,eax */
	0x0f, 0x32, 0x66, 0xe7, 0x10,       /* rdmsr; out */
	0x66, 0xb9, 0x20, 0x00, 0x00, 0x40, 0x0f, 0x32, 0x66, 0xe7, 0x10, /* TIME_REF_COUNT をもう一度 */
	0xe6, 0x11,                                                       /* out 0x11,al (終わり。HLT は WHP の中で待つので使わない) */
};

static const char *const names[] = {
	"CPUID 40000000 eax (最大の葉)", "  ebx", "  ecx", "  edx",
	"CPUID 40000001 eax (Hv#1 = 31237648)", "  ebx", "  ecx", "  edx",
	"CPUID 40000003 eax (使える MSR)", "  ebx (使える hypercall)", "  ecx", "  edx",
	"CPUID 40000004 eax (勧め)", "  ebx (spinlock の回数)", "  ecx", "  edx",
	"MSR VP_INDEX", "MSR TIME_REF_COUNT (下 32 ビット)", "MSR GUEST_OS_ID の読み戻し (下 32 ビット)",
	"MSR TIME_REF_COUNT (2 回目)",
};

static void run(int synth, UINT64 bits)
{
	printf("=== 合成の機能 %s (0x%016llx) ===\n", synth ? "あり" : "なし", (unsigned long long)(synth ? bits : 0));
	WHV_PARTITION_HANDLE p;
	HRESULT hr = WHvCreatePartition(&p);
	if (FAILED(hr)) {
		printf("WHvCreatePartition 0x%lx\n", hr);
		return;
	}
	WHV_PARTITION_PROPERTY prop;
	memset(&prop, 0, sizeof prop);
	prop.ProcessorCount = 1;
	WHvSetPartitionProperty(p, WHvPartitionPropertyCodeProcessorCount, &prop, sizeof prop);
	memset(&prop, 0, sizeof prop);
	prop.LocalApicEmulationMode = WHvX64LocalApicEmulationModeXApic;
	hr = WHvSetPartitionProperty(p, WHvPartitionPropertyCodeLocalApicEmulationMode, &prop, sizeof prop);
	if (FAILED(hr))
		printf("LocalApicEmulationMode 0x%lx\n", hr);
	memset(&prop, 0, sizeof prop);
	prop.ExtendedVmExits.X64MsrExit = 1;
	hr = WHvSetPartitionProperty(p, WHvPartitionPropertyCodeExtendedVmExits, &prop, sizeof prop);
	if (FAILED(hr))
		printf("ExtendedVmExits 0x%lx\n", hr);
	if (synth) {
		WHV_SYNTHETIC_PROCESSOR_FEATURES_BANKS b;
		memset(&b, 0, sizeof b);
		b.BanksCount = 1;
		b.AsUINT64[0] = bits;
		hr = WHvSetPartitionProperty(p, WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks, &b, sizeof b);
		printf("SyntheticProcessorFeaturesBanks を付ける: 0x%lx\n", hr);
	}
	hr = WHvSetupPartition(p);
	if (FAILED(hr)) {
		printf("WHvSetupPartition 0x%lx\n", hr);
		WHvDeletePartition(p);
		return;
	}
	unsigned char *mem = VirtualAlloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	memcpy(mem + 0x1000, code, sizeof code);
	hr = WHvMapGpaRange(p, mem, 0, 0x10000,
			    WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute);
	if (FAILED(hr) || FAILED(hr = WHvCreateVirtualProcessor(p, 0, 0))) {
		printf("map / vp 0x%lx\n", hr);
		WHvDeletePartition(p);
		return;
	}
	WHV_REGISTER_NAME rn[2] = {WHvX64RegisterCs, WHvX64RegisterRip};
	WHV_REGISTER_VALUE rv[2];
	WHvGetVirtualProcessorRegisters(p, 0, rn, 2, rv);
	rv[0].Segment.Base = 0;
	rv[0].Segment.Selector = 0;
	rv[1].Reg64 = 0x1000;
	WHvSetVirtualProcessorRegisters(p, 0, rn, 2, rv);
	unsigned nout = 0;
	for (int i = 0; i < 200; i++) {
		WHV_RUN_VP_EXIT_CONTEXT ex;
		hr = WHvRunVirtualProcessor(p, 0, &ex, sizeof ex);
		if (FAILED(hr)) {
			printf("WHvRunVirtualProcessor 0x%lx\n", hr);
			break;
		}
		UINT64 next = ex.VpContext.Rip + ex.VpContext.InstructionLength;
		if (ex.ExitReason == WHvRunVpExitReasonX64IoPortAccess && ex.IoPortAccess.PortNumber == 0x11) {
			printf("  終わり\n");
			break;
		} else if (ex.ExitReason == WHvRunVpExitReasonX64IoPortAccess) {
			unsigned v = (unsigned)ex.IoPortAccess.Rax;
			const char *n = nout < sizeof names / sizeof names[0] ? names[nout] : "?";
			printf("  %-40s 0x%08x", n, v);
			if (nout == 0 || nout == 1 || nout == 2 || nout == 3) {
				char s[5] = {0};
				memcpy(s, &v, 4);
				for (int k = 0; k < 4; k++)
					if (s[k] < 0x20 || s[k] > 0x7e)
						s[k] = '.';
				printf("  \"%s\"", s);
			}
			printf("\n");
			nout++;
			WHV_REGISTER_NAME n1 = WHvX64RegisterRip;
			WHV_REGISTER_VALUE v1;
			v1.Reg64 = next;
			WHvSetVirtualProcessorRegisters(p, 0, &n1, 1, &v1);
		} else if (ex.ExitReason == WHvRunVpExitReasonX64MsrAccess) {
			printf("  (MSR 0x%x の%sは WHP が答えず出口になった)\n", ex.MsrAccess.MsrNumber,
			       ex.MsrAccess.AccessInfo.IsWrite ? "書き込み" : "読み出し");
			WHV_REGISTER_NAME n3[3] = {WHvX64RegisterRip, WHvX64RegisterRax, WHvX64RegisterRdx};
			WHV_REGISTER_VALUE v3[3];
			memset(v3, 0, sizeof v3);
			v3[0].Reg64 = next;
			WHvSetVirtualProcessorRegisters(p, 0, n3, ex.MsrAccess.AccessInfo.IsWrite ? 1 : 3, v3);
		} else if (ex.ExitReason == WHvRunVpExitReasonX64Halt) {
			printf("  HLT で終わり\n");
			break;
		} else {
			printf("  ほかの出口 0x%x (rip 0x%llx)\n", ex.ExitReason, (unsigned long long)ex.VpContext.Rip);
			break;
		}
	}
	WHvDeletePartition(p);
	VirtualFree(mem, 0, MEM_RELEASE);
}

int main(void)
{
	SetConsoleOutputCP(CP_UTF8);
	setvbuf(stdout, NULL, _IONBF, 0);
	WHV_CAPABILITY cap;
	UINT32 n = 0;
	memset(&cap, 0, sizeof cap);
	HRESULT hr = WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &cap, sizeof cap, &n);
	printf("ハイパーバイザー: %s (0x%lx)\n", SUCCEEDED(hr) && cap.HypervisorPresent ? "あり" : "なし", hr);
	WHV_SYNTHETIC_PROCESSOR_FEATURES_BANKS b;
	memset(&b, 0, sizeof b);
	hr = WHvGetCapability(WHvCapabilityCodeSyntheticProcessorFeaturesBanks, &b, sizeof b, &n);
	printf("合成のプロセッサー機能の能力: 0x%lx、バンク %u、Bank0 = 0x%016llx\n", hr, b.BanksCount,
	       (unsigned long long)b.AsUINT64[0]);
	if (SUCCEEDED(hr)) {
		WHV_SYNTHETIC_PROCESSOR_FEATURES f = b.Bank0;
		printf("  HypervisorPresent %d Hv1 %d VpRunTime %d RefCounter %d Synic %d SynTimer %d IntrCtrl %d Hypercall %d "
		       "VpIndex %d RefTsc %d GuestIdle %d Freq %d\n",
		       (int)f.HypervisorPresent, (int)f.Hv1, (int)f.AccessVpRunTimeReg, (int)f.AccessPartitionReferenceCounter,
		       (int)f.AccessSynicRegs, (int)f.AccessSyntheticTimerRegs, (int)f.AccessIntrCtrlRegs,
		       (int)f.AccessHypercallRegs, (int)f.AccessVpIndex, (int)f.AccessPartitionReferenceTsc,
		       (int)f.AccessGuestIdleReg, (int)f.AccessFrequencyRegs);
		printf("  FastHypercallOutput %d DirectSynTimers %d ExtProcMasks %d TbFlush %d ClusterIpi %d LongSpinWait %d "
		       "SignalEvents %d EnlightenedVmcs %d\n",
		       (int)f.FastHypercallOutput, (int)f.DirectSyntheticTimers, (int)f.ExtendedProcessorMasks,
		       (int)f.TbFlushHypercalls, (int)f.SyntheticClusterIpi, (int)f.NotifyLongSpinWait, (int)f.SignalEvents,
		       (int)f.EnlightenedVmcs);
	}
	run(0, 0);
	if (SUCCEEDED(hr) && b.AsUINT64[0])
		run(1, b.AsUINT64[0]);
	return 0;
}
