/*
 * /dev/kvm (kvm.c、kvm_cpu.c、kvm_emu.c、kvm_irq.c、kvm_chip.c) の中で分け合うもの。構造体と ioctl の番号は Linux の
 * include/uapi/linux/kvm.h と arch/x86/include/uapi/asm/kvm.h による。
 */
#ifndef YDK_KVM_INT_H
#define YDK_KVM_INT_H

#include <windows.h>
#include <winhvplatformdefs.h>
#include <string.h>
#include <stdlib.h>
#include <lkl.h>
#include "runtime.h"

#define EINTR_ 4
#define EIO_ 5
#define EBADF_ 9
#define ENOMEM_ 12
#define EACCES_ 13
#define EFAULT_ 14
#define EBUSY_ 16
#define EEXIST_ 17
#define ENODEV_ 19
#define EINVAL_ 22
#define ENOTTY_ 25
#define ENOSPC_ 28
#define E2BIG_ 7
#define ENXIO_ 6
#define ENOENT_ 2

/* ioctl の番号 (KVMIO = 0xAE) */
#define KIO_(nr) (0xAE00u | (nr))
#define KIOR_(nr, sz) (0x80000000u | ((u32)(sz) << 16) | 0xAE00u | (nr))
#define KIOW_(nr, sz) (0x40000000u | ((u32)(sz) << 16) | 0xAE00u | (nr))
#define KIOWR_(nr, sz) (0xC0000000u | ((u32)(sz) << 16) | 0xAE00u | (nr))

/* システムの fd */
#define KVM_GET_API_VERSION KIO_(0x00)
#define KVM_CREATE_VM KIO_(0x01)
#define KVM_GET_MSR_INDEX_LIST KIOWR_(0x02, 4)
#define KVM_CHECK_EXTENSION KIO_(0x03)
#define KVM_GET_VCPU_MMAP_SIZE KIO_(0x04)
#define KVM_GET_SUPPORTED_CPUID KIOWR_(0x05, 8)
#define KVM_X86_GET_MCE_CAP_SUPPORTED KIOR_(0x9d, 8)
#define KVM_X86_SETUP_MCE KIOW_(0x9c, 8)
/* VM の fd */
#define KVM_CREATE_VCPU KIO_(0x41)
#define KVM_GET_DIRTY_LOG KIOW_(0x42, 16)
#define KVM_SET_USER_MEMORY_REGION KIOW_(0x46, 32)
#define KVM_SET_TSS_ADDR KIO_(0x47)
#define KVM_SET_IDENTITY_MAP_ADDR KIOW_(0x48, 8)
#define KVM_CREATE_IRQCHIP KIO_(0x60)
#define KVM_IRQ_LINE KIOW_(0x61, 8)
#define KVM_GET_IRQCHIP KIOWR_(0x62, 520)
#define KVM_SET_IRQCHIP KIOR_(0x63, 520)
#define KVM_CREATE_PIT KIO_(0x64)
#define KVM_GET_PIT KIOWR_(0x65, 72)
#define KVM_SET_PIT KIOR_(0x66, 72)
#define KVM_IRQ_LINE_STATUS KIOWR_(0x67, 8)
#define KVM_SET_GSI_ROUTING KIOW_(0x6a, 8)
#define KVM_REINJECT_CONTROL KIO_(0x71)
#define KVM_IRQFD KIOW_(0x76, 32)
#define KVM_CREATE_PIT2 KIOW_(0x77, 64)
#define KVM_GET_PIT2 KIOR_(0x9f, 112)
#define KVM_SET_PIT2 KIOW_(0xa0, 112)
#define KVM_IOEVENTFD KIOW_(0x79, 64)
#define KVM_SET_CLOCK KIOW_(0x7b, 48)
#define KVM_GET_CLOCK KIOR_(0x7c, 48)
#define KVM_ENABLE_CAP KIOW_(0xa3, 104)
#define KVM_SIGNAL_MSI KIOW_(0xa5, 32)
/* vCPU の fd */
#define KVM_RUN KIO_(0x80)
#define KVM_GET_REGS KIOR_(0x81, 0x90)
#define KVM_SET_REGS KIOW_(0x82, 0x90)
#define KVM_GET_SREGS KIOR_(0x83, 0x138)
#define KVM_SET_SREGS KIOW_(0x84, 0x138)
#define KVM_INTERRUPT KIOW_(0x86, 4)
#define KVM_GET_MSRS KIOWR_(0x88, 8)
#define KVM_SET_MSRS KIOW_(0x89, 8)
#define KVM_GET_LAPIC KIOR_(0x8e, 0x400)
#define KVM_SET_LAPIC KIOW_(0x8f, 0x400)
#define KVM_SET_CPUID2 KIOW_(0x90, 8)
#define KVM_GET_CPUID2 KIOWR_(0x91, 8)
#define KVM_TPR_ACCESS_REPORTING KIOWR_(0x92, 40)
#define KVM_SET_VAPIC_ADDR KIOW_(0x93, 8)
#define KVM_GET_MP_STATE KIOR_(0x98, 4)
#define KVM_SET_MP_STATE KIOW_(0x99, 4)
#define KVM_NMI KIO_(0x9a)
#define KVM_GET_VCPU_EVENTS KIOR_(0x9f, 64)
#define KVM_SET_VCPU_EVENTS KIOW_(0xa0, 64)
#define KVM_GET_DEBUGREGS KIOR_(0xa1, 128)
#define KVM_SET_DEBUGREGS KIOW_(0xa2, 128)
#define KVM_GET_XSAVE KIOR_(0xa4, 4096)
#define KVM_SET_XSAVE KIOW_(0xa5, 4096)
#define KVM_GET_XCRS KIOR_(0xa6, 392)
#define KVM_SET_XCRS KIOW_(0xa7, 392)
#define KVM_GET_SUPPORTED_HV_CPUID KIOWR_(0xc1, 8)

