# ffpng

ffpng is a single-header C99 PNG decoder for x86-64. On a Ryzen 9 9950X3D,
image-rs/image-png 0.18.1 reached 395.3 MP/s on the QOI benchmark suite
with experimental SIMD enabled. ffpng reached **587.6 MP/s**, a **48.7%**
lead. It won all 13 categories and decoded **2,845 of 2,848 PNGs** faster.

**That was the [strictly scalar version of ffpng](ffpng_scalar.h).**

And the other three PNGs? The [AVX2 version](ffpng.h) won those too.
It delivered **2.034× the throughput** of image-png on the 9950X3D and
had the lower median decode time on **all 2,848 images on all three CPUs**.

| CPU | ffpng AVX2 MP/s | image-png MP/s | ffpng advantage |
|-----|-----------:|---------------:|----------------:|
| Ryzen 9 9950X3D | **800.8** | 393.8 | **+103.4%** |
| Ryzen 9 7950X | **734.1** | 398.7 | **+84.1%** |
| Core i5-11500 | **523.0** | 297.1 | **+76.0%** |

Each run measured image-png with experimental SIMD enabled. Throughput is
the geometric mean of per-image median decode rates in megapixels per second.
Each PNG carries the same weight.

## ffpng vs image-png

On the 9950X3D, the AVX2 version more than doubled throughput in eight of the 13
categories. The smallest lead was on Tecnick photos (1.542×) and the
largest was on 512 × 512 icons (3.251×).

<picture>
	<source media="(prefers-color-scheme: dark)" srcset="charts/throughput-advantage.png">
	<source media="(prefers-color-scheme: light)" srcset="charts/throughput-advantage-light.png">
	<img src="charts/throughput-advantage-light.png" alt="Throughput and percentage advantage over image-png by category on the 9950X3D, 7950X and i5-11500">
</picture>

