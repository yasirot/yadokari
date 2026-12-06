/*
 * 中身の無い容量可変の VHDX を作る (ydk --new-disk と ydk --import --vhdx)。管理者の権限も Hyper-V も使わない。
 *
 * 置き方 (Hyper-V と WSL が作るものと同じ並び): 先頭にファイルの印、64KB と 128KB にヘッダ、192KB と 256KB に領域の表、
 * 1MB からログ (1MB)、2MB からメタデータ (1MB)、3MB から BAT。ブロックは 1MB (WSL と同じ。消した分を細かく返せる)、
 * 論理セクタは 512、物理セクタは 4096。ブロックはまだ無いので、ファイルは BAT の終わりまで (スパースにして BAT は穴)。
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#include <windows.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <stdlib.h>
#include <string.h>
#include "../boot/vhdx-format.h"
#include "vhdxnew.h"

#define KB 1024ull
#define MB (1024ull * 1024)

static int new_guid(GUID *g)
{
	return BCryptGenRandom(NULL, (PUCHAR)g, sizeof *g, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? 0 : -1;
}

static void meta_item(uint8_t *meta, int k, const GUID *g, uint32_t off, uint32_t len, uint32_t flags)
{
	struct meta_entry *e = (struct meta_entry *)(meta + sizeof(struct meta_hdr)) + k;
	e->item = *g;
	e->offset = off;
	e->length = len;
	e->flags = flags;
}

int vhdx_create(const char *path, uint64_t size)
{
	const uint32_t block = (uint32_t)MB, lsec = 512, psec = 4096;
	size = (size + MB - 1) & ~(MB - 1);
	if (!size || size > 64ull * 1024 * 1024 * MB) {
		SetLastError(ERROR_INVALID_PARAMETER);
		return -1;
	}
	uint64_t blocks = size / block, chunk = (1ull << 23) * lsec / block;
	uint64_t nbat = blocks + (blocks - 1) / chunk;
	uint64_t log_off = MB, meta_off = 2 * MB, bat_off = 3 * MB, bat_len = (nbat * 8 + MB - 1) & ~(MB - 1);
	uint8_t *buf = calloc(1, 3 * MB); /* 先頭からメタデータの終わりまで (ログは 0) */
	if (!buf) {
		SetLastError(ERROR_NOT_ENOUGH_MEMORY);
		return -1;
	}
	memcpy(buf, "vhdxfile", 8);
	memcpy(buf + 8, L"yadokari", sizeof L"yadokari");

	struct header h = {0};
	h.sig = 0x64616568; /* "head" */
	h.version = 1;
	h.log_length = (uint32_t)MB;
	h.log_offset = log_off;
	if (new_guid(&h.file_write) < 0 || new_guid(&h.data_write) < 0) {
		free(buf);
		return -1;
	}
	for (int i = 0; i < 2; i++) {
		h.seq = (uint64_t)i + 1;
		h.checksum = 0;
		h.checksum = crc32c(&h, sizeof h);
		memcpy(buf + (uint64_t)(i + 1) * 64 * KB, &h, sizeof h);
	}

	uint8_t *rt = buf + 192 * KB;
	struct region_hdr *rh = (struct region_hdr *)rt;
	struct region_entry *re = (struct region_entry *)(rh + 1);
	rh->sig = 0x69676572; /* "regi" */
	rh->count = 2;
	re[0] = (struct region_entry){BAT_GUID, bat_off, (uint32_t)bat_len, 1};
	re[1] = (struct region_entry){META_GUID, meta_off, (uint32_t)MB, 1};
	rh->checksum = crc32c(rt, 64 * KB);
	memcpy(buf + 256 * KB, rt, 64 * KB);

	/* メタデータの項目 (値は 64KB から)。flags: 1 は利用者のもの、2 は仮想ディスクのもの、4 は必須 */
	uint8_t *meta = buf + meta_off;
	struct meta_hdr *mh = (struct meta_hdr *)meta;
	memcpy(&mh->sig, "metadata", 8);
	mh->count = 5;
	uint8_t *val = meta + 64 * KB;
	GUID disk_id;
	if (new_guid(&disk_id) < 0) {
		free(buf);
		return -1;
	}
	memcpy(val, &block, 4); /* ブロックの大きさ。続く 4 バイトの印 (割り当てたまま、親あり) は 0 */
	memcpy(val + 8, &size, 8);
	memcpy(val + 16, &lsec, 4);
	memcpy(val + 20, &psec, 4);
	memcpy(val + 24, &disk_id, 16);
	meta_item(meta, 0, &FILE_PARAMS_GUID, 64 * KB, 8, 4);
	meta_item(meta, 1, &DISK_SIZE_GUID, 64 * KB + 8, 8, 6);
	meta_item(meta, 2, &LSEC_GUID, 64 * KB + 16, 4, 6);
	meta_item(meta, 3, &PSEC_GUID, 64 * KB + 20, 4, 6);
	meta_item(meta, 4, &DISK_ID_GUID, 64 * KB + 24, 16, 6);

	HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
	if (f == INVALID_HANDLE_VALUE) {
		free(buf);
		return -1;
	}
	DWORD n;
	FILE_SET_SPARSE_BUFFER sb = {TRUE};
	DeviceIoControl(f, FSCTL_SET_SPARSE, &sb, sizeof sb, NULL, 0, &n, NULL);
	LARGE_INTEGER end;
	end.QuadPart = (LONGLONG)(bat_off + bat_len);
	int ok = WriteFile(f, buf, (DWORD)(3 * MB), &n, NULL) && n == 3 * MB && SetFilePointerEx(f, end, NULL, FILE_BEGIN) &&
		 SetEndOfFile(f) && FlushFileBuffers(f);
	DWORD err = GetLastError();
	CloseHandle(f);
	free(buf);
	if (!ok) {
		DeleteFileA(path);
		SetLastError(err);
		return -1;
	}
	return 0;
}
