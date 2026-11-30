# ffpng

ffpng is a single-header C99 PNG decoder for x86-64, distributed as **[ffpng.h](ffpng.h)**.
On the 2,848-image QOI corpus with CPU boost disabled, ffpng leads image-rs/image-png
0.18.1 in all 13 categories on both CPUs. Overall throughput is the geometric mean
of per-image median decode rates, in megapixels per second (MP/s).

| CPU | ffpng MP/s | image-png MP/s | ffpng advantage |
|-----|-----------:|---------------:|----------------:|
| Ryzen 9 9950X3D | **459.6** | 297.6 | **+54.4%** |
| Ryzen 9 7950X | **474.6** | 327.7 | **+44.8%** |

## ffpng vs image-png

![Throughput in MP/s for ffpng and image-png, with ffpng's percentage advantage by category on each Ryzen CPU](charts/throughput-advantage.png)

Both machines ran the same x86-64-v3 executable on 2026-11-30 with image-png's
portable SIMD enabled. [Throughput in MP/s, ratios, and image counts](BENCHMARKS.md#throughput-by-category)

Both decoders passed all 2,848 images on each CPU, with ffpng's output
matching the image-png oracle byte for byte after conversion to canonical RGBA8.
A separate [one-pixel RGB regression](BENCHMARKS.md#rgb-average-row-boundary-regression)
also matches the oracle.

The comparison times native-channel decoding and output allocation, excluding
file I/O, correctness checks, and final output destruction. Each decoder gets
50 ms per image, with 5 to 2,000 iterations. GCC 16.2.1 builds ffpng; Rust
1.98.0-nightly builds image-png. See [BENCHMARKS.md](BENCHMARKS.md) for the
exact versions, flags, output conventions, and setup cycles per dynamic block.

The project began as a comparison against image-png, which image-rs described
as the "fastest PNG decoder in the world." Its June 2026 benchmark reported a
geometric mean of **339.9 MP/s** for image-png on the Ryzen 9 7950X with
portable SIMD disabled. [image-rs benchmark](https://blog.image-rs.org/2026/06/18/png-adoption.html#ryzen-9-7950x)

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
paired literals in mixed blocks and up to three literals per lookup in
literal-only blocks. Shifted bit windows shorten the dependent lookup chain.
Both inflaters use a 128-byte lookup table for the dynamic header's code-length
alphabet. Match copies select their width by distance. Long matches at distances
two through seven use repeating AVX2 patterns.

SIMD filters process channels in parallel. Sub computes four pixels' prefix sums
before adding the preceding group's carry. RGB/RGBA Average carries the
complemented left pixel, reducing the recurrence to a rounded average and a
byte subtraction. RGB/RGBA Paeth adds the residual to the predictor candidates
before selection, so the final blend feeds the next pixel directly. Zero
residuals can copy the row above when the left and upper-left pixels match.
CRC-32 folds four independent accumulators with PCLMULQDQ.

Large non-interlaced images stream inflate, filtering, and expansion in chunks.
The [technical notes](TECHNICAL.md) explain the algorithms, dependency chains,
buffer reuse, and remaining bottlenecks.

## Run the comparisons

The benchmark harness is separate from the library. It requires Rust nightly
and the reference decoder development libraries listed in [BENCHMARKS.md](BENCHMARKS.md).

```sh
git submodule update --init
./build.sh
chrt --other 0 taskset -c 9 ./bench --decoder image-png,ffpng --min-time-ms 50 --csv results.csv images
python3 analyze.py results.csv
```

[BENCHMARKS.md](BENCHMARKS.md) covers corpus download, timing, correctness,
Blend2D, filter comparisons, and hardware counters.
