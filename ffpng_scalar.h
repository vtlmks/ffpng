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

// NOTE(peter): Each row expands the eight single-bit CRCs after one more zero byte.
#define FFPNG__CRC_2(x, a) x, (x) ^ a
#define FFPNG__CRC_4(x, a, b) FFPNG__CRC_2(x, a), FFPNG__CRC_2((x) ^ b, a)
#define FFPNG__CRC_8(x, a, b, c) FFPNG__CRC_4(x, a, b), FFPNG__CRC_4((x) ^ c, a, b)
#define FFPNG__CRC_16(x, a, b, c, d) FFPNG__CRC_8(x, a, b, c), FFPNG__CRC_8((x) ^ d, a, b, c)
#define FFPNG__CRC_32(x, a, b, c, d, e) FFPNG__CRC_16(x, a, b, c, d), FFPNG__CRC_16((x) ^ e, a, b, c, d)
#define FFPNG__CRC_64(x, a, b, c, d, e, f) FFPNG__CRC_32(x, a, b, c, d, e), FFPNG__CRC_32((x) ^ f, a, b, c, d, e)
#define FFPNG__CRC_128(x, a, b, c, d, e, f, g) FFPNG__CRC_64(x, a, b, c, d, e, f), FFPNG__CRC_64((x) ^ g, a, b, c, d, e, f)
#define FFPNG__CRC_256(x, a, b, c, d, e, f, g, h) FFPNG__CRC_128(x, a, b, c, d, e, f, g), FFPNG__CRC_128((x) ^ h, a, b, c, d, e, f, g)

static uint32_t ffpng__crc_table[16][256] = {
	{ FFPNG__CRC_256(0, 0x77073096u, 0xee0e612cu, 0x076dc419u, 0x0edb8832u, 0x1db71064u, 0x3b6e20c8u, 0x76dc4190u, 0xedb88320u) },
	{ FFPNG__CRC_256(0, 0x191b3141u, 0x32366282u, 0x646cc504u, 0xc8d98a08u, 0x4ac21251u, 0x958424a2u, 0xf0794f05u, 0x3b83984bu) },
	{ FFPNG__CRC_256(0, 0x01c26a37u, 0x0384d46eu, 0x0709a8dcu, 0x0e1351b8u, 0x1c26a370u, 0x384d46e0u, 0x709a8dc0u, 0xe1351b80u) },
	{ FFPNG__CRC_256(0, 0xb8bc6765u, 0xaa09c88bu, 0x8f629757u, 0xc5b428efu, 0x5019579fu, 0xa032af3eu, 0x9b14583du, 0xed59b63bu) },
	{ FFPNG__CRC_256(0, 0x3d6029b0u, 0x7ac05360u, 0xf580a6c0u, 0x30704bc1u, 0x60e09782u, 0xc1c12f04u, 0x58f35849u, 0xb1e6b092u) },
	{ FFPNG__CRC_256(0, 0xcb5cd3a5u, 0x4dc8a10bu, 0x9b914216u, 0xec53826du, 0x03d6029bu, 0x07ac0536u, 0x0f580a6cu, 0x1eb014d8u) },
	{ FFPNG__CRC_256(0, 0xa6770bb4u, 0x979f1129u, 0xf44f2413u, 0x33ef4e67u, 0x67de9cceu, 0xcfbd399cu, 0x440b7579u, 0x8816eaf2u) },
	{ FFPNG__CRC_256(0, 0xccaa009eu, 0x4225077du, 0x844a0efau, 0xd3e51bb5u, 0x7cbb312bu, 0xf9766256u, 0x299dc2edu, 0x533b85dau) },
	{ FFPNG__CRC_256(0, 0x177b1443u, 0x2ef62886u, 0x5dec510cu, 0xbbd8a218u, 0xacc04271u, 0x82f182a3u, 0xde920307u, 0x6655004fu) },
	{ FFPNG__CRC_256(0, 0xefc26b3eu, 0x04f5d03du, 0x09eba07au, 0x13d740f4u, 0x27ae81e8u, 0x4f5d03d0u, 0x9eba07a0u, 0xe6050901u) },
	{ FFPNG__CRC_256(0, 0xc18edfc0u, 0x586cb9c1u, 0xb0d97382u, 0xbac3e145u, 0xaef6c4cbu, 0x869c8fd7u, 0xd64819efu, 0x77e1359fu) },
	{ FFPNG__CRC_256(0, 0x9ba54c6fu, 0xec3b9e9fu, 0x03063b7fu, 0x060c76feu, 0x0c18edfcu, 0x1831dbf8u, 0x3063b7f0u, 0x60c76fe0u) },
	{ FFPNG__CRC_256(0, 0xdd96d985u, 0x605cb54bu, 0xc0b96a96u, 0x5a03d36du, 0xb407a6dau, 0xb37e4bf5u, 0xbd8d91abu, 0xa06a2517u) },
	{ FFPNG__CRC_256(0, 0x9d0fe176u, 0xe16ec4adu, 0x19ac8f1bu, 0x33591e36u, 0x66b23c6cu, 0xcd6478d8u, 0x41b9f7f1u, 0x8373efe2u) },
	{ FFPNG__CRC_256(0, 0xb9fbdbe8u, 0xa886b191u, 0x8a7c6563u, 0xcf89cc87u, 0x44629f4fu, 0x88c53e9eu, 0xcafb7b7du, 0x4e87f0bbu) },
	{ FFPNG__CRC_256(0, 0xae689191u, 0x87a02563u, 0xd4314c87u, 0x73139f4fu, 0xe6273e9eu, 0x173f7b7du, 0x2e7ef6fau, 0x5cfdedf4u) }
};

