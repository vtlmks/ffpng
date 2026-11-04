# Benchmarks

The current ffpng vs image-png results, including all 13 categories and the
overall geometric mean, are in [README.md](README.md#ffpng-vs-image-png).
Implementation details are in [TECHNICAL.md](TECHNICAL.md).

## Current image-png comparison

Measured 2026-11-04 on a Ryzen 9 9950X3D with CPU boost disabled, using one
thread with explicit affinity and real-time scheduling. The measured core
belongs to the CCD with 32 MiB of L3 cache.

| Setting | Value |
|---------|-------|
| Corpus | QOI benchmark suite, 2,848 PNGs in 13 categories |
| ffpng | Four-pixel Sub/Paeth filters and AVX2 patterns for short match distances |
| C compiler | GCC 16.2.1 20260810 |
| Rust compiler | 1.98.0-nightly (`c1b22f44c`, 2026-06-17) |
| image-png | Unmodified 0.18.1, submodule commit `4ab5484` |
| Rust configuration | `unstable` portable SIMD, `target-cpu=x86-64-v3`, release optimization, LTO, one codegen unit |
| Timing budget | 50 ms per decoder per image; minimum 5, maximum 2,000 iterations |
| Result | ffpng 401.9 MP/s; image-png 293.9 MP/s; ratio 1.367 |
| Correctness | 2,848 passed and zero failed for each decoder |

The checked-in [build script](build.sh) compiles the C decoder with
`-std=c99 -O2 -march=x86-64-v3 -mbmi -mbmi2 -mpclmul`, function and loop
alignment, loop unrolling, and its existing code-generation and linking flags.
The Rust shim uses [its Cargo configuration](ext/shim/.cargo/config.toml).
Full disassembly of the benchmark executable, Rust static library, and C
objects found no AVX-512 instructions.

Both decoders return native-channel eight-bit output with `EXPAND | STRIP_16`
semantics. Neither pays for conversion to four channels inside the timer.
Decoding includes parsing, checksums, inflate, filtering, expansion, and
per-call allocation. ffpng can reuse its thread-local scratch storage between
calls. Final output destruction is outside the timed region.

The harness loads each input once. It establishes the image-png oracle and
checks each selected decoder's output as canonical RGBA8 before timing.
Conversion and comparison are outside timing. For each image, it times the
selected decoders sequentially in registration order: image-png, then ffpng.
Each decoder completes its iterations before the next decoder starts.

The timer is `CLOCK_MONOTONIC`. Per-image throughput uses the median decode
time. Category and overall throughput are geometric means of those per-image
values; the overall mean weights images equally, rather than weighting the 13
categories equally. The reported ratio is the geometric mean of per-image
throughput ratios. Minimum times are also recorded but do not form the tables.

## Match copying before and after

Long DEFLATE matches at distances two through seven now build a repeating
AVX2 pattern once and store it in groups, advancing by a multiple of the
distance. This replaces repeated loads from overlapping word stores.

The comparison against `4f474c8` used one decoder body and callback for both
paths, keeping code addresses and scratch storage fixed. An experimental
switch was selected outside timing and read only on qualifying long matches;
both modes included its overhead. Per-image order alternated, and the second
full run reversed it. Both used GCC 16.2.1, the project's `x86-64-v3` flags,
the boost-disabled Ryzen 9 9950X3D, and 10 ms per decoder per image with
5 to 2,000 iterations. Values are geometric means of per-image median MP/s.

| Workload | Images | Before MP/s | After MP/s | Gain | Reversed-order gain |
|----------|-------:|------------:|-----------:|-----:|--------------------:|
| Full corpus | 2848 | 393.4 | 394.4 | +0.25% | +0.30% |
| Game screenshots | 618 | 408.7 | 412.1 | +0.84% | +0.79% |
| Web screenshots | 14 | 829.4 | 946.3 | +14.09% | +13.39% |

Separate standard builds measured 394.2 to 400.4 MP/s and 393.6 to 399.3 MP/s
overall, gains of 1.57% and 1.45%. Those results include effects from code
generation and layout: `textures_pk` gained 2.76% to 3.08% despite containing
no qualifying long matches. The fixed-code comparison above isolates the
effect of the new copy loop. All 2,848 images matched image-png in every full run.

The kernel passed 196,608 copy/alignment cases and 3,072 leading/trailing
guard-page cases under ASan/UBSan. The checked-in test covers distances two
through seven, lengths three through 258, all 32 alignment offsets, four
input patterns, and the allocation padding:

```sh
cc -std=c99 -O2 -Wall -Wextra -march=x86-64-v3 -mpclmul -D_GNU_SOURCE -fsanitize=address,undefined -fno-omit-frame-pointer tests/match_copy.c -o match_copy
./match_copy
```

## Photo-category cost breakdown

The decoder at `e7ab6c3`, with four-pixel Sub and Paeth, was measured on all
169 images in the three photo categories below, using the same boost-disabled
Ryzen 9 9950X3D and GCC flags.
Each image received three warm-ups and 16 measured decodes. All images matched
the image-png oracle. Serialized TSC reads measured stage intervals; the
instrumented build ran 1.9% to 2.6% slower than the uninstrumented driver.

The percentages are shares of summed decode ticks within each category.
Inflate excludes the separately counted Huffman setup, and streamed filter and
expansion intervals are subtracted from its inclusive interval. Output cleanup
and file loading are outside the counted decode intervals.

| Category | Inflate | Huffman setup | Filters | CRC | Expansion | Other |
|----------|--------:|--------------:|--------:|----:|----------:|------:|
| photo_tecnick | 78.2% | 6.7% | 9.7% | 2.6% | 1.0% | 1.8% |
| photo_wikipedia | 61.7% | 3.8% | 31.0% | 1.7% | 0.7% | 1.1% |
| textures_photo | 58.8% | 6.5% | 30.9% | 1.9% | 0.7% | 1.2% |

Every Tecnick row uses Sub; its share fell from 14.9% before batching to 9.7%.
Wikipedia filtering costs are dominated by Paeth and Average, accounting for
16.8% and 13.7% of total decode ticks respectively. Photographic textures spend
16.9% in Average and 14.0% in Paeth. Inflate is the largest component in all
three sets, while filtering remains a substantial secondary cost.

## Reproduce

The library itself needs only the header. The comparison harness additionally
needs a C compiler, Rust nightly and Cargo, and development libraries for
libpng, zlib, libdeflate, and libspng. Its default build includes six decoders.

```sh
git submodule update --init
./build.sh
curl -O https://qoiformat.org/benchmark/qoi_benchmark_suite.tar
tar xf qoi_benchmark_suite.tar
./bench --decoder image-png,ffpng --min-time-ms 50 --csv results.csv images
python3 analyze.py results.csv
```

The corpus archive expands into `images/<category>/*.png`; the harness scans
that layout. The published run used boost off and explicit CPU affinity.
Record the CPU model, boost state, compiler, and build configuration with any
new result.

Without `--decoder`, all registered decoders run:

| Name | Implementation |
|------|----------------|
| `image-png` | image-rs/image-png through the Rust C ABI shim; correctness oracle |
| `ffpng` | This decoder |
| `ldpng` | ffpng front end with libdeflate inflate |
| `libspng` | libspng with miniz inflate |
| `stb_image` | stb_image.h |
| `libpng` | libpng with zlib |

`--filter SUBSTR` selects matching paths, and `--limit N` caps the image
count. `--min-time-ms`, `--min-iters`, and `--max-iters` control the iteration
budget. `--csv FILE` records per-image timing and dimensions.
`analyze.py FILE [reference] [candidate]` compares common passing images;
its defaults are `image-png` and `ffpng`.

## Blend2D comparison

A separate boost-disabled Ryzen 9 9950X3D run compared the four-pixel Paeth
implementation, before Sub batching, with Blend2D v0.21.3. It used GCC 16.2.1, the project's C flags,
and a 10 ms budget with 5 to 2,000 iterations per image. Values are geometric
means of per-image median MP/s.

| Workload | Images | ffpng MP/s | Blend2D MP/s | Ratio |
|----------|-------:|-----------:|-------------:|------:|
| All common passing images | 2847 | 396.8 | 342.2 | 1.160 |
| Game screenshots | 618 | 406.0 | 379.8 | 1.069 |
| 512px icons | 213 | 607.0 | 324.1 | 1.873 |

Blend2D rejected the sole 16-bit RGBA image, `pngimg/viber_PNG2.png`.
ffpng passed all 2,848 images; the aggregate above uses only the 2,847 common
passing images.

The Blend2D source is unmodified v0.21.3, commit
`58ca9460b4138af6e793184682e9324e0a8053b2`, with AsmJit commit
`104a10ea4dbf3d02152e49122871a0f64f9b98e7`. Its standard static Release
build has `BLEND2D_NO_JIT=OFF`. In this version, disabling JIT also removes
runtime CPU detection and prevents normal AVX/AVX2 codec dispatch.
The measured inflate path was verified to use AVX2.

`blend2d` calls `bl_image_read_from_data()`, producing premultiplied BGRA32
or opaque BGRX32. Its built-in allocation and pixel conversion are timed.
Plain ffpng returns native channels with straight alpha. Blend2D skips PNG
chunk CRC validation; ffpng validates critical chunk CRCs. These figures
compare those public decode paths and their respective output conventions.

The optional `ffpng-prgb` entry converts ffpng output to the same premultiplied
format using Blend2D's converter inside timing. It converts four-channel output
in place and allocates a four-channel buffer otherwise. Final output
destruction remains outside timing. Correctness for premultiplied output
uses a premultiplied image-png oracle and respects image stride.

To build the optional entries with the measured source revisions:

```sh
mkdir -p /tmp/blend2d-bench/3rdparty/asmjit
curl -fL https://codeload.github.com/blend2d/blend2d/tar.gz/58ca9460b4138af6e793184682e9324e0a8053b2 | tar xz -C /tmp/blend2d-bench --strip-components=1
curl -fL https://codeload.github.com/asmjit/asmjit/tar.gz/104a10ea4dbf3d02152e49122871a0f64f9b98e7 | tar xz -C /tmp/blend2d-bench/3rdparty/asmjit --strip-components=1
BLEND2D_DIR=/tmp/blend2d-bench ./build.sh
./bench --decoder ffpng,ffpng-prgb,blend2d --min-time-ms 10 --csv blend2d.csv images
python3 analyze.py blend2d.csv blend2d ffpng
```

## Rejected Average batching

A four-pixel RGB/RGBA Average candidate prepared `above + 2*filtered` in
16-bit lanes, then reconstructed each pixel as `((left + prepared) >> 1) & 255`.
It shared loads, widening, packing, and stores across each group. Paired tests
against `e7ab6c3` in one executable gained 0.22% overall in both decoder orders,
1.68% to 1.74% on Wikipedia photographs, and 1.48% to 1.52% on photographic
textures. Those gains did not carry over to the standard build.

Separate executables built by the existing `build.sh` measured the following
full-corpus geometric means. The first pass ran the original, a correctness-only
conditional-tail fix, and the Average candidate; the second reversed that order.
Each build also ran image-png as a reference. All used GCC 16.2.1, the project's
`x86-64-v3` flags, a boost-disabled Ryzen 9 9950X3D, and a 10 ms budget with
5 to 2,000 iterations per decoder per image.

| Implementation | First pass MP/s | Reverse pass MP/s | First ffpng/image-png ratio | Reverse ratio |
|----------------|----------------:|------------------:|---------------------------:|--------------:|
| Original | 397.5 | 398.0 | 1.365 | 1.366 |
| Conditional RGB tail fix | 393.3 | 392.6 | 1.342 | 1.341 |
| Four-pixel Average candidate | 393.5 | 393.3 | 1.347 | 1.347 |

The Average candidate was rejected. The retained correctness fix instead
extracts the left predictor from the existing SIMD state. Two subsequent
standard-build checks measured 394.8 and 398.2 MP/s, with image-png ratios of
1.356 and 1.365. The current 50 ms result is reported above. Every version
matched image-png on all 2,848 corpus images in every full run; the original
failed the separate one-pixel RGB fixture below.

The experimental Average kernels passed all 16,777,216 byte-valued predictor
triples, 65,792 row/alignment cases, and 1,028 leading/trailing guard-page cases
under ASan/UBSan. A one-pixel version of the same algebra lost 3.19% on Wikipedia
photographs and 4.06% on photographic textures and was also rejected.

### RGB Average row-boundary regression

Source review found that the previous RGB Average tail read `cur[i - 3]` for
`i < 3` on a one-pixel row. The left predictor must be zero there. This read
used bytes before the current row and produced incorrect pixel values.

The generated [1x2 RGB8 fixture](tests/rgb_width1_average.png) reproduced the
mismatch against image-png after the issue was identified in the source. Its
first row uses filter None and contains `(40, 80, 120)`; its second uses Average
and should decode to `(70, 110, 150)`. The retained fix extracts the last
reconstructed pixel from the existing SIMD register. Its zero initialization
provides the first pixel's zero predictor; no per-byte boundary guard is needed.
The corrected decoder matches image-png on this fixture and passed 32,896 RGB
row/alignment cases and 514 leading/trailing guard-page cases under ASan/UBSan.

The fixture is separate from the QOI performance corpus. Run its oracle check
with the existing harness:

```sh
./bench --decoder ffpng --min-time-ms 0 --min-iters 1 --max-iters 1 tests
```

The expected result is one passed image and zero failures. The header integration
test deliberately defines otherwise conflicting function names, globals, struct
tags, and macros, includes the implementation twice, and checks the public API
against the same six expected pixel bytes:

```sh
cc -std=c99 -O2 -Wall -Wextra -march=x86-64-v3 -mpclmul tests/header_namespace.c -o header_namespace
./header_namespace
```

## Sub before and after

RGB/RGBA Sub now computes four pixels' prefix sums independently before adding
the preceding group's carry. The comparison reuses the existing decoder and
benchmark harness, changing only these two kernels. It uses the same
boost-disabled Ryzen 9 9950X3D, GCC 16.2.1, and project build flags.

Both versions run in one process with alternating per-image decoder order,
10 ms per decoder per image, and 5 to 2,000 iterations. The second full-corpus
run reverses the starting order in the same executable. Values are geometric
means of per-image median MP/s.

| Workload | Images | Before MP/s | After MP/s | Gain | Reversed-order gain |
|----------|-------:|------------:|-----------:|-----:|--------------------:|
| Full corpus | 2848 | 396.8 | 398.9 | +0.51% | +0.31% |
| Tecnick photographs | 100 | 247.2 | 263.7 | +6.68% | +6.64% |
| 512px icons | 213 | 606.7 | 617.2 | +1.72% | +1.46% |
| textures_pk | 1002 | 528.5 | 527.3 | -0.24% | -0.93% |

Both versions matched the image-png oracle on all 2,848 images in both runs.
The kernels passed 65,792 row/alignment cases and 514 guard-page cases under
ASan/UBSan. RGB stores 12 bytes per bulk group and retains the bounded per-pixel
tail; RGBA stores 16 bytes. The remaining Huffman implementation is unchanged.

## Paeth before and after

The change replaces the earlier per-pixel RGB/RGBA Paeth loop with a
threshold predictor, wrapping byte additions, and four-pixel groups whose
shifts act on independent inputs. Parsing, CRC, inflate, allocation, and native
output code are reused.

The boost-disabled Ryzen 9 9950X3D measurements use GCC 16.2.1 and the project's
`x86-64-v3` flags. Both versions run in one process, alternating decoder
order per image, with 10 ms per decoder per image and 5 to 2,000 iterations.
Allocation is timed; final output destruction is excluded.

| Workload | Images | Before MP/s | After MP/s | Gain |
|----------|-------:|------------:|-----------:|-----:|
| Full corpus | 2848 | 359.0 | 396.7 | +10.5% |
| Game screenshots | 618 | 338.6 | 406.0 | +19.9% |
| 512px icons | 213 | 466.0 | 607.0 | +30.3% |
| Web screenshots | 14 | 839.3 | 826.0 | -1.6% |

Reversing the starting order measured 358.7 to 396.9 MP/s overall (+10.6%),
337.2 to 406.4 on game screenshots (+20.5%), and a 1.0% regression on web
screenshots. Both versions matched the oracle on every image in both runs.
These A/B figures and the current image-png comparison come from separate
runs; use their within-run ratios to assess each comparison.

The kernels also passed all 16,777,216 byte-valued predictor triples, 65,792
row/tail/alignment cases, and 130 guard-page cases under ASan/UBSan.

The initial four-pixel loop shuffled the reconstructed left pixel between
predictions and measured 381.1 MP/s on game screenshots, slightly below the
382.6 MP/s one-pixel threshold version. Shifting independent inputs instead
measured 406.8 MP/s, 6.7% above that initial grouped loop. Sharing loads and
stores alone did not account for the gain; feedback scheduling mattered.

## Instructions and IPC

These counter collections measure the Paeth change, before Sub batching.

Grouped per-thread `perf_event_open` events counted user-mode retired
instructions and cycles simultaneously. CPU boost was disabled, and enabled
and running times matched on every read, with no multiplexing or scaling.

Full decode/free counts cover 16 calls per image after three warm-ups, including
final output cleanup. Loading, oracle checks, and comparison are excluded.
Unfilter-only counts cover eight calls per image, with original filtered input
restored outside the counted region. All 2,848 decode images and 777 eligible
RGB/RGBA unfilter images matched.

Each metric below is a geometric mean of per-image values. Each cell gives
before to after. Full decode/free and unfilter-only count different code;
their IPC values must be compared within the same row.

| Region: original header to final | Images | Instructions/pixel | Cycles/pixel | IPC |
|---------------------------------|-------:|-------------------:|-------------:|----:|
| Full decode/free, all images | 2848 | 30.772 to 28.887 | 12.076 to 10.908 | 2.548 to 2.648 |
| Full decode/free, game screenshots | 618 | 26.263 to 22.869 | 12.840 to 10.617 | 2.045 to 2.154 |
| Full decode/free, 512px icons | 213 | 16.684 to 14.284 | 9.328 to 7.234 | 1.789 to 1.975 |
| Unfilter only, RGB/RGBA game screenshots | 564 | 7.573 to 5.657 | 4.150 to 2.930 | 1.825 to 1.930 |
| Unfilter only, 512px icons | 213 | 9.213 to 7.053 | 6.195 to 4.264 | 1.487 to 1.654 |

The complete update reduces full-corpus instructions/pixel by 6.1% and
cycles/pixel by 9.7%, with IPC rising 3.9%.

The scheduling change alone, from the first grouped loop to the final loop,
produces the following game-screenshot results:

| Region: initial grouped loop to final | Images | Instructions/pixel | Cycles/pixel | IPC |
|--------------------------------------|-------:|-------------------:|-------------:|----:|
| Full decode/free | 618 | 22.369 to 22.874 | 11.377 to 10.603 | 1.966 to 2.157 |
| Unfilter only, RGB/RGBA | 564 | 5.372 to 5.657 | 3.348 to 2.938 | 1.604 to 1.925 |

Unfiltering executes 5.3% more instructions while using 12.3% fewer cycles,
raising IPC by 20.0%. This isolates the benefit of moving shifts off the
feedback chain. Final game-screenshot cycles/pixel repeated within 0.3%
between the two collections.
