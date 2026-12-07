/*
 * /dev/kvm のカーネルの割り込みコントローラー (KVM_CREATE_IRQCHIP と KVM_CREATE_PIT2。kvm.c から): PIC (8259 が 2 個)、
 * IOAPIC、PIT (8254)。QEMU の -machine の既定 (kernel-irqchip=on) と libvirt の既定はこの形。ローカル APIC は split と
 * 同じく WHP が持つ。中身は Linux の arch/x86/kvm/i8259.c、ioapic.c、i8254.c を写したもの (下の著作権表示)。
 *
 * - I/O ポート (PIC の 0x20、0x21、0xa0、0xa1、ELCR の 0x4d0、0x4d1、PIT の 0x40〜0x43、KVM_PIT_SPEAKER_DUMMY のときの
 *   0x61) と IOAPIC の MMIO (0xfec00000 から 0x100 バイト) は、kvm.c の io_exit と kvm_emu.c の acc_step が kchip_pio と
 *   kchip_mmio を呼び、ユーザー空間に出さずに答える。範囲は KVM の I/O バスと同じく、アクセスが装置の範囲に収まるとき
 * - IOAPIC はピンの割り込みを MSI と同じく WHvRequestInterrupt で入れる (kirq_msi)。レベルトリガーの EOI は WHP の
 *   ApicEoi の出口 (kvm.c) から kchip_eoi で Remote IRR を下ろす
 * - PIC の出力は 0 番の vCPU の ExtINT (KVM と同じく、LVT0 が ExtINT で隠れていないか、APIC が切れているとき)。WHP の
 *   ローカル APIC には ExtINT を入れる口が無いので、split の KVM_INTERRUPT と同じく、割り込みの窓の出口で PendingEvent に
 *   入れる。kchip_pre_run (走らせる前) が窓を頼み、kchip_window (窓の出口) が INTA で番号を読む。出力が上がったとき
 *   0 番の vCPU は WHP の中で HLT で止まっているかもしれないので、チップのスレッドが WHvCancelRunVirtualProcessor で
 *   戻らせる。走らせる直前の取り消しは失われることがあるので、vCPU がループの頭で kick を消すまで、間を空けて取り消し
 *   直す (signal.c の監視スレッドと同じ)
 * - PIT のチャンネル 0 は、チップのスレッド (Windows のスレッド。LKL の syscall は使わず、k_lock も取らない) が高分解能の
 *   待ち受けタイマーで回し、GSI 0 を上げて下げる (QEMU の経路では PIC の 0 番と IOAPIC の 2 番)。KVM の既定 (reinject) は
 *   遅れた分を EOI を待って入れ直すが、WHP はエッジの割り込みの EOI を知らせないので、遅れた分は捨てる (QEMU の
 *   lost_tick_policy=discard と同じ。KVM_REINJECT_CONTROL は受けるだけ)
 * - 時刻は QueryPerformanceCounter の ns。KVM_GET_PIT2 の count_load_time だけは、QEMU が CLOCK_MONOTONIC と比べて
 *   スピーカー (0x61 の OUT2) を求めるので、このプロセスの CLOCK_MONOTONIC (vdso.c) に直す
 * - 無いもの: RTC の EOI の追跡 (KVM_IRQ_LINE_STATUS の重なりの知らせ。Windows のゲストの driftfix=slew)、LVT0 の NMI の
 *   ウォッチドッグ、irqfd の resample、ack の知らせ、IOAPIC の割り込みの嵐の遅らせ
 *
 * i8259.c: Copyright (c) 2003-2004 Fabrice Bellard, Copyright (c) 2007 Intel Corporation,
 *   Copyright 2009 Red Hat, Inc. and/or its affiliates. (MIT ライセンス。下の i8254.c と同じ文)
 * i8254.c: Copyright (c) 2003-2004 Fabrice Bellard, Copyright (c) 2006 Intel Corporation,
 *   Copyright (c) 2007 Keir Fraser, XenSource Inc, Copyright (c) 2008 Intel Corporation,
 *   Copyright 2009 Red Hat, Inc. and/or its affiliates.
 *   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
 *   documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
 *   rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
 *   permit persons to whom the Software is furnished to do so, subject to the following conditions:
 *   The above copyright notice and this permission notice shall be included in all copies or substantial portions of
 *   the Software.
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
 *   WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 *   COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 *   OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 * ioapic.c:
 *   Copyright (C) 2001  MandrakeSoft S.A.
 *   Copyright 2010 Red Hat, Inc. and/or its affiliates.
 *   This library is free software; you can redistribute it and/or modify it under the terms of the GNU Lesser General
 *   Public License as published by the Free Software Foundation; either version 2 of the License, or (at your option)
 *   any later version.
 *   This library is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied
 *   warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser General Public License for more
 *   details.
 *   Yunhong Jiang <yunhong.jiang@intel.com>, Yaozu (Eddie) Dong <eddie.dong@intel.com>. Based on Xen 3.1 code.
 */
#include "kvm_int.h"

/* KVM の kvm_pic_state と同じ並び (KVM_GET/SET_IRQCHIP でそのまま写す) */
struct kpic {
	u8 last_irr, irr, imr, isr, priority_add, irq_base, read_reg_select, poll, special_mask, init_state, auto_eoi,
		rotate_on_auto_eoi, special_fully_nested_mode, init4, elcr, elcr_mask;
};
_Static_assert(sizeof(struct kpic) == 16, "kvm_pic_state");

/* KVM の kvm_ioapic_state と同じ並び */
struct kioapic {
	u64 base_address;
	u32 ioregsel, id, irr, pad;
	u64 redirtbl[KVM_IOAPIC_PINS];
};
_Static_assert(sizeof(struct kioapic) == 216, "kvm_ioapic_state");
/* 振り分けの表の 1 項 */
#define RE_VECTOR(e) ((u32)(e) & 0xff)
#define RE_DELIV(e) (((u32)(e) >> 8) & 7)
#define RE_DESTMODE(e) (((u32)(e) >> 11) & 1)
#define RE_REMOTE_IRR (1ull << 14)
#define RE_LEVEL (1ull << 15)
#define RE_MASK (1ull << 16)
#define RE_DEST(e) ((u32)((e) >> 56))
#define IOAPIC_BASE 0xfec00000ull
#define IOAPIC_LEN 0x100

