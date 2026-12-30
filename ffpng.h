// Copyright (c) 2026 Peter Fors
// SPDX-License-Identifier: MIT

#ifndef FFPNG_H_INCLUDED
#define FFPNG_H_INCLUDED

#include <stdint.h>
#include <stddef.h>

// Decoded image. `pixels` is 8-bit, width*height*channels bytes, EXPAND|STRIP_16
// semantics (palette to RGB, sub-8-bit gray to 8-bit, tRNS to alpha, 16-bit
// truncated to high byte). channels: 1=gray 2=gray+a 3=rgb 4=rgba.
struct ffpng_image {
	uint8_t *pixels;
	uint32_t width;
	uint32_t height;
	uint8_t channels;
};

struct ffpng_info {
	size_t pixel_size;
	size_t buffer_size;
	uint32_t width;
	uint32_t height;
	uint8_t channels;
};

// Reports the packed pixel bytes and required writable capacity for this PNG.
// Reads chunk metadata without allocating, inflating or checking IDAT CRCs.
// Returns zero on success. A successful query does not guarantee a valid stream.
int ffpng_get_size(uint8_t *data, size_t len, struct ffpng_info *info);

// Decodes into caller-owned storage disjoint from the input. Supply at least
// buffer_size bytes. The first pixel_size bytes hold the packed image on success.
// Returns zero on success. Insufficient capacity leaves the buffer untouched.
// Other decode failures can leave partial data. Never pass this buffer to ffpng_free.
int ffpng_decode_into(uint8_t *data, size_t len, uint8_t *pixels, size_t capacity);

// Decodes a complete PNG from memory. Concurrent calls are safe. Returns 0 on
// success; on success the caller owns `out->pixels` and frees it with ffpng_free.
int ffpng_decode(uint8_t *data, size_t len, struct ffpng_image *out);

void ffpng_free(struct ffpng_image *img);

// Releases the calling thread's decode scratch cache. Call before terminating
// short-lived worker threads; stable worker pools can retain it for reuse.
void ffpng_free_thread_cache(void);

#endif

#if defined(FFPNG_IMPLEMENTATION) && !defined(FFPNG_IMPLEMENTATION_INCLUDED)
#define FFPNG_IMPLEMENTATION_INCLUDED

#include <stdlib.h>
#include <string.h>
#include <immintrin.h>

#if defined(FFPNG_MALLOC) || defined(FFPNG_REALLOC) || defined(FFPNG_FREE)
#if !defined(FFPNG_MALLOC) || !defined(FFPNG_REALLOC) || !defined(FFPNG_FREE)
#error "FFPNG_MALLOC, FFPNG_REALLOC, and FFPNG_FREE must be defined together"
#endif
#else
#define FFPNG_MALLOC(size) malloc(size)
#define FFPNG_REALLOC(ptr, size) realloc(ptr, size)
#define FFPNG_FREE(ptr) free(ptr)
#endif

// [=]===^=[ types ]===========================================================[=]

struct ffpng__bitreader {
	uint8_t *in;
	uint8_t *end;
	uint64_t bitbuf;
	uint32_t bitcnt;
};

#define FFPNG__FAST_BITS 9
#define FFPNG__FAST12_BITS 12
#define FFPNG__SMALL_FAST_BITS 8
#if 0
// NOTE(peter): Enable only to compare the previous inflater on Zen 4 before ejecting it.
#define FFPNG__TEST_ZEN4_INFLATER 1
#endif
#ifndef FFPNG__TEST_ZEN4_INFLATER
#define FFPNG__TEST_ZEN4_INFLATER 0
#endif
#if FFPNG__TEST_ZEN4_INFLATER
#define FFPNG__COMB_EOB 0x80000000u
#define FFPNG__COMB_LIT 0x0800u
#else
#define FFPNG__COMB_EOB 0x0040u
#define FFPNG__COMB_PREFIX 0x0200u
#define FFPNG__COMB_LIT 0x0400u
#endif

struct ffpng__step {
	uint32_t value;
	uint8_t shift;
	uint8_t literals;
	uint8_t bytes;
	uint8_t reserved;
};

struct ffpng__whole {
	uint8_t controls[1 << FFPNG__FAST12_BITS];
	struct ffpng__step steps[1 << FFPNG__FAST12_BITS];
	uint32_t count[12];
	uint32_t entry[12][22];
};

union ffpng__tables {
	uint32_t comb[2][1 << FFPNG__FAST12_BITS];
	struct ffpng__whole whole;
};

struct ffpng__huff {
	uint16_t fast[1 << FFPNG__FAST_BITS];
	uint32_t *comb;
	uint32_t dist_comb[1 << FFPNG__FAST_BITS];
	uint16_t firstcode[16];
	int32_t maxcode[17];
	uint16_t firstsymbol[16];
	uint8_t size[288];
	uint16_t value[288];
};

struct ffpng__small_huff {
	uint16_t fast[1 << FFPNG__SMALL_FAST_BITS];
	uint16_t slow[288];
	uint16_t firstcode[16];
	int32_t maxcode[17];
	uint16_t firstsymbol[16];
};

struct ffpng__small_cl_huff {
	uint8_t fast[128];
};

// Rows beyond the DEFLATE window are safe to mutate and consume while still resident in L2.
#define FFPNG__INFLATE_WINDOW 32768

// 128 KB amortizes comb-table reloads; 8 KB regressed moderate inflate-bound images.
#define FFPNG__STREAM_CHUNK (128 * 1024)

// Streaming wins beyond LLC capacity; below 16 MB the L3 reread is cheaper and interleaving costs about 0.3%.
#define FFPNG__STREAM_MIN (16u << 20)

struct ffpng__sink {
	uint8_t *raw;
	uint8_t *pixels;
	uint8_t *prev;
	uint8_t *plte;
	uint8_t *trns;
	uint32_t *pal32;
	size_t stride;
	size_t row_bytes;
	uint32_t crow;
	uint32_t height;
	uint32_t width;
	uint32_t bpp;
	uint32_t bd;
	uint32_t out_ch;
	uint32_t eff_trns;
	int32_t ct;
};

// [=]===^=[ globals ]=========================================================[=]

static uint16_t ffpng__length_base[29] = {
	3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};

