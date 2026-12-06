/*
 * VHDX ([MS-VHDX]) のファイルの形 (vhdx.c が読み書きし、src/ydk/vhdxnew.c が作る)。
 *
 * Copyright © 2026 yasirot and the yadokari contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef YDK_VHDX_FORMAT_H
#define YDK_VHDX_FORMAT_H
#include <windows.h>
#include <stddef.h>
#include <stdint.h>

/* 領域とメタデータの GUID (ファイルの中のバイトの並びは Windows の GUID の構造体と同じ) */
static const GUID __attribute__((unused)) BAT_GUID = {0x2DC27766, 0xF623, 0x4200, {0x9D, 0x64, 0x11, 0x5E, 0x9B, 0xFD, 0x4A, 0x08}};
static const GUID __attribute__((unused)) META_GUID = {0x8B7CA206, 0x4790, 0x4B9A, {0xB8, 0xFE, 0x57, 0x5F, 0x05, 0x0F, 0x88, 0x6E}};
static const GUID __attribute__((unused)) FILE_PARAMS_GUID = {0xCAA16737, 0xFA36, 0x4D43, {0xB3, 0xB6, 0x33, 0xF0, 0xAA, 0x44, 0xE7, 0x6B}};
static const GUID __attribute__((unused)) DISK_SIZE_GUID = {0x2FA54224, 0xCD1B, 0x4876, {0xB2, 0x11, 0x5D, 0xBE, 0xD8, 0x3B, 0xF4, 0xB8}};
static const GUID __attribute__((unused)) LSEC_GUID = {0x8141BF1D, 0xA96F, 0x4709, {0xBA, 0x47, 0xF2, 0x33, 0xA8, 0xFA, 0xAB, 0x5F}};
static const GUID __attribute__((unused)) PSEC_GUID = {0xCDA348C7, 0x445D, 0x4471, {0x9C, 0xC9, 0xE9, 0x88, 0x52, 0x51, 0xC5, 0x56}};
static const GUID __attribute__((unused)) DISK_ID_GUID = {0xBECA12AB, 0xB2E6, 0x4523, {0x93, 0xEF, 0xC3, 0x09, 0xE0, 0x00, 0xC7, 0x46}};
static const GUID __attribute__((unused)) PARENT_GUID = {0xA8D35F2D, 0xB30B, 0x454D, {0xAB, 0xF7, 0xD3, 0xD8, 0x48, 0x34, 0xAB, 0x0C}};
static const GUID __attribute__((unused)) ZERO_GUID;

#pragma pack(push, 1)
struct header {
	uint32_t sig; /* "head" */
	uint32_t checksum;
	uint64_t seq;
	GUID file_write, data_write, log;
	uint16_t log_version, version;
	uint32_t log_length;
	uint64_t log_offset;
	uint8_t reserved[4016];
};
struct region_hdr {
	uint32_t sig; /* "regi" */
	uint32_t checksum;
	uint32_t count;
	uint32_t reserved;
};
struct region_entry {
	GUID guid;
	uint64_t offset;
	uint32_t length;
	uint32_t required;
};
struct meta_hdr {
	uint64_t sig; /* "metadata" */
	uint16_t reserved;
	uint16_t count;
	uint32_t reserved2[5];
};
struct meta_entry {
	GUID item;
	uint32_t offset, length, flags, reserved;
};
struct log_entry {
	uint32_t sig; /* "loge" */
	uint32_t checksum;
	uint32_t length, tail;
	uint64_t seq;
	uint32_t ndesc, reserved;
	GUID log;
	uint64_t flushed, last;
};
struct log_desc {
	uint32_t sig; /* "zero" か "desc" */
	uint32_t trailing; /* desc: 元の 4092..4095。zero: 予約 */
	uint64_t leading;  /* desc: 元の 0..7。zero: 0 にする長さ */
	uint64_t offset;
	uint64_t seq;
};
struct log_data {
	uint32_t sig; /* "data" */
	uint32_t seq_high;
	uint8_t data[4084];
	uint32_t seq_low;
};
#pragma pack(pop)

#define SIG_LOGE 0x65676F6C
#define SIG_ZERO 0x6F72657A
#define SIG_DESC 0x63736564
#define SIG_DATA 0x61746164

/* --- CRC-32C (Castagnoli、反転した多項式 0x82F63B78) --------------------------------------- */
static inline uint32_t crc32c(const void *p, size_t n)
{
	static uint32_t crc_table[256];
	if (!crc_table[1])
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = c & 1 ? (c >> 1) ^ 0x82F63B78 : c >> 1;
			crc_table[i] = c;
		}
	uint32_t c = 0xffffffff;
	for (const uint8_t *b = p; n--; b++)
		c = crc_table[(c ^ *b) & 0xff] ^ (c >> 8);
	return c ^ 0xffffffff;
}

#endif