/* KVM の kvm_pit_channel_state と同じ並び。count_load_time は中では QPC の ns */
struct kpitch {
	u32 count;
	u16 latched_count;
	u8 count_latched, status_latched, status, read_state, write_state, write_latch, rw_mode, mode, bcd, gate;
	i64 count_load_time;
};
_Static_assert(sizeof(struct kpitch) == 24, "kvm_pit_channel_state");
#define PIT_FREQ 1193182ull
#define PIT_MIN_PERIOD 200000ll /* ns。KVM の min_timer_period_us */
#define KVM_PIT_FLAGS_HPET_LEGACY 1u
#define KVM_PIT_FLAGS_SPEAKER_DATA_ON 2u
#define KVM_PIT_SPEAKER_DUMMY 1u
#define RW_LSB 1
#define RW_MSB 2
#define RW_WORD0 3
#define RW_WORD1 4

struct kchip {
	struct kvm_vm *vm;
	/* PIC と IOAPIC (lock の下で) */
	SRWLOCK lock;
	struct kpic pic[2];
	int pic_wakeup;
	volatile int pic_output;
	u8 pic_lines[16];      /* ピンごとの、線を上げている持ち主 (KSRC_* のビット) */
	struct kioapic io;
	u32 irr_delivered;
	u8 io_lines[KVM_IOAPIC_PINS];
	/* PIT (pit_lock の下で) */
	int has_pit, speaker;
	SRWLOCK pit_lock;
	struct kpitch ch[3];
	u32 pit_flags;
	i64 period, next;      /* チャンネル 0 の周期と次の時刻 (ns) */
	int periodic, armed;
	/* チップのスレッド */
	HANDLE thread, evt, timer;
	volatile int stop;
	volatile int kick;     /* PIC の出力が上がった (0 番の vCPU がループの頭で消す) */
};

static i64 now_ns(void)
{
	static LARGE_INTEGER f;
	if (!f.QuadPart)
		QueryPerformanceFrequency(&f);
	LARGE_INTEGER c;
	QueryPerformanceCounter(&c);
	return (i64)((u64)c.QuadPart / (u64)f.QuadPart * 1000000000ull +
		     (u64)c.QuadPart % (u64)f.QuadPart * 1000000000ull / (u64)f.QuadPart);
}

/* ns → PIT の刻み (と逆) */
static u64 ns_to_ticks(i64 t)
{
	u64 u = t < 0 ? 0 : (u64)t;
	return u / 1000000000ull * PIT_FREQ + u % 1000000000ull * PIT_FREQ / 1000000000ull;
}

static void kick(struct kchip *c)
{
	__atomic_store_n(&c->kick, 1, __ATOMIC_SEQ_CST);
	SetEvent(c->evt);
}

/* lock を放す。PIC の出力が上がっていれば 0 番の vCPU を起こす (KVM の pic_unlock) */
static void chip_unlock(struct kchip *c)
{
	int wake = c->pic_wakeup && c->pic_output;
	c->pic_wakeup = 0;
	ReleaseSRWLockExclusive(&c->lock);
	if (wake)
		kick(c);
}

/* === PIC (i8259.c) ================================================================= */
static int pic_set_irq1(struct kpic *s, int irq, int level)
{
	int mask = 1 << irq, ret = 1;
	if (s->elcr & mask) { /* レベルトリガー */
		if (level) {
			ret = !(s->irr & mask);
			s->irr |= mask;
			s->last_irr |= mask;
		} else {
			s->irr &= ~mask;
			s->last_irr &= ~mask;
		}
	} else { /* エッジトリガー */
		if (level) {
			if ((s->last_irr & mask) == 0) {
				ret = !(s->irr & mask);
				s->irr |= mask;
			}
			s->last_irr |= mask;
		} else {
			s->last_irr &= ~mask;
		}
	}
	return (s->imr & mask) ? -1 : ret;
}

/* mask の中のいちばん高い優先度 (小さいほど高い)。無ければ 8 */
static int get_priority(const struct kpic *s, int mask)
{
	if (!mask)
		return 8;
	int p = 0;
	while (!(mask & (1 << ((p + s->priority_add) & 7))))
		p++;
	return p;
}

static int pic_get_irq(struct kchip *c, const struct kpic *s)
{
	int mask = s->irr & ~s->imr;
	int priority = get_priority(s, mask);
	if (priority == 8)
		return -1;
	/* マスターの special fully nested mode では、スレーブの分 (2 番) を今の優先度に数えない */
	mask = s->isr;
	if (s->special_fully_nested_mode && s == &c->pic[0])
		mask &= ~(1 << 2);
	return priority < get_priority(s, mask) ? (priority + s->priority_add) & 7 : -1;
}

static void pic_update_irq(struct kchip *c)
{
	if (pic_get_irq(c, &c->pic[1]) >= 0) {
		/* スレーブの割り込みはマスターの 2 番を鳴らす */
		pic_set_irq1(&c->pic[0], 2, 1);
		pic_set_irq1(&c->pic[0], 2, 0);
	}
	int level = pic_get_irq(c, &c->pic[0]) >= 0;
	if (!c->pic_output)
		c->pic_wakeup = 1;
	__atomic_store_n(&c->pic_output, level, __ATOMIC_SEQ_CST);
}

static void pic_intack(struct kpic *s, int irq)
{
	s->isr |= 1 << irq;
	if (!(s->elcr & (1 << irq))) /* レベルトリガーの IRR はここでは消さない */
		s->irr &= ~(1 << irq);
	if (s->auto_eoi) {
		if (s->rotate_on_auto_eoi)
			s->priority_add = (irq + 1) & 7;
		s->isr &= ~(1 << irq);
	}
}