#undef FFPNG__CRC_2
#undef FFPNG__CRC_4
#undef FFPNG__CRC_8
#undef FFPNG__CRC_16
#undef FFPNG__CRC_32
#undef FFPNG__CRC_64
#undef FFPNG__CRC_128
#undef FFPNG__CRC_256

// Reuse avoids page faults above this threshold; smaller fixed-address buffers regress through 4K aliasing.
#define FFPNG__RAW_REUSE_MIN (256 * 1024)
// 4 KB is the measured Zen 5 crossover where combined-table construction repays its fixed cost.
#define FFPNG__BIG_MIN 4096
// NOTE(peter): Match copies may write up to 31 bytes past their logical end.
#define FFPNG__COPY_PAD 32
static _Thread_local uint8_t *ffpng__raw_scratch;
static _Thread_local size_t ffpng__raw_scratch_cap;

static uint64_t ffpng__repeat_factor[8] = { 0, 0x0101010101010101, 0x0001000100010001, 0x0001000001000001, 0x0000000100000001, 0x0000010000000001, 0x0001000000000001, 0x0100000000000001 };
static uint8_t ffpng__repeat_step[8] = { 0, 8, 8, 6, 8, 5, 6, 7 };

// [=]===^=[ ffpng__raw_grow ]========================================================[=]
static uint8_t *ffpng__raw_grow(size_t n) {
	if(n > ffpng__raw_scratch_cap) {
		FFPNG_FREE(ffpng__raw_scratch);
		ffpng__raw_scratch = FFPNG_MALLOC(n + FFPNG__COPY_PAD);
		ffpng__raw_scratch_cap = ffpng__raw_scratch ? n : 0;
	}
	return ffpng__raw_scratch;
}

