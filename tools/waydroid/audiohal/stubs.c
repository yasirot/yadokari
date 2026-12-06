/*
 * リンクのためだけの bionic の libc.so と libdl.so の代わり (名前と DT_NEEDED を作るだけ。中身は使われない)。
 * 動くときは Android の linker64 が本物を読む (版の無い参照は既定の版 LIBC に結びつく)
 */
#ifdef STUB_LIBC
void __libc_init(void) {}
#else
void *dlopen(void) { return 0; }
void *dlsym(void) { return 0; }
const char *dlerror(void) { return 0; }
#endif