/* INTA: 入れる割り込みの番号 (lock の下で) */
static int pic_read_irq(struct kchip *c)
{
	int irq = pic_get_irq(c, &c->pic[0]), intno;
	if (irq >= 0) {
		pic_intack(&c->pic[0], irq);
		if (irq == 2) {
			int irq2 = pic_get_irq(c, &c->pic[1]);
			if (irq2 >= 0)
				pic_intack(&c->pic[1], irq2);
			else
				irq2 = 7; /* スレーブの偽の割り込み */
			intno = c->pic[1].irq_base + irq2;
		} else {
			intno = c->pic[0].irq_base + irq;
		}
	} else {
		intno = c->pic[0].irq_base + 7; /* マスターの偽の割り込み */
	}
	pic_update_irq(c);
	return intno;
}

static void pic_reset(struct kpic *s)
{
	u8 edge_irr = s->irr & ~s->elcr;
	s->last_irr = 0;
	s->irr &= s->elcr;
	s->imr = 0;
	s->priority_add = 0;
	s->special_mask = 0;
	s->read_reg_select = 0;
	if (!s->init4) {
		s->special_fully_nested_mode = 0;
		s->auto_eoi = 0;
	}
	s->init_state = 1;
	/* KVM は、PIC を受ける vCPU があるとき (0 番の LVT0 は既定で ExtINT)、エッジの IRR の分の ISR を消す */
	s->isr &= ~edge_irr;
}

static void pic_write(struct kchip *c, struct kpic *s, u32 addr, u32 val)
{
	if (!(addr & 1)) {
		if (val & 0x10) { /* ICW1 */
			s->init4 = val & 1;
			pic_reset(s);
		} else if (val & 0x08) { /* OCW3 */
			if (val & 0x04)
				s->poll = 1;
			if (val & 0x02)
				s->read_reg_select = val & 1;
			if (val & 0x40)
				s->special_mask = (val >> 5) & 1;
		} else { /* OCW2 */
			int cmd = val >> 5, irq, priority;
			switch (cmd) {
			case 0:
			case 4:
				s->rotate_on_auto_eoi = (u8)(cmd >> 2);
				break;
			case 1: /* EOI */
			case 5:
				priority = get_priority(s, s->isr);
				if (priority != 8) {
					irq = (priority + s->priority_add) & 7;
					if (cmd == 5)
						s->priority_add = (irq + 1) & 7;
					s->isr &= ~(1 << irq);
					pic_update_irq(c);
				}
				break;
			case 3: /* 番号を指した EOI */
				s->isr &= ~(1 << (val & 7));
				pic_update_irq(c);
				break;
			case 6:
				s->priority_add = (val + 1) & 7;
				pic_update_irq(c);
				break;
			case 7:
				irq = val & 7;
				s->priority_add = (irq + 1) & 7;
				s->isr &= ~(1 << irq);
				pic_update_irq(c);
				break;
			}
		}
		return;
	}
	switch (s->init_state) {
	case 0: /* OCW1 (IMR) */
		s->imr = (u8)val;
		pic_update_irq(c);
		break;
	case 1: /* ICW2 */
		s->irq_base = val & 0xf8;
		s->init_state = 2;
		break;
	case 2: /* ICW3 */
		s->init_state = s->init4 ? 3 : 0;
		break;
	case 3: /* ICW4 */
		s->special_fully_nested_mode = (val >> 4) & 1;
		s->auto_eoi = (val >> 1) & 1;
		s->init_state = 0;
		break;
	}
}

static u32 pic_poll_read(struct kchip *c, struct kpic *s, u32 addr)
{
	int ret = pic_get_irq(c, s);
	if (ret >= 0) {
		if (addr >> 7) {
			c->pic[0].isr &= ~(1 << 2);
			c->pic[0].irr &= ~(1 << 2);
		}
		s->irr &= ~(1 << ret);
		s->isr &= ~(1 << ret);
		if (addr >> 7 || ret != 2)
			pic_update_irq(c);
		return (u32)ret | 0x80;
	}
	pic_update_irq(c);
	return 0x07;
}

static u32 pic_read(struct kchip *c, struct kpic *s, u32 addr)
{
	if (s->poll) {
		u32 r = pic_poll_read(c, s, addr);
		s->poll = 0;
		return r;
	}
	if (!(addr & 1))
		return s->read_reg_select ? s->isr : s->irr;
	return s->imr;
}

/* === IOAPIC (ioapic.c) ============================================================== */
/* 振り分けの表の項をローカル APIC に入れる (MSI の形にして kirq_msi)。入れた数 */
static int ioapic_deliver(struct kchip *c, u64 e)
{
	u32 addr = 0xfee00000u | (RE_DEST(e) << 12) | (RE_DESTMODE(e) << 2);
	u32 data = RE_VECTOR(e) | (RE_DELIV(e) << 8) | (1u << 14) | ((e & RE_LEVEL) ? 1u << 15 : 0);
	i64 r = kirq_msi(c->vm, addr, 0, data);
	return r > 0 ? (int)r : 0;
}

static int ioapic_service(struct kchip *c, int irq)
{
	u64 *e = &c->io.redirtbl[irq];
	if ((*e & RE_MASK) || ((*e & RE_LEVEL) && (*e & RE_REMOTE_IRR)))
		return -1;
	if (!(*e & RE_LEVEL))
		c->irr_delivered |= 1u << irq;
	int ret = ioapic_deliver(c, *e);
	if (ret && (*e & RE_LEVEL))
		*e |= RE_REMOTE_IRR;
	return ret;
}

