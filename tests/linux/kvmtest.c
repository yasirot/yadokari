/*
 * /dev/kvm の試し (yadokari の src/runtime/kvm.c)。WSL2 の KVM と出力を突き合わせる (番地と時間は出さない)。
 *   kvmtest
 * 終了コードは NG の数。中身:
 * - api: API の版、能力、vCPU の写像の大きさ
 * - fd: VM と vCPU の fd の名前 (/proc/self/fd)、close-on-exec
 * - slot: スロットの重なり (EEXIST)、そろっていない番地 (EINVAL)
 * - guest: 実モードのゲスト。ホストが触っていない匿名のメモリ (yadokari の遅延コミット) に書いて読み、I/O ポートの OUT と IN、
 *   HLT。出口ごとに rip を出す (KVM が I/O ポートの命令をいつ終えるか)
 * - romem: 読むだけのスロット (KVM_MEM_READONLY)。読み出しはメモリから、書き込みは KVM_EXIT_MMIO で、メモリは変わらない
 * - intr: 回り続けるゲスト (jmp $) をシグナルで止める (EINTR と KVM_EXIT_INTR)、immediate_exit
 * - fork: fork の子から親の VM と vCPU を使う (Linux の KVM は EIO)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int ng;

#define CHECK(name, cond, ...)                                                                                       \
	do {                                                                                                         \
		int ok_ = (cond);                                                                                    \
		printf("%s: %s", name, ok_ ? "OK" : "NG");                                                            \
		printf(" " __VA_ARGS__);                                                                             \
		printf("\n");                                                                                        \
		if (!ok_)                                                                                            \
			ng++;                                                                                        \
	} while (0)

static int kvm, mmap_size;

struct vm {
	int fd, vcpu;
	struct kvm_run *run;
	uint8_t *mem;
	size_t memsz;
};

/* GPA 0 から memsz を 1 つのスロットに写し、code を 0x1000 に置いて、実モードで 0x1000 から始める vCPU を作る */
static int vm_make(struct vm *v, const uint8_t *code, size_t n, size_t memsz)
{
	memset(v, 0, sizeof *v);
	v->fd = ioctl(kvm, KVM_CREATE_VM, 0);
	if (v->fd < 0)
		return perror("KVM_CREATE_VM"), -1;
	v->memsz = memsz;
	v->mem = mmap(NULL, memsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (v->mem == MAP_FAILED)
		return perror("mmap"), -1;
	memcpy(v->mem + 0x1000, code, n);
	struct kvm_userspace_memory_region r = {.slot = 0, .guest_phys_addr = 0, .memory_size = memsz,
						 .userspace_addr = (uintptr_t)v->mem};
	if (ioctl(v->fd, KVM_SET_USER_MEMORY_REGION, &r) < 0)
		return perror("KVM_SET_USER_MEMORY_REGION"), -1;
	v->vcpu = ioctl(v->fd, KVM_CREATE_VCPU, 0);
	if (v->vcpu < 0)
		return perror("KVM_CREATE_VCPU"), -1;
	v->run = mmap(NULL, mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, v->vcpu, 0);
	if (v->run == MAP_FAILED)
		return perror("mmap(vcpu)"), -1;
	struct kvm_sregs s;
	if (ioctl(v->vcpu, KVM_GET_SREGS, &s) < 0)
		return perror("KVM_GET_SREGS"), -1;
	s.cs.base = 0;
	s.cs.selector = 0;
	if (ioctl(v->vcpu, KVM_SET_SREGS, &s) < 0)
		return perror("KVM_SET_SREGS"), -1;
	struct kvm_regs g;
	memset(&g, 0, sizeof g);
	g.rip = 0x1000;
	g.rflags = 2;
	if (ioctl(v->vcpu, KVM_SET_REGS, &g) < 0)
		return perror("KVM_SET_REGS"), -1;
	return 0;
}

static void vm_free(struct vm *v)
{
	munmap(v->run, mmap_size);
	munmap(v->mem, v->memsz);
	close(v->vcpu);
	close(v->fd);
}

static unsigned long long rip_of(int vcpu)
{
	struct kvm_regs g;
	return ioctl(vcpu, KVM_GET_REGS, &g) < 0 ? 0 : g.rip;
}

static void t_api(void)
{
	CHECK("api.version", ioctl(kvm, KVM_GET_API_VERSION, 0) == KVM_API_VERSION);
	CHECK("api.user_memory", ioctl(kvm, KVM_CHECK_EXTENSION, KVM_CAP_USER_MEMORY) > 0);
	CHECK("api.immediate_exit", ioctl(kvm, KVM_CHECK_EXTENSION, KVM_CAP_IMMEDIATE_EXIT) > 0);
	CHECK("api.nr_memslots", ioctl(kvm, KVM_CHECK_EXTENSION, KVM_CAP_NR_MEMSLOTS) >= 32);
	CHECK("api.max_vcpus", ioctl(kvm, KVM_CHECK_EXTENSION, KVM_CAP_MAX_VCPUS) >= 1);
	CHECK("api.mmap_size", mmap_size >= 2 * 4096);
	errno = 0;
	CHECK("api.create_vm_bad_type", ioctl(kvm, KVM_CREATE_VM, 31) < 0 && errno == EINVAL, "(errno %d)", errno);
}

static void fd_name(const char *name, int fd, const char *want)
{
	char p[64], l[128] = "";
	snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
	ssize_t n = readlink(p, l, sizeof l - 1);
	if (n > 0)
		l[n] = 0;
	CHECK(name, !strcmp(l, want), "(%s)", l);
}

static void t_fd(void)
{
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	int vcpu = vm >= 0 ? ioctl(vm, KVM_CREATE_VCPU, 0) : -1;
	fd_name("fd.vm", vm, "anon_inode:kvm-vm");
	fd_name("fd.vcpu", vcpu, "anon_inode:kvm-vcpu:0");
	CHECK("fd.cloexec", (fcntl(vm, F_GETFD) & FD_CLOEXEC) && (fcntl(vcpu, F_GETFD) & FD_CLOEXEC));
	errno = 0;
	CHECK("fd.vcpu_again", ioctl(vm, KVM_CREATE_VCPU, 0) < 0 && errno == EEXIST, "(errno %d)", errno);
	/* dup した fd も同じ vCPU。元を閉じても使える */
	int d = dup(vcpu);
	close(vcpu);
	struct kvm_regs g;
	CHECK("fd.dup", ioctl(d, KVM_GET_REGS, &g) == 0);
	close(d);
	close(vm);
}

static void t_slot(void)
{
	int vm = ioctl(kvm, KVM_CREATE_VM, 0);
	uint8_t *m = mmap(NULL, 0x20000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	struct kvm_userspace_memory_region r = {.slot = 0, .guest_phys_addr = 0, .memory_size = 0x10000,
						 .userspace_addr = (uintptr_t)m};
	CHECK("slot.set", ioctl(vm, KVM_SET_USER_MEMORY_REGION, &r) == 0);
	struct kvm_userspace_memory_region o = {.slot = 1, .guest_phys_addr = 0x8000, .memory_size = 0x10000,
						 .userspace_addr = (uintptr_t)(m + 0x10000)};
	errno = 0;
	CHECK("slot.overlap", ioctl(vm, KVM_SET_USER_MEMORY_REGION, &o) < 0 && errno == EEXIST, "(errno %d)", errno);
	o.guest_phys_addr = 0x10800;
	errno = 0;
	CHECK("slot.unaligned", ioctl(vm, KVM_SET_USER_MEMORY_REGION, &o) < 0 && errno == EINVAL, "(errno %d)", errno);
	o.guest_phys_addr = 0x10000;
	CHECK("slot.second", ioctl(vm, KVM_SET_USER_MEMORY_REGION, &o) == 0);
	r.memory_size = 0;
	CHECK("slot.delete", ioctl(vm, KVM_SET_USER_MEMORY_REGION, &r) == 0);
	munmap(m, 0x20000);
	close(vm);
}

static const char *exit_name(unsigned r)
{
	switch (r) {
	case KVM_EXIT_IO:
		return "IO";
	case KVM_EXIT_HLT:
		return "HLT";
	case KVM_EXIT_MMIO:
		return "MMIO";
	case KVM_EXIT_SHUTDOWN:
		return "SHUTDOWN";
	case KVM_EXIT_FAIL_ENTRY:
		return "FAIL_ENTRY";
	case KVM_EXIT_INTR:
		return "INTR";
	case KVM_EXIT_INTERNAL_ERROR:
		return "INTERNAL_ERROR";
	}
	return "?";
}

static void t_guest(void)
{
	/* 0x1000 から (実モード) */
	static const uint8_t code[] = {
		0xb8, 0x00, 0x80,       /* 1000 mov ax,0x8000 */
		0x8e, 0xd8,             /* 1003 mov ds,ax */
		0xc6, 0x06, 0, 0, 7,    /* 1005 mov byte [0],7 */
		0xa0, 0, 0,             /* 100a mov al,[0] */
		0xe6, 0x10,             /* 100d out 0x10,al */
		0xe4, 0x11,             /* 100f in al,0x11 */
		0x04, 0x01,             /* 1011 add al,1 */
		0xe6, 0x12,             /* 1013 out 0x12,al */
		0xba, 0xf8, 0x03,       /* 1015 mov dx,0x3f8 */
		0xb8, 0x34, 0x12,       /* 1018 mov ax,0x1234 */
		0xef,                   /* 101b out dx,ax */
		0xed,                   /* 101c in ax,dx */
		0xa3, 2, 0,             /* 101d mov [2],ax */
		0xf4,                   /* 1020 hlt */
	};
	struct vm v;
	/* 128MB。yadokari は 64MB 以上の匿名の写像を遅延コミット (256KB ずつ) にするので、ホストが触らない 0x80000 の
	 * まとまりは予約だけのまま、ゲストが初めて触る */
	if (vm_make(&v, code, sizeof code, 128 << 20) < 0) {
		CHECK("guest.make", 0);
		return;
	}
	static const struct {
		unsigned reason, dir, size, port, value;
	} want[] = {
		{KVM_EXIT_IO, KVM_EXIT_IO_OUT, 1, 0x10, 7},
		{KVM_EXIT_IO, KVM_EXIT_IO_IN, 1, 0x11, 0x42},
		{KVM_EXIT_IO, KVM_EXIT_IO_OUT, 1, 0x12, 0x43},
		{KVM_EXIT_IO, KVM_EXIT_IO_OUT, 2, 0x3f8, 0x1234},
		{KVM_EXIT_IO, KVM_EXIT_IO_IN, 2, 0x3f8, 0xbeef},
		{KVM_EXIT_HLT},
	};
	for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++) {
		char name[32];
		snprintf(name, sizeof name, "guest.exit%u", i);
		int r = ioctl(v.vcpu, KVM_RUN, 0);
		if (r < 0) {
			CHECK(name, 0, "(KVM_RUN errno %d)", errno);
			break;
		}
		struct kvm_run *k = v.run;
		unsigned long long rip = rip_of(v.vcpu);
		if (k->exit_reason == KVM_EXIT_IO) {
			uint8_t *data = (uint8_t *)k + k->io.data_offset;
			unsigned val = 0;
			if (k->io.direction == KVM_EXIT_IO_OUT)
				memcpy(&val, data, k->io.size);
			else
				memcpy(data, &want[i].value, k->io.size), val = want[i].value;
			CHECK(name,
			      k->exit_reason == want[i].reason && k->io.direction == want[i].dir &&
				      k->io.size == want[i].size && k->io.port == want[i].port && k->io.count == 1 &&
				      val == want[i].value,
			      "(IO %s size %u port 0x%x value 0x%x data_offset %llu rip 0x%llx)",
			      k->io.direction == KVM_EXIT_IO_OUT ? "out" : "in", k->io.size, k->io.port, val,
			      (unsigned long long)k->io.data_offset, rip);
		} else {
			CHECK(name, k->exit_reason == want[i].reason, "(%s rip 0x%llx)", exit_name(k->exit_reason), rip);
			if (k->exit_reason != want[i].reason)
				break;
		}
	}
	CHECK("guest.memory", v.mem[0x80000] == 7 && v.mem[0x80002] == 0xef && v.mem[0x80003] == 0xbe,
	      "(0x%x 0x%x 0x%x)", v.mem[0x80000], v.mem[0x80002], v.mem[0x80003]);
	struct kvm_regs g;
	ioctl(v.vcpu, KVM_GET_REGS, &g);
	CHECK("guest.rax", (g.rax & 0xffff) == 0xbeef, "(0x%llx)", (unsigned long long)(g.rax & 0xffff));
	vm_free(&v);
}

/* 読むだけのスロット (KVM_MEM_READONLY): 読み出しはメモリから、書き込みは KVM_EXIT_MMIO で、メモリは変わらない */
static void t_romem(void)
{
	static const uint8_t code[] = {
		0xb8, 0x00, 0x20,                   /* 1000 mov ax,0x2000 */
		0x8e, 0xd8,                         /* 1003 mov ds,ax */
		0xa0, 0, 0,                         /* 1005 mov al,[0] */
		0xa2, 1, 0,                         /* 1008 mov [1],al */
		0xc7, 0x06, 4, 0, 0x34, 0x12,       /* 100b mov word [4],0x1234 */
		0xa0, 1, 0,                         /* 1011 mov al,[1] */
		0xe6, 0x10,                         /* 1014 out 0x10,al */
		0xf4,                               /* 1016 hlt */
	};
	struct vm v;
	if (vm_make(&v, code, sizeof code, 0x10000) < 0) {
		CHECK("romem.make", 0);
		return;
	}
	CHECK("romem.cap", ioctl(v.fd, KVM_CHECK_EXTENSION, KVM_CAP_READONLY_MEM) > 0);
	uint8_t *ro = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	ro[0] = 0x5a;
	ro[1] = 0x66;
	struct kvm_userspace_memory_region r = {.slot = 1, .flags = KVM_MEM_READONLY, .guest_phys_addr = 0x20000,
						 .memory_size = 0x1000, .userspace_addr = (uintptr_t)ro};
	CHECK("romem.slot", ioctl(v.fd, KVM_SET_USER_MEMORY_REGION, &r) == 0);
	static const struct {
		unsigned reason;
		unsigned long long addr;
		unsigned len, value;
	} want[] = {
		{KVM_EXIT_MMIO, 0x20001, 1, 0x5a},
		{KVM_EXIT_MMIO, 0x20004, 2, 0x1234},
		{KVM_EXIT_IO, 0x10, 1, 0x66},
		{KVM_EXIT_HLT},
	};
	for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++) {
		char name[32];
		snprintf(name, sizeof name, "romem.exit%u", i);
		int rr = ioctl(v.vcpu, KVM_RUN, 0);
		if (rr < 0) {
			CHECK(name, 0, "(KVM_RUN errno %d)", errno);
			break;
		}
		struct kvm_run *k = v.run;
		unsigned long long rip = rip_of(v.vcpu);
		unsigned val = 0;
		if (k->exit_reason == KVM_EXIT_MMIO) {
			memcpy(&val, k->mmio.data, k->mmio.len <= 4 ? k->mmio.len : 4);
			CHECK(name,
			      want[i].reason == KVM_EXIT_MMIO && k->mmio.is_write && k->mmio.phys_addr == want[i].addr &&
				      k->mmio.len == want[i].len && val == want[i].value,
			      "(MMIO %s 0x%llx len %u value 0x%x rip 0x%llx)", k->mmio.is_write ? "write" : "read",
			      (unsigned long long)k->mmio.phys_addr, k->mmio.len, val, rip);
		} else if (k->exit_reason == KVM_EXIT_IO) {
			memcpy(&val, (uint8_t *)k + k->io.data_offset, k->io.size);
			CHECK(name, want[i].reason == KVM_EXIT_IO && k->io.port == want[i].addr && val == want[i].value,
			      "(IO port 0x%x value 0x%x rip 0x%llx)", k->io.port, val, rip);
		} else {
			CHECK(name, k->exit_reason == want[i].reason, "(%s rip 0x%llx)", exit_name(k->exit_reason), rip);
			if (k->exit_reason != want[i].reason)
				break;
		}
	}
	CHECK("romem.unchanged", ro[1] == 0x66 && ro[4] == 0 && ro[5] == 0, "(0x%x 0x%x 0x%x)", ro[1], ro[4], ro[5]);
	munmap(ro, 0x1000);
	vm_free(&v);
}

