/*
 * 性能の内訳を取る時刻の印 (internal/perf.md の「測り方」)。-DYDK_TT でビルドしたときだけ入る (ふつうのビルドでは
 * 何もしない)。TT(番号) で TSC の時刻と番号、Windows のスレッドの id をプロセスの中の輪に積み、tt_dump でファイルに
 * 書き出す。ydkd と ydkproc の両方で使い、TSC はコアの間でそろっているので、書き出したものを時刻で並べて合わせる。
 * 書き出す所は環境変数 YDK_TT_DIR (無ければ何もしない)。ydkproc はサンドボックスの中ではファイルを書けないので、
 * 測るときは --no-sandbox。番号の意味は tests/perf/tt-sum.py の表
 */
#ifndef YDK_TT_H
#define YDK_TT_H
#include <stdint.h>

#ifdef YDK_TT
#include <intrin.h>
struct tt_ev {
	uint64_t tsc;
	uint32_t id;
	uint32_t tid;
};
#define TT_N (1u << 21)
extern struct tt_ev *tt_buf;
extern volatile long tt_pos;
static inline void TT(uint32_t id)
{
	if (!tt_buf)
		return;
	long i = _InterlockedIncrement(&tt_pos) - 1;
	if ((unsigned long)i < TT_N) {
		tt_buf[i].tsc = __rdtsc();
		unsigned aux;
		__rdtscp(&aux); /* IA32_TSC_AUX: Windows はプロセッサの番号を入れている */
		tt_buf[i].id = id | ((aux & 0xff) << 24);
		tt_buf[i].tid = (uint32_t)__readgsdword(0x48); /* TEB の ClientId.UniqueThread (GetCurrentThreadId) */
	}
}
void tt_init(const char *who);
void tt_dump(void);
#else
#define TT(id) ((void)0)
#define tt_init(who) ((void)0)
#define tt_dump() ((void)0)
#endif

#endif