static uint8_t ffpng__length_extra[29] = {
	0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

static uint16_t ffpng__dist_base[30] = {
	1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};

static uint8_t ffpng__dist_extra[30] = {
	0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

static uint8_t ffpng__reverse[256] = {
	0, 128, 64, 192, 32, 160, 96, 224, 16, 144, 80, 208, 48, 176, 112, 240,
	8, 136, 72, 200, 40, 168, 104, 232, 24, 152, 88, 216, 56, 184, 120, 248,
	4, 132, 68, 196, 36, 164, 100, 228, 20, 148, 84, 212, 52, 180, 116, 244,
	12, 140, 76, 204, 44, 172, 108, 236, 28, 156, 92, 220, 60, 188, 124, 252,
	2, 130, 66, 194, 34, 162, 98, 226, 18, 146, 82, 210, 50, 178, 114, 242,
	10, 138, 74, 202, 42, 170, 106, 234, 26, 154, 90, 218, 58, 186, 122, 250,
	6, 134, 70, 198, 38, 166, 102, 230, 22, 150, 86, 214, 54, 182, 118, 246,
	14, 142, 78, 206, 46, 174, 110, 238, 30, 158, 94, 222, 62, 190, 126, 254,
	1, 129, 65, 193, 33, 161, 97, 225, 17, 145, 81, 209, 49, 177, 113, 241,
	9, 137, 73, 201, 41, 169, 105, 233, 25, 153, 89, 217, 57, 185, 121, 249,
	5, 133, 69, 197, 37, 165, 101, 229, 21, 149, 85, 213, 53, 181, 117, 245,
	13, 141, 77, 205, 45, 173, 109, 237, 29, 157, 93, 221, 61, 189, 125, 253,
	3, 131, 67, 195, 35, 163, 99, 227, 19, 147, 83, 211, 51, 179, 115, 243,
	11, 139, 75, 203, 43, 171, 107, 235, 27, 155, 91, 219, 59, 187, 123, 251,
	7, 135, 71, 199, 39, 167, 103, 231, 23, 151, 87, 215, 55, 183, 119, 247,
	15, 143, 79, 207, 47, 175, 111, 239, 31, 159, 95, 223, 63, 191, 127, 255
};

static uint8_t ffpng__clcidx[19] = {
	16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

static uint8_t ffpng__a7_xorig[7] = { 0, 4, 0, 2, 0, 1, 0 };
static uint8_t ffpng__a7_yorig[7] = { 0, 0, 4, 0, 2, 0, 1 };
static uint8_t ffpng__a7_xstep[7] = { 8, 8, 4, 4, 2, 2, 1 };
static uint8_t ffpng__a7_ystep[7] = { 8, 8, 8, 4, 4, 2, 2 };

static uint32_t ffpng__crc_table[256] = {
	0x00000000u, 0x77073096u, 0xee0e612cu, 0x990951bau, 0x076dc419u, 0x706af48fu, 0xe963a535u, 0x9e6495a3u,
	0x0edb8832u, 0x79dcb8a4u, 0xe0d5e91eu, 0x97d2d988u, 0x09b64c2bu, 0x7eb17cbdu, 0xe7b82d07u, 0x90bf1d91u,
	0x1db71064u, 0x6ab020f2u, 0xf3b97148u, 0x84be41deu, 0x1adad47du, 0x6ddde4ebu, 0xf4d4b551u, 0x83d385c7u,
	0x136c9856u, 0x646ba8c0u, 0xfd62f97au, 0x8a65c9ecu, 0x14015c4fu, 0x63066cd9u, 0xfa0f3d63u, 0x8d080df5u,
	0x3b6e20c8u, 0x4c69105eu, 0xd56041e4u, 0xa2677172u, 0x3c03e4d1u, 0x4b04d447u, 0xd20d85fdu, 0xa50ab56bu,
	0x35b5a8fau, 0x42b2986cu, 0xdbbbc9d6u, 0xacbcf940u, 0x32d86ce3u, 0x45df5c75u, 0xdcd60dcfu, 0xabd13d59u,
	0x26d930acu, 0x51de003au, 0xc8d75180u, 0xbfd06116u, 0x21b4f4b5u, 0x56b3c423u, 0xcfba9599u, 0xb8bda50fu,
	0x2802b89eu, 0x5f058808u, 0xc60cd9b2u, 0xb10be924u, 0x2f6f7c87u, 0x58684c11u, 0xc1611dabu, 0xb6662d3du,
	0x76dc4190u, 0x01db7106u, 0x98d220bcu, 0xefd5102au, 0x71b18589u, 0x06b6b51fu, 0x9fbfe4a5u, 0xe8b8d433u,
	0x7807c9a2u, 0x0f00f934u, 0x9609a88eu, 0xe10e9818u, 0x7f6a0dbbu, 0x086d3d2du, 0x91646c97u, 0xe6635c01u,
	0x6b6b51f4u, 0x1c6c6162u, 0x856530d8u, 0xf262004eu, 0x6c0695edu, 0x1b01a57bu, 0x8208f4c1u, 0xf50fc457u,
	0x65b0d9c6u, 0x12b7e950u, 0x8bbeb8eau, 0xfcb9887cu, 0x62dd1ddfu, 0x15da2d49u, 0x8cd37cf3u, 0xfbd44c65u,
	0x4db26158u, 0x3ab551ceu, 0xa3bc0074u, 0xd4bb30e2u, 0x4adfa541u, 0x3dd895d7u, 0xa4d1c46du, 0xd3d6f4fbu,
	0x4369e96au, 0x346ed9fcu, 0xad678846u, 0xda60b8d0u, 0x44042d73u, 0x33031de5u, 0xaa0a4c5fu, 0xdd0d7cc9u,
	0x5005713cu, 0x270241aau, 0xbe0b1010u, 0xc90c2086u, 0x5768b525u, 0x206f85b3u, 0xb966d409u, 0xce61e49fu,
	0x5edef90eu, 0x29d9c998u, 0xb0d09822u, 0xc7d7a8b4u, 0x59b33d17u, 0x2eb40d81u, 0xb7bd5c3bu, 0xc0ba6cadu,
	0xedb88320u, 0x9abfb3b6u, 0x03b6e20cu, 0x74b1d29au, 0xead54739u, 0x9dd277afu, 0x04db2615u, 0x73dc1683u,
	0xe3630b12u, 0x94643b84u, 0x0d6d6a3eu, 0x7a6a5aa8u, 0xe40ecf0bu, 0x9309ff9du, 0x0a00ae27u, 0x7d079eb1u,
	0xf00f9344u, 0x8708a3d2u, 0x1e01f268u, 0x6906c2feu, 0xf762575du, 0x806567cbu, 0x196c3671u, 0x6e6b06e7u,
	0xfed41b76u, 0x89d32be0u, 0x10da7a5au, 0x67dd4accu, 0xf9b9df6fu, 0x8ebeeff9u, 0x17b7be43u, 0x60b08ed5u,
	0xd6d6a3e8u, 0xa1d1937eu, 0x38d8c2c4u, 0x4fdff252u, 0xd1bb67f1u, 0xa6bc5767u, 0x3fb506ddu, 0x48b2364bu,
	0xd80d2bdau, 0xaf0a1b4cu, 0x36034af6u, 0x41047a60u, 0xdf60efc3u, 0xa867df55u, 0x316e8eefu, 0x4669be79u,
	0xcb61b38cu, 0xbc66831au, 0x256fd2a0u, 0x5268e236u, 0xcc0c7795u, 0xbb0b4703u, 0x220216b9u, 0x5505262fu,
	0xc5ba3bbeu, 0xb2bd0b28u, 0x2bb45a92u, 0x5cb36a04u, 0xc2d7ffa7u, 0xb5d0cf31u, 0x2cd99e8bu, 0x5bdeae1du,
	0x9b64c2b0u, 0xec63f226u, 0x756aa39cu, 0x026d930au, 0x9c0906a9u, 0xeb0e363fu, 0x72076785u, 0x05005713u,
	0x95bf4a82u, 0xe2b87a14u, 0x7bb12baeu, 0x0cb61b38u, 0x92d28e9bu, 0xe5d5be0du, 0x7cdcefb7u, 0x0bdbdf21u,
	0x86d3d2d4u, 0xf1d4e242u, 0x68ddb3f8u, 0x1fda836eu, 0x81be16cdu, 0xf6b9265bu, 0x6fb077e1u, 0x18b74777u,
	0x88085ae6u, 0xff0f6a70u, 0x66063bcau, 0x11010b5cu, 0x8f659effu, 0xf862ae69u, 0x616bffd3u, 0x166ccf45u,
	0xa00ae278u, 0xd70dd2eeu, 0x4e048354u, 0x3903b3c2u, 0xa7672661u, 0xd06016f7u, 0x4969474du, 0x3e6e77dbu,
	0xaed16a4au, 0xd9d65adcu, 0x40df0b66u, 0x37d83bf0u, 0xa9bcae53u, 0xdebb9ec5u, 0x47b2cf7fu, 0x30b5ffe9u,
	0xbdbdf21cu, 0xcabac28au, 0x53b39330u, 0x24b4a3a6u, 0xbad03605u, 0xcdd70693u, 0x54de5729u, 0x23d967bfu,
	0xb3667a2eu, 0xc4614ab8u, 0x5d681b02u, 0x2a6f2b94u, 0xb40bbe37u, 0xc30c8ea1u, 0x5a05df1bu, 0x2d02ef8du
};

// Reuse avoids page faults above this threshold; smaller fixed-address buffers regress through 4K aliasing.
#define FFPNG__RAW_REUSE_MIN (256 * 1024)
// 4 KB is the measured Zen 5 crossover where combined-table construction repays its fixed cost.
#define FFPNG__BIG_MIN 4096
// Padding makes unconditional vector stores safe; slop is overwritten before it can become output.
#define FFPNG__COPY_PAD 32
static _Thread_local uint8_t *ffpng__raw_scratch;
static _Thread_local size_t ffpng__raw_scratch_cap;

static uint8_t ffpng__repeat_shuffle[6][32] = {
	{ 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1 },
	{ 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1 },
	{ 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3 },
	{ 0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0, 1 },
	{ 0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5, 0, 1 },
	{ 0, 1, 2, 3, 4, 5, 6, 0, 1, 2, 3, 4, 5, 6, 0, 1, 2, 3, 4, 5, 6, 0, 1, 2, 3, 4, 5, 6, 0, 1, 2, 3 }
};

static uint8_t ffpng__repeat_step[6] = { 32, 30, 32, 30, 30, 28 };

// [=]===^=[ ffpng__raw_grow ]========================================================[=]
static uint8_t *ffpng__raw_grow(size_t n) {
	if(n > ffpng__raw_scratch_cap) {
		FFPNG_FREE(ffpng__raw_scratch);
		ffpng__raw_scratch = FFPNG_MALLOC(n + FFPNG__COPY_PAD);
		ffpng__raw_scratch_cap = ffpng__raw_scratch ? n : 0;
	}
	return ffpng__raw_scratch;
}

// [=]===^=[ ffpng__crc_bytes ]=======================================================[=]
static uint32_t ffpng__crc_bytes(uint32_t c, uint8_t *buf, size_t len) {
	while(len--) {
		c = ffpng__crc_table[(c ^ *buf++) & 0xff] ^ (c >> 8);
	}
	return c;
}

// [=]===^=[ ffpng__crc32_calc ]======================================================[=]
static uint32_t ffpng__crc32_calc(uint8_t *buf, size_t len) {
	if(len < 16) {
		return ffpng__crc_bytes(0xffffffffu, buf, len) ^ 0xffffffffu;
	}
	size_t bulk = len & ~(size_t)15;
	__m128i k34 = _mm_set_epi64x(0xccaa009eLL, 0x1751997d0LL);
	__m128i x1;
	if(bulk >= 64) {
		__m128i k12 = _mm_set_epi64x(0x1c6e41596LL, 0x154442bd4LL);
		x1 = _mm_xor_si128(_mm_loadu_si128((__m128i *)buf), _mm_cvtsi32_si128((int)0xffffffffu));
		__m128i x2 = _mm_loadu_si128((__m128i *)(buf + 16));
		__m128i x3 = _mm_loadu_si128((__m128i *)(buf + 32));
		__m128i x4 = _mm_loadu_si128((__m128i *)(buf + 48));
		size_t o = 64;
		for(; o + 64 <= bulk; o += 64) {
			__m128i x5 = _mm_clmulepi64_si128(x1, k12, 0x00);
			x1 = _mm_clmulepi64_si128(x1, k12, 0x11);
			x1 = _mm_xor_si128(_mm_xor_si128(x1, _mm_loadu_si128((__m128i *)(buf + o))), x5);
			x5 = _mm_clmulepi64_si128(x2, k12, 0x00);
			x2 = _mm_clmulepi64_si128(x2, k12, 0x11);
			x2 = _mm_xor_si128(_mm_xor_si128(x2, _mm_loadu_si128((__m128i *)(buf + o + 16))), x5);
			x5 = _mm_clmulepi64_si128(x3, k12, 0x00);
			x3 = _mm_clmulepi64_si128(x3, k12, 0x11);
			x3 = _mm_xor_si128(_mm_xor_si128(x3, _mm_loadu_si128((__m128i *)(buf + o + 32))), x5);
			x5 = _mm_clmulepi64_si128(x4, k12, 0x00);
			x4 = _mm_clmulepi64_si128(x4, k12, 0x11);
			x4 = _mm_xor_si128(_mm_xor_si128(x4, _mm_loadu_si128((__m128i *)(buf + o + 48))), x5);
		}
		__m128i fold48 = _mm_set_epi64x(0x174359406LL, 0x3db1ecdcLL);
		__m128i fold32 = _mm_set_epi64x(0x15a546366LL, 0xf1da05aaLL);
		x1 = _mm_xor_si128(_mm_clmulepi64_si128(x1, fold48, 0x00), _mm_clmulepi64_si128(x1, fold48, 0x11));
		x2 = _mm_xor_si128(_mm_clmulepi64_si128(x2, fold32, 0x00), _mm_clmulepi64_si128(x2, fold32, 0x11));
		x3 = _mm_xor_si128(_mm_clmulepi64_si128(x3, k34, 0x00), _mm_clmulepi64_si128(x3, k34, 0x11));
		x1 = _mm_xor_si128(_mm_xor_si128(x1, x2), _mm_xor_si128(x3, x4));

		for(; o < bulk; o += 16) {
			__m128i x5 = _mm_clmulepi64_si128(x1, k34, 0x00);
			x1 = _mm_clmulepi64_si128(x1, k34, 0x11);
			x1 = _mm_xor_si128(_mm_xor_si128(x1, _mm_loadu_si128((__m128i *)(buf + o))), x5);
		}
	} else {
		x1 = _mm_xor_si128(_mm_loadu_si128((__m128i *)buf), _mm_cvtsi32_si128((int)0xffffffffu));
		for(size_t o = 16; o < bulk; o += 16) {
			__m128i x5 = _mm_clmulepi64_si128(x1, k34, 0x00);
			x1 = _mm_clmulepi64_si128(x1, k34, 0x11);
			x1 = _mm_xor_si128(_mm_xor_si128(x1, _mm_loadu_si128((__m128i *)(buf + o))), x5);
		}
	}

	// Reflected 128 -> 32 reduction (verified against the bit-serial CRC).
	__m128i k50 = _mm_set_epi64x(0, 0x163cd6124LL);
	__m128i poly = _mm_set_epi64x(0x1f7011641LL, 0x1db710641LL);	// [mu : P]
	__m128i m32 = _mm_set_epi32(0, (int)0xffffffff, 0, (int)0xffffffff);
	__m128i x2 = _mm_clmulepi64_si128(x1, k34, 0x10);
	x1 = _mm_xor_si128(_mm_srli_si128(x1, 8), x2);
	x2 = _mm_srli_si128(x1, 4);
	x1 = _mm_and_si128(x1, m32);
	x1 = _mm_clmulepi64_si128(x1, k50, 0x00);
	x1 = _mm_xor_si128(x1, x2);
	x2 = _mm_and_si128(x1, m32);
	x2 = _mm_clmulepi64_si128(x2, poly, 0x10);
	x2 = _mm_and_si128(x2, m32);
	x2 = _mm_clmulepi64_si128(x2, poly, 0x00);
	x1 = _mm_xor_si128(x1, x2);

	uint32_t crc = (uint32_t)_mm_extract_epi32(x1, 1);
	return ffpng__crc_bytes(crc, buf + bulk, len - bulk) ^ 0xffffffffu;
}

// [=]===^=[ ffpng__refill ]==========================================================[=]
static inline void ffpng__refill(struct ffpng__bitreader *b) {
	if(b->in + 8 <= b->end) {
		uint64_t chunk;
		memcpy(&chunk, b->in, 8);
		b->bitbuf |= chunk << b->bitcnt;
		uint32_t adv = (63 - b->bitcnt) >> 3;
		b->in += adv;
		b->bitcnt += adv << 3;

	} else {
		while(b->bitcnt <= 56 && b->in < b->end) {
			b->bitbuf |= (uint64_t)*b->in++ << b->bitcnt;
			b->bitcnt += 8;
		}
	}
}

// [=]===^=[ ffpng__getbits ]=========================================================[=]
static inline uint32_t ffpng__getbits(struct ffpng__bitreader *b, uint32_t n) {
	if(b->bitcnt < n) {
		ffpng__refill(b);
	}
	uint32_t v = (uint32_t)(b->bitbuf & (((uint64_t)1 << n) - 1));
	b->bitbuf >>= n;
	b->bitcnt -= n;
	return v;
}

// [=]===^=[ ffpng__bit_reverse16 ]===================================================[=]
static inline uint32_t ffpng__bit_reverse16(uint32_t v, uint32_t bits) {
	return ((ffpng__reverse[v & 255] << 8) | ffpng__reverse[v >> 8]) >> (16 - bits);

}

// [=]===^=[ ffpng__huff_build_tables ]===============================================[=]
// mode is 0 for literal, 1 for combined literal, 2 for combined distance, and 3 for packed distance.
__attribute__((always_inline))
static inline int32_t ffpng__huff_build_tables(struct ffpng__huff *h, uint8_t *lengths, uint32_t num, uint32_t mode, uint32_t *pairs, struct ffpng__whole *offsets) {
	uint32_t sizes[17] = { 0 };
	uint32_t next_code[16];

	if(mode != 1) {
		memset(h->fast, 0, sizeof(h->fast));
	}
	if(mode == 2) {
		memset(h->dist_comb, 0, sizeof(h->dist_comb));
	}
	uint32_t i = 0;
	if(mode == 1) {
		uint32_t sizes_alt[17] = { 0 };
		for(; i + 1 < num; i += 2) {
			sizes[lengths[i]]++;
			sizes_alt[lengths[i + 1]]++;
		}
		if(i < num) {
			sizes[lengths[i]]++;
		}
		for(i = 0; i < 17; ++i) {
			sizes[i] += sizes_alt[i];
		}

	} else {
		uint32_t sizes_alt[17] = { 0 };
		uint32_t sizes_alt2[17] = { 0 };
		uint32_t sizes_alt3[17] = { 0 };
		for(; i + 3 < num; i += 4) {
			sizes[lengths[i]]++;
			sizes_alt[lengths[i + 1]]++;
			sizes_alt2[lengths[i + 2]]++;
			sizes_alt3[lengths[i + 3]]++;
		}
		for(; i < num; ++i) {
			sizes[lengths[i]]++;
		}
		for(i = 0; i < 17; ++i) {
			sizes[i] += sizes_alt[i] + sizes_alt2[i] + sizes_alt3[i];
		}
	}
	sizes[0] = 0;
	for(uint32_t i = 1; i < 16; ++i) {
		if(sizes[i] > (1u << i)) {
			return -1;
		}
	}

	uint32_t code = 0, k = 0;
	for(uint32_t i = 1; i < 16; ++i) {
		next_code[i] = code;
		h->firstcode[i] = (uint16_t)code;
		h->firstsymbol[i] = (uint16_t)k;
		code += sizes[i];
		if(sizes[i] && code - 1 >= (1u << i)) {
			return -1;
		}
		h->maxcode[i] = (int32_t)(code << (16 - i));
		code <<= 1;
		k += sizes[i];
	}
	h->maxcode[16] = 0x10000;

	if(mode != 1) {
		for(uint32_t i = 0; i < num; ++i) {
			uint32_t s = lengths[i];
			if(s) {
				uint32_t cw = next_code[s]++;
				uint32_t key = ffpng__bit_reverse16(cw, s);

#if !FFPNG__TEST_ZEN4_INFLATER
				if(offsets && i >= 8 && i < 30 && s < 12) {
					offsets->entry[s][offsets->count[s]++] = ((uint32_t)ffpng__dist_base[i] << 16) | (key << 5) | ffpng__dist_extra[i];

				}
#endif
				if(s > FFPNG__FAST_BITS) {
					uint32_t c = cw - h->firstcode[s] + h->firstsymbol[s];
					h->size[c] = (uint8_t)s;
					h->value[c] = (uint16_t)i;

				} else {
					uint32_t j = key;
					uint16_t fast_entry;
					if(mode == 3) {
						fast_entry = (uint16_t)(s | ((uint32_t)ffpng__dist_extra[i] << 4) | (i << 8));

					} else {
						fast_entry = (uint16_t)((s << 9) | i);
					}
					if(mode == 2 && i < 30) {
						uint32_t dist_entry;
#if FFPNG__TEST_ZEN4_INFLATER
						dist_entry = s | ((uint32_t)ffpng__dist_extra[i] << 4) | ((uint32_t)ffpng__dist_base[i] << 8);
#else
						dist_entry = (s + ffpng__dist_extra[i]) | (s << 8) | ((uint32_t)ffpng__dist_base[i] << 16);
#endif
						while(j < (1u << FFPNG__FAST_BITS)) {
							h->fast[j] = fast_entry;
							h->dist_comb[j] = dist_entry;
							j += 1u << s;
						}

					} else {
						while(j < (1u << FFPNG__FAST_BITS)) {
							h->fast[j] = fast_entry;
							j += 1u << s;
						}
					}
				}
			}
		}
	}

	// Table doubling is about 7x cheaper than strided scatter plus a full fusion scan while producing the same extensions.
	if(mode == 1) {
		uint16_t *sorted = h->value;
		uint16_t codes[288];
		uint32_t offset[16];
		uint32_t fill[16];
		uint32_t lit_sizes[16];
		offset[0] = k; // NOTE(peter): Bucket zero starts after all active symbols so the final scatter can include absent length codes.

		for(uint32_t len = 1; len < 16; ++len) {
			offset[len] = h->firstsymbol[len];

		}

		memcpy(fill, offset, sizeof(fill));

		for(uint32_t i = 0; i < 256; i += 32) {
			__m256i group = _mm256_loadu_si256((__m256i *)(lengths + i));
			uint32_t mask = _mm256_movemask_epi8(_mm256_cmpgt_epi8(group, _mm256_setzero_si256()));

			while(mask) {
				uint32_t sym = i + _tzcnt_u32(mask);
				sorted[fill[lengths[sym]]++] = sym;
				mask &= mask - 1;

			}
		}

		for(uint32_t len = 0; len < 16; ++len) {
			lit_sizes[len] = fill[len] - offset[len];

		}

		for(uint32_t i = 256; i < num; ++i) {
			sorted[fill[lengths[i]]++] = i;

		}

		if(!pairs) {
			for(uint32_t len = FFPNG__FAST12_BITS + 1; len < 16; ++len) {
				memset(h->size + offset[len], len, sizes[len]);

			}
		}

		uint32_t pair_start[FFPNG__FAST12_BITS + 1];
		uint32_t pair_count = 0;
		uint32_t min_len = 1;

		if(offsets) {
			offsets->controls[0] = 32;
			offsets->controls[1] = 32;
			offsets->steps[0] = (struct ffpng__step){ 0 };
			offsets->steps[1] = (struct ffpng__step){ 0 };

		} else {
			h->comb[0] = 0;
			h->comb[1] = 0; // NOTE(peter): Each doubling initializes the next half from these seeds.

		}

		while(min_len <= FFPNG__FAST12_BITS && !lit_sizes[min_len]) {
			++min_len;

		}

		uint32_t si = 0;

		for(uint32_t len = 1; len <= FFPNG__FAST12_BITS; ++len) {
			uint32_t cw = h->firstcode[len];
			pair_start[len] = pair_count;

			for(uint32_t n = 0; n < sizes[len]; ++n) {
				uint32_t i = sorted[si++];
				uint32_t idx = ffpng__bit_reverse16(cw, len);
				uint32_t centry;
				uint32_t control = 32;

				if(pairs) {
					centry = i < 256 ? (i << 8) | (1u << 6) | len : 0;

				} else if(i < 256) {
					centry = offsets ? (128u << 16) | i : (i << 16) | (1u << 12) | (FFPNG__FAST12_BITS << 8) | len;
					control = len;
					h->fast[i] = len;

				} else if(i == 256) {
					centry = FFPNG__COMB_EOB | len;

				} else if(i - 257 < 29) {
					uint32_t li = i - 257;
#if FFPNG__TEST_ZEN4_INFLATER
					centry = ((uint32_t)ffpng__length_extra[li] << 8) | ((uint32_t)ffpng__length_base[li] << 16) | (li << 25) | len;
#else
					uint32_t base = ffpng__length_base[li] - 3; // NOTE(peter): Biasing 3..258 frees the high byte for a preceding literal.
					centry = (len + ffpng__length_extra[li]) | 0x80u | (FFPNG__FAST_BITS << 8) | (len << 12) | (base << 16);
					control = 32 | (centry & 31); // NOTE(peter): Split matches can start the distance lookup before the length payload arrives.
					h->fast[256 + base] = offsets ? (len << 9) | i : i;
#endif

				} else {
					centry = 0;
				}

				if(offsets) {
					offsets->controls[idx] = control;
					offsets->steps[idx] = (struct ffpng__step){ centry, 31, 1, 1, 0 };

				} else {
					h->comb[idx] = centry;

				}

				codes[i] = (uint16_t)idx;
				++cw;
			}
			// Enumerating actual literal pairs avoids scanning every comb slot.
			for(uint32_t len1 = min_len; len1 < len; ++len1) {
				uint32_t len2 = len - len1;

				if(!lit_sizes[len1] || !sizes[len2]) {
					continue;

				}

				uint32_t end1 = offset[len1] + lit_sizes[len1];
				uint32_t end2 = offset[len2] + lit_sizes[len2];
				for(uint32_t a = offset[len1]; a < end1; ++a) {
					uint32_t sym1 = sorted[a];
					for(uint32_t b = offset[len2]; b < end2; ++b) {
						uint32_t sym2 = sorted[b];
						uint32_t idx = codes[sym1] | ((uint32_t)codes[sym2] << len1);

						if(pairs) {
							h->comb[idx] = (sym2 << 16) | (sym1 << 8) | (2u << 6) | len;

							if(len + min_len <= FFPNG__FAST12_BITS) {
								pairs[pair_count++] = idx | (sym1 << 16) | (sym2 << 24);

							}

						} else if(offsets) {
							offsets->steps[idx] = (struct ffpng__step){ (128u << 16) | sym1 | ((uint32_t)sym2 << 8), 31, 2, 2, 0 };
							offsets->controls[idx] = len;

						} else {
							h->comb[idx] = (2u << 12) | (FFPNG__FAST12_BITS << 8) | ((uint32_t)sym1 << 16) | ((uint32_t)sym2 << 24) | len;

						}
					}
				}

#if !FFPNG__TEST_ZEN4_INFLATER
				if(!pairs && !offsets) {
					uint32_t limit = offset[len2] + sizes[len2];

					for(uint32_t b = end2; b < limit; ++b) {
						uint32_t sym2 = sorted[b];

						if(sym2 >= 257 && sym2 <= 285) {
							uint32_t key = (uint32_t)codes[sym2] << len1;
							uint32_t match = (h->comb[codes[sym2]] + len1 * (1 + (1u << 12))) | FFPNG__COMB_PREFIX;

							for(uint32_t a = offset[len1]; a < end1; ++a) {
								uint32_t sym1 = sorted[a];
								h->comb[key | codes[sym1]] = match | (sym1 << 24);

							}
						}
					}
				}
#endif
			}

			if(pairs) {
				for(uint32_t len1 = min_len; len1 + 2 * min_len <= len; ++len1) {
					uint32_t pair_len = len - len1;
					uint32_t end_pair = pair_start[pair_len + 1];

					for(uint32_t i = pair_start[pair_len]; i < end_pair; ++i) {
						uint32_t pair = pairs[i];
						uint32_t key = (pair & ((1u << FFPNG__FAST12_BITS) - 1)) << len1;
						uint32_t payload = (pair & 0xffff0000u) | (3u << 6) | len;

						for(uint32_t j = 0; j < lit_sizes[len1]; ++j) {
							uint32_t symbol = sorted[offset[len1] + j];
							h->comb[key | codes[symbol]] = payload | (symbol << 8);

						}
					}
				}
			}

#if !FFPNG__TEST_ZEN4_INFLATER
			if(offsets) {
				for(uint32_t li = 0; li < 11 && 257 + li < num; ++li) {
					uint32_t width = lengths[257 + li];
					uint32_t bits = width + ffpng__length_extra[li];

					if(!width || bits >= len) {
						continue;

					}

					uint32_t size = len - bits;
					uint32_t key = codes[257 + li];
					uint32_t bytes = ffpng__length_base[li];

					for(uint32_t j = 0; j < offsets->count[size]; ++j) {
						uint32_t offset = offsets->entry[size][j];
						uint32_t idx = key | (((offset >> 5) & 2047) << bits);
						uint32_t value = len + (offset & 31);
						uint32_t payload = (offset & 0xffff0000u) | ((1u << (offset & 31)) - 1);
						offsets->steps[idx] = (struct ffpng__step){ payload, len, 0, bytes, 0 };
						offsets->controls[idx] = value;

						if(bits != width) {
							offsets->steps[idx | (1u << width)] = (struct ffpng__step){ payload, len, 0, bytes + 1, 0 };
							offsets->controls[idx | (1u << width)] = value;

						}
					}
				}
			}
#endif

			if(len < FFPNG__FAST12_BITS) {
				if(offsets) {
					memcpy(offsets->controls + (1u << len), offsets->controls, 1u << len);
					memcpy(offsets->steps + (1u << len), offsets->steps, (1u << len) * sizeof(offsets->steps[0]));

				} else {
					memcpy(h->comb + (1u << len), h->comb, (1u << len) * sizeof(h->comb[0]));

				}
			}
		}

	}
	return 0;
}

// [=]===^=[ ffpng__huff_build ]======================================================[=]
static int32_t ffpng__huff_build(struct ffpng__huff *h, uint8_t *lengths, uint32_t num, uint32_t mode) {
	return ffpng__huff_build_tables(h, lengths, num, mode, 0, 0);

}

// [=]===^=[ ffpng__small_huff_build ]================================================[=]
static int32_t ffpng__small_huff_build(struct ffpng__small_huff *h, uint8_t *lengths, uint32_t num, uint32_t distance) {
	uint32_t sizes[17] = { 0 };
	uint32_t sizes_alt[17] = { 0 };
	uint32_t sizes_alt2[17] = { 0 };
	uint32_t sizes_alt3[17] = { 0 };
	uint32_t next_code[16];
	uint32_t next_rev[FFPNG__SMALL_FAST_BITS + 1];
	uint32_t i = 0;
	for(; i + 3 < num; i += 4) {
		++sizes[lengths[i]];
		++sizes_alt[lengths[i + 1]];
		++sizes_alt2[lengths[i + 2]];
		++sizes_alt3[lengths[i + 3]];
	}
	for(; i < num; ++i) {
		++sizes[lengths[i]];
	}
	for(i = 0; i < 17; ++i) {
		sizes[i] += sizes_alt[i] + sizes_alt2[i] + sizes_alt3[i];
	}
	sizes[0] = 0;
	for(i = 1; i < 16; ++i) {
		if(sizes[i] > (1u << i)) {
			return -1;
		}
	}

	uint32_t code = 0;
	uint32_t symbols = 0;
	for(i = 1; i < 16; ++i) {
		next_code[i] = code;
		h->firstcode[i] = (uint16_t)code;
		h->firstsymbol[i] = (uint16_t)symbols;
		code += sizes[i];
		if(sizes[i] && code - 1 >= (1u << i)) {
			return -1;
		}
		h->maxcode[i] = (int32_t)(code << (16 - i));
		code <<= 1;
		symbols += sizes[i];
	}
	h->maxcode[16] = 0x10000;
	for(i = 1; i <= FFPNG__SMALL_FAST_BITS; ++i) {
		if(sizes[i]) {
			next_rev[i] = ffpng__bit_reverse16(next_code[i], i);
		}
	}

	memset(h->fast, 0, sizeof(h->fast));
	for(i = 0; i < num; ++i) {
		uint32_t s = lengths[i];
		if(s > FFPNG__SMALL_FAST_BITS) {
			uint32_t idx = next_code[s] - h->firstcode[s] + h->firstsymbol[s];
			h->slow[idx] = (uint16_t)((s << 9) | i);
			++next_code[s];

		} else if(s) {
			uint32_t j = next_rev[s];
			uint16_t entry;
			if(distance) {
				entry = i < 30 ? (uint16_t)(s | ((uint32_t)ffpng__dist_extra[i] << 4) | (i << 8)) : (uint16_t)(s | (i << 8));

			} else {
				entry = (uint16_t)((i << 6) | s);

			}

			while(j < (1u << FFPNG__SMALL_FAST_BITS)) {
				h->fast[j] = entry;
				j += 1u << s;
			}
			uint32_t bit = 1u << (s - 1);
			while(next_rev[s] & bit) {
				next_rev[s] ^= bit;
				bit >>= 1;
			}
			next_rev[s] ^= bit;
		}
	}
	return 0;
}

// [=]===^=[ ffpng__small_cl_huff_build ]=============================================[=]
static int32_t ffpng__small_cl_huff_build(struct ffpng__small_cl_huff *h, uint8_t *lengths) {
	uint32_t sizes[8] = { 0 };
	uint32_t next_code[8];

	for(uint32_t i = 0; i < 19; ++i) {
		++sizes[lengths[i]];
	}
	sizes[0] = 0;
	uint32_t code = 0;
	for(uint32_t i = 1; i < 8; ++i) {
		if(sizes[i] > (1u << i)) {
			return -1;
		}
		next_code[i] = code;
		code += sizes[i];
		if(sizes[i] && code - 1 >= (1u << i)) {
			return -1;
		}
		code <<= 1;

	}

	memset(h->fast, 0, sizeof(h->fast));
	for(uint32_t i = 0; i < 19; ++i) {
		uint32_t s = lengths[i];
		if(s) {
			uint32_t j = ffpng__reverse[next_code[s]++] >> (8 - s);
			uint8_t entry = (uint8_t)((i << 3) | s);

			while(j < 128) {
				h->fast[j] = entry;
				j += 1u << s;

			}
		}
	}
	return 0;
}

// [=]===^=[ ffpng__small_huff_decode ]===============================================[=]
static inline int32_t ffpng__small_huff_decode(struct ffpng__bitreader *b, struct ffpng__small_huff *h) {
	if(b->bitcnt < 16) {
		ffpng__refill(b);
	}
	uint32_t entry = h->fast[b->bitbuf & ((1u << FFPNG__SMALL_FAST_BITS) - 1)];

	if(entry) {
		b->bitbuf >>= entry & 63;
		b->bitcnt -= entry & 63;
		return (int32_t)(entry >> 6);

	}

	uint32_t key = ffpng__bit_reverse16((uint32_t)(b->bitbuf & 0xffff), 16);
	uint32_t s = FFPNG__SMALL_FAST_BITS + 1;
	while((int32_t)key >= h->maxcode[s]) {
		++s;
	}
	if(s >= 16) {
		return -1;
	}
	uint32_t idx = (key >> (16 - s)) - h->firstcode[s] + h->firstsymbol[s];
	if(idx >= 288 || h->slow[idx] >> 9 != s) {
		return -1;
	}
	b->bitbuf >>= s;
	b->bitcnt -= s;
	return h->slow[idx] & 511;
}

// [=]===^=[ ffpng__small_huff_decode_nf ]============================================[=]
static inline int32_t ffpng__small_huff_decode_nf(struct ffpng__bitreader *b, struct ffpng__small_huff *h) {
	uint32_t entry = h->fast[b->bitbuf & ((1u << FFPNG__SMALL_FAST_BITS) - 1)];

	if(entry) {
		b->bitbuf >>= entry & 63;
		b->bitcnt -= entry & 63;
		return (int32_t)(entry >> 6);

	}

	uint32_t key = ffpng__bit_reverse16((uint32_t)(b->bitbuf & 0xffff), 16);
	uint32_t s = FFPNG__SMALL_FAST_BITS + 1;
	while((int32_t)key >= h->maxcode[s]) {
		++s;
	}
	if(s >= 16) {
		return -1;
	}
	uint32_t idx = (key >> (16 - s)) - h->firstcode[s] + h->firstsymbol[s];
	if(idx >= 288 || h->slow[idx] >> 9 != s) {
		return -1;
	}
	b->bitbuf >>= s;
	b->bitcnt -= s;
	return h->slow[idx] & 511;
}

// [=]===^=[ ffpng__small_cl_huff_decode ]============================================[=]
static inline int32_t ffpng__small_cl_huff_decode(struct ffpng__bitreader *b, struct ffpng__small_cl_huff *h) {
	if(b->bitcnt < 16) {
		ffpng__refill(b);
	}
	uint32_t entry = h->fast[b->bitbuf & 127];
	if(!entry) {
		return -1;
	}
	uint32_t s = entry & 7;
	b->bitbuf >>= s;
	b->bitcnt -= s;
	return (int32_t)(entry >> 3);
}

// [=]===^=[ ffpng__huff_decode ]=====================================================[=]
static inline int32_t ffpng__huff_decode(struct ffpng__bitreader *b, struct ffpng__huff *h) {
	if(b->bitcnt < 16) {
		ffpng__refill(b);
	}
	uint32_t f = h->fast[b->bitbuf & ((1u << FFPNG__FAST_BITS) - 1)];
	if(f) {
		uint32_t s = f >> 9;
		b->bitbuf >>= s;
		b->bitcnt -= s;
		return (int32_t)(f & 511);
	}
	uint32_t key = ffpng__bit_reverse16((uint32_t)(b->bitbuf & 0xffff), 16);
	uint32_t s = FFPNG__FAST_BITS + 1;
	while((int32_t)key >= h->maxcode[s]) {
		++s;
	}
	if(s >= 16) {
		return -1;
	}
	uint32_t idx = (key >> (16 - s)) - h->firstcode[s] + h->firstsymbol[s];
	if(idx >= 288 || h->size[idx] != s) {
		return -1;
	}
	b->bitbuf >>= s;
	b->bitcnt -= s;
	return h->value[idx];
}

// [=]===^=[ ffpng__huff_decode_full ]================================================[=]
// NOTE(peter): The combined table uses fast for first-literal lengths and match symbols in the single-symbol tail.
__attribute__((always_inline))
static inline int32_t ffpng__huff_decode_full(struct ffpng__bitreader *b, struct ffpng__huff *h, struct ffpng__whole *whole) {
	if(b->bitcnt < 16) {
		ffpng__refill(b);
	}
	uint32_t slot = b->bitbuf & 4095;
	uint32_t e = whole ? whole->steps[slot].value : h->comb[slot];

	if(whole) {
		uint32_t control = whole->controls[b->bitbuf & 4095];

		if(!(control & 32)) {
			if(whole->steps[slot].literals) {
				uint32_t sym = e & 255;
				uint32_t bits = h->fast[sym];
				b->bitbuf >>= bits;
				b->bitcnt -= bits;
				return sym;

			}

			uint32_t base = whole->steps[slot].bytes - 3;
			uint32_t symbol = h->fast[256 + (base < 8 ? base : base & ~1u)];
			b->bitbuf >>= symbol >> 9;
			b->bitcnt -= symbol >> 9;
			return symbol & 511;

		}
	} else if(e & FFPNG__COMB_LIT) {
		// A fused pair consumes only its first code so the second remains for the next call.
		uint32_t s = h->fast[(e >> 16) & 255];
		b->bitbuf >>= s;
		b->bitcnt -= s;
		return (int32_t)((e >> 16) & 0xff);
	}

	if(e & FFPNG__COMB_EOB) {
		b->bitbuf >>= e & 31;
		b->bitcnt -= e & 31;
		return 256;
	}
	if(e) {
#if FFPNG__TEST_ZEN4_INFLATER
		b->bitbuf >>= (uint8_t)e;
		b->bitcnt -= (uint8_t)e;
		return (int32_t)(257 + ((e >> 25) & 0x1f));

#else
		if(e & FFPNG__COMB_PREFIX) {
			uint32_t sym = e >> 24;
			uint32_t bits = h->fast[sym];
			b->bitbuf >>= bits;
			b->bitcnt -= bits;
			return (int32_t)sym;

		}

		uint32_t s = (e >> 12) & 15;
		b->bitbuf >>= s;
		b->bitcnt -= s;
		uint32_t symbol = h->fast[256 + ((e >> 16) & 255)];
		return whole ? symbol & 511 : symbol;

#endif
	}
	uint32_t key = ffpng__bit_reverse16((uint32_t)(b->bitbuf & 0xffff), 16);
	uint32_t s = FFPNG__FAST12_BITS + 1;
	while((int32_t)key >= h->maxcode[s]) {
		++s;
	}
	if(s >= 16) {
		return -1;
	}
	uint32_t idx = (key >> (16 - s)) - h->firstcode[s] + h->firstsymbol[s];
	if(idx >= 288 || h->size[idx] != s) {
		return -1;
	}
	b->bitbuf >>= s;
	b->bitcnt -= s;
	return h->value[idx];
}

// [=]===^=[ ffpng__huff_decode_nf ]==================================================[=]
static inline int32_t ffpng__huff_decode_nf(struct ffpng__bitreader *b, struct ffpng__huff *h) {
	uint32_t f = h->fast[b->bitbuf & ((1u << FFPNG__FAST_BITS) - 1)];
	if(f) {
		uint32_t s = f >> 9;
		b->bitbuf >>= s;
		b->bitcnt -= s;
		return (int32_t)(f & 511);
	}
	uint32_t key = ffpng__bit_reverse16((uint32_t)(b->bitbuf & 0xffff), 16);
	uint32_t s = FFPNG__FAST_BITS + 1;
	while((int32_t)key >= h->maxcode[s]) {
		++s;
	}
	if(s >= 16) {
		return -1;
	}
	uint32_t idx = (key >> (16 - s)) - h->firstcode[s] + h->firstsymbol[s];
	if(idx >= 288 || h->size[idx] != s) {
		return -1;
	}
	b->bitbuf >>= s;
	b->bitcnt -= s;
	return h->value[idx];
}

// [=]===^=[ ffpng__copy_match ]======================================================[=]
static inline void ffpng__copy_match(uint8_t *out, size_t pos, size_t distance, size_t length) {
	uint8_t *src = out + pos - distance;
	uint8_t *dst = out + pos;
	uint8_t *end = dst + length;

	if(distance >= 8) {
		memcpy(dst, src, 8);
		memcpy(dst + 8, src + 8, 8);
		memcpy(dst + 16, src + 16, 8);
		memcpy(dst + 24, src + 24, 8);

		if(length > 32) {
			size_t i = 32;

			if(distance >= 32) {
				do {
					_mm256_storeu_si256((__m256i *)(dst + i), _mm256_loadu_si256((__m256i *)(src + i)));
					i += 32;

				} while(i < length);

			} else {
				do {
					memcpy(dst + i, src + i, 8);
					i += 8;

				} while(i < length);
			}
		}

	} else if(distance == 1) {
		memset(dst, src[0], length);

	} else {
		__m128i seed = _mm_loadl_epi64((__m128i *)src);
		__m256i pattern = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(seed), _mm256_loadu_si256((__m256i *)ffpng__repeat_shuffle[distance - 2]));
		size_t step = ffpng__repeat_step[distance - 2];

		do {
			_mm256_storeu_si256((__m256i *)dst, pattern);
			dst += step;

		} while(dst < end);
	}
}

// [=]===^=[ ffpng__do_match ]========================================================[=]
__attribute__((always_inline))
static inline int32_t ffpng__do_match(struct ffpng__bitreader *b, uint32_t sym, struct ffpng__huff *dist, uint8_t *out, size_t *pos, size_t outsize) {
	uint32_t li = sym - 257;
	if(li >= 29) {
		return -1;
	}
	size_t length = ffpng__length_base[li] + ffpng__getbits(b, ffpng__length_extra[li]);
	int32_t dsym = ffpng__huff_decode(b, dist);
	if(dsym < 0 || dsym >= 30) {
		return -1;
	}
	size_t distance = ffpng__dist_base[dsym] + ffpng__getbits(b, ffpng__dist_extra[dsym]);
	if(distance > *pos || *pos + length > outsize) {
		return -1;
	}
	ffpng__copy_match(out, *pos, distance, length);
	*pos += length;
	return 0;
}

// [=]===^=[ ffpng__do_match_small ]==================================================[=]
__attribute__((always_inline))
static inline int32_t ffpng__do_match_small(struct ffpng__bitreader *b, uint32_t sym, struct ffpng__huff *dist, uint8_t *out, size_t *pos, size_t outsize) {
	uint32_t li = sym - 257;
	if(li >= 29) {
		return -1;
	}
	size_t length = ffpng__length_base[li] + ffpng__getbits(b, ffpng__length_extra[li]);
	if(b->bitcnt < 16) {
		ffpng__refill(b);
	}
	uint32_t de = dist->fast[b->bitbuf & ((1u << FFPNG__FAST_BITS) - 1)];
	size_t distance;
	if(de) {
		uint32_t dcb = de & 15;
		uint32_t dex = (de >> 4) & 15;
		uint32_t dsym = de >> 8;
		uint32_t base = dsym < 4 ? dsym + 1 : 1 + ((2 | (dsym & 1)) << dex);
		b->bitbuf >>= dcb;
		b->bitcnt -= dcb;
		distance = base + ffpng__getbits(b, dex);

	} else {
		uint32_t key = ffpng__bit_reverse16((uint32_t)(b->bitbuf & 0xffff), 16);
		uint32_t s = FFPNG__FAST_BITS + 1;
		while((int32_t)key >= dist->maxcode[s]) {
			++s;
		}
		if(s >= 16) {
			return -1;
		}
		uint32_t idx = (key >> (16 - s)) - dist->firstcode[s] + dist->firstsymbol[s];
		if(idx >= 288 || dist->size[idx] != s) {
			return -1;
		}
		uint32_t dsym = dist->value[idx];
		if(dsym >= 30) {
			return -1;
		}
		b->bitbuf >>= s;
		b->bitcnt -= s;
		distance = ffpng__dist_base[dsym] + ffpng__getbits(b, ffpng__dist_extra[dsym]);
	}
	if(distance > *pos || *pos + length > outsize) {
		return -1;
	}
	ffpng__copy_match(out, *pos, distance, length);
	*pos += length;
	return 0;
}

// [=]===^=[ ffpng__small_do_match ]==================================================[=]
__attribute__((always_inline))
static inline int32_t ffpng__small_do_match(struct ffpng__bitreader *b, uint32_t sym, struct ffpng__small_huff *dist, uint8_t *out, size_t *pos, size_t outsize) {
	uint32_t li = sym - 257;
	if(li >= 29) {
		return -1;
	}
	size_t length = ffpng__length_base[li] + ffpng__getbits(b, ffpng__length_extra[li]);
	if(b->bitcnt < 16) {
		ffpng__refill(b);
	}
	uint32_t entry = dist->fast[b->bitbuf & ((1u << FFPNG__SMALL_FAST_BITS) - 1)];
	size_t distance;
	if(entry) {
		uint32_t code_bits = entry & 15;
		uint32_t extra = (entry >> 4) & 15;
		uint32_t symbol = entry >> 8;
		if(symbol >= 30) {
			return -1;
		}
		uint32_t base = symbol < 4 ? symbol + 1 : 1 + ((2 | (symbol & 1)) << extra);
		b->bitbuf >>= code_bits;
		b->bitcnt -= code_bits;
		distance = base + ffpng__getbits(b, extra);

	} else {
		uint32_t key = ffpng__bit_reverse16((uint32_t)(b->bitbuf & 0xffff), 16);
		uint32_t s = FFPNG__SMALL_FAST_BITS + 1;
		while((int32_t)key >= dist->maxcode[s]) {
			++s;
		}
		if(s >= 16) {
			return -1;
		}
		uint32_t idx = (key >> (16 - s)) - dist->firstcode[s] + dist->firstsymbol[s];
		if(idx >= 288 || dist->slow[idx] >> 9 != s) {
			return -1;
		}
		uint32_t symbol = dist->slow[idx] & 511;
		if(symbol >= 30) {
			return -1;
		}
		b->bitbuf >>= s;
		b->bitcnt -= s;
		distance = ffpng__dist_base[symbol] + ffpng__getbits(b, ffpng__dist_extra[symbol]);
	}
	if(distance > *pos || *pos + length > outsize) {
		return -1;
	}
	ffpng__copy_match(out, *pos, distance, length);
	*pos += length;
	return 0;
}

// [=]===^=[ ffpng__small_do_fixed_match ]============================================[=]
__attribute__((always_inline))
static inline int32_t ffpng__small_do_fixed_match(struct ffpng__bitreader *b, uint32_t sym, uint8_t *out, size_t *pos, size_t outsize) {
	uint32_t li = sym - 257;
	if(li >= 29) {
		return -1;
	}
	size_t length = ffpng__length_base[li] + ffpng__getbits(b, ffpng__length_extra[li]);
	if(b->bitcnt < 16) {
		ffpng__refill(b);
	}

	static uint32_t fixed_distance[32] = { // NOTE(peter): Reversed five-bit codes pack the base above four extra-bit count bits. Zero marks reserved codes.
		0x00010, 0x01017, 0x00113, 0x1001b, 0x00051, 0x04019, 0x00415, 0x4001d,
		0x00030, 0x02018, 0x00214, 0x2001c, 0x00092, 0x0801a, 0x00816, 0x00000,
		0x00020, 0x01817, 0x00193, 0x1801b, 0x00071, 0x06019, 0x00615, 0x6001d,
		0x00040, 0x03018, 0x00314, 0x3001c, 0x000d2, 0x0c01a, 0x00c16, 0x00000
	};
	uint32_t entry = fixed_distance[b->bitbuf & 31];
	b->bitbuf >>= 5;
	b->bitcnt -= 5;

	if(!entry) {
		return -1;

	}

	size_t distance = (entry >> 4) + ffpng__getbits(b, entry & 15);

	if(distance > *pos || *pos + length > outsize) {
		return -1;
	}
	ffpng__copy_match(out, *pos, distance, length);
	*pos += length;
	return 0;
}

// [=]===^=[ ffpng__paeth ]===========================================================[=]
static uint8_t ffpng__paeth(int32_t a, int32_t b, int32_t c) {
	int32_t p = a + b - c;
	int32_t pa = p > a ? p - a : a - p;
	int32_t pb = p > b ? p - b : b - p;
	int32_t pc = p > c ? p - c : c - p;
	if(pa <= pb && pa <= pc) {
		return (uint8_t)a;
	}
	if(pb <= pc) {
		return (uint8_t)b;
	}
	return (uint8_t)c;
}

// [=]===^=[ ffpng__load4_u16 ]=======================================================[=]
static inline __m128i ffpng__load4_u16(uint8_t *p) {
	int t;
	memcpy(&t, p, 4);
	return _mm_cvtepu8_epi16(_mm_cvtsi32_si128(t));
}

// [=]===^=[ ffpng__store4 ]==========================================================[=]
static inline void ffpng__store4(uint8_t *p, __m128i res) {
	int t = _mm_cvtsi128_si32(_mm_packus_epi16(res, res));
	memcpy(p, &t, 4);
}

// [=]===^=[ ffpng__store3 ]==========================================================[=]
static inline void ffpng__store3(uint8_t *p, __m128i res) {
	// A four-byte store would clobber the next pixel's unread input byte.
	res = _mm_packus_epi16(res, res);
	uint16_t lo = (uint16_t)_mm_extract_epi16(res, 0);
	memcpy(p, &lo, 2);
	p[2] = (uint8_t)_mm_extract_epi8(res, 2);
}

// [=]===^=[ ffpng__unfilter_up ]=====================================================[=]
static void ffpng__unfilter_up(uint8_t *dst, uint8_t *cur, uint8_t *prev, size_t n) {
	size_t i = 0;
	for(; i + 32 <= n; i += 32) {
		__m256i c = _mm256_loadu_si256((__m256i *)(cur + i));
		__m256i p = _mm256_loadu_si256((__m256i *)(prev + i));
		_mm256_storeu_si256((__m256i *)(dst + i), _mm256_add_epi8(c, p));
	}
	for(; i < n; ++i) {
		dst[i] = (uint8_t)(cur[i] + prev[i]);
	}
}

// [=]===^=[ ffpng__paeth_predict_simd ]==============================================[=]
static inline __m128i ffpng__paeth_predict_simd(__m128i a, __m128i b, __m128i c, __m128i d) {
	__m128i lo = _mm_min_epi16(a, b);
	__m128i hi = _mm_max_epi16(a, b);
	__m128i threshold = _mm_sub_epi16(d, a);
	__m128i pred = _mm_blendv_epi8(lo, c, _mm_cmpgt_epi16(hi, threshold));
	return _mm_blendv_epi8(hi, pred, _mm_cmpgt_epi16(threshold, lo));

}

// [=]===^=[ ffpng__paeth_select ]====================================================[=]
__attribute__((always_inline))
static inline __m128i ffpng__paeth_select(__m128i a, __m128i lower, __m128i upper, __m128i split, __m128i low, __m128i high, __m128i filtered) {
	__m128i inside = _mm_and_si128(_mm_cmpgt_epi16(a, lower), _mm_cmpgt_epi16(upper, a));
	__m128i pixel = _mm_blendv_epi8(low, high, _mm_cmpgt_epi16(a, split));
	return _mm_blendv_epi8(_mm_add_epi8(a, filtered), pixel, inside);

}

// [=]===^=[ ffpng__paeth_group ]=====================================================[=]
// NOTE(peter): Outside the open interval between b and 3*c-2*b, Paeth selects a. Bias the midpoint so ties inside select b.
__attribute__((always_inline))
static inline __m128i ffpng__paeth_group(__m128i *left, __m128i above, __m128i above_left, __m128i filtered, uint32_t bpp) {
	__m128i b = _mm_cvtepu8_epi16(above);
	__m128i c = _mm_cvtepu8_epi16(above_left);
	__m128i d = _mm_maddubs_epi16(_mm_unpacklo_epi8(above_left, above), _mm_set1_epi16(0xff03));
	__m128i limit = _mm_sub_epi16(d, b);
	__m128i lower = _mm_min_epi16(b, limit);
	__m128i upper = _mm_max_epi16(b, limit);
	__m128i split = _mm_srai_epi16(_mm_add_epi16(d, _mm_cmpgt_epi16(b, c)), 1);
	__m128i residual = _mm_cvtepu8_epi16(filtered);
	__m128i low = _mm_add_epi8(_mm_min_epi16(b, c), residual);
	__m128i high = _mm_add_epi8(_mm_max_epi16(b, c), residual);
	__m128i p0 = ffpng__paeth_select(*left, lower, upper, split, low, high, residual);

	if(bpp == 8) {
		*left = p0;
		return p0;

	}

	if(bpp == 2) {
		__m128i p1 = ffpng__paeth_select(p0, _mm_srli_si128(lower, 4), _mm_srli_si128(upper, 4), _mm_srli_si128(split, 4), _mm_srli_si128(low, 4), _mm_srli_si128(high, 4), _mm_srli_si128(residual, 4));
		__m128i p2 = ffpng__paeth_select(p1, _mm_srli_si128(lower, 8), _mm_srli_si128(upper, 8), _mm_srli_si128(split, 8), _mm_srli_si128(low, 8), _mm_srli_si128(high, 8), _mm_srli_si128(residual, 8));
		__m128i p3 = ffpng__paeth_select(p2, _mm_srli_si128(lower, 12), _mm_srli_si128(upper, 12), _mm_srli_si128(split, 12), _mm_srli_si128(low, 12), _mm_srli_si128(high, 12), _mm_srli_si128(residual, 12));
		*left = p3;
		return _mm_unpacklo_epi64(_mm_unpacklo_epi32(p0, p1), _mm_unpacklo_epi32(p2, p3));

	}

	__m128i p1;

	if(bpp == 3) {
		p1 = ffpng__paeth_select(p0, _mm_srli_si128(lower, 6), _mm_srli_si128(upper, 6), _mm_srli_si128(split, 6), _mm_srli_si128(low, 6), _mm_srli_si128(high, 6), _mm_srli_si128(residual, 6));

	} else {
		p1 = ffpng__paeth_select(p0, _mm_srli_si128(lower, 8), _mm_srli_si128(upper, 8), _mm_srli_si128(split, 8), _mm_srli_si128(low, 8), _mm_srli_si128(high, 8), _mm_srli_si128(residual, 8));

	}

	*left = p1;
	return _mm_unpacklo_epi64(p0, p1);

}

// [=]===^=[ ffpng__paeth_simd_bpp4 ]=================================================[=]
// Keep the reconstructed left pixel in the low lanes; moving it between lanes lengthens the recurrence.
static void ffpng__paeth_simd_bpp4(uint8_t *dst, uint8_t *cur, uint8_t *prev, size_t n) {
	__m128i a = _mm_setzero_si128();
	__m128i prev_tail = _mm_setzero_si128();
	size_t i = 0;

	for(; i + 16 <= n; i += 16) {
		__m128i above = _mm_loadu_si128((__m128i *)(prev + i));
		__m128i filtered = _mm_loadu_si128((__m128i *)(cur + i));
		__m128i above_left = _mm_alignr_epi8(above, prev_tail, 12);

		if(_mm_testz_si128(filtered, filtered)) {
			if(_mm_cvtsi128_si32(_mm_packus_epi16(a, a)) == _mm_cvtsi128_si32(above_left)) {
				_mm_storeu_si128((__m128i *)(dst + i), above);

				while(n - i >= 48) {
					__m256i block = _mm256_loadu_si256((__m256i *)(cur + i + 16));

					if(!_mm256_testz_si256(block, block)) {
						break;

					}

					__m256i source = _mm256_loadu_si256((__m256i *)(prev + i + 16));
					_mm256_storeu_si256((__m256i *)(dst + i + 16), source);
					above = _mm256_extracti128_si256(source, 1);
					i += 32;

				}

				a = _mm_cvtepu8_epi16(_mm_srli_si128(above, 12));
				prev_tail = above;
				continue;

			}

			// NOTE(peter): A flat previous row reduces Paeth to Sub, so zero residuals repeat the left pixel.
			__m128i delta = _mm_xor_si128(above, above_left);

			if(_mm_testz_si128(delta, delta)) {
				__m128i repeat = _mm_shuffle_epi32(_mm_packus_epi16(a, a), 0);
				_mm_storeu_si128((__m128i *)(dst + i), repeat);
				prev_tail = above;
				continue;

			}
		}

		__m128i first = ffpng__paeth_group(&a, above, above_left, filtered, 4);
		__m128i second = ffpng__paeth_group(&a, _mm_srli_si128(above, 8), _mm_srli_si128(above_left, 8), _mm_srli_si128(filtered, 8), 4);
		__m128i result = _mm_packus_epi16(first, second);

		_mm_storeu_si128((__m128i *)(dst + i), result);
		prev_tail = above;

	}

	__m128i c = _mm_cvtepu8_epi16(_mm_srli_si128(prev_tail, 12));

	for(; i < n; i += 4) {
		__m128i b = ffpng__load4_u16(prev + i);
		__m128i d = _mm_sub_epi16(_mm_add_epi16(c, _mm_add_epi16(c, c)), b);
		__m128i res = _mm_add_epi8(ffpng__load4_u16(cur + i), ffpng__paeth_predict_simd(a, b, c, d));

		ffpng__store4(dst + i, res);
		a = res;
		c = b;

	}
}

// [=]===^=[ ffpng__paeth_simd_bpp3 ]=================================================[=]
static void ffpng__paeth_simd_bpp3(uint8_t *dst, uint8_t *cur, uint8_t *prev, size_t n) {
	__m128i pack = _mm_setr_epi8(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1);
	__m128i a = _mm_setzero_si128();
	__m128i prev_tail = _mm_setzero_si128();
	size_t i = 0;

	for(; i + 16 <= n; i += 12) {
		__m128i above = _mm_loadu_si128((__m128i *)(prev + i));
		__m128i filtered = _mm_loadu_si128((__m128i *)(cur + i));
		__m128i above_left = _mm_alignr_epi8(above, _mm_slli_si128(prev_tail, 4), 13);
		__m128i mask = _mm_set_epi32(0, -1, -1, -1);

		if(_mm_testz_si128(filtered, mask)) {
			if((((uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(a, a)) ^ (uint32_t)_mm_cvtsi128_si32(above_left)) & 0xffffff) == 0) {
				_mm_storel_epi64((__m128i *)(dst + i), above);
				uint32_t tail = (uint32_t)_mm_extract_epi32(above, 2);
				memcpy(dst + i + 8, &tail, 4);
				a = _mm_cvtepu8_epi16(_mm_srli_si128(above, 9));
				prev_tail = above;
				continue;

			}

			// NOTE(peter): A flat previous row reduces Paeth to Sub, so zero residuals repeat the left pixel.
			__m128i delta = _mm_xor_si128(above, above_left);

			if(_mm_testz_si128(delta, mask)) {
				__m128i repeat = _mm_shuffle_epi8(a, _mm_setr_epi8(0, 2, 4, 0, 2, 4, 0, 2, 4, 0, 2, 4, -1, -1, -1, -1));
				_mm_storel_epi64((__m128i *)(dst + i), repeat);
				uint32_t tail = _mm_extract_epi32(repeat, 2);
				memcpy(dst + i + 8, &tail, 4);
				prev_tail = above;
				continue;

			}
		}

		__m128i first = ffpng__paeth_group(&a, above, above_left, filtered, 3);
		__m128i second = ffpng__paeth_group(&a, _mm_srli_si128(above, 6), _mm_srli_si128(above_left, 6), _mm_srli_si128(filtered, 6), 3);
		__m128i result = _mm_shuffle_epi8(_mm_packus_epi16(first, second), pack);
		uint32_t tail = (uint32_t)_mm_extract_epi32(result, 2);

		_mm_storel_epi64((__m128i *)(dst + i), result);
		memcpy(dst + i + 8, &tail, 4);
		prev_tail = above;

	}

	__m128i c = _mm_cvtepu8_epi16(_mm_srli_si128(prev_tail, 9));

	for(; i + 4 <= n; i += 3) {
		__m128i b = ffpng__load4_u16(prev + i);
		__m128i d = _mm_sub_epi16(_mm_add_epi16(c, _mm_add_epi16(c, c)), b);
		__m128i res = _mm_add_epi8(ffpng__load4_u16(cur + i), ffpng__paeth_predict_simd(a, b, c, d));

		ffpng__store3(dst + i, res);
		a = res;
		c = b;

	}

	for(; i < n; ++i) {
		dst[i] = (uint8_t)(cur[i] + ffpng__paeth(i >= 3 ? dst[i - 3] : 0, prev[i], i >= 3 ? prev[i - 3] : 0));

	}
}

// [=]===^=[ ffpng__sub_simd ]========================================================[=]
__attribute__((always_inline))
static inline void ffpng__sub_simd(uint8_t *dst, uint8_t *cur, size_t n, uint32_t bpp) {
	__m128i carry = _mm_setzero_si128();
	size_t i = 0;

	for(; i + 16 <= n; i += 16) {
		__m128i filtered = _mm_loadu_si128((__m128i *)(cur + i));
		__m128i sums = filtered;
		__m128i delta;

		if(bpp == 1) {
			sums = _mm_add_epi8(sums, _mm_slli_si128(sums, 1));

		}

		if(bpp <= 2) {
			sums = _mm_add_epi8(sums, _mm_slli_si128(sums, 2));

		}

		if(bpp <= 4) {
			sums = _mm_add_epi8(sums, _mm_slli_si128(sums, 4));

		}

		sums = _mm_add_epi8(sums, _mm_slli_si128(sums, 8));

		if(bpp == 1) {
			delta = _mm_shuffle_epi8(sums, _mm_set1_epi8(15));

		} else if(bpp == 2) {
			delta = _mm_shuffle_epi8(sums, _mm_set1_epi16(0x0f0e));

		} else if(bpp == 4) {
			delta = _mm_shuffle_epi32(sums, 0xff);

		} else {
			delta = _mm_unpackhi_epi64(sums, sums);

		}

		_mm_storeu_si128((__m128i *)(dst + i), _mm_add_epi8(sums, carry));
		carry = _mm_add_epi8(carry, delta);

	}

	for(; i < n; i += bpp) {
		uint64_t filtered = 0;
		memcpy(&filtered, cur + i, bpp);
		carry = _mm_add_epi8(_mm_cvtsi64_si128(filtered), carry);
		uint64_t decoded = _mm_cvtsi128_si64(carry);
		memcpy(dst + i, &decoded, bpp);

	}
}

// [=]===^=[ ffpng__sub_simd_bpp3 ]===================================================[=]
static void ffpng__sub_simd_bpp3(uint8_t *dst, uint8_t *cur, size_t n) {
	__m128i repeat = _mm_setr_epi8(9, 10, 11, 9, 10, 11, 9, 10, 11, 9, 10, 11, 9, 10, 11, 9);
	__m128i carry = _mm_setzero_si128();
	size_t i = 0;

	// NOTE(peter): Four bytes of compaction space keep the overlapping stores behind unread data.
	if(cur - dst >= 4) {
		for(; i + 16 <= n; i += 12) {
			__m128i filtered = _mm_loadu_si128((__m128i *)(cur + i));
			__m128i sums = _mm_add_epi8(filtered, _mm_slli_si128(filtered, 3));
			sums = _mm_add_epi8(sums, _mm_slli_si128(sums, 6));
			_mm_storeu_si128((__m128i *)(dst + i), _mm_add_epi8(sums, carry));
			carry = _mm_add_epi8(carry, _mm_shuffle_epi8(sums, repeat));

		}
	}

	for(; i + 16 <= n; i += 12) {
		__m128i filtered = _mm_loadu_si128((__m128i *)(cur + i));
		__m128i sums = _mm_add_epi8(filtered, _mm_slli_si128(filtered, 3));

		sums = _mm_add_epi8(sums, _mm_slli_si128(sums, 6));
		__m128i pixels = _mm_add_epi8(sums, carry);
		carry = _mm_add_epi8(carry, _mm_shuffle_epi8(sums, repeat));
		uint32_t tail = (uint32_t)_mm_extract_epi32(pixels, 2);
		_mm_storel_epi64((__m128i *)(dst + i), pixels);
		memcpy(dst + i + 8, &tail, 4);

	}

	for(; i + 4 <= n; i += 3) {
		uint32_t filtered;

		memcpy(&filtered, cur + i, 4);
		carry = _mm_add_epi8(_mm_cvtsi32_si128(filtered), carry);
		uint16_t lo = (uint16_t)_mm_extract_epi16(carry, 0);
		memcpy(dst + i, &lo, 2);
		dst[i + 2] = (uint8_t)_mm_extract_epi8(carry, 2);

	}

	if(i < 3) {
		dst[0] = cur[0];
		dst[1] = cur[1];
		dst[2] = cur[2];
		i = 3;

	}

	for(; i < n; ++i) {
		dst[i] = (uint8_t)(cur[i] + dst[i - 3]);

	}
}

// [=]===^=[ ffpng__avg_simd ]========================================================[=]
// NOTE(peter): Complementing both inputs turns PAVGB's upward rounding into PNG's downward rounding.
__attribute__((always_inline))
static inline void ffpng__avg_simd(uint8_t *dst, uint8_t *cur, uint8_t *prev, size_t n, uint32_t bpp) {
	__m128i ones = _mm_set1_epi8(-1);
	__m128i inv_left = ones;

	for(size_t i = 0; i < n; i += bpp) {
		uint64_t above = 0, filtered = 0;
		memcpy(&above, prev + i, bpp);
		memcpy(&filtered, cur + i, bpp);
		__m128i inv_above = _mm_xor_si128(_mm_cvtsi64_si128(above), ones);
		inv_left = _mm_sub_epi8(_mm_avg_epu8(inv_left, inv_above), _mm_cvtsi64_si128(filtered));
		uint64_t pixel = _mm_cvtsi128_si64(_mm_xor_si128(inv_left, ones));
		memcpy(dst + i, &pixel, bpp);

	}
}

// [=]===^=[ ffpng__avg_simd_bpp3 ]===================================================[=]
static void ffpng__avg_simd_bpp3(uint8_t *dst, uint8_t *cur, uint8_t *prev, size_t n) {
	__m128i ones = _mm_set1_epi8(-1);
	__m128i inv_left = ones;
	size_t i = 0;

	for(; i + 4 <= n; i += 3) {
		uint32_t above, filtered;

		memcpy(&above, prev + i, 4);
		memcpy(&filtered, cur + i, 4);
		__m128i inv_above = _mm_xor_si128(_mm_cvtsi32_si128(above), ones);
		inv_left = _mm_sub_epi8(_mm_avg_epu8(inv_left, inv_above), _mm_cvtsi32_si128(filtered));
		uint32_t pixel = (uint32_t)_mm_cvtsi128_si32(_mm_xor_si128(inv_left, ones));
		uint16_t lo = (uint16_t)pixel;
		memcpy(dst + i, &lo, 2);
		dst[i + 2] = (uint8_t)(pixel >> 16);

	}

	uint32_t left = ~(uint32_t)_mm_cvtsi128_si32(inv_left);

	for(; i < n; ++i) {
		dst[i] = (uint8_t)(cur[i] + (((left & 255) + prev[i]) >> 1));
		left >>= 8;

	}
}

// [=]===^=[ ffpng__unfilter_row ]====================================================[=]
static int32_t ffpng__unfilter_row(uint8_t *dst, uint8_t *cur, uint8_t *prev, uint8_t f, size_t row_bytes, uint32_t bpp) {
	switch(f) {
		case 0: {
		} break;

		case 1: {
			if(bpp == 4) {
				ffpng__sub_simd(dst, cur, row_bytes, 4);

			} else if(bpp == 2) {
				ffpng__sub_simd(dst, cur, row_bytes, 2);

			} else if(bpp == 8) {
				ffpng__sub_simd(dst, cur, row_bytes, 8);

			} else if(bpp == 3) {
				ffpng__sub_simd_bpp3(dst, cur, row_bytes);

			} else if(bpp == 1) {
				ffpng__sub_simd(dst, cur, row_bytes, 1);

			} else {
				for(size_t i = 0; i < bpp; ++i) {
					dst[i] = cur[i];

				}

				for(size_t i = bpp; i < row_bytes; ++i) {
					dst[i] = (uint8_t)(cur[i] + dst[i - bpp]);
				}
			}
		} break;

		case 2: {
			if(prev) {
				ffpng__unfilter_up(dst, cur, prev, row_bytes);

			} else if(dst != cur) {
				memmove(dst, cur, row_bytes);

			}
		} break;

		case 3: {
			if(prev && bpp == 4) {
				ffpng__avg_simd(dst, cur, prev, row_bytes, 4);

			} else if(prev && bpp == 2) {
				ffpng__avg_simd(dst, cur, prev, row_bytes, 2);

			} else if(prev && bpp == 8) {
				ffpng__avg_simd(dst, cur, prev, row_bytes, 8);

			} else if(prev && bpp == 3) {
				ffpng__avg_simd_bpp3(dst, cur, prev, row_bytes);

			} else {
				for(size_t i = 0; i < row_bytes; ++i) {
					int32_t a = i >= bpp ? dst[i - bpp] : 0;
					int32_t b = prev ? prev[i] : 0;
					dst[i] = (uint8_t)(cur[i] + ((a + b) >> 1));
				}
			}
		} break;

		case 4: {
			if(prev && bpp == 4) {
				ffpng__paeth_simd_bpp4(dst, cur, prev, row_bytes);

			} else if(prev && bpp == 3) {
				ffpng__paeth_simd_bpp3(dst, cur, prev, row_bytes);

			} else if(prev && bpp == 8) {
				__m128i a = _mm_setzero_si128();
				__m128i c = _mm_setzero_si128();

				for(size_t i = 0; i < row_bytes; i += 8) {
					__m128i above = _mm_loadl_epi64((__m128i *)(prev + i));
					__m128i filtered = _mm_loadl_epi64((__m128i *)(cur + i));
					__m128i pixel = ffpng__paeth_group(&a, above, c, filtered, 8);
					_mm_storel_epi64((__m128i *)(dst + i), _mm_packus_epi16(pixel, pixel));
					c = above;

				}

			} else if(prev && bpp == 1) {
				uint32_t a = 0;
				uint32_t c = 0;
				size_t i = 0;

				while(i < row_bytes) {
					if(row_bytes - i >= 16) {
						__m128i block = _mm_loadu_si128((__m128i *)(cur + i));

						if(_mm_testz_si128(block, block)) {
							__m128i above = _mm_loadu_si128((__m128i *)(prev + i));

							if(a == c) {
								_mm_storeu_si128((__m128i *)(dst + i), above);
								c = _mm_extract_epi8(above, 15);
								a = c;
								i += 16;
								continue;

							}

							if(_mm_movemask_epi8(_mm_cmpeq_epi8(above, _mm_set1_epi8(c))) == 0xffff) {
								_mm_storeu_si128((__m128i *)(dst + i), _mm_set1_epi8(a));
								i += 16;
								continue;

							}
						}
					}

					size_t end = row_bytes - i < 16 ? row_bytes : i + 16;

					for(; i < end; ++i) {
						uint32_t b = prev[i];
						int32_t limit = 3 * (int32_t)c - 2 * (int32_t)b;
						int32_t lower = limit < (int32_t)b ? limit : (int32_t)b;
						int32_t upper = limit > (int32_t)b ? limit : (int32_t)b;
						uint32_t inside = (a - lower - (b > c)) < (uint32_t)(upper - lower - (b > c)); // NOTE(peter): Including a == b at the lower end is harmless and keeps the interval empty when b == c.
						uint32_t low = b < c ? b : c;
						uint32_t high = b > c ? b : c;
						uint32_t candidate = 2 * a + b + (b > c) > 3 * c ? high : low;
						a = (uint8_t)(cur[i] + (inside ? candidate : a));
						dst[i] = (uint8_t)a;
						c = b;

					}
				}

			} else if(prev && bpp == 2) {
				__m128i a = _mm_setzero_si128();
				__m128i prev_tail = _mm_setzero_si128();
				size_t i = 0;

				for(; i + 8 <= row_bytes; i += 8) {
					__m128i above = _mm_loadl_epi64((__m128i *)(prev + i));
					__m128i filtered = _mm_loadl_epi64((__m128i *)(cur + i));
					__m128i above_left = _mm_alignr_epi8(above, prev_tail, 14);

					if(_mm_testz_si128(filtered, filtered) && (uint16_t)_mm_cvtsi128_si32(_mm_packus_epi16(a, a)) == (uint16_t)_mm_cvtsi128_si32(above_left)) {
						_mm_storel_epi64((__m128i *)(dst + i), above);
						a = _mm_cvtepu8_epi16(_mm_srli_si128(above, 6));
						prev_tail = _mm_slli_si128(above, 8);
						continue;

					}

					__m128i pixels = ffpng__paeth_group(&a, above, above_left, filtered, 2);
					_mm_storel_epi64((__m128i *)(dst + i), _mm_packus_epi16(pixels, pixels));
					prev_tail = _mm_slli_si128(above, 8);

				}

				__m128i c = _mm_cvtepu8_epi16(_mm_srli_si128(prev_tail, 14));

				for(; i < row_bytes; i += 2) {
					uint16_t above, filtered;
					memcpy(&above, prev + i, 2);
					memcpy(&filtered, cur + i, 2);
					__m128i b = _mm_cvtepu8_epi16(_mm_cvtsi32_si128(above));
					__m128i d = _mm_sub_epi16(_mm_add_epi16(c, _mm_add_epi16(c, c)), b);
					__m128i residual = _mm_cvtepu8_epi16(_mm_cvtsi32_si128(filtered));
					a = _mm_add_epi8(ffpng__paeth_predict_simd(a, b, c, d), residual);
					uint16_t pixel = (uint16_t)_mm_cvtsi128_si32(_mm_packus_epi16(a, a));
					memcpy(dst + i, &pixel, 2);
					c = b;

				}

			} else {
				for(size_t i = 0; i < row_bytes; ++i) {
					int32_t a = i >= bpp ? dst[i - bpp] : 0;
					int32_t b = prev ? prev[i] : 0;
					int32_t c = (prev && i >= bpp) ? prev[i - bpp] : 0;
					dst[i] = (uint8_t)(cur[i] + ffpng__paeth(a, b, c));
				}
			}
		} break;

		default: {
			return -1;
		}
	}
	return 0;
}

// [=]===^=[ ffpng__unfilter ]========================================================[=]
static int32_t ffpng__unfilter(uint8_t *raw, uint32_t rows, size_t row_bytes, uint32_t bpp) {
	size_t stride = row_bytes + 1;
	uint8_t *prev = 0;
	for(uint32_t y = 0; y < rows; ++y) {
		uint8_t *cur = raw + (size_t)y * stride + 1;
		if(ffpng__unfilter_row(cur, cur, prev, raw[(size_t)y * stride], row_bytes, bpp) != 0) {
			return -1;
		}
		prev = cur;
	}
	return 0;
}

// [=]===^=[ ffpng__sample_bits ]=====================================================[=]
static uint32_t ffpng__sample_bits(uint8_t *row, uint32_t i, uint32_t bd) {
	uint32_t per_byte = 8 / bd;
	uint32_t byte = row[i / per_byte];
	uint32_t shift = (per_byte - 1 - (i % per_byte)) * bd;
	return (byte >> shift) & ((1u << bd) - 1);
}

// [=]===^=[ ffpng__expand_packed ]===================================================[=]
__attribute__((always_inline))
static inline void ffpng__expand_packed(uint8_t *src, uint8_t *dst, uint32_t width, uint32_t bd, uint8_t *plte, uint8_t *trns, uint32_t out_ch) {
	uint32_t x = 0;

	for(; x + 16 <= width; x += 16) {
		__m128i idx;

		if(bd == 1) {
			uint16_t bits;
			memcpy(&bits, src + x / 8, 2);
			__m128i bytes = _mm_shuffle_epi8(_mm_cvtsi32_si128(bits), _mm_set_epi64x(0x0101010101010101, 0));
			__m128i mask = _mm_set1_epi64x(0x0102040810204080);
			idx = _mm_and_si128(_mm_cmpeq_epi8(_mm_and_si128(bytes, mask), mask), _mm_set1_epi8(1));

		} else if(bd == 2) {
			uint32_t bits;
			memcpy(&bits, src + x / 4, 4);
			__m128i bytes = _mm_cvtsi32_si128(bits);
			__m128i pairs = _mm_unpacklo_epi8(_mm_srli_epi16(bytes, 4), bytes);
			idx = _mm_and_si128(_mm_unpacklo_epi8(_mm_srli_epi16(pairs, 2), pairs), _mm_set1_epi8(3));

		} else {
			__m128i bytes = _mm_loadl_epi64((__m128i *)(src + x / 2));
			idx = _mm_and_si128(_mm_unpacklo_epi8(_mm_srli_epi16(bytes, 4), bytes), _mm_set1_epi8(15));

		}

		__m128i r = _mm_shuffle_epi8(_mm_loadu_si128((__m128i *)plte), idx);
		__m128i g = _mm_shuffle_epi8(_mm_loadu_si128((__m128i *)(plte + 16)), idx);
		__m128i b = _mm_shuffle_epi8(_mm_loadu_si128((__m128i *)(plte + 32)), idx);

		if(out_ch == 4) {
			__m128i a = _mm_shuffle_epi8(_mm_loadu_si128((__m128i *)trns), idx);
			__m128i rg0 = _mm_unpacklo_epi8(r, g);
			__m128i rg1 = _mm_unpackhi_epi8(r, g);
			__m128i ba0 = _mm_unpacklo_epi8(b, a);
			__m128i ba1 = _mm_unpackhi_epi8(b, a);
			_mm_storeu_si128((__m128i *)dst, _mm_unpacklo_epi16(rg0, ba0));
			_mm_storeu_si128((__m128i *)(dst + 16), _mm_unpackhi_epi16(rg0, ba0));
			_mm_storeu_si128((__m128i *)(dst + 32), _mm_unpacklo_epi16(rg1, ba1));
			_mm_storeu_si128((__m128i *)(dst + 48), _mm_unpackhi_epi16(rg1, ba1));

		} else {
			__m128i pixels0 = _mm_or_si128(_mm_or_si128(_mm_shuffle_epi8(r, _mm_setr_epi8(0, -1, -1, 1, -1, -1, 2, -1, -1, 3, -1, -1, 4, -1, -1, 5)), _mm_shuffle_epi8(g, _mm_setr_epi8(-1, 0, -1, -1, 1, -1, -1, 2, -1, -1, 3, -1, -1, 4, -1, -1))), _mm_shuffle_epi8(b, _mm_setr_epi8(-1, -1, 0, -1, -1, 1, -1, -1, 2, -1, -1, 3, -1, -1, 4, -1)));
			__m128i pixels1 = _mm_or_si128(_mm_or_si128(_mm_shuffle_epi8(r, _mm_setr_epi8(-1, -1, 6, -1, -1, 7, -1, -1, 8, -1, -1, 9, -1, -1, 10, -1)), _mm_shuffle_epi8(g, _mm_setr_epi8(5, -1, -1, 6, -1, -1, 7, -1, -1, 8, -1, -1, 9, -1, -1, 10))), _mm_shuffle_epi8(b, _mm_setr_epi8(-1, 5, -1, -1, 6, -1, -1, 7, -1, -1, 8, -1, -1, 9, -1, -1)));
			__m128i pixels2 = _mm_or_si128(_mm_or_si128(_mm_shuffle_epi8(r, _mm_setr_epi8(-1, 11, -1, -1, 12, -1, -1, 13, -1, -1, 14, -1, -1, 15, -1, -1)), _mm_shuffle_epi8(g, _mm_setr_epi8(-1, -1, 11, -1, -1, 12, -1, -1, 13, -1, -1, 14, -1, -1, 15, -1))), _mm_shuffle_epi8(b, _mm_setr_epi8(10, -1, -1, 11, -1, -1, 12, -1, -1, 13, -1, -1, 14, -1, -1, 15)));
			_mm_storeu_si128((__m128i *)dst, pixels0);
			_mm_storeu_si128((__m128i *)(dst + 16), pixels1);
			_mm_storeu_si128((__m128i *)(dst + 32), pixels2);

		}

		dst += 16 * out_ch;

	}

	for(; x < width; ++x) {
		uint32_t idx = ffpng__sample_bits(src, x, bd);
		dst[0] = plte[idx];
		dst[1] = plte[idx + 16];
		dst[2] = plte[idx + 32];

		if(out_ch == 4) {
			dst[3] = trns[idx];

		}

		dst += out_ch;

	}
}

// [=]===^=[ ffpng__expand_gray ]====================================================[=]
__attribute__((always_inline))
static inline void ffpng__expand_gray(uint8_t *src, uint8_t *dst, uint32_t width, uint32_t bd, uint32_t tgray, uint32_t out_ch) {
	uint32_t scale = 255 / ((1u << bd) - 1);
	__m128i key = _mm_set1_epi8(tgray * scale);
	uint32_t x = 0;

	for(; x + 16 <= width; x += 16) {
		__m128i gray;

		if(bd == 1) {
			uint16_t bits;
			memcpy(&bits, src + x / 8, 2);
			__m128i bytes = _mm_shuffle_epi8(_mm_cvtsi32_si128(bits), _mm_set_epi64x(0x0101010101010101, 0));
			__m128i mask = _mm_set1_epi64x(0x0102040810204080);
			gray = _mm_cmpeq_epi8(_mm_and_si128(bytes, mask), mask);

		} else if(bd == 2) {
			uint32_t bits;
			memcpy(&bits, src + x / 4, 4);
			__m128i bytes = _mm_shuffle_epi8(_mm_cvtsi32_si128(bits), _mm_set_epi32(0x03030303, 0x02020202, 0x01010101, 0));
			__m128i mask = _mm_set1_epi32(0x01041040);
			__m128i lo = _mm_cmpeq_epi8(_mm_and_si128(bytes, mask), mask);
			__m128i hi = _mm_cmpeq_epi8(_mm_and_si128(_mm_srli_epi16(bytes, 1), mask), mask);
			gray = _mm_or_si128(_mm_and_si128(lo, _mm_set1_epi8(0x55)), _mm_andnot_si128(_mm_set1_epi8(0x55), hi));

		} else {
			__m128i bytes = _mm_loadl_epi64((__m128i *)(src + x / 2));
			__m128i samples = _mm_and_si128(_mm_unpacklo_epi8(_mm_srli_epi16(bytes, 4), bytes), _mm_set1_epi8(15));
			gray = _mm_or_si128(samples, _mm_slli_epi16(samples, 4));

		}

		if(out_ch == 2) {
			__m128i alpha = _mm_xor_si128(_mm_cmpeq_epi8(gray, key), _mm_set1_epi8(-1));
			_mm_storeu_si128((__m128i *)dst, _mm_unpacklo_epi8(gray, alpha));
			_mm_storeu_si128((__m128i *)(dst + 16), _mm_unpackhi_epi8(gray, alpha));

		} else {
			_mm_storeu_si128((__m128i *)dst, gray);

		}

		dst += 16 * out_ch;

	}

	for(; x < width; ++x) {
		uint32_t sample = ffpng__sample_bits(src, x, bd);
		dst[0] = (uint8_t)(sample * scale);

		if(out_ch == 2) {
			dst[1] = sample == tgray ? 0 : 0xff;

		}

		dst += out_ch;

	}
}

// [=]===^=[ ffpng__expand_rgb8 ]====================================================[=]
static inline void ffpng__expand_rgb8(uint8_t *src, uint8_t *dst, uint32_t width, uint32_t *pal32) {
	uint32_t x = 0;

	// NOTE(peter): Palette entries have zero high bytes. A third pixel absorbs the two-byte store overlap.
#pragma GCC unroll 4
	for(; width - x > 2; x += 2) {
		uint64_t pair = pal32[src[x]] | ((uint64_t)pal32[src[x + 1]] << 24);
		memcpy(dst, &pair, 8);
		dst += 6;

	}

	if(width - x == 2) {
		memcpy(dst, &pal32[src[x]], 4);
		++x;
		dst += 3;

	}

	memcpy(dst, &pal32[src[x]], 3);

}

// [=]===^=[ ffpng__expand_row ]======================================================[=]
static void ffpng__expand_row(uint8_t *src, uint8_t *dst, uint32_t width, uint32_t bd, int32_t ct, uint8_t *plte, uint8_t *trns, uint32_t trns_len, uint32_t out_ch, uint32_t *pal32) {
	if(bd == 8 && (ct == 6 || ct == 4 || (ct == 2 && out_ch == 3) || (ct == 0 && out_ch == 1))) {
		memcpy(dst, src, (size_t)width * out_ch);
		return;
	}
	switch(ct) {
		case 0: {
			uint32_t maxval = (1u << bd) - 1;
			uint32_t tgray = (trns_len >= 2) ? (((uint32_t)trns[0] << 8 | trns[1]) & maxval) : 0xffffffffu;

			if(bd == 1) {
				ffpng__expand_gray(src, dst, width, 1, tgray, out_ch);

			} else if(bd == 2) {
				ffpng__expand_gray(src, dst, width, 2, tgray, out_ch);

			} else if(bd == 4) {
				ffpng__expand_gray(src, dst, width, 4, tgray, out_ch);

			} else {
				for(uint32_t x = 0; x < width; ++x) {
					uint32_t sample = bd == 16 ? ((uint32_t)src[x * 2] << 8) | src[x * 2 + 1] : src[x];
					dst[0] = src[x * (bd / 8)];

					if(out_ch == 2) {
						dst[1] = sample == tgray ? 0 : 0xff;

					}

					dst += out_ch;

				}
			}
		} break;

		case 2: {
			uint32_t maxval = (1u << bd) - 1;
			uint32_t tr = 0xffffffffu, tg = 0, tb = 0;

			if(trns_len >= 6) {
				tr = ((uint32_t)trns[0] << 8 | trns[1]) & maxval;
				tg = ((uint32_t)trns[2] << 8 | trns[3]) & maxval;
				tb = ((uint32_t)trns[4] << 8 | trns[5]) & maxval;
			}
			for(uint32_t x = 0; x < width; ++x) {
				uint32_t r16, g16, b16;
				if(bd == 16) {
					r16 = (uint32_t)src[x * 6 + 0] << 8 | src[x * 6 + 1];
					g16 = (uint32_t)src[x * 6 + 2] << 8 | src[x * 6 + 3];
					b16 = (uint32_t)src[x * 6 + 4] << 8 | src[x * 6 + 5];
					dst[0] = src[x * 6 + 0];
					dst[1] = src[x * 6 + 2];
					dst[2] = src[x * 6 + 4];

				} else {
					r16 = src[x * 3 + 0];
					g16 = src[x * 3 + 1];
					b16 = src[x * 3 + 2];
					dst[0] = src[x * 3 + 0];
					dst[1] = src[x * 3 + 1];
					dst[2] = src[x * 3 + 2];
				}
				if(out_ch == 4) {
					dst[3] = (r16 == tr && g16 == tg && b16 == tb) ? 0 : 0xff;
				}
				dst += out_ch;
			}
		} break;

		case 3: {
			if(bd == 8 && out_ch == 4) {
				for(uint32_t x = 0; x < width; ++x) {
					memcpy(dst + (size_t)x * 4, &pal32[src[x]], 4);
				}

			} else if(bd == 8) {
				ffpng__expand_rgb8(src, dst, width, pal32);

			} else if(bd == 1) {
				if(out_ch == 4) {
					ffpng__expand_packed(src, dst, width, 1, plte, trns, 4);

				} else {
					ffpng__expand_packed(src, dst, width, 1, plte, trns, 3);

				}

			} else if(bd == 2) {
				if(out_ch == 4) {
					ffpng__expand_packed(src, dst, width, 2, plte, trns, 4);

				} else {
					ffpng__expand_packed(src, dst, width, 2, plte, trns, 3);

				}

			} else {
				if(out_ch == 4) {
					ffpng__expand_packed(src, dst, width, 4, plte, trns, 4);

				} else {
					ffpng__expand_packed(src, dst, width, 4, plte, trns, 3);

				}
			}
		} break;

		case 4: {
			for(uint32_t x = 0; x < width; ++x) {
				if(bd == 16) {
					dst[0] = src[x * 4 + 0];
					dst[1] = src[x * 4 + 2];

				} else {
					dst[0] = src[x * 2 + 0];
					dst[1] = src[x * 2 + 1];
				}
				dst += out_ch;
			}
		} break;

		case 6: {
			__m256i mask = _mm256_set1_epi16(0xff);
			uint32_t x = 0;

			for(; x + 8 <= width; x += 8) {
				__m256i first = _mm256_and_si256(_mm256_loadu_si256((__m256i *)src), mask);
				__m256i second = _mm256_and_si256(_mm256_loadu_si256((__m256i *)(src + 32)), mask);
				_mm256_storeu_si256((__m256i *)dst, _mm256_permute4x64_epi64(_mm256_packus_epi16(first, second), 0xd8));
				src += 64;
				dst += 32;

			}

			for(; x < width; ++x) {
				dst[0] = src[0];
				dst[1] = src[2];
				dst[2] = src[4];
				dst[3] = src[6];
				src += 8;
				dst += 4;

			}
		} break;
	}
}

// [=]===^=[ ffpng__sink_consume ]====================================================[=]
// Only rows beyond window can be mutated before inflate completes; a zero window performs the final drain.
static int32_t ffpng__sink_consume(struct ffpng__sink *s, size_t pos, size_t window) {
	while(s->crow < s->height && (size_t)(s->crow + 1) * s->stride + window <= pos) {
		uint8_t *cur = s->raw + (size_t)s->crow * s->stride + 1;

		if(s->raw == s->pixels) {
			// NOTE(peter): The compacted destination precedes cur, so forward reconstruction preserves unread residuals.
			uint8_t *dst = s->pixels + (size_t)s->crow * s->row_bytes;

			if(!cur[-1]) {
				memmove(dst, cur, s->row_bytes);

			} else if(ffpng__unfilter_row(dst, cur, s->prev, cur[-1], s->row_bytes, s->bpp)) {
				return -1;

			}

			s->prev = dst;

		} else {
			uint8_t *dst = s->pixels + (size_t)s->crow * s->width * s->out_ch;

			if(cur[-1] && ffpng__unfilter_row(cur, cur, s->prev, cur[-1], s->row_bytes, s->bpp)) {
				return -1;

			}

			if(s->pal32 && s->out_ch == 3) {
				ffpng__expand_rgb8(cur, dst, s->width, s->pal32);

			} else {
				ffpng__expand_row(cur, dst, s->width, s->bd, s->ct, s->plte, s->trns, s->eff_trns, s->out_ch, s->pal32);

			}

			s->prev = cur;

		}

		++s->crow;
	}
	return 0;
}

// [=]===^=[ ffpng__small_fixed_decode ]==============================================[=]
static inline int32_t ffpng__small_fixed_decode(struct ffpng__bitreader *b) {
	static uint16_t fixed[512] = { // NOTE(peter): RFC 1951 fixed codes indexed LSB first, with the shift count in the low six bits.
		0x4007, 0x1408, 0x0408, 0x4608, 0x4407, 0x1c08, 0x0c08, 0x3009, 0x4207, 0x1808, 0x0808, 0x2809, 0x0008, 0x2008, 0x1008, 0x3809,
		0x4107, 0x1608, 0x0608, 0x2409, 0x4507, 0x1e08, 0x0e08, 0x3409, 0x4307, 0x1a08, 0x0a08, 0x2c09, 0x0208, 0x2208, 0x1208, 0x3c09,
		0x4087, 0x1508, 0x0508, 0x4708, 0x4487, 0x1d08, 0x0d08, 0x3209, 0x4287, 0x1908, 0x0908, 0x2a09, 0x0108, 0x2108, 0x1108, 0x3a09,
		0x4187, 0x1708, 0x0708, 0x2609, 0x4587, 0x1f08, 0x0f08, 0x3609, 0x4387, 0x1b08, 0x0b08, 0x2e09, 0x0308, 0x2308, 0x1308, 0x3e09,
		0x4047, 0x1488, 0x0488, 0x4688, 0x4447, 0x1c88, 0x0c88, 0x3109, 0x4247, 0x1888, 0x0888, 0x2909, 0x0088, 0x2088, 0x1088, 0x3909,
		0x4147, 0x1688, 0x0688, 0x2509, 0x4547, 0x1e88, 0x0e88, 0x3509, 0x4347, 0x1a88, 0x0a88, 0x2d09, 0x0288, 0x2288, 0x1288, 0x3d09,
		0x40c7, 0x1588, 0x0588, 0x4788, 0x44c7, 0x1d88, 0x0d88, 0x3309, 0x42c7, 0x1988, 0x0988, 0x2b09, 0x0188, 0x2188, 0x1188, 0x3b09,
		0x41c7, 0x1788, 0x0788, 0x2709, 0x45c7, 0x1f88, 0x0f88, 0x3709, 0x43c7, 0x1b88, 0x0b88, 0x2f09, 0x0388, 0x2388, 0x1388, 0x3f09,
		0x4007, 0x1448, 0x0448, 0x4648, 0x4407, 0x1c48, 0x0c48, 0x3089, 0x4207, 0x1848, 0x0848, 0x2889, 0x0048, 0x2048, 0x1048, 0x3889,
		0x4107, 0x1648, 0x0648, 0x2489, 0x4507, 0x1e48, 0x0e48, 0x3489, 0x4307, 0x1a48, 0x0a48, 0x2c89, 0x0248, 0x2248, 0x1248, 0x3c89,
		0x4087, 0x1548, 0x0548, 0x4748, 0x4487, 0x1d48, 0x0d48, 0x3289, 0x4287, 0x1948, 0x0948, 0x2a89, 0x0148, 0x2148, 0x1148, 0x3a89,
		0x4187, 0x1748, 0x0748, 0x2689, 0x4587, 0x1f48, 0x0f48, 0x3689, 0x4387, 0x1b48, 0x0b48, 0x2e89, 0x0348, 0x2348, 0x1348, 0x3e89,
		0x4047, 0x14c8, 0x04c8, 0x46c8, 0x4447, 0x1cc8, 0x0cc8, 0x3189, 0x4247, 0x18c8, 0x08c8, 0x2989, 0x00c8, 0x20c8, 0x10c8, 0x3989,
		0x4147, 0x16c8, 0x06c8, 0x2589, 0x4547, 0x1ec8, 0x0ec8, 0x3589, 0x4347, 0x1ac8, 0x0ac8, 0x2d89, 0x02c8, 0x22c8, 0x12c8, 0x3d89,
		0x40c7, 0x15c8, 0x05c8, 0x47c8, 0x44c7, 0x1dc8, 0x0dc8, 0x3389, 0x42c7, 0x19c8, 0x09c8, 0x2b89, 0x01c8, 0x21c8, 0x11c8, 0x3b89,
		0x41c7, 0x17c8, 0x07c8, 0x2789, 0x45c7, 0x1fc8, 0x0fc8, 0x3789, 0x43c7, 0x1bc8, 0x0bc8, 0x2f89, 0x03c8, 0x23c8, 0x13c8, 0x3f89,
		0x4007, 0x1408, 0x0408, 0x4608, 0x4407, 0x1c08, 0x0c08, 0x3049, 0x4207, 0x1808, 0x0808, 0x2849, 0x0008, 0x2008, 0x1008, 0x3849,
		0x4107, 0x1608, 0x0608, 0x2449, 0x4507, 0x1e08, 0x0e08, 0x3449, 0x4307, 0x1a08, 0x0a08, 0x2c49, 0x0208, 0x2208, 0x1208, 0x3c49,
		0x4087, 0x1508, 0x0508, 0x4708, 0x4487, 0x1d08, 0x0d08, 0x3249, 0x4287, 0x1908, 0x0908, 0x2a49, 0x0108, 0x2108, 0x1108, 0x3a49,
		0x4187, 0x1708, 0x0708, 0x2649, 0x4587, 0x1f08, 0x0f08, 0x3649, 0x4387, 0x1b08, 0x0b08, 0x2e49, 0x0308, 0x2308, 0x1308, 0x3e49,
		0x4047, 0x1488, 0x0488, 0x4688, 0x4447, 0x1c88, 0x0c88, 0x3149, 0x4247, 0x1888, 0x0888, 0x2949, 0x0088, 0x2088, 0x1088, 0x3949,
		0x4147, 0x1688, 0x0688, 0x2549, 0x4547, 0x1e88, 0x0e88, 0x3549, 0x4347, 0x1a88, 0x0a88, 0x2d49, 0x0288, 0x2288, 0x1288, 0x3d49,
		0x40c7, 0x1588, 0x0588, 0x4788, 0x44c7, 0x1d88, 0x0d88, 0x3349, 0x42c7, 0x1988, 0x0988, 0x2b49, 0x0188, 0x2188, 0x1188, 0x3b49,
		0x41c7, 0x1788, 0x0788, 0x2749, 0x45c7, 0x1f88, 0x0f88, 0x3749, 0x43c7, 0x1b88, 0x0b88, 0x2f49, 0x0388, 0x2388, 0x1388, 0x3f49,
		0x4007, 0x1448, 0x0448, 0x4648, 0x4407, 0x1c48, 0x0c48, 0x30c9, 0x4207, 0x1848, 0x0848, 0x28c9, 0x0048, 0x2048, 0x1048, 0x38c9,
		0x4107, 0x1648, 0x0648, 0x24c9, 0x4507, 0x1e48, 0x0e48, 0x34c9, 0x4307, 0x1a48, 0x0a48, 0x2cc9, 0x0248, 0x2248, 0x1248, 0x3cc9,
		0x4087, 0x1548, 0x0548, 0x4748, 0x4487, 0x1d48, 0x0d48, 0x32c9, 0x4287, 0x1948, 0x0948, 0x2ac9, 0x0148, 0x2148, 0x1148, 0x3ac9,
		0x4187, 0x1748, 0x0748, 0x26c9, 0x4587, 0x1f48, 0x0f48, 0x36c9, 0x4387, 0x1b48, 0x0b48, 0x2ec9, 0x0348, 0x2348, 0x1348, 0x3ec9,
		0x4047, 0x14c8, 0x04c8, 0x46c8, 0x4447, 0x1cc8, 0x0cc8, 0x31c9, 0x4247, 0x18c8, 0x08c8, 0x29c9, 0x00c8, 0x20c8, 0x10c8, 0x39c9,
		0x4147, 0x16c8, 0x06c8, 0x25c9, 0x4547, 0x1ec8, 0x0ec8, 0x35c9, 0x4347, 0x1ac8, 0x0ac8, 0x2dc9, 0x02c8, 0x22c8, 0x12c8, 0x3dc9,
		0x40c7, 0x15c8, 0x05c8, 0x47c8, 0x44c7, 0x1dc8, 0x0dc8, 0x33c9, 0x42c7, 0x19c8, 0x09c8, 0x2bc9, 0x01c8, 0x21c8, 0x11c8, 0x3bc9,
		0x41c7, 0x17c8, 0x07c8, 0x27c9, 0x45c7, 0x1fc8, 0x0fc8, 0x37c9, 0x43c7, 0x1bc8, 0x0bc8, 0x2fc9, 0x03c8, 0x23c8, 0x13c8, 0x3fc9
	};
	uint32_t entry = fixed[b->bitbuf & 511];
	b->bitbuf >>= entry & 63;
	b->bitcnt -= entry & 63;
	return (int32_t)(entry >> 6);

}

// [=]===^=[ ffpng__inflate_small_dynamic_tables ]====================================[=]
static int32_t ffpng__inflate_small_dynamic_tables(struct ffpng__bitreader *b, struct ffpng__small_huff *lit, struct ffpng__small_huff *dist) {
	uint32_t hlit = ffpng__getbits(b, 5) + 257;
	uint32_t hdist = ffpng__getbits(b, 5) + 1;
	uint32_t hclen = ffpng__getbits(b, 4) + 4;

	uint8_t cl_lengths[19] = { 0 };
	for(uint32_t i = 0; i < hclen; ++i) {
		cl_lengths[ffpng__clcidx[i]] = (uint8_t)ffpng__getbits(b, 3);
	}
	struct ffpng__small_cl_huff cl;
	if(ffpng__small_cl_huff_build(&cl, cl_lengths) != 0) {
		return -1;
	}

	uint8_t lengths[288 + 32];
	uint32_t n = 0;
	uint32_t total = hlit + hdist;
	while(n < total) {
		int32_t sym = ffpng__small_cl_huff_decode(b, &cl);
		if(sym < 0) {
			return -1;
		}
		if(sym < 16) {
			lengths[n++] = (uint8_t)sym;

		} else if(sym == 16) {
			if(n == 0) {
				return -1;
			}
			uint32_t rep = ffpng__getbits(b, 2) + 3;
			uint8_t prev = lengths[n - 1];
			while(rep-- && n < total) {
				lengths[n++] = prev;
			}

		} else if(sym == 17) {
			uint32_t rep = ffpng__getbits(b, 3) + 3;
			while(rep-- && n < total) {
				lengths[n++] = 0;
			}

		} else {
			uint32_t rep = ffpng__getbits(b, 7) + 11;
			while(rep-- && n < total) {
				lengths[n++] = 0;
			}
		}
	}

	if(ffpng__small_huff_build(lit, lengths, hlit, 0) != 0 || ffpng__small_huff_build(dist, lengths + hlit, hdist, 1) != 0) {
		return -1;
	}
	return 0;
}

// [=]===^=[ ffpng__inflate_small_fixed_block ]=======================================[=]
__attribute__((always_inline))
static inline int32_t ffpng__inflate_small_fixed_block(struct ffpng__bitreader *b, uint8_t *out, size_t outsize, size_t *outpos) {
	size_t pos = *outpos;
	for(;;) {
		if(b->in + 8 <= b->end && pos + 3 <= outsize) {
			ffpng__refill(b);
			int32_t sym = ffpng__small_fixed_decode(b);
			if(sym < 256) {
				out[pos++] = (uint8_t)sym;
				sym = ffpng__small_fixed_decode(b);
				if(sym < 256) {
					out[pos++] = (uint8_t)sym;
					sym = ffpng__small_fixed_decode(b);
					if(sym < 256) {
						out[pos++] = (uint8_t)sym;
						continue;
					}
				}
			}
			if(sym == 256) {
				*outpos = pos;
				return 0;
			}
			if(ffpng__small_do_fixed_match(b, (uint32_t)sym, out, &pos, outsize)) {
				*outpos = pos;
				return -1;
			}
			continue;
		}

		ffpng__refill(b);
		int32_t sym = ffpng__small_fixed_decode(b);
		if(sym < 256) {
			if(pos >= outsize) {
				*outpos = pos;
				return -1;
			}
			out[pos++] = (uint8_t)sym;
			continue;
		}
		if(sym == 256) {
			*outpos = pos;
			return 0;
		}
		if(ffpng__small_do_fixed_match(b, (uint32_t)sym, out, &pos, outsize)) {
			*outpos = pos;
			return -1;
		}
	}
}

// [=]===^=[ ffpng__inflate_small_dynamic_block ]=====================================[=]
static int32_t ffpng__inflate_small_dynamic_block(struct ffpng__bitreader *b, struct ffpng__small_huff *lit, struct ffpng__small_huff *dist, uint8_t *out, size_t outsize, size_t *outpos) {
	size_t pos = *outpos;
	for(;;) {
		if(b->in + 8 <= b->end && pos + 3 <= outsize) {
			ffpng__refill(b);
			int32_t sym = ffpng__small_huff_decode_nf(b, lit);
			if(sym < 256) {
				out[pos++] = (uint8_t)sym;
				sym = ffpng__small_huff_decode_nf(b, lit);
				if(sym < 256) {
					out[pos++] = (uint8_t)sym;
					sym = ffpng__small_huff_decode_nf(b, lit);
					if(sym < 256) {
						out[pos++] = (uint8_t)sym;
						continue;
					}
				}
			}
			if(sym == 256) {
				*outpos = pos;
				return 0;
			}
			if(sym < 0 || ffpng__small_do_match(b, (uint32_t)sym, dist, out, &pos, outsize)) {
				*outpos = pos;
				return -1;
			}
			continue;
		}

		int32_t sym = ffpng__small_huff_decode(b, lit);
		if(sym < 256) {
			if(sym < 0 || pos >= outsize) {
				*outpos = pos;
				return -1;
			}
			out[pos++] = (uint8_t)sym;
			continue;
		}
		if(sym == 256) {
			*outpos = pos;
			return 0;
		}
		if(ffpng__small_do_match(b, (uint32_t)sym, dist, out, &pos, outsize)) {
			*outpos = pos;
			return -1;
		}
	}
}

// [=]===^=[ ffpng__inflate_small_stream ]============================================[=]
__attribute__((noinline, aligned(512), flatten))
static int32_t ffpng__inflate_small_stream(uint8_t *in, size_t inlen, uint8_t *out, size_t outsize) {
	struct ffpng__bitreader b = { in + 2, in + inlen, 0, 0 };
	size_t outpos = 0;
	for(;;) {
		uint32_t bfinal = ffpng__getbits(&b, 1);
		uint32_t btype = ffpng__getbits(&b, 2);
		if(btype == 0) {
			uint32_t drop = b.bitcnt & 7;
			b.bitbuf >>= drop;
			b.bitcnt -= drop;
			uint32_t len = ffpng__getbits(&b, 16);
			uint32_t nlen = ffpng__getbits(&b, 16);
			if((len ^ 0xffff) != nlen || outpos + len > outsize || len > b.bitcnt / 8 + (size_t)(b.end - b.in)) {
				return -1;
			}
			uint32_t buffered = len < b.bitcnt / 8 ? len : b.bitcnt / 8;
			for(uint32_t i = 0; i < buffered; ++i) {
				out[outpos++] = (uint8_t)b.bitbuf;
				b.bitbuf >>= 8;
				b.bitcnt -= 8;
			}
			uint32_t remaining = len - buffered;
			if(remaining) {
				b.bitbuf = 0;
				memcpy(out + outpos, b.in, remaining);
				b.in += remaining;
				outpos += remaining;
			}

		} else if(btype == 1) {
			if(ffpng__inflate_small_fixed_block(&b, out, outsize, &outpos)) {
				return -1;
			}

		} else if(btype == 2) {
			struct ffpng__small_huff lit;
			struct ffpng__small_huff dist;
			if(ffpng__inflate_small_dynamic_tables(&b, &lit, &dist) || ffpng__inflate_small_dynamic_block(&b, &lit, &dist, out, outsize, &outpos)) {
				return -1;
			}

		} else {
			return -1;
		}
		if(bfinal) {
			break;
		}
	}
	return outpos == outsize ? 0 : -1;
}

// [=]===^=[ ffpng__refill_values ]===================================================[=]
static inline void ffpng__refill_values(uint8_t **in, uint8_t *end, uint64_t *bitbuf, uint32_t *bitcnt) {
	if(*in + 8 <= end) {
		uint64_t chunk;
		memcpy(&chunk, *in, 8);
		*bitbuf |= chunk << (uint8_t)*bitcnt;
		uint32_t count = (uint8_t)*bitcnt;
		uint32_t advance = (63 - count) >> 3;
		*in += advance;
		*bitcnt += advance << 3;
	}
}

// [=]===^=[ ffpng__inflate_block ]===================================================[=]
__attribute__((always_inline))
static inline int32_t ffpng__inflate_block(struct ffpng__bitreader *restrict b, struct ffpng__huff *lit, struct ffpng__huff *dist, uint8_t *restrict out, size_t outsize, size_t *outpos, uint32_t big, struct ffpng__sink *sink, uint32_t literal_only, struct ffpng__whole *whole, uint32_t checked) {
	if(literal_only) {
		size_t pos = *outpos;

		for(;;) {
			size_t limit = outsize;

			if(sink && outsize - pos > FFPNG__STREAM_CHUNK) {
				limit = pos + FFPNG__STREAM_CHUNK;

			}

			if((size_t)(b->end - b->in) >= 8 && limit - pos >= 9) {
				// NOTE(peter): Two low padding bits turn the next key into a byte offset. Refill from the first whole unread byte.
				uint64_t bits = b->bitbuf << 2;
				uint32_t count = (b->bitcnt & 7) + 2;
				uint8_t *in = b->in - (b->bitcnt >> 3);

				ffpng__refill_values(&in, b->end, &bits, &count);
				uint32_t entry = *(uint32_t *)((uint8_t *)lit->comb + (bits & 0x3ffc));

				// NOTE(peter): Zero consumes no bits or bytes, so lookahead stops at EOB or a long code.
				for(;;) {
#pragma GCC unroll 3
					for(uint32_t i = 0; i < 3; ++i) {
						uint32_t payload = entry >> 8;
						bits >>= entry & 63;
						memcpy(out + pos, &payload, 4);
						pos += (entry >> 6) & 3;
						count -= entry;
						entry = *(uint32_t *)((uint8_t *)lit->comb + (bits & 0x3ffc));

					}

					count &= 63;

					if(!entry || (size_t)(b->end - in) < 8 || limit - pos < 9) {
						break;

					}

					uint64_t chunk;
					memcpy(&chunk, in, 8);
					bits |= chunk << count;
					uint32_t advance = (63 - count) >> 3;
					in += advance;
					count += advance << 3;

				}

				b->in = in;
				b->bitbuf = bits >> 2;
				b->bitcnt = count - 2;

			}

			if(limit < outsize && limit - pos < 9 && ffpng__sink_consume(sink, pos, FFPNG__INFLATE_WINDOW)) {
				return -1;

			}

			if(b->bitcnt < 16) {
				ffpng__refill(b);

			}

			uint32_t key = ffpng__bit_reverse16((uint32_t)b->bitbuf & 0xffff, 16);
			uint32_t s = 1;

			while((int32_t)key >= lit->maxcode[s]) {
				++s;

			}

			if(s == 16) {
				return -1;

			}

			uint32_t idx = (key >> (16 - s)) - lit->firstcode[s] + lit->firstsymbol[s];
			uint32_t sym = lit->value[idx];
			b->bitbuf >>= s;
			b->bitcnt -= s;

			if(sym == 256) {
				*outpos = pos;
				return 0;

			}

			if(pos == outsize) {
				return -1;

			}

			out[pos++] = (uint8_t)sym;

		}
	}

#if FFPNG__TEST_ZEN4_INFLATER
	size_t pos = *outpos;
	for(;;) {
		if(big) {
			ffpng__refill(b);
			uint32_t e1 = lit->comb[b->bitbuf & ((1u << FFPNG__FAST12_BITS) - 1)];
			for(;;) {
				size_t chunk_end = outsize;
				if(sink) {
					chunk_end = pos + FFPNG__STREAM_CHUNK;
					if(chunk_end > outsize) {
						chunk_end = outsize;
					}
				}
				while(b->in + 8 <= b->end && pos + 8 <= chunk_end) {
					if(e1 & FFPNG__COMB_LIT) {
						uint32_t e2 = lit->comb[(b->bitbuf >> (uint8_t)e1) & ((1u << FFPNG__FAST12_BITS) - 1)];
						uint32_t e3 = lit->comb[(b->bitbuf >> ((uint8_t)e1 + (uint8_t)e2)) & ((1u << FFPNG__FAST12_BITS) - 1)];
						uint32_t e4 = 0;
						if(__builtin_expect(big == 1, 1)) {
							e4 = lit->comb[(b->bitbuf >> ((uint8_t)e1 + (uint8_t)e2 + (uint8_t)e3)) & ((1u << FFPNG__FAST12_BITS) - 1)];
						}
						uint16_t v1 = (uint16_t)(e1 >> 16);
						memcpy(out + pos, &v1, 2);
						pos += (e1 >> 12) & 3;
						if(e2 & FFPNG__COMB_LIT) {
							uint16_t v2 = (uint16_t)(e2 >> 16);
							memcpy(out + pos, &v2, 2);
							pos += (e2 >> 12) & 3;
							if(e3 & FFPNG__COMB_LIT) {
								if(big > 1) {
									e4 = lit->comb[(b->bitbuf >> ((uint8_t)e1 + (uint8_t)e2 + (uint8_t)e3)) & ((1u << FFPNG__FAST12_BITS) - 1)];
								}
								uint16_t v3 = (uint16_t)(e3 >> 16);
								memcpy(out + pos, &v3, 2);
								pos += (e3 >> 12) & 3;
								b->bitbuf >>= (uint8_t)e1 + (uint8_t)e2 + (uint8_t)e3;
								b->bitcnt -= (uint8_t)e1 + (uint8_t)e2 + (uint8_t)e3;
								e1 = e4;
								ffpng__refill(b);
								continue;
							}
							b->bitbuf >>= (uint8_t)e1 + (uint8_t)e2;
							b->bitcnt -= (uint8_t)e1 + (uint8_t)e2;
							e1 = e3;

						} else {
							b->bitbuf >>= (uint8_t)e1;
							b->bitcnt -= (uint8_t)e1;
							e1 = e2;
						}
						ffpng__refill(b);
					}
					if(e1 == 0) {
						break;
					}
					b->bitbuf >>= (uint8_t)e1;
					b->bitcnt -= (uint8_t)e1;
					if(e1 & FFPNG__COMB_EOB) {
						*outpos = pos;
						return 0;
					}
					size_t length = ((e1 >> 16) & 0x1ff) + ffpng__getbits(b, (e1 >> 8) & 7);
					uint32_t de = dist->dist_comb[b->bitbuf & ((1u << FFPNG__FAST_BITS) - 1)];
					size_t distance;
					if(de) {
						uint32_t dcb = de & 15;
						uint32_t dex = (de >> 4) & 15;
						distance = (de >> 8) + ((b->bitbuf >> dcb) & (((uint32_t)1 << dex) - 1));
						b->bitbuf >>= dcb + dex;
						b->bitcnt -= dcb + dex;

					} else {
						int32_t dsym = ffpng__huff_decode(b, dist);
						if(dsym < 0 || dsym >= 30) {
							*outpos = pos;
							return -1;
						}
						distance = ffpng__dist_base[dsym] + ffpng__getbits(b, ffpng__dist_extra[dsym]);
					}
					if((checked && distance > pos) || pos + length > outsize) {
						*outpos = pos;
						return -1;
					}
					ffpng__refill(b);
					e1 = lit->comb[b->bitbuf & ((1u << FFPNG__FAST12_BITS) - 1)];
					ffpng__copy_match(out, pos, distance, length);
					pos += length;
				}
				if(b->in + 8 <= b->end && pos + 8 <= chunk_end) {
					break;
				}
				if(sink) {
					if(ffpng__sink_consume(sink, pos, FFPNG__INFLATE_WINDOW) != 0) {
						*outpos = pos;
						return -1;
					}
					if(b->in + 8 <= b->end && chunk_end < outsize) {
						continue;
					}
				}
				break;
			}

		} else if(b->in + 8 <= b->end && pos + 3 <= outsize) {
			ffpng__refill(b);
			int32_t sym = ffpng__huff_decode_nf(b, lit);
			if(sym < 256) {
				out[pos++] = (uint8_t)sym;
				sym = ffpng__huff_decode_nf(b, lit);
				if(sym < 256) {
					out[pos++] = (uint8_t)sym;
					sym = ffpng__huff_decode_nf(b, lit);
					if(sym < 256) {
						out[pos++] = (uint8_t)sym;
						continue;
					}
				}
			}
			if(sym == 256) {
				*outpos = pos;
				return 0;
			}
			if(sym < 0) {
				*outpos = pos;
				return -1;
			}
			if(ffpng__do_match_small(b, (uint32_t)sym, dist, out, &pos, outsize)) {
				*outpos = pos;
				return -1;
			}
			continue;
		}

		int32_t sym = big ? ffpng__huff_decode_full(b, lit, whole) : ffpng__huff_decode(b, lit);
		if(sym < 256) {
			if(sym < 0 || pos >= outsize) {
				*outpos = pos;
				return -1;
			}
			out[pos++] = (uint8_t)sym;
			continue;
		}
		if(sym == 256) {
			*outpos = pos;
			return 0;
		}
		if(big ? ffpng__do_match(b, (uint32_t)sym, dist, out, &pos, outsize) : ffpng__do_match_small(b, (uint32_t)sym, dist, out, &pos, outsize)) {
			*outpos = pos;
			return -1;
		}
	}
#else
	size_t pos = *outpos;
	uint8_t *in = b->in;
	uint8_t *end = b->end;
	uint64_t bitbuf = b->bitbuf;
	uint32_t bitcnt = b->bitcnt;
	for(;;) {
		if(big && (whole || (size_t)(end - in) >= 8)) {
			uint32_t pad = whole ? 0 : 2;

			if(!whole) {
				// NOTE(peter): Two padding bits turn the next 12-bit key into a byte offset without scaling the load.
				in -= bitcnt >> 3;
				bitcnt = (bitcnt & 7) + 2;
				bitbuf <<= 2;

			}

			ffpng__refill_values(&in, end, &bitbuf, &bitcnt);
			uint32_t idx = (bitbuf >> pad) & 4095;
			uint32_t control = whole ? whole->controls[idx] : 0;
			uint32_t e1 = whole ? 0 : lit->comb[idx];
			// Chunk boundaries amortize consumer table eviction while keeping consumed rows beyond the back-reference window.
			for(;;) {
				size_t chunk_end = outsize;
				if(sink) {
					chunk_end = pos + FFPNG__STREAM_CHUNK;
					if(chunk_end > outsize) {
						chunk_end = outsize;
					}
				}
				while(in + 8 <= end && (!whole || !checked || pos >= 129) && pos + (whole ? 32 : 8) <= chunk_end) {
					if(whole) {
						// NOTE(peter): Two 25-bit steps leave the next 12-bit key in the 64-bit lookahead. Literal steps copy from initialized history past their output.
						if(__builtin_expect(control < 32, 1)) {
							uint8_t *dst = out + pos;

#pragma GCC unroll 2
							for(uint32_t i = 0; i < 2; ++i) {
								uint32_t prev = idx;
								uint32_t saved = bitbuf;
								bitbuf >>= control;
								bitcnt -= control;
								idx = bitbuf & 4095;
								control = whole->controls[idx];
								struct ffpng__step step = whole->steps[prev];
								uint16_t low = step.value;
								size_t distance = (step.value >> 16) + ((saved >> step.shift) & low);

								if(checked && distance > (size_t)(dst - out)) {
									*outpos = dst - out;
									return -1;

								}

								memcpy(dst, &low, 2);
								memcpy(dst + step.literals, dst + step.literals - distance, 16);
								dst += step.bytes;

								if(__builtin_expect(control >= 32, 0)) {
									break;

								}
							}

							uint64_t chunk;
							memcpy(&chunk, in, 8);
							bitbuf |= chunk << (bitcnt & 63);
							in += 7 ^ ((bitcnt >> 3) & 7);
							bitcnt = (bitcnt & 7) | 56;
							pos = dst - out;
							continue;

						}

						if(control == 32) {
							break;

						}

						e1 = whole->steps[idx].value;

					} else if(__builtin_expect((e1 & FFPNG__COMB_LIT) != 0, 1)) {
						uint64_t bits2 = bitbuf >> (e1 & 63);
						uint32_t e2 = *(uint32_t *)((uint8_t *)lit->comb + (bits2 & 0x3ffc));
						uint64_t bits3 = bits2 >> (e2 & 63);
						uint32_t e3 = *(uint32_t *)((uint8_t *)lit->comb + (bits3 & 0x3ffc));
						uint64_t bits4 = bits3 >> (e3 & 63);
						uint32_t e4 = *(uint32_t *)((uint8_t *)lit->comb + (bits4 & 0x3ffc));
						uint16_t v1 = (uint16_t)(e1 >> 16);
						memcpy(out + pos, &v1, 2);
						pos += (e1 >> 12) & 3;

						if(__builtin_expect((e2 & FFPNG__COMB_LIT) != 0, 1)) {
							uint16_t v2 = (uint16_t)(e2 >> 16);
							memcpy(out + pos, &v2, 2);
							pos += (e2 >> 12) & 3;

							if(__builtin_expect((e3 & FFPNG__COMB_LIT) != 0, 1)) {
								uint16_t v3 = (uint16_t)(e3 >> 16);
								memcpy(out + pos, &v3, 2);
								pos += (e3 >> 12) & 3;
								bitbuf = bits4;
								bitcnt -= e1 + e2 + e3;
								e1 = e4;
								ffpng__refill_values(&in, end, &bitbuf, &bitcnt);
								continue;

							}

							bitbuf = bits3;
							bitcnt -= e1 + e2;
							e1 = e3;
							ffpng__refill_values(&in, end, &bitbuf, &bitcnt);

						} else {
							bitbuf = bits2;
							bitcnt -= e1;
							e1 = e2;
							ffpng__refill_values(&in, end, &bitbuf, &bitcnt);

						}
					}

					if(!whole && e1 == 0) {
						break;

					}

					uint64_t saved = bitbuf >> pad;
					uint32_t count = (whole ? control : e1) & 31;
					bitbuf >>= count;
					bitcnt -= count;

					if(!whole && (e1 & FFPNG__COMB_EOB)) {
						bitcnt = (uint8_t)bitcnt;
						b->in = in;
						b->bitbuf = bitbuf >> 2;
						b->bitcnt = bitcnt - 2;
						*outpos = pos;
						return 0;

					}

					uint32_t code_bits = (e1 >> 12) & 15;
					size_t length = 3 + ((e1 >> 16) & 255) + (_bzhi_u32(saved, count) >> code_bits);
					uint32_t de = dist->dist_comb[whole ? bitbuf & ((1u << FFPNG__FAST_BITS) - 1) : __bextr_u64(saved, e1 & ((FFPNG__FAST_BITS << 8) | 31))];

					if(!whole) {
						if(__builtin_expect(!de, 0)) {
							bitbuf = saved << 2;
							bitcnt += count;
							break;

						}

						out[pos] = (uint8_t)(e1 >> 24);
						pos += (e1 >> 9) & 1;

					}

					size_t distance;

					if(!whole || de) {
						uint64_t saved = bitbuf >> pad;
						uint32_t count = (uint8_t)de;
						uint32_t code_bits = (de >> 8) & 15;
						bitbuf >>= count;
						bitcnt -= de;
						distance = (de >> 16) + (_bzhi_u64(saved, count) >> code_bits);
						idx = (bitbuf >> pad) & 4095; // NOTE(peter): A direct match consumes at most 17 + 22 bits, leaving the next 12-bit key intact.

						if(whole) {
							control = whole->controls[idx];

						} else {
							e1 = lit->comb[idx];

						}

						ffpng__refill_values(&in, end, &bitbuf, &bitcnt);

					} else {
						bitcnt = (uint8_t)bitcnt;
						b->in = in;
						b->bitbuf = bitbuf;
						b->bitcnt = bitcnt;
						int32_t dsym = ffpng__huff_decode(b, dist);
						if(dsym < 0 || dsym >= 30) {
							*outpos = pos;
							return -1;
						}
						distance = ffpng__dist_base[dsym] + ffpng__getbits(b, ffpng__dist_extra[dsym]);
						in = b->in;
						bitbuf = b->bitbuf;
						bitcnt = b->bitcnt;
						ffpng__refill_values(&in, end, &bitbuf, &bitcnt);
						idx = bitbuf & 4095;
						control = whole->controls[idx];

					}

					if((checked && distance > pos) || pos + length > outsize) {
						*outpos = pos;
						return -1;
					}

					ffpng__copy_match(out, pos, distance, length);
					pos += length;
				}
				if(in + 8 <= end && pos + 8 <= chunk_end) {
					break;
				}
				if(sink) {
					if(ffpng__sink_consume(sink, pos, FFPNG__INFLATE_WINDOW) != 0) {
						*outpos = pos;
						return -1;
					}
					if(in + 8 <= end && chunk_end < outsize) {
						continue;
					}
				}
				break;
			}

			bitbuf >>= pad;
			bitcnt -= pad;

		} else if(!big && (size_t)(b->end - b->in) >= 8 && pos + 3 <= outsize) {
			ffpng__refill(b);
			int32_t sym = ffpng__huff_decode_nf(b, lit);
			if(sym < 256) {
				out[pos++] = (uint8_t)sym;
				sym = ffpng__huff_decode_nf(b, lit);
				if(sym < 256) {
					out[pos++] = (uint8_t)sym;
					sym = ffpng__huff_decode_nf(b, lit);
					if(sym < 256) {
						out[pos++] = (uint8_t)sym;
						continue;
					}
				}
			}
			if(sym == 256) {
				*outpos = pos;
				return 0;
			}
			if(sym < 0) {
				*outpos = pos;
				return -1;
			}
			if(ffpng__do_match_small(b, (uint32_t)sym, dist, out, &pos, outsize)) {
				*outpos = pos;
				return -1;
			}
			continue;
		}

		if(big) {
			bitcnt = (uint8_t)bitcnt;
			b->in = in;
			b->bitbuf = bitbuf;
			b->bitcnt = bitcnt;
		}
		int32_t sym = big ? ffpng__huff_decode_full(b, lit, whole) : ffpng__huff_decode(b, lit);
		if(big) {
			in = b->in;
			bitbuf = b->bitbuf;
			bitcnt = b->bitcnt;
		}
		if(sym < 256) {
			if(sym < 0 || pos >= outsize) {
				*outpos = pos;
				return -1;
			}
			out[pos++] = (uint8_t)sym;
			continue;
		}
		if(sym == 256) {
			*outpos = pos;
			return 0;
		}
		if(big ? ffpng__do_match(b, (uint32_t)sym, dist, out, &pos, outsize) : ffpng__do_match_small(b, (uint32_t)sym, dist, out, &pos, outsize)) {
			*outpos = pos;
			return -1;
		}
		if(big) {
			in = b->in;
			bitbuf = b->bitbuf;
			bitcnt = b->bitcnt;
		}
	}
#endif
}

// [=]===^=[ ffpng__inflate_fixed_tables ]============================================[=]
static void ffpng__inflate_fixed_tables(struct ffpng__huff *lit, struct ffpng__huff *dist, uint32_t big) {
	uint8_t lengths[288];
	uint32_t i = 0;
	for(; i < 144; ++i) {
		lengths[i] = 8;
	}
	for(; i < 256; ++i) {
		lengths[i] = 9;
	}
	for(; i < 280; ++i) {
		lengths[i] = 7;
	}
	for(; i < 288; ++i) {
		lengths[i] = 8;
	}
	ffpng__huff_build(lit, lengths, 288, big ? 1 : 0);

	uint8_t dlengths[30];
	for(i = 0; i < 30; ++i) {
		dlengths[i] = 5;
	}
	ffpng__huff_build(dist, dlengths, 30, big ? 2 : 3);
}

// [=]===^=[ ffpng__inflate_dynamic_tables ]==========================================[=]
__attribute__((always_inline))
static inline int32_t ffpng__inflate_dynamic_tables(struct ffpng__bitreader *b, struct ffpng__huff *lit, struct ffpng__huff *dist, uint32_t big, uint32_t *literal_only, struct ffpng__whole *table, uint32_t *whole, size_t remaining, uint32_t threshold) {
	uint32_t hlit = ffpng__getbits(b, 5) + 257;
	uint32_t hdist = ffpng__getbits(b, 5) + 1;
	uint32_t hclen = ffpng__getbits(b, 4) + 4;

	uint8_t cl_lengths[19] = { 0 };
	for(uint32_t i = 0; i < hclen; ++i) {
		cl_lengths[ffpng__clcidx[i]] = (uint8_t)ffpng__getbits(b, 3);
	}

	struct ffpng__small_cl_huff cl;

	if(ffpng__small_cl_huff_build(&cl, cl_lengths) != 0) {
		return -1;

	}

	uint8_t lengths[288 + 32];
	uint32_t n = 0;
	uint32_t total = hlit + hdist;
	while(n < total) {
		int32_t sym = ffpng__small_cl_huff_decode(b, &cl);

		if(sym < 0) {
			return -1;
		}
		if(sym < 16) {
			lengths[n++] = (uint8_t)sym;

		} else if(sym == 16) {
			if(n == 0) {
				return -1;
			}
			uint32_t rep = ffpng__getbits(b, 2) + 3;
			uint8_t prev = lengths[n - 1];
			while(rep-- && n < total) {
				lengths[n++] = prev;
			}

		} else if(sym == 17) {
			uint32_t rep = ffpng__getbits(b, 3) + 3;
			while(rep-- && n < total) {
				lengths[n++] = 0;
			}

		} else {
			uint32_t rep = ffpng__getbits(b, 7) + 11;
			while(rep-- && n < total) {
				lengths[n++] = 0;
			}
		}
	}

	if(big && !FFPNG__TEST_ZEN4_INFLATER) {
		uint32_t i = 257;

		while(i < hlit && !lengths[i]) {
			++i;

		}

		*literal_only = i == hlit;

	}

	if(!FFPNG__TEST_ZEN4_INFLATER && !*literal_only && remaining >= FFPNG__INFLATE_WINDOW && threshold) {
		uint32_t lengths_weight = 0;
		uint32_t distance_weight = 0;

		for(uint32_t j = 257; j < hlit && j <= 267; ++j) {
			lengths_weight += 4096u >> (lengths[j] ? lengths[j] : 15);

		}

		for(uint32_t j = 8; j < hdist && j < 30; ++j) {
			distance_weight += 4096u >> (lengths[hlit + j] ? lengths[hlit + j] : 15);

		}

		uint32_t long_weight = 0;

		for(uint32_t j = 268; j < hlit; ++j) {
			long_weight += 4096u >> (lengths[j] ? lengths[j] : 15);

		}

		// NOTE(peter): A code of width n occupies 4096 >> n lookup slots. Estimate short matches before paying for the wider table.
		uint32_t weight = lengths_weight * distance_weight;

		if(weight >= threshold && weight >= (lengths_weight + long_weight) * 2560) {
			memset(table->count, 0, sizeof(table->count));
			*whole = 1;

			if(ffpng__huff_build_tables(dist, lengths + hlit, hdist, 2, 0, table)) {
				return -1;

			}

			return ffpng__huff_build_tables(lit, lengths, hlit, 1, 0, table);

		}
	}

	if(*literal_only) {
		if(ffpng__huff_build_tables(lit, lengths, hlit, 1, dist->comb, 0)) {
			return -1;

		}

	} else if(ffpng__huff_build(lit, lengths, hlit, big ? 1 : 0)) {
		return -1;

	}

	if(ffpng__huff_build(dist, lengths + hlit, hdist, big ? 2 : 3)) {
		return -1;

	}

	return 0;
}

// [=]===^=[ ffpng__inflate_large_stream ]============================================[=]
__attribute__((noinline, aligned(512)))
static int32_t ffpng__inflate_large_stream(uint8_t *in, size_t inlen, uint8_t *out, size_t outsize, uint32_t big, struct ffpng__sink *sink) {
	if(inlen < 2) {
		return -1;
	}
	if((in[0] & 0x0f) != 8 || ((in[0] << 8 | in[1]) % 31) != 0 || (in[1] & 0x20)) {
		return -1;
	}

	struct ffpng__bitreader b = { in + 2, in + inlen, 0, 0 };
	struct ffpng__huff lit, dist;
	union ffpng__tables tables;
	uint32_t threshold = outsize / 5 < inlen / 4 ? 0 : (outsize < 131072 ? 768 : 256) * 4096;
	uint32_t fixed = 0;
	uint32_t small_blocks = 0;
	uint32_t short_input = 0;
	size_t outpos = 0;
	lit.comb = tables.comb[0];
	dist.comb = tables.comb[1];

	for(;;) {
		uint32_t header = ffpng__getbits(&b, 3);
		uint32_t bfinal = header & 1;
		uint32_t btype = header >> 1;

		if(btype == 0) {
			b.bitbuf >>= b.bitcnt & 7;
			b.bitcnt -= b.bitcnt & 7;
			uint32_t len = ffpng__getbits(&b, 16);
			uint32_t nlen = ffpng__getbits(&b, 16);
			if((len ^ 0xffff) != nlen || outpos + len > outsize) {
				return -1;
			}
			if(len > b.bitcnt / 8 + (size_t)(b.end - b.in)) {
				return -1;
			}
			uint32_t buffered = len < b.bitcnt / 8 ? len : b.bitcnt / 8;
			for(uint32_t i = 0; i < buffered; ++i) {
				out[outpos++] = (uint8_t)ffpng__getbits(&b, 8);
			}
			uint32_t remaining = len - buffered;
			if(remaining) {
				b.bitbuf = 0;
				memcpy(out + outpos, b.in, remaining);
				b.in += remaining;
				outpos += remaining;
			}

		} else if(btype == 1 && small_blocks) { // NOTE(peter): Short alternating blocks cannot amortize rebuilding the fixed tables.
			size_t start = outpos;

			if(ffpng__inflate_small_fixed_block(&b, out, outsize, &outpos)) {
				return -1;

			}

			small_blocks = outpos - start < FFPNG__BIG_MIN;

		} else if(btype == 1 || btype == 2) {
			uint8_t *input = b.in;
			uint32_t whole = 0;
			uint32_t literal_only = 0;
			size_t start = outpos;

			if(btype == 1) {
				if(!fixed) {
					ffpng__inflate_fixed_tables(&lit, &dist, big);
					fixed = 1;

				}

			} else {
				fixed = 0;

				if(ffpng__inflate_dynamic_tables(&b, &lit, &dist, big, &literal_only, &tables.whole, &whole, outsize - outpos, short_input ? 0 : threshold)) {
					return -1;

				}
			}

			if(whole) {
				if(outpos >= FFPNG__INFLATE_WINDOW) {
					if(ffpng__inflate_block(&b, &lit, &dist, out, outsize, &outpos, big, sink, 0, &tables.whole, 0)) {
						return -1;

					}
				} else if(ffpng__inflate_block(&b, &lit, &dist, out, outsize, &outpos, big, sink, 0, &tables.whole, 1)) {
					return -1;

				}
			} else if(ffpng__inflate_block(&b, &lit, &dist, out, outsize, &outpos, big, sink, literal_only, 0, 1)) {
				return -1;

			}

			small_blocks = btype == 2 && outpos - start < FFPNG__BIG_MIN;
			short_input = btype == 2 && b.in - input < 1536;

		} else {
			return -1;
		}
		if(bfinal) {
			break;
		}
	}
	return outpos == outsize ? 0 : -1;
}

// [=]===^=[ ffpng__inflate_stream ]==================================================[=]
#if defined(FFPNG_EXTERNAL_INFLATE)
#define FFPNG_INFLATE_LINKAGE
#else
#define FFPNG_INFLATE_LINKAGE static
#endif
// out must have FFPNG__COPY_PAD writable bytes beyond outsize for full-width match stores.
FFPNG_INFLATE_LINKAGE int32_t ffpng__inflate_stream(uint8_t *in, size_t inlen, uint8_t *out, size_t outsize, uint32_t big, struct ffpng__sink *sink) {
	if(!big) {
		if(inlen < 2 || (in[0] & 0x0f) != 8 || ((in[0] << 8 | in[1]) % 31) != 0 || (in[1] & 0x20)) {
			return -1;
		}
		return ffpng__inflate_small_stream(in, inlen, out, outsize);
	}
	return ffpng__inflate_large_stream(in, inlen, out, outsize, big, sink);
}
#undef FFPNG_INFLATE_LINKAGE

#ifndef FFPNG_INFLATE_STREAM
#define FFPNG_INFLATE_STREAM ffpng__inflate_stream
#endif

// [=]===^=[ ffpng__output_channels ]=================================================[=]
static uint32_t ffpng__output_channels(int32_t ct, uint32_t trns_len) {
	switch(ct) {
		case 0: {
			return trns_len ? 2 : 1;
		}

		case 2: {
			return trns_len ? 4 : 3;
		}

		case 3: {
			return trns_len ? 4 : 3;
		}

		case 4: {
			return 2;
		}

		case 6: {
			return 4;
		}
	}
	return 0;
}

// [=]===^=[ ffpng__raw_channels ]====================================================[=]
static uint32_t ffpng__raw_channels(int32_t ct) {
	switch(ct) {
		case 0: {
			return 1;
		}

		case 2: {
			return 3;
		}

		case 3: {
			return 1;
		}

		case 4: {
			return 2;
		}

		case 6: {
			return 4;
		}
	}
	return 0;
}

// [=]===^=[ ffpng__chunk_length ]===================================================[=]
static inline uint32_t ffpng__chunk_length(uint8_t *chunk) {
	uint32_t length;
	memcpy(&length, chunk, sizeof(length));
	return __builtin_bswap32(length);

}

// [=]===^=[ ffpng__decode ]=====================================================[=]
static int32_t ffpng__decode(uint8_t *data, size_t len, struct ffpng_image *out, struct ffpng_info *info, uint8_t *pixels, size_t capacity) {
	static uint8_t sig[8] = { 0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a };
	if(len < 8 || memcmp(data, sig, 8) != 0) {
		return 1;
	}

	uint32_t width = 0, height = 0;
	uint32_t bd = 0;
	int32_t ct = -1;
	uint32_t interlace = 0;
	uint8_t plte[256 * 3];
	uint8_t trns[256];
	uint32_t plte_len = 0;
	uint32_t trns_len = 0;
	uint32_t have_ihdr = 0;
	uint8_t *first_idat = 0;
	size_t idat_len = 0;

	size_t pos = 8;
	uint32_t saw_iend = 0;
	while(pos <= len && len - pos >= 8) {
		uint32_t clen = ffpng__chunk_length(data + pos);
		uint8_t *type = data + pos + 4;
		if((clen & 0x80000000u) || len - pos < 12 || (size_t)clen > len - pos - 12) {
			break;
		}
		size_t chunk_size = (size_t)clen + 12;
		uint8_t *cdata = data + pos + 8;
		// Ancillary CRC failures are tolerated to match image-png's skip_ancillary_crc_failures behavior.
		if(!(type[0] & 0x20) && (!info || memcmp(type, "IDAT", 4) != 0)) {
			uint32_t stored = (uint32_t)data[pos + 8 + clen] << 24 | (uint32_t)data[pos + 9 + clen] << 16 | (uint32_t)data[pos + 10 + clen] << 8 | data[pos + 11 + clen];
			if(ffpng__crc32_calc(type, clen + 4) != stored) {
				return 1;
			}
		}

		if(memcmp(type, "IHDR", 4) == 0) {
			if(clen != 13 || have_ihdr || pos != 8) {
				return 1;
			}
			width = (uint32_t)cdata[0] << 24 | (uint32_t)cdata[1] << 16 | (uint32_t)cdata[2] << 8 | cdata[3];
			height = (uint32_t)cdata[4] << 24 | (uint32_t)cdata[5] << 16 | (uint32_t)cdata[6] << 8 | cdata[7];
			bd = cdata[8];
			ct = cdata[9];
			interlace = cdata[12];
			uint32_t valid_format = (ct == 0 && (bd == 1 || bd == 2 || bd == 4 || bd == 8 || bd == 16)) || (ct == 2 && (bd == 8 || bd == 16)) || (ct == 3 && (bd == 1 || bd == 2 || bd == 4 || bd == 8)) || (ct == 4 && (bd == 8 || bd == 16)) || (ct == 6 && (bd == 8 || bd == 16));
			if(width > 0x7fffffffu || height > 0x7fffffffu || !valid_format || cdata[10] != 0 || cdata[11] != 0) {
				return 1;
			}
			have_ihdr = 1;

		} else if(memcmp(type, "PLTE", 4) == 0) {
			if(!have_ihdr || first_idat || plte_len || clen == 0 || clen > sizeof(plte) || clen % 3 != 0 || ct == 0 || ct == 4 || (ct == 3 && clen / 3 > (1u << bd))) {
				return 1;

			}
			if(ct == 3 && bd < 8) {
				// NOTE(peter): Each channel of a packed palette fits in one PSHUFB table.
				memset(plte, 0, 48);

				for(uint32_t i = 0; i < clen / 3; ++i) {
					plte[i] = cdata[i * 3];
					plte[i + 16] = cdata[i * 3 + 1];
					plte[i + 32] = cdata[i * 3 + 2];

				}
			} else {
				memcpy(plte, cdata, clen);

			}

			plte_len = clen;

		} else if(memcmp(type, "tRNS", 4) == 0) {
			uint32_t valid_trns = (ct == 0 && clen == 2) || (ct == 2 && clen == 6) || (ct == 3 && plte_len && clen > 0 && clen <= plte_len / 3);
			if(!have_ihdr || first_idat || trns_len || !valid_trns) {
				return 1;

			}
			trns_len = clen;
			memcpy(trns, cdata, trns_len);

			if(ct == 3 && bd < 8) {
				memset(trns + trns_len, 0xff, 16 - trns_len);

			}

		} else if(memcmp(type, "IDAT", 4) == 0) {
			if(!have_ihdr || (ct == 3 && !plte_len)) {
				return 1;
			}

			if(!idat_len) {
				first_idat = data + pos;

			}

			idat_len += clen; // NOTE(peter): Disjoint, bounds-checked payloads sum to at most len.

		} else if(memcmp(type, "IEND", 4) == 0) {
			if(clen != 0 || !first_idat) {
				return 1;

			}

			saw_iend = 1;
			break;
		}
		pos += chunk_size;
	}

	if(!saw_iend || width == 0 || height == 0) {
		return 1;

	}

	if(interlace != 0 && interlace != 1) {
		return 1;
	}
	uint32_t rch = ffpng__raw_channels(ct);
	uint32_t out_ch = ffpng__output_channels(ct, (ct == 0 || ct == 2 || ct == 3) ? trns_len : 0);
	if(rch == 0 || out_ch == 0) {
		return 1;
	}
	uint32_t eff_trns = (ct == 0 || ct == 2 || ct == 3) ? trns_len : 0;
	size_t bits_per_pixel = (size_t)rch * bd;
	uint32_t bpp = (uint32_t)((bits_per_pixel + 7) / 8);
	if(bpp == 0) {
		bpp = 1;
	}

	size_t pixel_count;
	size_t pixel_size;
	if(__builtin_mul_overflow((size_t)width, (size_t)height, &pixel_count) || __builtin_mul_overflow(pixel_count, (size_t)out_ch, &pixel_size)) {
		return 1;
	}

	uint32_t pw[7] = { 0 };
	uint32_t ph[7] = { 0 };
	size_t prb[7] = { 0 };
	size_t poff[7] = { 0 };
	size_t row_bytes = 0;
	size_t stride = 0;
	size_t raw_size = 0;
	size_t temp_size = 0;
	if(interlace == 0) {
		size_t row_bits;
		if(__builtin_mul_overflow((size_t)width, bits_per_pixel, &row_bits) || __builtin_add_overflow(row_bits, (size_t)7, &row_bits)) {
			return 1;
		}
		row_bytes = row_bits / 8;
		if(__builtin_add_overflow(row_bytes, (size_t)1, &stride) || __builtin_mul_overflow(stride, (size_t)height, &raw_size)) {
			return 1;
		}

	} else {
		uint32_t maxw = 0;
		for(uint32_t p = 0; p < 7; ++p) {
			pw[p] = width > ffpng__a7_xorig[p] ? (width - ffpng__a7_xorig[p] + ffpng__a7_xstep[p] - 1) / ffpng__a7_xstep[p] : 0;
			ph[p] = height > ffpng__a7_yorig[p] ? (height - ffpng__a7_yorig[p] + ffpng__a7_ystep[p] - 1) / ffpng__a7_ystep[p] : 0;
			size_t pass_bits;
			if(__builtin_mul_overflow((size_t)pw[p], bits_per_pixel, &pass_bits) || __builtin_add_overflow(pass_bits, (size_t)7, &pass_bits)) {
				return 1;
			}
			prb[p] = pass_bits / 8;
			poff[p] = raw_size;
			if(pw[p] && ph[p]) {
				size_t pass_stride;
				size_t pass_size;
				if(__builtin_add_overflow(prb[p], (size_t)1, &pass_stride) || __builtin_mul_overflow(pass_stride, (size_t)ph[p], &pass_size) || __builtin_add_overflow(raw_size, pass_size, &raw_size)) {
					return 1;
				}
			}
			if(pw[p] > maxw) {
				maxw = pw[p];
			}
		}
		if(__builtin_mul_overflow((size_t)maxw, (size_t)out_ch, &temp_size)) {
			return 1;
		}
	}
	if(raw_size > SIZE_MAX - FFPNG__COPY_PAD || raw_size > SIZE_MAX - FFPNG__STREAM_CHUNK) {
		return 1;
	}

	uint32_t split = idat_len != ffpng__chunk_length(first_idat);
	uint32_t compact = !interlace && bd == 8 && rch == out_ch && raw_size >= FFPNG__RAW_REUSE_MIN && (!split || idat_len <= raw_size);
	size_t buffer_size = compact ? raw_size + FFPNG__COPY_PAD : pixel_size;

	if(info) {
		*info = (struct ffpng_info){ .pixel_size = pixel_size, .buffer_size = buffer_size, .width = width, .height = height, .channels = out_ch };
		return 0;

	}

	if(out) {
		pixels = FFPNG_MALLOC(buffer_size);

		if(!pixels) {
			return 1;

		}
	} else if(capacity < buffer_size) {
		return 1;

	}

	uint32_t pal32[256];
	uint32_t *pal32_ptr = 0;
	if(ct == 3 && bd == 8) {
		if(out_ch == 3) {
			__m256i unpack = _mm256_setr_epi8(0, 1, 2, -1, 3, 4, 5, -1, 6, 7, 8, -1, 9, 10, 11, -1, 4, 5, 6, -1, 7, 8, 9, -1, 10, 11, 12, -1, 13, 14, 15, -1);

			for(uint32_t i = 0; i < 256; i += 8) {
				__m256i rgb = _mm256_loadu2_m128i((__m128i *)(plte + i * 3 + 8), (__m128i *)(plte + i * 3));
				_mm256_storeu_si256((__m256i *)(pal32 + i), _mm256_shuffle_epi8(rgb, unpack));

			}
		} else {
			for(uint32_t i = 0; i < 256; ++i) {
				uint32_t a = i < eff_trns ? trns[i] : 0xff;
				pal32[i] = plte[i * 3 + 0] | (uint32_t)plte[i * 3 + 1] << 8 | (uint32_t)plte[i * 3 + 2] << 16 | a << 24;

			}
		}

		pal32_ptr = pal32;
	}

	uint32_t streaming = !interlace && raw_size > FFPNG__STREAM_MIN;
	uint8_t *idat = first_idat + 8;
	uint8_t *owned_idat = 0;

	if(split) {
		if(compact) {
			idat = ffpng__raw_grow(idat_len);

			if(!idat) {
				if(out) {
					FFPNG_FREE(pixels);

				}

				return 1;

			}

		} else if(streaming || idat_len > pixel_size) {
			owned_idat = FFPNG_MALLOC(idat_len);

			if(!owned_idat) {
				if(out) {
					FFPNG_FREE(pixels);

				}

				return 1;

			}

			idat = owned_idat;

		} else {
			idat = pixels + (pixel_size - idat_len);

		}

		uint8_t *chunk = first_idat;
		size_t copied = 0;

		while(copied < idat_len) {
			uint32_t clen = ffpng__chunk_length(chunk);

			if(memcmp(chunk + 4, "IDAT", 4) == 0) {
				memcpy(idat + copied, chunk + 8, clen);
				copied += clen;

			}

			chunk += clen + 12;

		}
	}

	uint32_t raw_owned = raw_size < FFPNG__RAW_REUSE_MIN;
	uint8_t *raw = pixels;

	if(!compact) {
		raw = raw_owned ? FFPNG_MALLOC(raw_size + FFPNG__COPY_PAD) : ffpng__raw_grow(raw_size);

		if(!raw) {
			FFPNG_FREE(owned_idat);

			if(out) {
				FFPNG_FREE(pixels);

			}

			return 1;

		}
	}

	struct ffpng__sink sink = { raw, pixels, 0, plte, trns, pal32_ptr, stride, row_bytes, 0, height, width, bpp, bd, out_ch, eff_trns, ct };
	uint32_t big = raw_size >= FFPNG__BIG_MIN ? (raw_size / 5 < idat_len / 2 ? 2 : 1) : 0;
	int32_t inflated = FFPNG_INFLATE_STREAM(idat, idat_len, raw, raw_size, big, streaming ? &sink : 0);

	if(owned_idat) {
		FFPNG_FREE(owned_idat);

	}

	if(inflated != 0 || (!interlace && ffpng__sink_consume(&sink, raw_size, 0) != 0)) {
		if(raw_owned) {
			FFPNG_FREE(raw);

		}

		if(out) {
			FFPNG_FREE(pixels);

		}

		return 1;

	}

	if(interlace) {
		uint8_t *temp = FFPNG_MALLOC(temp_size);

		if(!temp) {
			if(raw_owned) {
				FFPNG_FREE(raw);

			}

			if(out) {
				FFPNG_FREE(pixels);

			}

			return 1;

		}

		uint32_t ok = 1;
		for(uint32_t p = 0; p < 7; ++p) {
			if(!pw[p] || !ph[p]) {
				continue;
			}
			uint8_t *praw = raw + poff[p];
			if(ffpng__unfilter(praw, ph[p], prb[p], bpp) != 0) {
				ok = 0;
				break;
			}
			for(uint32_t r = 0; r < ph[p]; ++r) {
				uint8_t *src = praw + (size_t)r * (prb[p] + 1) + 1;
				uint32_t y = ffpng__a7_yorig[p] + r * ffpng__a7_ystep[p];
				uint8_t *dstrow = pixels + (size_t)y * width * out_ch;

				if(ffpng__a7_xstep[p] == 1) {
					ffpng__expand_row(src, dstrow, pw[p], bd, ct, plte, trns, eff_trns, out_ch, pal32_ptr);

				} else if(ct == 6 && bd == 8) {
					uint8_t *dst = dstrow + ffpng__a7_xorig[p] * 4;
					size_t step = (size_t)ffpng__a7_xstep[p] * 4;

					for(uint32_t c = 0; c < pw[p]; ++c) {
						memcpy(dst + (size_t)c * step, src + (size_t)c * 4, 4);

					}

				} else {
					ffpng__expand_row(src, temp, pw[p], bd, ct, plte, trns, eff_trns, out_ch, pal32_ptr);

					for(uint32_t c = 0; c < pw[p]; ++c) {
						uint32_t x = ffpng__a7_xorig[p] + c * ffpng__a7_xstep[p];
						memcpy(dstrow + (size_t)x * out_ch, temp + (size_t)c * out_ch, out_ch);

					}
				}
			}
		}
		FFPNG_FREE(temp);

		if(!ok) {
			if(raw_owned) {
				FFPNG_FREE(raw);

			}

			if(out) {
				FFPNG_FREE(pixels);

			}

			return 1;

		}
	}

	if(raw_owned) {
		FFPNG_FREE(raw);

	}

	if(out) {
		out->pixels = pixels;
		out->width = width;
		out->height = height;
		out->channels = out_ch;

	}

	return 0;

}

// [=]===^=[ ffpng_decode ]======================================================[=]
int ffpng_decode(uint8_t *data, size_t len, struct ffpng_image *out) {
	return ffpng__decode(data, len, out, 0, 0, 0);

}

// [=]===^=[ ffpng_get_size ]====================================================[=]
int ffpng_get_size(uint8_t *data, size_t len, struct ffpng_info *info) {
	if(!data || !info) {
		return 1;

	}

	return ffpng__decode(data, len, 0, info, 0, 0);

}

// [=]===^=[ ffpng_decode_into ]=================================================[=]
int ffpng_decode_into(uint8_t *data, size_t len, uint8_t *pixels, size_t capacity) {
	if(!data || !pixels) {
		return 1;

	}

	return ffpng__decode(data, len, 0, 0, pixels, capacity);

}

// [=]===^=[ ffpng_free ]========================================================[=]
void ffpng_free(struct ffpng_image *img) {
	FFPNG_FREE(img->pixels);
	img->pixels = 0;
}

// [=]===^=[ ffpng_free_thread_cache ]============================================[=]
void ffpng_free_thread_cache(void) {
	FFPNG_FREE(ffpng__raw_scratch);
	ffpng__raw_scratch = 0;
	ffpng__raw_scratch_cap = 0;
}

#endif