#define KVM_API_VERSION 12
/* KVM_CHECK_EXTENSION */
#define KVM_CAP_IRQCHIP 0
#define KVM_CAP_USER_MEMORY 3
#define KVM_CAP_SET_TSS_ADDR 4
#define KVM_CAP_EXT_CPUID 7
#define KVM_CAP_NR_VCPUS 9
#define KVM_CAP_NR_MEMSLOTS 10
#define KVM_CAP_PIT 11
#define KVM_CAP_MP_STATE 14
#define KVM_CAP_SYNC_MMU 16
#define KVM_CAP_DESTROY_MEMORY_REGION_WORKS 21
#define KVM_CAP_REINJECT_CONTROL 24
#define KVM_CAP_IRQ_ROUTING 25
#define KVM_CAP_IRQ_INJECT_STATUS 26
#define KVM_CAP_PIT2 33
#define KVM_CAP_PIT_STATE2 35
#define KVM_CAP_JOIN_MEMORY_REGIONS_WORKS 30
#define KVM_CAP_MCE 31
#define KVM_CAP_IRQFD 32
#define KVM_CAP_IOEVENTFD 36
#define KVM_CAP_SET_IDENTITY_MAP_ADDR 37
#define KVM_CAP_ADJUST_CLOCK 39
#define KVM_CAP_INTERNAL_ERROR_DATA 40
#define KVM_CAP_VCPU_EVENTS 41
#define KVM_CAP_HYPERV 44
#define KVM_CAP_HYPERV_VAPIC 45
#define KVM_CAP_HYPERV_SPIN 46
#define KVM_CAP_HYPERV_TIME 96
#define KVM_CAP_HYPERV_SYNIC 123
#define KVM_CAP_HYPERV_SYNIC2 148
#define KVM_CAP_HYPERV_VP_INDEX 149
#define KVM_CAP_HYPERV_TLBFLUSH 155
#define KVM_CAP_HYPERV_SEND_IPI 161
#define KVM_CAP_HYPERV_CPUID 167
#define KVM_CAP_DEBUGREGS 50
#define KVM_CAP_X86_ROBUST_SINGLESTEP 51
#define KVM_CAP_XSAVE 55
#define KVM_CAP_XCRS 56
#define KVM_CAP_MAX_VCPUS 66
#define KVM_CAP_SIGNAL_MSI 77
#define KVM_CAP_READONLY_MEM 81
#define KVM_CAP_SPLIT_IRQCHIP 121
#define KVM_CAP_IOEVENTFD_ANY_LENGTH 122
#define KVM_CAP_MAX_VCPU_ID 128
#define KVM_CAP_IMMEDIATE_EXIT 136

#define KVM_MEM_LOG_DIRTY_PAGES 1u
#define KVM_MEM_READONLY 2u

