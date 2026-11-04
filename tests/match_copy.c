// Copyright (c) 2026 Peter Fors
// SPDX-License-Identifier: MIT

#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

#define FFPNG_IMPLEMENTATION
#include "../ffpng.h"

static uint8_t storage[512];
static uint8_t expected[512];
static uint32_t random_state = 0x12345678;

// [=]===^=[ fill_bytes ]=======================================================================[=]
static void fill_bytes(uint8_t *bytes, size_t n, uint32_t pattern) {
	for(size_t i = 0; i < n; ++i) {
		random_state ^= random_state << 13;
		random_state ^= random_state >> 17;
		random_state ^= random_state << 5;
		bytes[i] = pattern == 0 ? 0 : pattern == 1 ? 255 : pattern == 2 ? (uint8_t)i : (uint8_t)random_state;

	}
}

// [=]===^=[ check_copy ]=======================================================================[=]
static uint32_t check_copy(uint8_t *out, size_t pos, size_t distance, size_t length) {
	memcpy(expected, out, pos + length + 32);

	for(size_t i = 0; i < length; ++i) {
		expected[pos + i] = expected[pos + i - distance];

	}

	ffpng__copy_match(out, pos, distance, length);
	return memcmp(out, expected, pos + length) == 0;

}

// [=]===^=[ main ]=============================================================================[=]
int main(void) {
	uint32_t cases = 0;

	for(uint32_t distance = 2; distance <= 7; ++distance) {
		for(uint32_t length = 3; length <= 258; ++length) {
			for(uint32_t offset = 0; offset < 32; ++offset) {
				for(uint32_t pattern = 0; pattern < 4; ++pattern) {
					size_t pos = 64 + offset;

					fill_bytes(storage, sizeof(storage), pattern);
					memcpy(expected, storage, sizeof(storage));

					if(!check_copy(storage, pos, distance, length)) {
						fprintf(stderr, "copy mismatch: distance=%u length=%u offset=%u pattern=%u\n", distance, length, offset, pattern);
						return 1;

					}

					for(size_t i = pos + length + 32; i < sizeof(storage); ++i) {
						if(storage[i] != expected[i]) {
							fprintf(stderr, "write beyond allocation padding\n");
							return 1;

						}
					}

					++cases;

				}
			}
		}
	}

	size_t page = (size_t)sysconf(_SC_PAGESIZE);
	uint8_t *mapping = mmap(0, page * 3, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if(mapping != MAP_FAILED) {
		if(mprotect(mapping + page, page, PROT_READ | PROT_WRITE) == 0) {
			uint32_t guards = 0;

			for(uint32_t distance = 2; distance <= 7; ++distance) {
				for(uint32_t length = 3; length <= 258; ++length) {
					for(uint32_t edge = 0; edge < 2; ++edge) {
						size_t n = distance + length + 32;
						uint8_t *out = mapping + page + (edge ? page - n : 0);

						fill_bytes(out, n, 3);

						if(!check_copy(out, distance, distance, length)) {
							fprintf(stderr, "guarded copy mismatch\n");
							munmap(mapping, page * 3);
							return 1;

						}

						++guards;

					}
				}
			}

			munmap(mapping, page * 3);
			printf("%u copy/alignment cases, %u guard cases passed\n", cases, guards);
			return 0;

		} else {
			fprintf(stderr, "mprotect failed\n");

		}

		munmap(mapping, page * 3);

	} else {
		fprintf(stderr, "mmap failed\n");

	}

	return 1;

}