static int ioapic_set_irq(struct kchip *c, int irq, int level)
{
	u32 mask = 1u << irq;
	if (!level) {
		c->io.irr &= ~mask;
		return 1;
	}
	u32 old = c->io.irr;
	c->io.irr |= mask;
	if (!(c->io.redirtbl[irq] & RE_LEVEL)) {
		c->irr_delivered &= ~mask;
		if (old == c->io.irr)
			return 0; /* 前のエッジがまだ届いていない (隠れている) */
	}
	return ioapic_service(c, irq);
}

static u32 ioapic_read_indirect(struct kchip *c)
{
	switch (c->io.ioregsel) {
	case 0x01: /* 版 */
		return ((KVM_IOAPIC_PINS - 1) << 16) | 0x11;
	case 0x00: /* ID */
	case 0x02: /* 調停の ID */
		return (c->io.id & 0xf) << 24;
	}
	u32 idx = (c->io.ioregsel - 0x10) >> 1;
	u64 v = idx < KVM_IOAPIC_PINS && c->io.ioregsel >= 0x10 ? c->io.redirtbl[idx] : ~0ull;
	return (c->io.ioregsel & 1) ? (u32)(v >> 32) : (u32)v;
}

static void ioapic_write_indirect(struct kchip *c, u32 val)
{
	switch (c->io.ioregsel) {
	case 0x01:
	case 0x02:
		return;
	case 0x00:
		c->io.id = (val >> 24) & 0xf;
		return;
	}
	if (c->io.ioregsel < 0x10)
		return;
	u32 idx = (c->io.ioregsel - 0x10) >> 1;
	if (idx >= KVM_IOAPIC_PINS)
		return;
	u64 *e = &c->io.redirtbl[idx];
	u64 keep = *e & (RE_REMOTE_IRR | (1ull << 12)); /* Remote IRR と配送中の印は読むだけ */
	if (c->io.ioregsel & 1)
		*e = (*e & 0xffffffffull) | ((u64)val << 32);
	else
		*e = (*e & ~0xffffffffull) | val;
	*e = (*e & ~(RE_REMOTE_IRR | (1ull << 12))) | keep;
	/* エッジにしたら Remote IRR を消す (EOI のレジスタの無い IOAPIC で、Linux と Xen が EOI の代わりにする) */
	if (!(*e & RE_LEVEL))
		*e &= ~RE_REMOTE_IRR;
	/* レベルの線が上がったまま隠しを外したら入れる (resample は無いので、KVM と同じく入れる) */
	if ((*e & RE_LEVEL) && (c->io.irr & (1u << idx)) && !(*e & RE_MASK) && !(*e & RE_REMOTE_IRR))
		ioapic_service(c, (int)idx);
}

static void ioapic_reset(struct kchip *c)
{
	for (int i = 0; i < KVM_IOAPIC_PINS; i++)
		c->io.redirtbl[i] = RE_MASK;
	c->io.base_address = IOAPIC_BASE;
	c->io.ioregsel = 0;
	c->io.irr = 0;
	c->io.id = 0;
	c->irr_delivered = 0;
}

/* WHP の ApicEoi の出口 (レベルトリガーの割り込みの EOI) */
void kchip_eoi(struct kvm_vm *vm, u32 vector)
{
	struct kchip *c = vm->chip;
	if (!c)
		return;
	AcquireSRWLockExclusive(&c->lock);
	for (int i = 0; i < KVM_IOAPIC_PINS; i++) {
		u64 *e = &c->io.redirtbl[i];
		if (RE_VECTOR(*e) != vector || !(*e & RE_LEVEL))
			continue;
		*e &= ~RE_REMOTE_IRR;
		if (!(*e & RE_MASK) && (c->io.irr & (1u << i)))
			ioapic_service(c, i);
	}
	chip_unlock(c);
}

/* === PIT (i8254.c) ================================================================= */
/* チャンネルが数え始めてからの時間 (ns)。チャンネル 0 の周期のものは今の周期の中の時間 */
static i64 pit_elapsed(struct kchip *c, int ch, i64 now)
{
	i64 t = now - c->ch[ch].count_load_time;
	if (ch == 0) {
		if (!c->period)
			return 0;
		if (c->periodic && t > 0)
			t %= c->period;
	}
	return t;
}

static int pit_get_count(struct kchip *c, int ch)
{
	struct kpitch *s = &c->ch[ch];
	u64 d = ns_to_ticks(pit_elapsed(c, ch, now_ns()));
	switch (s->mode) {
	case 0:
	case 1:
	case 4:
	case 5:
		return (int)((s->count - d) & 0xffff);
	case 3:
		return (int)(s->count - (2 * d) % s->count);
	default:
		return (int)(s->count - d % s->count);
	}
}

static int pit_get_out(struct kchip *c, int ch)
{
	struct kpitch *s = &c->ch[ch];
	u64 d = ns_to_ticks(pit_elapsed(c, ch, now_ns()));
	switch (s->mode) {
	default:
	case 0:
		return d >= s->count;
	case 1:
		return d < s->count;
	case 2:
		return d % s->count == 0 && d != 0;
	case 3:
		return d % s->count < ((s->count + 1) >> 1);
	case 4:
	case 5:
		return d == s->count;
	}
}

static void pit_set_gate(struct kchip *c, int ch, u32 val)
{
	struct kpitch *s = &c->ch[ch];
	if (s->mode == 1 || s->mode == 2 || s->mode == 3 || s->mode == 5)
		if (s->gate < val) /* 上がりで数え直す */
			s->count_load_time = now_ns();
	s->gate = (u8)val;
}

/* チャンネル 0 の時計を決める (pit_lock の下で)。チップのスレッドに測り直させる */
static void pit_timer(struct kchip *c, u32 val, int periodic)
{
	if (c->pit_flags & KVM_PIT_FLAGS_HPET_LEGACY)
		return; /* HPET がチャンネル 0 の代わり (QEMU が KVM_SET_PIT2 で知らせる) */
	i64 interval = (i64)((u64)val * 1000000000ull / PIT_FREQ);
	i64 now = now_ns();
	c->period = interval;
	c->periodic = periodic;
	if (periodic && c->period < PIT_MIN_PERIOD)
		c->period = PIT_MIN_PERIOD;
	c->ch[0].count_load_time = now;
	c->next = now + interval;
	c->armed = 1;
	SetEvent(c->evt);
}