/* kvm_run の exit_reason */
#define KVM_EXIT_UNKNOWN 0
#define KVM_EXIT_IO 2
#define KVM_EXIT_MMIO 6
#define KVM_EXIT_IRQ_WINDOW_OPEN 7
#define KVM_EXIT_HLT 5
#define KVM_EXIT_SHUTDOWN 8
#define KVM_EXIT_FAIL_ENTRY 9
#define KVM_EXIT_INTR 10
#define KVM_EXIT_INTERNAL_ERROR 17
#define KVM_EXIT_IOAPIC_EOI 26
#define KVM_INTERNAL_ERROR_EMULATION 1
#define KVM_INTERNAL_ERROR_UNEXPECTED_EXIT_REASON 4
#define KVM_EXIT_IO_IN 0
#define KVM_EXIT_IO_OUT 1

/* KVM_GET/SET_MP_STATE */
#define KVM_MP_STATE_RUNNABLE 0
#define KVM_MP_STATE_UNINITIALIZED 1
#define KVM_MP_STATE_INIT_RECEIVED 2
#define KVM_MP_STATE_HALTED 3
#define KVM_MP_STATE_SIPI_RECEIVED 4

#define KVM_SLOTS 512        /* KVM_CAP_NR_MEMSLOTS */
#define KVM_MAX_FD 4096
#define KVM_MAX_GSI 1024     /* KVM_CAP_IRQ_ROUTING */
#define RUN_PAGES 2          /* kvm_run と I/O ポートのデータ */
#define PIO_OFF PAGE_SZ      /* kvm_run の io.data_offset */

/* struct kvm_run の頭 (32 バイト)。この後に出口ごとの共用体 (256 バイト) */
struct run_head {
	u8 request_interrupt_window, immediate_exit, padding1[6];
	u32 exit_reason;
	u8 ready_for_interrupt_injection, if_flag;
	u16 flags;
	u64 cr8, apic_base;
};
_Static_assert(sizeof(struct run_head) == 32, "kvm_run");
#define RUN_EXIT_OFF 32

struct kvm_cpuid_entry2_u {
	u32 function, index, flags, eax, ebx, ecx, edx, padding[3];
};
_Static_assert(sizeof(struct kvm_cpuid_entry2_u) == 40, "kvm_cpuid_entry2");
#define KVM_CPUID_FLAG_SIGNIFCANT_INDEX 1u

/* --- WHP の関数 (System32 から読む。kvm.c の whp_load) ------------------------------- */
struct whv_fns {
	HRESULT(WINAPI *GetCapability)(WHV_CAPABILITY_CODE, VOID *, UINT32, UINT32 *);
	HRESULT(WINAPI *CreatePartition)(WHV_PARTITION_HANDLE *);
	HRESULT(WINAPI *SetupPartition)(WHV_PARTITION_HANDLE);
	HRESULT(WINAPI *DeletePartition)(WHV_PARTITION_HANDLE);
	HRESULT(WINAPI *SetPartitionProperty)(WHV_PARTITION_HANDLE, WHV_PARTITION_PROPERTY_CODE, const VOID *, UINT32);
	HRESULT(WINAPI *MapGpaRange)(WHV_PARTITION_HANDLE, VOID *, WHV_GUEST_PHYSICAL_ADDRESS, UINT64,
				     WHV_MAP_GPA_RANGE_FLAGS);
	HRESULT(WINAPI *UnmapGpaRange)(WHV_PARTITION_HANDLE, WHV_GUEST_PHYSICAL_ADDRESS, UINT64);
	HRESULT(WINAPI *TranslateGva)(WHV_PARTITION_HANDLE, UINT32, WHV_GUEST_VIRTUAL_ADDRESS, WHV_TRANSLATE_GVA_FLAGS,
				      WHV_TRANSLATE_GVA_RESULT *, WHV_GUEST_PHYSICAL_ADDRESS *);
	HRESULT(WINAPI *CreateVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32, UINT32);
	HRESULT(WINAPI *DeleteVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32);
	HRESULT(WINAPI *RunVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32, VOID *, UINT32);
	HRESULT(WINAPI *CancelRunVirtualProcessor)(WHV_PARTITION_HANDLE, UINT32, UINT32);
	HRESULT(WINAPI *GetVirtualProcessorRegisters)(WHV_PARTITION_HANDLE, UINT32, const WHV_REGISTER_NAME *, UINT32,
						      WHV_REGISTER_VALUE *);
	HRESULT(WINAPI *SetVirtualProcessorRegisters)(WHV_PARTITION_HANDLE, UINT32, const WHV_REGISTER_NAME *, UINT32,
						      const WHV_REGISTER_VALUE *);
	HRESULT(WINAPI *RequestInterrupt)(WHV_PARTITION_HANDLE, const WHV_INTERRUPT_CONTROL *, UINT32);
	/* 無い Windows もあるもの (NULL のことがある) */
	HRESULT(WINAPI *GetVirtualProcessorXsaveState)(WHV_PARTITION_HANDLE, UINT32, VOID *, UINT32, UINT32 *);
	HRESULT(WINAPI *SetVirtualProcessorXsaveState)(WHV_PARTITION_HANDLE, UINT32, const VOID *, UINT32);
	HRESULT(WINAPI *GetVirtualProcessorInterruptControllerState2)(WHV_PARTITION_HANDLE, UINT32, VOID *, UINT32,
								      UINT32 *);
	HRESULT(WINAPI *SetVirtualProcessorInterruptControllerState2)(WHV_PARTITION_HANDLE, UINT32, const VOID *, UINT32);
	HRESULT(WINAPI *GetVirtualProcessorCpuidOutput)(WHV_PARTITION_HANDLE, UINT32, UINT32, UINT32, WHV_CPUID_OUTPUT *);
	HRESULT(WINAPI *QueryGpaRangeDirtyBitmap)(WHV_PARTITION_HANDLE, WHV_GUEST_PHYSICAL_ADDRESS, UINT64, UINT64 *,
						  UINT32);
};
extern struct whv_fns whv;

