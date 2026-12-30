// Copyright (c) 2026 Peter Fors
// SPDX-License-Identifier: MIT

#include <stdint.h>
#include <stddef.h>
#include <libdeflate.h>

static _Thread_local struct libdeflate_decompressor *decompressor;

// [=]===^=[ ldpng_inflate_stream ]============================================[=]
static int32_t ldpng_inflate_stream(uint8_t *in, size_t inlen, uint8_t *out, size_t outsize, uint32_t big, void *sink) {
	if(inlen < 2 || big > 2 || (sink && !out) || (in[0] & 0x0f) != 8 || ((in[0] << 8 | in[1]) % 31) != 0 || (in[1] & 0x20)) {
		return -1;
	}
	if(!decompressor) {
		decompressor = libdeflate_alloc_decompressor();
	}
	if(!decompressor) {
		return -1;
	}
	size_t got;
	if(libdeflate_deflate_decompress(decompressor, in + 2, inlen - 2, out, outsize, &got) != LIBDEFLATE_SUCCESS || got != outsize) {
		return -1;
	}
	return 0;
}

#define ffpng_decode ldpng_decode
#define ffpng_get_size ldpng_get_size_unused
#define ffpng_decode_into ldpng_decode_into_unused
#define ffpng_free ldpng_free_unused
#define ffpng_free_thread_cache ldpng_free_thread_cache_unused
#define FFPNG_EXTERNAL_INFLATE
#define FFPNG_INFLATE_STREAM ldpng_inflate_stream
#define FFPNG_IMPLEMENTATION
#include "ffpng.h"
#undef FFPNG_IMPLEMENTATION
#undef FFPNG_INFLATE_STREAM
#undef FFPNG_EXTERNAL_INFLATE
#undef ffpng_free_thread_cache
#undef ffpng_free
#undef ffpng_decode_into
#undef ffpng_get_size
#undef ffpng_decode
