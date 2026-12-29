/* ydk --import / --install (distro.c) */
#ifndef YDK_DISTRO_H
#define YDK_DISTRO_H

/* rootfs の形 */
enum { DISTRO_IMG, DISTRO_DIR, DISTRO_VHDX };
/* 置き場 (フォルダ) に rootfs.img を作って元 (Windows の tar、http(s)://、docker://) を取り込み、ydk.conf に
 * [名前] を足す。gb はイメージの大きさ (疎なファイル)。form が DISTRO_DIR ならイメージの代わりに 置き場\rootfs の
 * フォルダに、DISTRO_VHDX なら容量可変の rootfs.vhdx に展開する。終了コード */
int distro_import(const char *name, const char *dir, const char *src, unsigned gb, int form);
/* 一覧のディストリを入れる。name と dir は NULL なら、ディストリの名前と %LOCALAPPDATA%\ydk\<名前> */
int distro_install(const char *distro, const char *name, const char *dir, unsigned gb, int form);
/* ext4 の空のディスク (.vhdx なら容量可変の VHDX) を作る。終了コード */
int distro_new_disk(const char *path, unsigned gb);
void distro_list_online(void);
unsigned distro_default_gb(void);
/* system.img (sysimg.c)。ensure: 無ければ組み立て、パスを sys に入れて 0。setup: ydk --setup。終了コード。
 * hint: ydkd (名前) を起動するとき、無いか古ければ知らせる */
int sysimg_ensure(char *sys, size_t n);
int sysimg_setup(int force);
void sysimg_hint(const char *name);
/* ydk.exe と同じフォルダのファイルのパス (ydkd.exe、system.img、ydkrdp.exe) */
int beside_exe(const char *file, char *out, size_t n);

#endif