static void pit_load_count(struct kchip *c, int ch, u32 val, int hpet_start)
{
	if (!val)
		val = 0x10000;
	c->ch[ch].count = val;
	if (ch != 0) {
		c->ch[ch].count_load_time = now_ns();
		return;
	}
	u8 mode = hpet_start ? 0xff : c->ch[0].mode;
	switch (mode) {
	case 0:
	case 1:
	case 4:
		pit_timer(c, val, 0);
		break;
	case 2:
	case 3:
		pit_timer(c, val, 1);
		break;
	default:
		c->armed = 0;
		SetEvent(c->evt);
	}
}

static void pit_latch_count(struct kchip *c, int ch)
{
	struct kpitch *s = &c->ch[ch];
	if (!s->count_latched) {
		s->latched_count = (u16)pit_get_count(c, ch);
		s->count_latched = s->rw_mode;
	}
}

static void pit_latch_status(struct kchip *c, int ch)
{
	struct kpitch *s = &c->ch[ch];
	if (!s->status_latched) {
		s->status = (u8)((pit_get_out(c, ch) << 7) | (s->rw_mode << 4) | (s->mode << 1) | s->bcd);
		s->status_latched = 1;
	}
}

static void pit_write(struct kchip *c, u32 addr, u32 val)
{
	val &= 0xff;
	addr &= 3;
	if (addr == 3) {
		int ch = val >> 6;
		if (ch == 3) { /* 読み戻しのコマンド */
			for (ch = 0; ch < 3; ch++)
				if (val & (2u << ch)) {
					if (!(val & 0x20))
						pit_latch_count(c, ch);
					if (!(val & 0x10))
						pit_latch_status(c, ch);
				}
			return;
		}
		struct kpitch *s = &c->ch[ch];
		u32 access = (val >> 4) & 3;
		if (!access) {
			pit_latch_count(c, ch);
		} else {
			s->rw_mode = s->read_state = s->write_state = (u8)access;
			s->mode = (val >> 1) & 7;
			if (s->mode > 5)
				s->mode -= 4;
			s->bcd = val & 1;
		}
		return;
	}
	struct kpitch *s = &c->ch[addr];
	switch (s->write_state) {
	default:
	case RW_LSB:
		pit_load_count(c, (int)addr, val, 0);
		break;
	case RW_MSB:
		pit_load_count(c, (int)addr, val << 8, 0);
		break;
	case RW_WORD0:
		s->write_latch = (u8)val;
		s->write_state = RW_WORD1;
		break;
	case RW_WORD1:
		pit_load_count(c, (int)addr, s->write_latch | (val << 8), 0);
		s->write_state = RW_WORD0;
		break;
	}
}

static u32 pit_read(struct kchip *c, u32 addr)
{
	addr &= 3;
	if (addr == 3)
		return 0;
	struct kpitch *s = &c->ch[addr];
	u32 ret;
	if (s->status_latched) {
		s->status_latched = 0;
		ret = s->status;
	} else if (s->count_latched) {
		switch (s->count_latched) {
		default:
		case RW_LSB:
			ret = s->latched_count & 0xff;
			s->count_latched = 0;
			break;
		case RW_MSB:
			ret = s->latched_count >> 8;
			s->count_latched = 0;
			break;
		case RW_WORD0:
			ret = s->latched_count & 0xff;
			s->count_latched = RW_MSB;
			break;
		}
	} else {
		int count = pit_get_count(c, (int)addr);
		switch (s->read_state) {
		default:
		case RW_LSB:
			ret = count & 0xff;
			break;
		case RW_MSB:
			ret = (count >> 8) & 0xff;
			break;
		case RW_WORD0:
			ret = count & 0xff;
			s->read_state = RW_WORD1;
			break;
		case RW_WORD1:
			ret = (count >> 8) & 0xff;
			s->read_state = RW_WORD0;
			break;
		}
	}
	return ret;
}

static void pit_reset(struct kchip *c)
{
	c->pit_flags = 0;
	for (int i = 0; i < 3; i++) {
		c->ch[i].mode = 0xff;
		c->ch[i].gate = i != 2;
		pit_load_count(c, i, 0, 0);
	}
}

/* チップのスレッド: 時刻が来たらチャンネル 0 の割り込み (GSI 0 を上げて下げる) */
static void pit_expire(struct kchip *c)
{
	int fire = 0;
	AcquireSRWLockExclusive(&c->pit_lock);
	i64 now = now_ns();
	if (c->armed && now >= c->next) {
		fire = !(c->pit_flags & KVM_PIT_FLAGS_HPET_LEGACY);
		if (c->periodic) {
			c->next += c->period;
			if (c->next <= now) /* 遅れた分は捨てる */
				c->next = now + c->period;
		} else {
			c->armed = 0;
		}
	}
	ReleaseSRWLockExclusive(&c->pit_lock);
	if (fire) {
		kirq_set_gsi(c->vm, 0, 1, KSRC_PIT);
		kirq_set_gsi(c->vm, 0, 0, KSRC_PIT);
	}
}

