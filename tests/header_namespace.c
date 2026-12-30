// Copyright (c) 2026 Peter Fors
// SPDX-License-Identifier: MIT

#include <stdint.h>
#include <string.h>

#define FAST_BITS 123
#define COPY_PAD 456

struct bitreader {
	uint32_t value;
};

struct huff {
	uint32_t value;
};

struct sink {
	uint32_t value;
};

static uint32_t crc_table;
static uint32_t length_base;
static uint32_t raw_scratch;

// [=]===^=[ refill ]===========================================================================[=]
static void refill(void) {
	++crc_table;

}

// [=]===^=[ getbits ]==========================================================================[=]
static void getbits(void) {
	++length_base;

}

// [=]===^=[ inflate_stream ]===================================================================[=]
static void inflate_stream(void) {
	++raw_scratch;

}

#define FFPNG_IMPLEMENTATION
#include "../ffpng.h"
#include "../ffpng.h"

// [=]===^=[ main ]=============================================================================[=]
int main(void) {
	uint8_t png[] = { 0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x08, 0x02, 0x00, 0x00, 0x00, 0x16, 0xe3, 0x21, 0x70, 0x00, 0x00, 0x00, 0x10, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xd0, 0x08, 0xa8, 0x60, 0x36, 0x72, 0x8b, 0x02, 0x00, 0x06, 0xe0, 0x01, 0xc6, 0xbf, 0x4f, 0xb8, 0x3d, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82 };
	uint8_t expected[] = { 40, 80, 120, 70, 110, 150 };
	uint8_t pixels[sizeof(expected) + 1] = { 0 };
	uint8_t empty[sizeof(pixels)] = { 0 };
	struct ffpng_info info;
	struct ffpng_image image;

	refill();
	getbits();
	inflate_stream();

	if(crc_table != 1 || length_base != 1 || raw_scratch != 1 || FAST_BITS != 123 || COPY_PAD != 456 || sizeof(struct bitreader) != sizeof(uint32_t) || sizeof(struct huff) != sizeof(uint32_t) || sizeof(struct sink) != sizeof(uint32_t)) {
		return 1;

	}

	if(ffpng_get_size(png, sizeof(png), &info) || info.width != 1 || info.height != 2 || info.channels != 3 || info.pixel_size != sizeof(expected) || info.buffer_size != sizeof(expected)) {
		return 1;

	}

	if(!ffpng_decode_into(png, sizeof(png), pixels, info.buffer_size - 1) || memcmp(pixels, empty, sizeof(pixels))) {
		return 1;

	}

	if(ffpng_decode_into(png, sizeof(png), pixels, info.buffer_size) || memcmp(pixels, expected, sizeof(expected)) || pixels[sizeof(expected)]) {
		return 1;

	}

	if(!ffpng_get_size(png, sizeof(png) - 1, &info)) {
		return 1;

	}

	png[41] ^= 1;

	if(ffpng_get_size(png, sizeof(png), &info) || !ffpng_decode_into(png, sizeof(png), pixels, sizeof(pixels))) {
		return 1;

	}

	png[41] ^= 1;

	if(ffpng_decode(png, sizeof(png), &image) == 0) {
		uint32_t mismatch = image.width != 1 || image.height != 2 || image.channels != 3 || memcmp(image.pixels, expected, sizeof(expected)) != 0;

		ffpng_free(&image);
		ffpng_free_thread_cache();
		return mismatch ? 1 : 0;

	}

	return 1;

}