static volatile int got_usr1;
static void on_usr1(int s)
{
	(void)s;
	got_usr1 = 1;
}

static void *kicker(void *arg)
{
	usleep(200 * 1000);
	pthread_kill(*(pthread_t *)arg, SIGUSR1);
	return NULL;
}

static void t_intr(void)
{
	static const uint8_t code[] = {0xeb, 0xfe}; /* jmp $ */
	struct vm v;
	if (vm_make(&v, code, sizeof code, 0x10000) < 0) {
		CHECK("intr.make", 0);
		return;
	}
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_usr1; /* SA_RESTART なし */
	sigaction(SIGUSR1, &sa, NULL);
	pthread_t me = pthread_self(), th;
	pthread_create(&th, NULL, kicker, &me);
	errno = 0;
	int r = ioctl(v.vcpu, KVM_RUN, 0);
	int e = errno;
	pthread_join(th, NULL);
	CHECK("intr.signal", r < 0 && e == EINTR && got_usr1 && v.run->exit_reason == KVM_EXIT_INTR,
	      "(r %d errno %d handler %d exit %s)", r, e, got_usr1, exit_name(v.run->exit_reason));
	v.run->immediate_exit = 1;
	errno = 0;
	r = ioctl(v.vcpu, KVM_RUN, 0);
	e = errno;
	v.run->immediate_exit = 0;
	CHECK("intr.immediate_exit", r < 0 && e == EINTR, "(r %d errno %d)", r, e);
	vm_free(&v);
}

