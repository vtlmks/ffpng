# ffpng

ffpng is a single-header C99 PNG decoder for x86-64, distributed as **[ffpng.h](ffpng.h)**.
On the 2,848-image QOI corpus, it decodes **37.1% faster** than unmodified
image-rs/image-png 0.18.1 by geometric mean on a **Ryzen 9 9950X3D with boost off**.
It leads in all 13 categories.

## ffpng vs image-png

Measured 2026-11-03. Both decoders target `x86-64-v3`; image-png has its
optional portable SIMD enabled. Values are geometric means of per-image median
throughput; ratio is ffpng / image-png. Each image has equal weight.

| Category | ffpng MP/s | image-png MP/s | Ratio | Images |
|----------|-----------:|---------------:|------:|-------:|
| textures_photo | 165.6 | 148.3 | 1.116 | 20 |
| photo_tecnick | 262.7 | 234.6 | 1.120 | 100 |
| photo_wikipedia | 178.4 | 157.3 | 1.134 | 49 |
| photo_kodak | 178.4 | 148.3 | 1.203 | 24 |
| textures_plants | 294.6 | 224.9 | 1.310 | 60 |
| textures_pk02 | 209.0 | 157.1 | 1.331 | 235 |
| pngimg | 377.2 | 280.6 | 1.344 | 187 |
| textures_pk | 526.3 | 387.2 | 1.359 | 1002 |
| textures_pk01 | 265.0 | 190.3 | 1.392 | 113 |
| screenshot_game | 409.9 | 291.2 | 1.408 | 618 |
| icon_64 | 317.0 | 224.3 | 1.413 | 213 |
| icon_512 | 627.1 | 396.2 | 1.583 | 213 |
| screenshot_web | 811.1 | 442.8 | 1.832 | 14 |
| **Overall** | **399.9** | **291.6** | **1.371** | **2848** |

**Correctness:** both decoders passed all 2,848 images, with ffpng's output
matching the image-png oracle byte for byte after conversion to canonical RGBA8.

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

Other translation units include the header normally for declarations.
The implementation needs a C99 compiler targeting x86-64 with AVX2, BMI2, and
PCLMULQDQ, plus libc and `<immintrin.h>`. For example, compile with
`-O2 -std=c99 -march=x86-64-v3 -mpclmul`. GCC and Clang are supported.

The API decodes a complete PNG held in memory:

```c
int pd_decode(uint8_t *data, size_t len, struct pd_image *out);
void pd_free(struct pd_image *img);
void pd_free_thread_cache(void);
```

`pd_decode()` returns zero on success. The returned `struct pd_image` contains
`pixels`, `width`, `height`, and `channels`. The pixel allocation contains
`width * height * channels` bytes and belongs to the caller; release it with
`pd_free()`.

Output uses eight-bit samples and native channels: 1 for grayscale, 2 for
grayscale with alpha, 3 for RGB, and 4 for RGBA. This matches image-png's
`EXPAND | STRIP_16`: palettes and low-bit-depth grayscale are expanded,
transparency keys become alpha, and 16-bit samples retain their high byte.

All PNG color types and legal bit depths are supported, including Adam7
interlacing. ffpng decodes images; it has no encoder.

Concurrent calls are safe. Large scratch allocations are retained per thread;
call `pd_free_thread_cache()` before terminating short-lived worker threads.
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
the dependent lookup chain. Match copies select their width by distance.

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
Blend2D, and the Paeth before/after measurements and hardware counters.