/* === チップのスレッド (PIT の時計と、0 番の vCPU を起こすこと) ============================= */
static DWORD WINAPI chip_thread(void *p)
{
	struct kchip *c = p;
	DWORD backoff = 0;
	while (!__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE)) {
		AcquireSRWLockShared(&c->pit_lock);
		int armed = c->armed;
		i64 next = c->next;
		ReleaseSRWLockShared(&c->pit_lock);
		if (armed) {
			i64 due = next - now_ns();
			LARGE_INTEGER li;
			li.QuadPart = due > 100 ? -(due / 100) : -1;
			SetWaitableTimer(c->timer, &li, 0, NULL, NULL, FALSE);
		} else {
			CancelWaitableTimer(c->timer);
		}
		HANDLE hs[2] = {c->evt, c->timer};
		WaitForMultipleObjects(2, hs, FALSE, backoff ? backoff : INFINITE);
		if (__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE))
			break;
		pit_expire(c);
		/* PIC の出力が上がった: 0 番の vCPU が KVM_RUN の中なら戻らせる。ループの頭で kick を消すまで取り消し直す */
		int again = 0;
		if (__atomic_load_n(&c->kick, __ATOMIC_SEQ_CST)) {
			AcquireSRWLockShared(&c->vm->lock);
			struct kvm_vcpu *v = c->vm->vcpu[0];
			if (v && __atomic_load_n(&v->running, __ATOMIC_ACQUIRE)) {
				whv.CancelRunVirtualProcessor(c->vm->part, 0, 0);
				again = 1;
			}
			ReleaseSRWLockShared(&c->vm->lock);
		}
		backoff = again ? (backoff ? (backoff < 16 ? backoff * 2 : 16) : 1) : 0;
	}
	return 0;
}

/* === 入口 ========================================================================= */
i64 kchip_create(struct kvm_vm *vm)
{
	if (!kvm_lapic_ok())
		return -EINVAL_;
	struct kchip *c = calloc(1, sizeof *c);
	if (!c)
		return -ENOMEM_;
	c->vm = vm;
	InitializeSRWLock(&c->lock);
	InitializeSRWLock(&c->pit_lock);
	c->pic[0].elcr_mask = 0xf8;
	c->pic[1].elcr_mask = 0xde;
	ioapic_reset(c);
	c->evt = CreateEventW(NULL, FALSE, FALSE, NULL);
	c->timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
	if (!c->timer)
		c->timer = CreateWaitableTimerW(NULL, FALSE, NULL);
	i64 r = 0;
	AcquireSRWLockExclusive(&vm->lock);
	if (vm->lapic)
		r = -EEXIST_; /* split か、もう作った */
	else if (vm->setup)
		r = -EINVAL_; /* vCPU を作った後 */
	else if (!c->evt || !c->timer)
		r = -ENOMEM_;
	else if (!(c->thread = CreateThread(NULL, 64 << 10, chip_thread, c, 0, NULL)))
		r = -ENOMEM_;
	if (!r) {
		vm->chip = c;
		vm->kchip = 1;
		vm->lapic = 1;
	}
	ReleaseSRWLockExclusive(&vm->lock);
	if (r) {
		if (c->evt)
			CloseHandle(c->evt);
		if (c->timer)
			CloseHandle(c->timer);
		free(c);
		return r;
	}
	return kirq_default_routes(vm);
}

/* VM を消すとき (vm_free。WHvDeletePartition の前): スレッドを止めて待つ */
void kchip_free(struct kvm_vm *vm)
{
	struct kchip *c = vm->chip;
	if (!c)
		return;
	__atomic_store_n(&c->stop, 1, __ATOMIC_RELEASE);
	SetEvent(c->evt);
	WaitForSingleObject(c->thread, INFINITE);
	CloseHandle(c->thread);
	CloseHandle(c->evt);
	CloseHandle(c->timer);
	vm->chip = NULL;
	free(c);
}

/* GSI の経路から: チップのピンの線の高さを変える (KVM の kvm_pic_set_irq、kvm_ioapic_set_irq) */
int kchip_set_irq(struct kvm_vm *vm, u32 chip, u32 pin, int src, int level)
{
	struct kchip *c = vm->chip;
	if (!c)
		return -1;
	int ret;
	AcquireSRWLockExclusive(&c->lock);
	if (chip <= KVM_IRQCHIP_PIC_SLAVE) {
		u32 irq = (pin & 7) + chip * 8;
		if (level)
			c->pic_lines[irq] |= (u8)(1 << src);
		else
			c->pic_lines[irq] &= (u8)~(1 << src);
		ret = pic_set_irq1(&c->pic[irq >> 3], irq & 7, c->pic_lines[irq] != 0);
		pic_update_irq(c);
	} else {
		pin %= KVM_IOAPIC_PINS;
		if (level)
			c->io_lines[pin] |= (u8)(1 << src);
		else
			c->io_lines[pin] &= (u8)~(1 << src);
		ret = ioapic_set_irq(c, (int)pin, c->io_lines[pin] != 0);
	}
	chip_unlock(c);
	return ret;
}

/* ポートが装置のものか (文字列の I/O をエミュレーターに回すため) */
int kchip_port(struct kvm_vm *vm, u32 port)
{
	struct kchip *c = vm->chip;
	if (!c)
		return 0;
	return (port >= 0x20 && port < 0x22) || (port >= 0xa0 && port < 0xa2) || (port >= 0x4d0 && port < 0x4d2) ||
	       (c->has_pit && port >= 0x40 && port < 0x44) || (c->has_pit && c->speaker && port >= 0x61 && port < 0x65);
}