/* --- VM と vCPU ------------------------------------------------------------------ */
struct kslot {
	u64 gpa, size, hva;
	u32 flags;
	int used, mapped;
};

/* GSI の経路 (KVM_SET_GSI_ROUTING)。split の irqchip では MSI だけ */
struct kroute {
	u32 gsi, type;
	u32 a, b, c; /* MSI: address_lo、address_hi、data。IRQCHIP: a = チップ (下の KVM_IRQCHIP_*)、b = ピン */
};
#define KVM_IRQ_ROUTING_IRQCHIP 1
#define KVM_IRQ_ROUTING_MSI 2
#define KVM_IRQCHIP_PIC_MASTER 0
#define KVM_IRQCHIP_PIC_SLAVE 1
#define KVM_IRQCHIP_IOAPIC 2
#define KVM_IOAPIC_PINS 24
/* 線の持ち主 (KVM の irq_source_id)。線の高さは持ち主ごとの OR */
#define KSRC_USER 0  /* KVM_IRQ_LINE */
#define KSRC_PIT 1
#define KSRC_IRQFD 2

/* KVM_IOEVENTFD */
struct kioev {
	u64 addr, datamatch;
	u32 len, flags;
	int fd;
};
#define KVM_IOEVENTFD_FLAG_DATAMATCH 1u
#define KVM_IOEVENTFD_FLAG_PIO 2u
#define KVM_IOEVENTFD_FLAG_DEASSIGN 4u

struct kvm_vcpu;

struct kvm_vm {
	int refs;              /* fd の数 + vCPU の数 (k_lock の下で数える) */
	DWORD pid;             /* 作ったプロセス */
	WHV_PARTITION_HANDLE part;
	int setup;             /* WHvSetupPartition を済ませた */
	int lapic;             /* ローカル APIC は WHP (KVM_CAP_SPLIT_IRQCHIP か KVM_CREATE_IRQCHIP) */
	int kchip;             /* KVM_CREATE_IRQCHIP: PIC と IOAPIC (と PIT) も ydkproc (kvm_chip.c)。0 なら split */
	struct kchip *chip;    /* kvm_chip.c */
	int cpuid_exits;       /* CPUID の出口を一覧で受けている */
	int hv;                /* 区画に WHP の合成のプロセッサー機能 (Hyper-V の enlightenment) を付けた (kvm.c の vm_setup) */
	u32 nvp;               /* 区画の vCPU の数 (KVM_CAP_MAX_VCPUS) */
	SRWLOCK lock;          /* slots、setup、vcpu、split */
	struct kslot slots[KVM_SLOTS];
	struct kvm_vcpu **vcpu; /* [nvp] */
	/* 割り込みの経路と ioeventfd (irq_lock の下で。kvm_irq.c) */
	SRWLOCK irq_lock;
	struct kroute *routes;
	u32 nroutes;
	struct kioev *ioev;
	u32 nioev;
};

