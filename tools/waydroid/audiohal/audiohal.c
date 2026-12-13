/*
 * Android の音声の HAL (HIDL の IDevicesFactory と IEffectsFactory、4.0) を 64 ビットで動かす入れ物。
 * Waydroid のイメージの /vendor/bin/hw/android.hardware.audio.service は 32 ビットだけで yadokari では動かず、audioserver が
 * HAL を、system_server の AudioService が audioserver を待ち続けて起動が止まる。実装 (/vendor/lib64/hw の *-impl.so)
 * は 64 ビットがあるので、それを読んで hwservicemanager に登録する (元の service.cpp の
 * registerPassthroughServiceImplementation と同じこと)。
 * NDK が無いので、bionic の libc.so と libdl.so だけに頼り、C++ の関数は dlsym で引いて呼ぶ。std::string は libc++ の
 * 短い文字列の形 (先頭のバイトが長さ * 2) で作る。ビルドは build.sh
 */
#include <stddef.h>
#include <stdint.h>

void *dlopen(const char *path, int flags);
void *dlsym(void *h, const char *name);
const char *dlerror(void);
#define RTLD_NOW 2

/* bionic の動的な実行ファイルの初め (crtbegin_dynamic と同じ)。並びの先頭は -1、終わりは 0 */
struct structors {
	void (**preinit)(void);
	void (**init)(void);
	void (**fini)(void);
};
void __libc_init(void *raw_args, void (*onexit)(void), int (*slingshot)(int, char **, char **),
		 const struct structors *s) __attribute__((noreturn));

static int (*logp)(int prio, const char *tag, const char *fmt, ...);
#define LOG(prio, ...) (logp ? logp(prio, "ydk-audiohal", __VA_ARGS__) : 0)
enum { L_INFO = 4, L_ERROR = 6 };

/* libc++ の std::string (24 バイト。短い文字列は先頭のバイトが長さ * 2、続けて中身と NUL) */
struct cxxstr {
	unsigned char b[24];
};

static void mkstr(struct cxxstr *s, const char *v)
{
	size_t n = 0;
	while (v[n] && n < 22)
		n++;
	for (size_t i = 0; i < sizeof s->b; i++)
		s->b[i] = 0;
	s->b[0] = (unsigned char)(n * 2);
	for (size_t i = 0; i < n; i++)
		s->b[1 + i] = (unsigned char)v[i];
}

/* impl を読み、HIDL_FETCH_<iface>("default") の実装を registerAsService("default") で登録する。成功なら 0。
 * registerAsService は impl が引き込んだ android.hardware.audio@4.0.so などにあり、ハンドルからの dlsym で引ける */
static int reg(const char *impl, const char *fetch, const char *regsym)
{
	void *h = dlopen(impl, RTLD_NOW);
	if (!h) {
		LOG(L_ERROR, "%s を読めません: %s", impl, dlerror());
		return -1;
	}
	void *(*f)(const char *) = (void *(*)(const char *))dlsym(h, fetch);
	int (*r)(void *, const struct cxxstr *) = (int (*)(void *, const struct cxxstr *))dlsym(h, regsym);
	if (!f || !r) {
		LOG(L_ERROR, "%s に %s か registerAsService がありません", impl, fetch);
		return -1;
	}
	void *obj = f("default");
	if (!obj) {
		LOG(L_ERROR, "%s(\"default\") が NULL", fetch);
		return -1;
	}
	struct cxxstr name;
	mkstr(&name, "default");
	int st = r(obj, &name);
	LOG(st ? L_ERROR : L_INFO, "%s を登録しました (status %d)", fetch, st);
	return st ? -1 : 0;
}

static int main_(int argc, char **argv, char **envp)
{
	(void)argc, (void)argv, (void)envp;
	void *ll = dlopen("liblog.so", RTLD_NOW);
	if (ll)
		logp = (int (*)(int, const char *, const char *, ...))dlsym(ll, "__android_log_print");
	void *hb = dlopen("libhidlbase.so", RTLD_NOW);
	void (*cfg)(size_t, int) = hb ? (void (*)(size_t, int))dlsym(hb, "_ZN7android8hardware22configureRpcThreadpoolEmb") : NULL;
	void (*join)(void) = hb ? (void (*)(void))dlsym(hb, "_ZN7android8hardware17joinRpcThreadpoolEv") : NULL;
	if (!cfg || !join) {
		LOG(L_ERROR, "libhidlbase.so の configureRpcThreadpool / joinRpcThreadpool がありません: %s", dlerror());
		return 1;
	}
	cfg(16, 1);
	int ok = reg("/vendor/lib64/hw/android.hardware.audio@4.0-impl.so", "HIDL_FETCH_IDevicesFactory",
		     "_ZN7android8hardware5audio4V4_015IDevicesFactory17registerAsServiceERKNSt3__112basic_stringIcNS4_11char_"
		     "traitsIcEENS4_9allocatorIcEEEE") == 0;
	/* 音の効果は無くても audioserver は動く */
	reg("/vendor/lib64/hw/android.hardware.audio.effect@4.0-impl.so", "HIDL_FETCH_IEffectsFactory",
	    "_ZN7android8hardware5audio6effect4V4_015IEffectsFactory17registerAsServiceERKNSt3__112basic_stringIcNS5_11char_"
	    "traitsIcEENS5_9allocatorIcEEEE");
	if (!ok)
		return 1;
	join();
	return 0;
}

static void (*pre_arr[])(void) = {(void (*)(void))-1, 0};
static void (*init_arr[])(void) = {(void (*)(void))-1, 0};
static void (*fini_arr[])(void) = {(void (*)(void))-1, 0};

void start_c(void *raw_args)
{
	static const struct structors s = {pre_arr, init_arr, fini_arr};
	__libc_init(raw_args, NULL, main_, &s);
}