/* I/O ポート。アクセスが装置の範囲に収まれば答えて 1 */
int kchip_pio(struct kvm_vm *vm, u32 port, u32 size, int write, u8 *data)
{
	struct kchip *c = vm->chip;
	if (!c || !size || size > 4)
		return 0;
	u32 end = port + size, val = 0, ret = 0;
	memcpy(&val, data, size);
	if ((port >= 0x20 && end <= 0x22) || (port >= 0xa0 && end <= 0xa2)) {
		/* PIC: 1 バイト以外は書き込みを捨て、読み出しは 0 (KVM と同じ) */
		AcquireSRWLockExclusive(&c->lock);
		struct kpic *s = &c->pic[port >= 0xa0];
		if (size == 1) {
			if (write)
				pic_write(c, s, port, val & 0xff);
			else
				ret = pic_read(c, s, port);
		}
		chip_unlock(c);
	} else if (port >= 0x4d0 && end <= 0x4d2) {
		AcquireSRWLockExclusive(&c->lock);
		struct kpic *s = &c->pic[port & 1];
		if (size == 1) {
			if (write)
				s->elcr = (u8)val & s->elcr_mask;
			else
				ret = s->elcr;
		}
		chip_unlock(c);
	} else if (c->has_pit && port >= 0x40 && end <= 0x44) {
		AcquireSRWLockExclusive(&c->pit_lock);
		if (write)
			pit_write(c, port, val);
		else
			ret = pit_read(c, port);
		ReleaseSRWLockExclusive(&c->pit_lock);
	} else if (c->has_pit && c->speaker && port == 0x61) {
		AcquireSRWLockExclusive(&c->pit_lock);
		if (write) {
			if (val & 2)
				c->pit_flags |= KVM_PIT_FLAGS_SPEAKER_DATA_ON;
			else
				c->pit_flags &= ~KVM_PIT_FLAGS_SPEAKER_DATA_ON;
			pit_set_gate(c, 2, val & 1);
		} else {
			/* リフレッシュの時計は約 15us ごとに替わる (2^14 ns で近似) */
			u32 refresh = (u32)((u64)now_ns() >> 14) & 1;
			ret = (!!(c->pit_flags & KVM_PIT_FLAGS_SPEAKER_DATA_ON) << 1) | c->ch[2].gate |
			      ((u32)pit_get_out(c, 2) << 5) | (refresh << 4);
		}
		ReleaseSRWLockExclusive(&c->pit_lock);
	} else {
		return 0;
	}
	if (!write)
		memcpy(data, &ret, size);
	return 1;
}

/* IOAPIC の MMIO */
int kchip_mmio(struct kvm_vm *vm, u64 gpa, u32 size, int write, u8 *data)
{
	struct kchip *c = vm->chip;
	if (!c || !size || size > 8)
		return 0;
	AcquireSRWLockExclusive(&c->lock);
	u64 base = c->io.base_address;
	if (gpa < base || gpa + size > base + IOAPIC_LEN) {
		ReleaseSRWLockExclusive(&c->lock);
		return 0;
	}
	u32 reg = (u32)(gpa & 0xff);
	if (write) {
		u32 v = 0;
		memcpy(&v, data, size >= 4 ? 4 : size);
		if (reg == 0x00)
			c->io.ioregsel = v & 0xff;
		else if (reg == 0x10)
			ioapic_write_indirect(c, v);
	} else {
		u64 v = reg == 0x00 ? c->io.ioregsel : reg == 0x10 ? ioapic_read_indirect(c) : 0;
		memcpy(data, &v, size);
	}
	chip_unlock(c);
	return 1;
}

/* 0 番の vCPU の LVT0 が PIC の割り込みを受けるか (KVM の kvm_apic_accept_pic_intr) */
static int pic_accepted(struct kvm_vcpu *v)
{
	WHV_REGISTER_NAME an = WHvX64RegisterApicBase;
	WHV_REGISTER_VALUE av;
	if (SUCCEEDED(whv.GetVirtualProcessorRegisters(v->vm->part, v->id, &an, 1, &av)) && !(av.Reg64 & 0x800))
		return 1; /* APIC が切れている */
	u8 *buf = malloc(4096);
	if (!buf)
		return 0;
	UINT32 n = 0;
	int r = 0;
	if (SUCCEEDED(whv.GetVirtualProcessorInterruptControllerState2(v->vm->part, v->id, buf, 4096, &n))) {
		u32 lvt0;
		memcpy(&lvt0, buf + 0x350, 4);
		r = !(lvt0 & 0x10000) && ((lvt0 >> 8) & 7) == 7;
	}
	free(buf);
	return r;
}

/* 0 番の vCPU の、ゲストを走らせる前 (毎回): PIC の出力が上がっていて LVT0 が受けるなら、割り込みの窓を頼む */
i64 kchip_pre_run(struct kvm_vcpu *v)
{
	struct kchip *c = v->vm->chip;
	__atomic_store_n(&c->kick, 0, __ATOMIC_SEQ_CST);
	if (!__atomic_load_n(&c->pic_output, __ATOMIC_SEQ_CST) || v->pic_window || v->ext_pending)
		return 0;
	/* LVT0 を見るのは出力が上がっている間だけ。受けると分かれば 10ms は見直さない */
	i64 now = now_ns();
	if (!v->pic_accept || now - v->pic_seen > 10000000) {
		v->pic_accept = pic_accepted(v);
		v->pic_seen = now;
	}
	if (!v->pic_accept)
		return 0;
	WHV_REGISTER_NAME n = WHvX64RegisterDeliverabilityNotifications;
	WHV_REGISTER_VALUE val;
	memset(&val, 0, sizeof val);
	val.DeliverabilityNotifications.InterruptNotification = 1;
	HRESULT hr = whv.SetVirtualProcessorRegisters(v->vm->part, v->id, &n, 1, &val);
	if (FAILED(hr))
		return hr_errno(hr);
	v->pic_window = 1;
	return 0;
}

/* 割り込みの窓の出口: PIC の割り込みを受け取る (INTA)。入れる番号、出力が下がっていれば -1 */
int kchip_window(struct kvm_vcpu *v)
{
	struct kchip *c = v->vm->chip;
	v->pic_window = 0;
	AcquireSRWLockExclusive(&c->lock);
	int vec = c->pic_output ? pic_read_irq(c) : -1;
	chip_unlock(c);
	return vec;
}

/* --- KVM_GET/SET_IRQCHIP、PIT の ioctl ------------------------------------------------ */
struct kvm_irqchip_u {
	u32 chip_id, pad;
	union {
		u8 dummy[512];
		struct kpic pic;
		struct kioapic ioapic;
	} chip;
};
_Static_assert(sizeof(struct kvm_irqchip_u) == 520, "kvm_irqchip");

