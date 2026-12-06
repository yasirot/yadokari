/*
 * INI の形の設定 (internal/history/usability.md)。ホストの ydk.conf (%USERPROFILE%\.ydk.conf) と、Linux 側の /etc/ydk.conf。
 *
 *   [節]
 *   キー = 値
 *
 * 行の先頭 (空白を除く) が # か ; なら注釈。節とキーの名前は大文字小文字を区別しない。値の前後の空白は取り、
 * "..." で囲んであれば外す。同じキーが2回あれば後のもの。文字は UTF-8 (先頭の BOM は読み飛ばす)。
 */
#ifndef YDK_CONF_H
#define YDK_CONF_H
#include <stddef.h>

/* text (NUL 終端) の [sec] の key の値を out に入れる。見つかれば 1 */
int ini_get(const char *text, const char *sec, const char *key, char *out, size_t n);
/* 節の名前を順に取る。*pos は最初に text を入れておく。無くなれば 0 */
int ini_next_section(const char **pos, char *out, size_t n);
/* 値を真偽にする (true / yes / on / 1、false / no / off / 0)。どれでもなければ def */
int ini_bool(const char *v, int def);

/* --- ホストの ydk.conf (ydk.exe と ydkd serve が読む) --------------------------------------- */
/* ファイルのパス (環境変数 YDK_CONFIG、なければ %USERPROFILE%\.ydk.conf)。読めなかったときも返す */
const char *ydkconf_file(void);
/* 読んだ内容。ファイルが無ければ NULL */
const char *ydkconf_text(void);
/* 値 (UTF-8) */
int ydkconf_get(const char *sec, const char *key, char *out, size_t n);
int ydkconf_bool(const char *sec, const char *key, int def);
/*
 * Windows のパスの値。相対パスは ydk.conf のあるフォルダから。ANSI のコードページにして返す (CreateFileA などに
 * 渡す)。mount が 1 なら "イメージ:/マウント先" の形 (disk) で、パスの部分だけを直す
 */
int ydkconf_path(const char *sec, const char *key, char *out, size_t n, int mount);
/* -n を省いたときの名前 ([ydk] default、なければ "default") */
const char *ydkconf_default_name(void);
/* [sec] があるか */
int ydkconf_has_section(const char *sec);
/* 末尾に [sec] と body ("キー = 値\n" を並べたもの。UTF-8) を書き足す (ydk --import)。もうあれば -1。
 * ファイルは別名に書いてから置き換える。ファイルが無ければ作る */
int ydkconf_add_section(const char *sec, const char *body);
/* [sec] の見出しから次の見出しの前までを消す (ydk --unregister)。ほかの行と注釈は残す */
int ydkconf_remove_section(const char *sec);

#endif
