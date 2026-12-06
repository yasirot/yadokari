/* 中身の無い容量可変の VHDX を作る (vhdxnew.c) */
#ifndef YDK_VHDXNEW_H
#define YDK_VHDXNEW_H
#include <stdint.h>

/* path に size バイト (1MB に切り上げる) の VHDX を作る。もうあれば失敗。失敗なら -1 (GetLastError) */
int vhdx_create(const char *path, uint64_t size);

#endif