// [=]===^=[ ffpng__crc32_calc ]======================================================[=]
static uint32_t ffpng__crc32_calc(uint8_t *buf, size_t len) {
	uint32_t crc = 0xffffffffu;

	while(len >= 16) {
		uint32_t a, b, c, d;
		memcpy(&a, buf, 4);
		memcpy(&b, buf + 4, 4);
		memcpy(&c, buf + 8, 4);
		memcpy(&d, buf + 12, 4);
		a ^= crc;
		crc = ffpng__crc_table[15][a & 255] ^ ffpng__crc_table[14][(a >> 8) & 255] ^ ffpng__crc_table[13][(a >> 16) & 255] ^ ffpng__crc_table[12][a >> 24];
		crc ^= ffpng__crc_table[11][b & 255] ^ ffpng__crc_table[10][(b >> 8) & 255] ^ ffpng__crc_table[9][(b >> 16) & 255] ^ ffpng__crc_table[8][b >> 24];
		crc ^= ffpng__crc_table[7][c & 255] ^ ffpng__crc_table[6][(c >> 8) & 255] ^ ffpng__crc_table[5][(c >> 16) & 255] ^ ffpng__crc_table[4][c >> 24];
		crc ^= ffpng__crc_table[3][d & 255] ^ ffpng__crc_table[2][(d >> 8) & 255] ^ ffpng__crc_table[1][(d >> 16) & 255] ^ ffpng__crc_table[0][d >> 24];
		buf += 16;
		len -= 16;

	}

	while(len--) {
		crc = ffpng__crc_table[0][(crc ^ *buf++) & 255] ^ (crc >> 8);

	}

	return crc ^ 0xffffffffu;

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

		for(uint32_t i = 0; i < 256; i += 8) {
			uint64_t group;
			memcpy(&group, lengths + i, 8);

			while(group) {
				uint32_t bit = __builtin_ctzll(group) & 56;
				uint32_t sym = i + (bit >> 3);
				sorted[fill[lengths[sym]]++] = sym;
				group &= ~(0xffull << bit);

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
		do {
			memcpy(dst, src, 8);
			memcpy(dst + 8, src + 8, 8);
			memcpy(dst + 16, src + 16, 8);
			memcpy(dst + 24, src + 24, 8);
			src += 32;
			dst += 32;

		} while(dst < end);

	} else {
		uint64_t seed;
		memcpy(&seed, src, 8);
		uint64_t pattern = (seed & ((1ull << (distance * 8)) - 1)) * ffpng__repeat_factor[distance];
		size_t step = ffpng__repeat_step[distance];

		do {
			memcpy(dst, &pattern, 8);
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
static inline uint8_t ffpng__paeth(int32_t a, int32_t b, int32_t c) {
	int32_t limit = 3 * c - b - a;
	int32_t low = a < b ? a : b;
	int32_t high = a > b ? a : b;
	int32_t predictor = limit >= high ? low : c;
	return limit <= low ? high : predictor;

}

// [=]===^=[ ffpng__zero_block ]======================================================[=]
static inline uint32_t ffpng__zero_block(uint8_t *src, uint32_t words) {
	uint64_t residual = 0;

	for(uint32_t j = 0; j < words; ++j) {
		uint64_t word;
		memcpy(&word, src + 8 * j, 8);
		residual |= word;

	}

	return residual == 0;

}

// [=]===^=[ ffpng__reconstruct ]=====================================================[=]
__attribute__((always_inline))
static inline void ffpng__reconstruct(uint8_t *dst, uint8_t *cur, uint8_t *prev, size_t n, uint32_t bpp, uint32_t filter) {
	uint8_t left[8] = { 0 };
	size_t i = 0;

	if(filter == 4) {
		for(uint32_t j = 0; j < bpp; ++j) {
			left[j] = cur[j] + prev[j];
			dst[j] = left[j];

		}

		i = bpp;

	}

	while(i < n) {
		size_t end = n;

		if(filter == 4 && n - i >= 8 * bpp) {
			end = i + 8 * bpp;

			if(ffpng__zero_block(cur + i, bpp)) {
				if(!memcmp(dst + i - bpp, prev + i - bpp, bpp)) {
					memcpy(dst + i, prev + i, 8 * bpp);
					memcpy(left, prev + end - bpp, bpp);
					i = end;
					continue;

				}

				if(!memcmp(prev + i, prev + i - bpp, 8 * bpp)) {
					for(; i < end; i += bpp) {
						memcpy(dst + i, left, bpp);

					}

					continue;

				}
			}
		}

		for(; i < end; i += bpp) {
			for(uint32_t j = 0; j < bpp; ++j) {
				uint32_t predictor = left[j];

				if(filter == 3) {
					predictor = (predictor + prev[i + j]) >> 1;

				} else if(filter == 4) {
					predictor = ffpng__paeth(predictor, prev[i + j], prev[i + j - bpp]);

				}

				left[j] = cur[i + j] + predictor;
				dst[i + j] = left[j];

			}
		}
	}
}

// [=]===^=[ ffpng__unfilter_row ]====================================================[=]
static int32_t ffpng__unfilter_row(uint8_t *dst, uint8_t *cur, uint8_t *prev, uint8_t f, size_t row_bytes, uint32_t bpp) {
	if(!prev && f == 4) {
		f = 1;

	}

	switch(f) {
		case 0: {
		} break;

		case 1: {
			if(bpp == 4) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 4, 1);

			} else if(bpp == 3) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 3, 1);

			} else if(bpp == 1) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 1, 1);

			} else if(bpp == 2) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 2, 1);

			} else if(bpp == 8) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 8, 1);

			} else {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 6, 1);

			}
		} break;

		case 2: {
			if(prev) {
				size_t i = 0;

				for(; i + 32 <= row_bytes; i += 32) {
					if(ffpng__zero_block(cur + i, 4)) {
						memcpy(dst + i, prev + i, 32);

					} else {
						for(uint32_t j = 0; j < 32; ++j) {
							dst[i + j] = cur[i + j] + prev[i + j];

						}
					}
				}

				for(; i < row_bytes; ++i) {
					dst[i] = cur[i] + prev[i];

				}

			} else if(dst != cur) {
				memmove(dst, cur, row_bytes);

			}
		} break;

		case 3: {
			if(!prev) {
				for(size_t i = 0; i < row_bytes; ++i) {
					dst[i] = cur[i] + (i >= bpp ? dst[i - bpp] >> 1 : 0);

				}

			} else if(bpp == 4) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 4, 3);

			} else if(bpp == 3) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 3, 3);

			} else if(bpp == 1) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 1, 3);

			} else if(bpp == 2) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 2, 3);

			} else if(bpp == 8) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 8, 3);

			} else {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 6, 3);

			}
		} break;

		case 4: {
			if(bpp == 4) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 4, 4);

			} else if(bpp == 3) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 3, 4);

			} else if(bpp == 1) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 1, 4);

			} else if(bpp == 2) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 2, 4);

			} else if(bpp == 8) {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 8, 4);

			} else {
				ffpng__reconstruct(dst, cur, prev, row_bytes, 6, 4);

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
static inline void ffpng__expand_packed(uint8_t *src, uint8_t *dst, uint32_t width, uint32_t bd, uint32_t *pal32, uint32_t out_ch) {
	uint32_t x = 0;

	for(; x + 1 < width; ++x) {
		uint32_t idx = ffpng__sample_bits(src, x, bd);
		memcpy(dst, &pal32[idx], 4);
		dst += out_ch;

	}

	memcpy(dst, &pal32[ffpng__sample_bits(src, x, bd)], out_ch);

}

// [=]===^=[ ffpng__expand_gray ]====================================================[=]
__attribute__((always_inline))
static inline void ffpng__expand_gray(uint8_t *src, uint8_t *dst, uint32_t width, uint32_t bd, uint32_t tgray, uint32_t out_ch) {
	uint32_t scale = 255 / ((1u << bd) - 1);

	for(uint32_t x = 0; x < width; ++x) {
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
static void ffpng__expand_row(uint8_t *src, uint8_t *dst, uint32_t width, uint32_t bd, int32_t ct, uint8_t *trns, uint32_t trns_len, uint32_t out_ch, uint32_t *pal32) {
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
					ffpng__expand_packed(src, dst, width, 1, pal32, 4);

				} else {
					ffpng__expand_packed(src, dst, width, 1, pal32, 3);

				}

			} else if(bd == 2) {
				if(out_ch == 4) {
					ffpng__expand_packed(src, dst, width, 2, pal32, 4);

				} else {
					ffpng__expand_packed(src, dst, width, 2, pal32, 3);

				}

			} else {
				if(out_ch == 4) {
					ffpng__expand_packed(src, dst, width, 4, pal32, 4);

				} else {
					ffpng__expand_packed(src, dst, width, 4, pal32, 3);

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
			for(uint32_t x = 0; x < width; ++x) {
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

			if(s->bd == 8 && s->pal32 && s->out_ch == 3) {
				ffpng__expand_rgb8(cur, dst, s->width, s->pal32);

			} else {
				ffpng__expand_row(cur, dst, s->width, s->bd, s->ct, s->trns, s->eff_trns, s->out_ch, s->pal32);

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
					size_t length = 3 + ((e1 >> 16) & 255) + (((uint32_t)saved & ((1u << count) - 1)) >> code_bits);
					uint32_t de = dist->dist_comb[whole ? bitbuf & ((1u << FFPNG__FAST_BITS) - 1) : (saved >> count) & ((1u << FFPNG__FAST_BITS) - 1)];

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
						distance = (de >> 16) + ((saved & ((1ull << count) - 1)) >> code_bits);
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
	uint8_t *plte = 0;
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
			if(!have_ihdr || first_idat || plte_len || clen == 0 || clen > 256 * 3 || clen % 3 != 0 || ct == 0 || ct == 4 || (ct == 3 && clen / 3 > (1u << bd))) {
				return 1;

			}

			plte = cdata;
			plte_len = clen;

		} else if(memcmp(type, "tRNS", 4) == 0) {
			uint32_t valid_trns = (ct == 0 && clen == 2) || (ct == 2 && clen == 6) || (ct == 3 && plte_len && clen > 0 && clen <= plte_len / 3);
			if(!have_ihdr || first_idat || trns_len || !valid_trns) {
				return 1;

			}
			trns_len = clen;
			memcpy(trns, cdata, trns_len);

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

	if(ct == 3) {
		uint32_t entries = plte_len / 3;

		for(uint32_t i = 0; i < entries; ++i) {
			uint32_t a = out_ch == 3 ? 0 : i < eff_trns ? trns[i] : 0xff;
			pal32[i] = plte[i * 3] | (uint32_t)plte[i * 3 + 1] << 8 | (uint32_t)plte[i * 3 + 2] << 16 | a << 24;

		}

		for(uint32_t i = entries; i < (1u << bd); ++i) {
			pal32[i] = out_ch == 3 ? 0 : 0xff000000u;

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

	struct ffpng__sink sink = { raw, pixels, 0, trns, pal32_ptr, stride, row_bytes, 0, height, width, bpp, bd, out_ch, eff_trns, ct };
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
					ffpng__expand_row(src, dstrow, pw[p], bd, ct, trns, eff_trns, out_ch, pal32_ptr);

				} else if(ct == 6 && bd == 8) {
					uint8_t *dst = dstrow + ffpng__a7_xorig[p] * 4;
					size_t step = (size_t)ffpng__a7_xstep[p] * 4;

					for(uint32_t c = 0; c < pw[p]; ++c) {
						memcpy(dst + (size_t)c * step, src + (size_t)c * 4, 4);

					}

				} else {
					ffpng__expand_row(src, temp, pw[p], bd, ct, trns, eff_trns, out_ch, pal32_ptr);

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