/* 命令のエミュレーション (kvm_emu.c): 1 命令の中の I/O と MMIO の読み書きを順に覚える。書き込みは止めずに覚え、命令が
 * 終わってから (か、値の要る読み出しの前に) 1 つずつユーザー空間に出す。読み出しは出て答えを聞き、次の KVM_RUN で
 * 命令を頭からやり直す (覚えたアクセスには覚えた値で答える) */
struct kacc {
	u64 addr;
	u8 size, write, pio, done; /* done: ユーザー空間に出した (ioeventfd で鳴らした) か、読み出しの答えがある */
	u8 data[8];
};
#define KEMU_MAX_ACC (1u << 20)
#define KEMU_MAX_SET 64
struct kemu {
	int active;            /* 続きがある (次の KVM_RUN で kemu_resume) */
	int kind;              /* 1: MMIO、2: I/O ポート */
	WHV_RUN_VP_EXIT_CONTEXT ex;
	struct kacc *acc;      /* 命令の中のアクセス (順に) */
	u32 nacc, cap;
	u32 ncur;              /* やり直しの中で何番目か */
	u32 nout;              /* 頭から、ユーザー空間に出し終えたもの */
	int awaiting;          /* 答えを待っている読み出し (acc の番号。無ければ -1) */
	int done;              /* 命令は終わった (レジスタを書いた)。残りの書き込みを出すだけ */
	int fresh_read;        /* 今回のやり直しで新しい読み出しに当たった */
	u32 nset;              /* 命令が終わったら書くレジスタ */
	WHV_REGISTER_NAME setn[KEMU_MAX_SET];
	WHV_REGISTER_VALUE setv[KEMU_MAX_SET];
	int set_overflow;
};

/* rep の INS と OUTS (kvm_emu.c): 1 回の出口で count 個を出し、次の KVM_RUN でゲストのメモリと rsi / rdi、rcx を進める */
struct ksio {
	int active, in;
	u8 size;
	u32 n;
	int df;               /* 方向 (rflags の DF) */
	u64 hva;              /* 最初の要素のこのプロセスの番地 */
	WHV_REGISTER_NAME idx; /* rsi か rdi */
	u64 idx_new, rcx_new, rip_new;
	int rep;
};

struct kmsr {
	u32 index;
	u64 value;
};
#define KVM_SHADOW_MSRS 32
#define KVM_MCE_BANKS 32     /* KVM_CAP_MCE */

struct kvm_vcpu {
	int refs;              /* fd の数 + KVM_RUN の中のスレッド */
	DWORD pid;
	struct kvm_vm *vm;
	u32 id;
	u64 run;               /* kvm_run を写した番地 (まだなら 0) */
	volatile int running;  /* KVM_RUN の中 */
	/* 次の KVM_RUN で終える I/O ポートの命令 (1: IN、2: OUT)。大きさ、次の rip */
	int io_pending;
	u8 io_size;
	u64 io_next_rip;
	u64 last_gpa;          /* 続けてメモリの出口になったページ (コミットしても直らないものを見分ける) */
	int last_gpa_n;
	/* 割り込み (KVM_INTERRUPT、KVM_NMI) */
	int ext_pending, nmi_pending;
	u8 ext_vector;
	/* カーネルの PIC (kvm_chip.c。0 番の vCPU だけ): pic_window は割り込みの窓を待っている、pic_seen と pic_accept は
	 * LVT0 を前に見た時刻 (ns) と答え */
	int pic_window;
	i64 pic_seen;
	int pic_accept;
	int mp_state;          /* ローカル APIC の無い VM の KVM_SET_MP_STATE */
	u64 apic_base;         /* KVM_SET_SREGS の apic_base (ローカル APIC の無い区画では WHP に書けない) */
	/* KVM_X86_SETUP_MCE と MCG、MCi の MSR (QEMU のための値だけ。ゲストが読むのは WHP のもの。kvm_cpu.c) */
	u64 mcg_cap, mcg_status, mcg_ctl, mce_banks[KVM_MCE_BANKS * 4];
	/* KVM_SET_CPUID2 (kvm_cpu.c) */
	struct kvm_cpuid_entry2_u *cpuid;
	u32 ncpuid;
	/* WHP にレジスタの無い MSR の値 (kvm_cpu.c) */
	struct kmsr shadow[KVM_SHADOW_MSRS];
	u32 nshadow;
	/* 命令のエミュレーション (kvm_emu.c) */
	void *emulator;
	struct kemu emu;
	struct ksio sio;
};

