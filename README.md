# ffpng

ffpng is a single-header C99 PNG decoder for x86-64, distributed as **[ffpng.h](ffpng.h)**.
On the 2,848-image QOI corpus, it decodes **36.7% faster** than unmodified
image-rs/image-png 0.18.1 by geometric mean on a **Ryzen 9 9950X3D with boost off**.
It leads in all 13 categories.

## ffpng vs image-png

Measured 2026-11-04. Both decoders target `x86-64-v3`; image-png has its
optional portable SIMD enabled. Values are geometric means of per-image median
throughput; ratio is ffpng / image-png. Each image has equal weight.

| Category | ffpng MP/s | image-png MP/s | Ratio | Images |
|----------|-----------:|---------------:|------:|-------:|
| textures_photo | 166.2 | 149.9 | 1.109 | 20 |
| photo_wikipedia | 178.2 | 158.3 | 1.125 | 49 |
| photo_tecnick | 264.6 | 235.0 | 1.126 | 100 |
| photo_kodak | 178.2 | 150.5 | 1.185 | 24 |
| textures_plants | 296.2 | 227.5 | 1.302 | 60 |
| textures_pk02 | 210.0 | 159.7 | 1.315 | 235 |
| pngimg | 381.1 | 283.2 | 1.345 | 187 |
| textures_pk | 525.7 | 389.1 | 1.351 | 1002 |
| textures_pk01 | 264.4 | 193.4 | 1.367 | 113 |
| icon_64 | 317.7 | 225.2 | 1.410 | 213 |
| screenshot_game | 415.7 | 294.2 | 1.413 | 618 |
| icon_512 | 627.0 | 397.9 | 1.576 | 213 |
| screenshot_web | 953.9 | 450.2 | 2.119 | 14 |
| **Overall** | **401.9** | **293.9** | **1.367** | **2848** |

**Correctness:** both decoders passed all 2,848 images, with ffpng's output
matching the image-png oracle byte for byte after conversion to canonical RGBA8.
A separate [one-pixel RGB regression](BENCHMARKS.md#rgb-average-row-boundary-regression)
also matches the oracle.

The comparison times native-channel decoding and output allocation, excluding
file I/O, correctness checks, and final output destruction. Each decoder gets
50 ms per image, with 5 to 2,000 iterations. GCC 16.2.1 builds ffpng; Rust
1.98.0-nightly builds image-png. See [BENCHMARKS.md](BENCHMARKS.md) for the
exact versions, flags, output conventions, and reproduction instructions.

The project began as a comparison against image-png, described in its
[June 2026 performance post](https://blog.image-rs.org/2026/06/18/png-adoption.html)
as the "fastest PNG decoder in the world."

## Use ffpng

Copy `ffpng.h` into your project. In exactly one C translation unit:

```c
#define FFPNG_IMPLEMENTATION
#include "ffpng.h"
```

Other translation units include the header normally for declarations. Public names
use `ffpng_*`; implementation functions, globals, and struct tags use `ffpng__*`.
All header macros use `FFPNG_*`.
The implementation needs a C99 compiler targeting x86-64 with AVX2, BMI2, and
PCLMULQDQ, plus libc and `<immintrin.h>`. For example, compile with
`-O2 -std=c99 -march=x86-64-v3 -mpclmul`. GCC and Clang are supported.

The API decodes a complete PNG held in memory:

```c
int ffpng_decode(uint8_t *data, size_t len, struct ffpng_image *out);
void ffpng_free(struct ffpng_image *img);
void ffpng_free_thread_cache(void);
```

`ffpng_decode()` returns zero on success. The returned `struct ffpng_image` contains
`pixels`, `width`, `height`, and `channels`. The pixel allocation contains
`width * height * channels` bytes and belongs to the caller; release it with
`ffpng_free()`.

Output uses eight-bit samples and native channels: 1 for grayscale, 2 for
grayscale with alpha, 3 for RGB, and 4 for RGBA. This matches image-png's
`EXPAND | STRIP_16`: palettes and low-bit-depth grayscale are expanded,
transparency keys become alpha, and 16-bit samples retain their high byte.

All PNG color types and legal bit depths are supported, including Adam7
interlacing. ffpng decodes images; it has no encoder.

Concurrent calls are safe. Large scratch allocations are retained per thread;
call `ffpng_free_thread_cache()` before terminating short-lived worker threads.
Stable worker pools can retain that storage between calls.

## Custom allocation

Define all three macros before the implementation:

```c
#define FFPNG_MALLOC(size) my_alloc(size)
#define FFPNG_REALLOC(ptr, size) my_realloc(ptr, size)
#define FFPNG_FREE(ptr) my_free(ptr)
#define FFPNG_IMPLEMENTATION
#include "ffpng.h"
```

## Why it is fast

Inflate uses separate paths for small and large streams. Large streams use
combined Huffman entries, paired literals, and shifted bit windows that shorten
the dependent lookup chain. Match copies select their width by distance;
long matches at distances two through seven use repeating AVX2 patterns.

SIMD filters process channels in parallel. Sub computes four pixels' prefix sums
before adding the preceding group's carry. RGB/RGBA Paeth groups four pixels,
shares packing and stores, and keeps independent shifts off the left-pixel
feedback chain. CRC-32 folds four independent accumulators with PCLMULQDQ.

Large non-interlaced images stream inflate, filtering, and expansion in chunks.
The [technical notes](TECHNICAL.md) explain the algorithms, dependency chains,
buffer reuse, and remaining bottlenecks.

## Run the comparisons

The benchmark harness is separate from the library. It requires Rust nightly
and the reference decoder development libraries listed in [BENCHMARKS.md](BENCHMARKS.md).

```sh
git submodule update --init
./build.sh
./bench --decoder image-png,ffpng --min-time-ms 50 --csv results.csv images
python3 analyze.py results.csv
```

[BENCHMARKS.md](BENCHMARKS.md) covers corpus download, timing, correctness,
Blend2D, filter comparisons, and hardware counters.