static i64 irqchip_get_set(struct kchip *c, i64 arg, int set)
{
	struct kvm_irqchip_u u;
	if (uc_copy(&u, (const void *)arg, sizeof u) < 0)
		return -EFAULT_;
	if (u.chip_id > KVM_IRQCHIP_IOAPIC)
		return -EINVAL_;
	AcquireSRWLockExclusive(&c->lock);
	if (!set) {
		if (u.chip_id == KVM_IRQCHIP_IOAPIC) {
			u.chip.ioapic = c->io;
			u.chip.ioapic.irr &= ~c->irr_delivered;
		} else {
			u.chip.pic = c->pic[u.chip_id];
		}
	} else if (u.chip_id == KVM_IRQCHIP_IOAPIC) {
		u32 irr = u.chip.ioapic.irr;
		c->io = u.chip.ioapic;
		c->io.irr = 0;
		c->irr_delivered = 0;
		for (int i = 0; i < KVM_IOAPIC_PINS; i++)
			if (irr & (1u << i))
				ioapic_set_irq(c, i, 1);
	} else {
		c->pic[u.chip_id] = u.chip.pic;
		pic_update_irq(c);
	}
	chip_unlock(c);
	if (!set && uc_copy((void *)arg, &u, sizeof u) < 0)
		return -EFAULT_;
	return 0;
}

struct kvm_pit_state2_u {
	struct kpitch channels[3];
	u32 flags, reserved[9];
};
_Static_assert(sizeof(struct kvm_pit_state2_u) == 112, "kvm_pit_state2");

/* KVM_GET_PIT(2): count_load_time はこのプロセスの CLOCK_MONOTONIC にして返す */
static i64 pit_get(struct kchip *c, i64 arg, int v2)
{
	struct kvm_pit_state2_u s;
	memset(&s, 0, sizeof s);
	struct {
		i64 sec, nsec;
	} ts = {0, 0};
	vdso_clock_gettime(1 /* CLOCK_MONOTONIC */, (i64)&ts);
	i64 mono = ts.sec * 1000000000ll + ts.nsec;
	AcquireSRWLockExclusive(&c->pit_lock);
	i64 now = now_ns();
	for (int i = 0; i < 3; i++) {
		s.channels[i] = c->ch[i];
		s.channels[i].count_load_time = mono - (now - c->ch[i].count_load_time);
	}
	s.flags = c->pit_flags;
	ReleaseSRWLockExclusive(&c->pit_lock);
	return uc_copy((void *)arg, &s, v2 ? sizeof s : sizeof s.channels) < 0 ? -EFAULT_ : 0;
}

/* KVM_SET_PIT(2): KVM と同じく、数え始めの時刻は渡されたものを使わず、どのチャンネルも今から数え直す */
static i64 pit_set(struct kchip *c, i64 arg, int v2)
{
	struct kvm_pit_state2_u s;
	memset(&s, 0, sizeof s);
	if (uc_copy(&s, (const void *)arg, v2 ? sizeof s : sizeof s.channels) < 0)
		return -EFAULT_;
	AcquireSRWLockExclusive(&c->pit_lock);
	int start = 0;
	if (v2) {
		start = !(c->pit_flags & KVM_PIT_FLAGS_HPET_LEGACY) && (s.flags & KVM_PIT_FLAGS_HPET_LEGACY);
		c->pit_flags = s.flags;
	}
	memcpy(c->ch, s.channels, sizeof c->ch);
	for (int i = 0; i < 3; i++)
		pit_load_count(c, i, c->ch[i].count, start && i == 0);
	ReleaseSRWLockExclusive(&c->pit_lock);
	return 0;
}

static i64 pit_create(struct kvm_vm *vm, struct kchip *c, u32 flags)
{
	if (!c)
		return -ENOENT_; /* KVM も、カーネルの PIC が無ければ ENOENT */
	i64 r = 0;
	AcquireSRWLockExclusive(&c->pit_lock);
	if (c->has_pit) {
		r = -EEXIST_;
	} else {
		c->speaker = (flags & KVM_PIT_SPEAKER_DUMMY) != 0;
		pit_reset(c);
		__atomic_store_n(&c->has_pit, 1, __ATOMIC_RELEASE);
	}
	ReleaseSRWLockExclusive(&c->pit_lock);
	(void)vm;
	return r;
}

i64 kchip_vm_ioctl(struct kvm_vm *vm, u32 cmd, i64 arg, int *handled)
{
	struct kchip *c = vm->chip;
	*handled = 1;
	switch (cmd) {
	case KVM_GET_IRQCHIP:
	case KVM_SET_IRQCHIP:
		return c ? irqchip_get_set(c, arg, cmd == KVM_SET_IRQCHIP) : -ENXIO_;
	case KVM_CREATE_PIT:
		return pit_create(vm, c, KVM_PIT_SPEAKER_DUMMY);
	case KVM_CREATE_PIT2: {
		struct {
			u32 flags, pad[15];
		} cfg;
		if (uc_copy(&cfg, (const void *)arg, sizeof cfg) < 0)
			return -EFAULT_;
		return pit_create(vm, c, cfg.flags);
	}
	case KVM_GET_PIT:
	case KVM_GET_PIT2:
		return c && c->has_pit ? pit_get(c, arg, cmd == KVM_GET_PIT2) : -ENXIO_;
	case KVM_SET_PIT:
	case KVM_SET_PIT2:
		return c && c->has_pit ? pit_set(c, arg, cmd == KVM_SET_PIT2) : -ENXIO_;
	case KVM_REINJECT_CONTROL: {
		/* 遅れた分を入れ直すか (pit_reinject)。いつも捨てるので、受けるだけ */
		u8 b[32];
		if (uc_copy(b, (const void *)arg, sizeof b) < 0)
			return -EFAULT_;
		return c && c->has_pit ? 0 : -ENXIO_;
	}
	}
	*handled = 0;
	return 0;
}