static void t_fork(void)
{
	static const uint8_t code[] = {0xf4}; /* hlt */
	struct vm v;
	if (vm_make(&v, code, sizeof code, 0x10000) < 0) {
		CHECK("fork.make", 0);
		return;
	}
	fflush(stdout);
	pid_t pid = fork();
	if (pid == 0) {
		struct kvm_regs g;
		errno = 0;
		int r = ioctl(v.vcpu, KVM_GET_REGS, &g);
		CHECK("fork.child_regs", r < 0 && errno == EIO, "(r %d errno %d)", r, errno);
		errno = 0;
		r = ioctl(v.vcpu, KVM_RUN, 0);
		CHECK("fork.child_run", r < 0 && errno == EIO, "(r %d errno %d)", r, errno);
		errno = 0;
		r = ioctl(v.fd, KVM_CREATE_VCPU, 1);
		CHECK("fork.child_vcpu", r < 0 && errno == EIO, "(r %d errno %d)", r, errno);
		fflush(stdout);
		_exit(ng);
	}
	int st = 0;
	waitpid(pid, &st, 0);
	ng += WIFEXITED(st) ? WEXITSTATUS(st) : 1;
	/* 親はそのまま使える */
	int r = ioctl(v.vcpu, KVM_RUN, 0);
	CHECK("fork.parent_run", r == 0 && v.run->exit_reason == KVM_EXIT_HLT, "(r %d exit %s)", r,
	      exit_name(v.run->exit_reason));
	vm_free(&v);
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (kvm < 0) {
		perror("/dev/kvm");
		return 1;
	}
	mmap_size = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
	t_api();
	t_fd();
	t_slot();
	t_guest();
	t_romem();
	t_intr();
	t_fork();
	printf("NG: %d\n", ng);
	return ng;
}