All three machines ran the same x86-64-v3 executable with CPU boost enabled
on 2026-12-30. The [category results](BENCHMARKS.md#throughput-by-category)
give throughput, ratios and image counts for each CPU.

## Correctness and timing

For the strict scalar run, GCC 16.2.0 compiled `ffpng_scalar.h` with
`-fno-tree-vectorize -mgeneral-regs-only`. Disassembly showed **zero SIMD
instructions** in the ffpng decoder object and SIMD instructions in image-png's
row filters. The scalar build still uses BMI and BMI2. Standard libc memory
routines may use SIMD.

Allowing GCC to auto-vectorize the same header raised throughput by **1.4%**
to 595.8 MP/s. In that run, image-png reached 393.2 MP/s and ffpng won
2,846 of 2,848 images.

Both scalar comparisons ran on the 9950X3D with boost enabled and one thread
pinned to logical CPU 9. All three ffpng builds matched the image-png oracle
byte for byte on all 2,848 images after conversion to canonical RGBA8.
On the 9950X3D, caller-allocated output also matched the native pixels from
`ffpng_decode()` on every image.
A separate [one-pixel RGB regression](BENCHMARKS.md#rgb-average-row-boundary-regression)
also matches the oracle.

Fuzzing campaigns ran the decoder and inflater 599,279,865 times
under ASan and UBSan with no sanitizer findings. Differential testing against
stb_image led to a fix for a `tRNS` bug that left matching grayscale and RGB
pixels opaque.

Each comparison times native-channel decoding and output allocation, excluding
file I/O, correctness checks and final output destruction. Each decoder gets
50 ms per image, with 5 to 2,000 iterations. Rust 1.98.0-nightly builds
image-png with the [`unstable` feature](ext/shim/Cargo.toml) and
`target-cpu=x86-64-v3`. The full-corpus benchmark measures elapsed time only.

The separate [seven-image comparison](BENCHMARKS.md#paired-qoi-and-png-benchmark)
includes conversion to PRGB32 and output release. In that test ffpng used
12.77, 13.01 and 15.15 user cycles per pixel on the 9950X3D, 7950X and
i5-11500, respectively. Effective rates were 5.70, 5.60 and 4.59 user
cycles per elapsed nanosecond.

The project began as a comparison against image-png, which image-rs described
as the "fastest PNG decoder in the world." Its June 2026 benchmark reported a
geometric mean of **339.9 MP/s** for image-png on the Ryzen 9 7950X with
portable SIMD disabled. [image-rs benchmark](https://blog.image-rs.org/2026/06/18/png-adoption.html#ryzen-9-7950x)

## Use ffpng

Copy `ffpng.h` into your project. Define `FFPNG_IMPLEMENTATION` in exactly
one C translation unit.

```c
#define FFPNG_IMPLEMENTATION
#include "ffpng.h"
```

Other translation units include the header normally for declarations. Public names
use `ffpng_*`. Implementation functions, globals, and struct tags use `ffpng__*`.
All header macros use `FFPNG_*`.
The implementation needs a C99 compiler targeting x86-64 with AVX2, BMI2, and
PCLMULQDQ, plus libc and `<immintrin.h>`. For example, compile with
`-O2 -std=c99 -march=x86-64-v3 -mpclmul`. GCC and Clang are supported.

### Decoder-allocated output

```c
int ffpng_decode(uint8_t *data, size_t len, struct ffpng_image *out);
void ffpng_free(struct ffpng_image *img);
```

Pass a complete PNG in memory. On success, `ffpng_decode()` returns zero and
sets `pixels`, `width`, `height`, and `channels` in the image. Release it with
`ffpng_free()`. Each returned image remains valid across subsequent decodes
and calls to `ffpng_free_thread_cache()`.

### Caller-allocated output

```c
int ffpng_get_size(uint8_t *data, size_t len, struct ffpng_info *info);
int ffpng_decode_into(uint8_t *data, size_t len, uint8_t *pixels, size_t capacity);
```

Both calls return zero on success. `ffpng_get_size()` scans the complete PNG
through IEND without allocating or inflating. It skips IDAT checksums, so
check the return value of the decode as well. The query fills in `width`,
`height`, `channels`, and two byte counts in `struct ffpng_info`.

| Field | Meaning |
|-------|---------|
| `pixel_size` | Packed output bytes, equal to `width * height * channels` |
| `buffer_size` | Minimum writable capacity to pass to `ffpng_decode_into()` |

The caller can allocate once and reuse the storage for any PNG that fits.

```c
struct ffpng_info info;

if(ffpng_get_size(data, len, &info) == 0) {
	uint8_t *pixels = malloc(info.buffer_size);

	if(pixels) {
		if(ffpng_decode_into(data, len, pixels, info.buffer_size) == 0) {
			consume_pixels(pixels, info.pixel_size, info.width, info.height, info.channels);

		}

		free(pixels);

	}
}
```

Use a buffer disjoint from the input. It stays yours on success and failure.
An undersized buffer is left untouched. Other errors may leave partial data.
You can skip the query if you already have enough space. Decoding can still
allocate scratch storage.

When ffpng inflates directly into the destination, it needs one filter byte
per row plus 32 bytes for full-width AVX2 match stores at the end of the
stream. For the 512 × 768 RGB image `kodim10.png`, allocate **1,180,448 bytes**
and consume **1,179,648 bytes**. The rows are packed with no gaps after
decoding. On paths with separate inflate storage the two sizes are equal.

### Pixel format and scratch storage

Both decode functions produce eight-bit samples with one channel for grayscale, two
for grayscale with alpha, three for RGB, and four for RGBA. This matches
image-png's `EXPAND | STRIP_16`. Palettes and low-bit-depth grayscale are
expanded, transparency keys become alpha, and 16-bit samples retain their
high byte. All PNG color types and legal bit depths are supported, including
Adam7 interlacing.

```c
void ffpng_free_thread_cache(void);
```

Concurrent calls are safe with independent destinations. A thread can reuse
its scratch allocation across calls. Call `ffpng_free_thread_cache()`
before terminating short-lived worker threads. Stable worker pools can retain
that storage between calls.

## Custom allocation

Define all three macros before including the implementation.

```c
#define FFPNG_MALLOC(size) my_alloc(size)
#define FFPNG_REALLOC(ptr, size) my_realloc(ptr, size)
#define FFPNG_FREE(ptr) my_free(ptr)
#define FFPNG_IMPLEMENTATION
#include "ffpng.h"
```

## Why it is fast

**DEFLATE.** Each Huffman lookup determines where the next one starts.
ffpng reduces the number of dependent lookups by decoding up to three
literals at once in literal-only blocks. In mixed blocks, a 16 KiB table
can return two literals or [a literal and a match length](BENCHMARKS.md#literal-and-length-fusion).
Two low padding bits in the bit reader let a mask turn the next 12 bits
directly into a byte offset for a four-byte entry. The entry records the
literal count explicitly, so every byte value can appear in a pair.

When the Huffman codes favor short matches, ffpng can instead decode the
length and distance codes together. A separate control byte tells the
decoder how far to advance, so the next lookup can start while the current
match is copied. The decoder uses the code lengths and stream size to
decide when building the wider table is worth the setup cost. Streams
smaller than 4 KiB after inflation use compact tables.

In an earlier [isolated inflate test](BENCHMARKS.md#literal-and-length-fusion)
on the 9950X3D, combining literals and lengths reduced the cost from
2.496 to 2.391 cycles per output byte. The same test measured 2.619 for
libdeflate 1.27. On `kodim16.png`, fusion avoided about 52,800 branch
misses per decode. On web screenshots, only 3% of fast-path matches qualified and
the extra work per match reduced throughput.

**Row reconstruction.** Large eight-bit images that need no conversion
can share one buffer for inflate and output. Each leading filter byte
increases the gap between the inflated data and its packed destination
by one byte. Reconstructing pixels directly at their final addresses
eliminates a separate copy of each filtered row.

RGB and RGBA Sub compute four pixels' prefix sums before adding the
preceding group's carry. Average carries the complemented left pixel,
reducing the recurrence to a rounded average and a byte subtraction.
Paeth adds the residual to the predictor candidates before selection.
For groups with zero residuals, it can copy the row above when the left
and upper-left pixels match. If all the pixels above equal the upper-left
pixel, it can repeat the left pixel instead.

**Palette expansion.** For 1-, 2- and 4-bit indexed PNGs, each color
channel fits in a 16-byte lookup table. Byte shuffles turn 16 unpacked
indices into 16 RGB or RGBA pixels at a time.

**Input and streaming.** ffpng reads a single IDAT payload directly from
the PNG. CRC-32 uses four independent PCLMULQDQ accumulators and combines
them with parallel 48-, 32- and 16-byte folds. For non-interlaced
images above 16 MiB of filtered data, ffpng can reconstruct rows during
inflate once they fall outside the 32 KiB match window. The
[technical notes](TECHNICAL.md) cover CRC-32 folding, streaming,
scratch storage and the remaining dependency chains.

## Run the comparisons

The benchmark harness is separate from the library. It requires Rust nightly
and the reference decoder development libraries listed in [BENCHMARKS.md](BENCHMARKS.md).

The strict scalar comparison uses GCC and the same image-png build as the
AVX2 comparison.

```sh
git submodule update --init
FFPNG_SCALAR=strict ./build.sh
chrt --other 0 taskset -c 9 ./build/bench-scalar-strict --decoder image-png,ffpng --min-time-ms 50 --csv scalar.csv images
python3 analyze.py scalar.csv
```

For the auto-vectorized run, replace `strict` with `auto` in the build
command and executable name. Use a separate CSV to keep both results.
The default build uses the AVX2 decoder.

```sh
./build.sh
chrt --other 0 taskset -c 9 ./bench --decoder image-png,ffpng --min-time-ms 50 --csv results.csv images
python3 analyze.py results.csv
```

[BENCHMARKS.md](BENCHMARKS.md) covers corpus download, timing, correctness,
Blend2D, filter comparisons, and hardware counters.