/* kvm.c */
void run_put(struct kvm_vcpu *v, u32 reason, const void *exit, u32 n);
void run_internal(struct kvm_vcpu *v, u32 sub, u64 d0);
i64 hr_errno(HRESULT hr);
u64 kvm_gpa_to_hva(struct kvm_vm *vm, u64 gpa, int write, int *ro);
u32 kvm_max_vcpus(void);
int kvm_lapic_ok(void);
u64 kvm_hv_bits(void); /* 区画に付ける合成のプロセッサー機能 (0 なら hv-* を出さない) */

/* kvm_cpu.c。kcpu_cpuid_exit_list の small は、長い一覧を WHP が受けなかったときの短い一覧 */
i64 kcpu_supported_cpuid(i64 arg);
i64 kcpu_msr_index_list(i64 arg);
u32 kcpu_cpuid_exit_list(u32 *list, u32 max, int small);
void kcpu_cpuid_exit(struct kvm_vcpu *v, const WHV_RUN_VP_EXIT_CONTEXT *ex);
i64 kcpu_vcpu_ioctl(struct kvm_vcpu *v, u32 cmd, i64 arg, int *handled);
void kcpu_vcpu_free(struct kvm_vcpu *v);

/* kvm_emu.c。kemu_* は 1 ならユーザー空間に出る (kvm_run を書いた)、0 は続ける、負はエラー */
int kemu_mmio(struct kvm_vcpu *v, const WHV_RUN_VP_EXIT_CONTEXT *ex, i64 *err);
int kemu_io(struct kvm_vcpu *v, const WHV_RUN_VP_EXIT_CONTEXT *ex, i64 *err);
int kemu_resume(struct kvm_vcpu *v, i64 *err);
i64 ksio_complete(struct kvm_vcpu *v);
void kemu_vcpu_free(struct kvm_vcpu *v);

/* kvm_irq.c。kirq_set_gsi は線の高さを変える (KVM の kvm_set_irq。届けた数、全部が隠れていれば -1)、kirq_msi は
 * MSI の番地とデータの割り込みを WHP のローカル APIC に入れる (入れたら 1) */
i64 kirq_vm_ioctl(struct kvm_vm *vm, u32 cmd, i64 arg, int *handled);
int kirq_ioeventfd(struct kvm_vm *vm, int pio, u64 addr, u32 len, u64 data);
i64 kirq_set_gsi(struct kvm_vm *vm, u32 gsi, int level, int src);
i64 kirq_msi(struct kvm_vm *vm, u32 addr_lo, u32 addr_hi, u32 data);
i64 kirq_default_routes(struct kvm_vm *vm);
void kirq_vm_free(struct kvm_vm *vm);
void kirq_after_fork(void);

/* kvm_chip.c: カーネルの PIC、IOAPIC、PIT (KVM_CREATE_IRQCHIP)。kchip_pio と kchip_mmio は扱ったら 1 (読み出しは data に
 * 入れる)。kchip_pre_run は 0 番の vCPU の走らせる前、kchip_window は割り込みの窓の出口 (入れる番号か -1) */
i64 kchip_create(struct kvm_vm *vm);
i64 kchip_vm_ioctl(struct kvm_vm *vm, u32 cmd, i64 arg, int *handled);
int kchip_set_irq(struct kvm_vm *vm, u32 chip, u32 pin, int src, int level);
int kchip_port(struct kvm_vm *vm, u32 port);
int kchip_pio(struct kvm_vm *vm, u32 port, u32 size, int write, u8 *data);
int kchip_mmio(struct kvm_vm *vm, u64 gpa, u32 size, int write, u8 *data);
void kchip_eoi(struct kvm_vm *vm, u32 vector);
i64 kchip_pre_run(struct kvm_vcpu *v);
int kchip_window(struct kvm_vcpu *v);
void kchip_free(struct kvm_vm *vm);

#endif
