# ffpng

ffpng is distributed as one file: **`ffpng.h`**. Download or copy that file into
your project; no other file from this repository is needed.

ffpng is a from-scratch C PNG decoder for x86-64, optimized against
`image-rs/image-png`, the Rust decoder behind the 2026 ["fastest PNG decoder in the world" post](https://blog.image-rs.org/2026/06/18/png-adoption.html). Over the
whole QOI benchmark corpus it decodes about 1.12x faster than image-png by
geometric mean on a Ryzen 7950X. Both decoders use the same AVX2 instruction set
(`x86-64-v3`), image-png's fastest build on Zen 4 (see below). ffpng is faster in
all 13 corpus categories; the smallest ratios occur on the densest-entropy
photographs, where decode is almost entirely serial literal work (see Numbers).

Decode only, no encoder. Output is image-png's native `EXPAND | STRIP_16`: 8-bit
samples, channels native to the color type, for every PNG color type and bit
depth (palette, grayscale, RGB, RGBA, 1/2/4/8/16-bit, interlaced). Output is
verified byte-for-byte against image-png on all 2848 corpus images.

## Use ffpng

In exactly one C translation unit:

```c
#define FFPNG_IMPLEMENTATION
#include "ffpng.h"
```

Other translation units can include `ffpng.h` normally for the declarations.
The header requires a C99 compiler targeting x86-64-v3 and uses only libc and
`<immintrin.h>`; it does not require libpng, zlib, Cargo, or anything else in
this repository.

To use a custom allocator, define all three allocation macros before the
implementation:

```c
#define FFPNG_MALLOC(size) my_alloc(size)
#define FFPNG_REALLOC(ptr, size) my_realloc(ptr, size)
#define FFPNG_FREE(ptr) my_free(ptr)
#define FFPNG_IMPLEMENTATION
#include "ffpng.h"
```

## How it works

**Inflate** accounts for most of the decode time. A 64-bit
refill bit reader feeds a two-level Huffman scheme: a 9-bit direct table for
short codes with a canonical maxcode fallback for the rare long ones. For images
whose raw (filtered) size clears 4 KB it also builds a 12-bit *combined* table
whose every entry resolves in a single load to one or two literals, a match
length base, or end-of-block. The literal path runs a four-deep speculative
cascade: each lookup indexes an already-shifted window and produces the shift
count for the next window, so the serial recurrence is one `shrx` and one L1
load per entry without cumulative-count extraction or addition. Up to three
literals are emitted before one refill. This structure is modeled on
`fdeflate`, image-png's inflate backend. Each entry keeps its code length in the
low byte so the packed entry feeds `shrx` directly. On large streams whose
raw-to-compressed ratio is below 2.5, the fourth speculative lookup is delayed
until the first three entries have proved to be literals. Delaying the lookup
shortens its live range on dense data without selecting by image category,
dimensions, or name.

The combined table is built by incremental doubling: each symbol is placed once
at its codeword, adjacent literal pairs are fused, and the table is doubled with
one copy per added bit, instead of a strided per-symbol scatter. Sorting and
canonical-fallback construction share one pass, and codes covered by a direct
table do not populate the fallback arrays. Code-length histograms use two
interleaved accumulators for the 288-symbol combined tree and four for the
smaller trees, breaking the repeated-bin dependency before one final reduction.
Packed distance entries are formed once per symbol and written beside the fast
table during the same scatter. The 9-bit builders maintain each next canonical
code in reversed form and advance it by carry propagation instead of reversing
every symbol. The match copy selects 32-byte AVX2, 16-byte SSE, 8-byte overlap
propagation, or `memset` according to distance; padding makes its unconditional
tail stores safe.

The 4 KB cutoff comes from measurements on the Ryzen 9950X3D. Lowering it from
64 KB improved the full corpus by 3.6% and `textures_pk` by 6.9%. The combined
table lost 2.2% on the exact 2-to-4 KB crossover set, so smaller streams retain
the 9-bit path.

**CRC-32** folds four independent XMM accumulators over 64-byte groups with
`PCLMULQDQ` (the reflected algorithm), collapses them to one, and finishes the
sub-16-byte tail from a table.

**Unfilter** is SSE/AVX2. Up is a flat 32-byte vertical add. Sub, Average, and
Paeth are per-pixel, since the left-neighbour dependency is serial; Sub and
Average run in 8-bit lanes (the Average floor is `avg_epu8(a,b) - ((a^b)&1)`),
Paeth in 16-bit lanes.

For large non-interlaced images the inflate, unfilter, and expand passes are
**fused and streamed**: a row is unfiltered in place and expanded to pixels as
soon as it falls a full 32 KB window behind the inflate write frontier (so it
can no longer be back-referenced), while it is still hot in cache, instead of a
second cold pass over the raw buffer.

Match-heavy data (textures, screenshots, icons) exercises the match loop;
dense-literal photographs are limited by the serial literal cascade. ffpng is
ahead of image-png in both regimes, but by only about 3% on the two densest photo
sets.

## Build the benchmark suite

The remaining files in this repository build and run the decoder comparisons;
they are not part of the ffpng library.

```sh
git submodule update --init     # fetch the image-png competitor
./build.sh
```

Needs:
- `gcc` (tested 16.1 and 16.2) targeting `x86-64-v3` (AVX2 + BMI2) with PCLMUL
- Rust `nightly` + `cargo` (image-png's `unstable` feature requires it; current follow-up uses 1.98.0-nightly `c1b22f44c`)
- `libpng` and `zlib` (the benchmark also times libpng as a reference)
- `libdeflate` and `libspng` (two more reference decoders the benchmark times)

Use gcc for the numbers above. ffpng compiles cleanly with clang too, but on
this workload clang runs about 10% slower: it schedules the SIMD unfilter worse
and inlines the match path less aggressively than gcc.

`build.sh` builds the image-png shim staticlib with cargo (a no-op when nothing
changed), compiles `ldpng.o` and `bench.o`, and links `./bench`. The
competitor is the unmodified `image-rs/image-png` repository, vendored as a git
submodule at `ext/image-png` and pinned to the exact commit benchmarked
(`4ab5484`, v0.18.1). It is built with `--features=unstable` and
`target-cpu=x86-64-v3`, the same AVX2 instruction set as ffpng and image-png's
fastest configuration on Zen 4 (`target-cpu=native` emits AVX-512, which
measured ~9% slower; see below).

## AVX2, not AVX-512

Both decoders are benchmarked as pure AVX2 because AVX-512 is slower for this
workload on Zen 4. Compiled `target-cpu=native`, image-png
emits hundreds of AVX-512 instructions, including the upper `zmm16`-`zmm31`
registers that exist only in AVX-512; compiled `target-cpu=x86-64-v3` it emits
none, and so does ffpng:

```sh
# the benchmarked x86-64-v3 builds: no AVX-512
objdump -d ext/shim/target/release/libimagepng_shim.a | grep -c '%zmm'   # 0
objdump -d bench.o                                     | grep -c '%zmm'   # 0
# rebuild the shim with target-cpu=native and image-png emits ~950 zmm uses
```

The AVX-512 build of image-png runs about 9% slower on this corpus than its
x86-64-v3 build. The same ffpng binary served as a drift anchor across both runs
and produced byte-identical output. Zen 4 double-pumps 512-bit operations; the
inflate hot loop uses scalar bit operations and unfiltering uses short vectors,
so neither gains from the extra width. Both decoders therefore use x86-64-v3.
The resulting binaries run on AVX2 CPUs from Intel since 2013 and AMD since
2017.

## Benchmark

```sh
./bench [--decoder NAME[,NAME...]] [--csv FILE] images
python3 analyze.py FILE          # per-category ratios from a CSV
```

Pin to one core at real-time priority, and disable CPU boost, for stable
numbers. `bench` registers six decoders, times each on every image, and
verifies correctness: the first decoder (image-png) is the oracle; every other
decoder's output is converted to canonical RGBA8 outside the timing loop and
`memcmp`'d against it.

Without `--decoder`, all six run. `--decoder` accepts one name or a
comma-separated list, where each `NAME` is one of:

| `NAME`      | decoder                                       |
|-------------|-----------------------------------------------|
| `image-png` | image-rs/image-png (the oracle)               |
| `ffpng`     | this decoder                                  |
| `ldpng`     | libdeflate's inflate behind this decoder's front end |
| `libspng`   | libspng (miniz inflate)                       |
| `stb_image` | stb_image.h                                   |
| `libpng`    | libpng + zlib                                 |

The other flags: `--csv FILE` writes per-image results, `--filter SUBSTR` keeps
only paths containing `SUBSTR`, `--limit N` caps the corpus to the first `N`
images, and `--min-time-ms` / `--min-iters` / `--max-iters` tune the per-image
timing budget.

Timing covers decode only and reports the geometric mean of per-image
megapixels/second over many iterations per image. The timed region includes
per-decode allocation. The more stable comparison is the per-image
*ratio* against image-png: both decoders are timed microseconds apart on the same
image, while absolute MP/s varies with CPU, boost, and thermal state.

The published table uses the command above without timing overrides: 50 ms per
image, at least 5 iterations and at most 2000 iterations, for all six decoders.

## Measurement

Run-to-run variation from clock drift, thermal state, and code-layout shifts can
exceed 1%. The benchmark uses within-run ratios to measure
sub-percent changes.

**Drift anchor.** Absolute throughput varies by a few percent between runs. Both implementations are therefore timed in the same run,
microseconds apart on each image, and compared by their per-image ratio. Clock
and thermal variation affects both implementations over many iterations and
cancels in the ratio. Code layout is fixed per binary and does not
cancel; alignment and branch aliasing remain part of the measured ratio. The
harness applies this method to ffpng and image-png. To A/B two versions of one
decoder, the harness registers both, alternates them per image, and computes the
ratio. Layout differences between the versions remain part of the measured
delta. The overall ratio agrees to three digits with CPU boost on and off,
although absolute throughput differs by about 20%. Disabling boost stabilizes absolute MP/s and tightens the median. During development, the
corpus geomean resolves changes of about 0.1%.

**Median and minimum.** Each image is decoded for a fixed time budget over many
iterations. The harness records the median and minimum and reports the median.
The median is insensitive to occasional high outliers. The minimum estimates
execution time without external interference, which can only add elapsed time.

**Wall-clock timing.** The benchmark uses wall-clock time and compares
implementations by their within-run ratio. The Huffman lookups form a dependency chain:
each table load depends on the result of the previous load, so they serialize at
L1 load-use latency (see The limit). Instruction-count and cachegrind-style
estimates do not model this dependency chain correctly, so their cycle estimates
do not track measured runtime.

## Numbers

### Published Ryzen 7950X run

Ryzen 7950X, single core at real-time priority, boost off, gcc 16.1, image-png
v0.18.1 `--features=unstable` at `target-cpu=x86-64-v3`, 2848 images. Both
decoders are pure AVX2. Sorted worst-first. `ffpng` and `image-png` are geomean
megapixels/second; `ratio` is `ffpng / image-png`.

An earlier boost-on/boost-off pair produced the same overall ratio to three
digits. Only the fixed-clock numbers are shown.

| category        | ffpng | image-png | ratio |    N |
|-----------------|------:|----------:|------:|-----:|
| photo_tecnick   | 225.3 |     218.4 | 1.031 |  100 |
| photo_wikipedia | 172.2 |     166.8 | 1.032 |   49 |
| textures_photo  | 162.8 |     157.1 | 1.037 |   20 |
| icon_64         | 251.4 |     237.1 | 1.060 |  213 |
| photo_kodak     | 167.1 |     155.9 | 1.072 |   24 |
| pngimg          | 358.2 |     326.8 | 1.096 |  187 |
| textures_pk02   | 196.1 |     178.7 | 1.097 |  235 |
| textures_plants | 284.5 |     259.2 | 1.098 |   60 |
| textures_pk01   | 240.5 |     217.4 | 1.106 |  113 |
| textures_pk     | 436.3 |     391.3 | 1.115 | 1002 |
| screenshot_game | 390.8 |     343.8 | 1.137 |  618 |
| icon_512        | 619.3 |     512.6 | 1.208 |  213 |
| screenshot_web  | 681.3 |     434.2 | 1.569 |   14 |
| **overall**     | **356.3** | **319.5** | **1.115** | 2848 |

ffpng is faster in every category, but only by about 3% on `photo_tecnick` and
`photo_wikipedia`. They are the densest-literal sets in the corpus (tecnick is
1200x1200 RGB, only about 1.8x compressible), so decode is almost entirely the
serial Huffman literal chain. The ratios for the two highest-weight categories,
`textures_pk` (35% of the corpus) and `screenshot_game` (22%), are 11.5% and
13.7% above image-png.

An independently generated eight-image holdout created after schedule selection
covered random RGB, grayscale, and RGBA noise, plasma, gradient, checkerboard,
and radial-gradient PNGs with unseen dimensions. At the same 50 ms budget, the
holdout geomean improved by 3.2% and 3.8% in the two decoder orders. Every
dense/random image improved by 3.7% to 9.2%. The highly compressible checkerboard
regressed by 0.5% to 0.7%, with ffpng still 31% ahead of image-png. The holdout is
not part of the published QOI aggregate.

### Ryzen 9950X3D follow-up

Ryzen 9950X3D, single thread at real-time priority, boost off, gcc 16.1,
image-png v0.18.1 at `target-cpu=x86-64-v3`, and the same 2848-image corpus. The
50 ms interleaved run measured:

| category        | ffpng | image-png | ratio |    N |
|-----------------|------:|----------:|------:|-----:|
| icon_64         | 218.4 |     226.2 | 0.966 |  213 |
| photo_wikipedia | 157.7 |     158.5 | 0.995 |   49 |
| photo_tecnick   | 234.7 |     235.1 | 0.998 |  100 |
| textures_photo  | 149.3 |     149.3 | 1.000 |   20 |
| photo_kodak     | 163.5 |     150.7 | 1.085 |   24 |
| pngimg          | 309.9 |     281.7 | 1.100 |  187 |
| screenshot_game | 334.1 |     300.1 | 1.114 |  618 |
| textures_plants | 253.1 |     226.9 | 1.115 |   60 |
| textures_pk     | 461.8 |     412.6 | 1.119 | 1002 |
| textures_pk02   | 181.5 |     159.9 | 1.135 |  235 |
| textures_pk01   | 223.3 |     193.0 | 1.157 |  113 |
| icon_512        | 469.9 |     398.5 | 1.179 |  213 |
| screenshot_web  | 726.4 |     412.7 | 1.760 |   14 |
| **overall**     | **333.2** | **301.3** | **1.106** | 2848 |

The exact implementation from the published Zen 4 run initially produced a
1.0298 overall ratio on this processor. I kept the result as regression data
rather than replacing the Zen 4 numbers. Immediately before the
shifted-window change, the current implementation measured 323.9 MP/s in the
same selected run; shifted windows measured 333.2 MP/s, a paired 2.88% gain.
Both decoder orders in separate full-corpus runs improved, and every category
improved against that pre-change implementation.

Lowering the combined-table threshold from 64 KB to its measured 4 KB crossover
improved the current implementation from 332.2 to 344.1
MP/s and from 332.0 to 344.1 MP/s in a 10 ms full-corpus A/B/B/A sequence. The
Huffman-builder changes then improved the committed 4 KB implementation from
344.318 to 350.032 MP/s in a controlled 10 ms full-corpus comparison, a 1.659%
gain. All 13 categories improved; `textures_pk` gained 2.44%, and the exact
4-to-32 KB set gained 3.59% in paired 20 ms runs.

Maintaining incrementally reversed canonical codes improved the 62-file sub-4
KB set from 84.4% to 86.9% of the `ldpng` implementation bound in
a production-order 10 ms A/B/B/A comparison, a 2.962% paired-ratio gain. The
final geomeans were 409.5 versus 471.2 MP/s. A zero-loss cycles profile put
`huff_build` at 13.29%, down from 14.12%. Sorting and doubling the direct tables
reduced builder samples further in an experimental link, but regressed the
production layout; forcing 1 KB code alignment made the result placement
dependent and was rejected.

The current 10 ms interleaved `image-png,ffpng` run on 2026-09-02 used the same
boost-disabled configuration with gcc 16.2.1. It measured:

| category        | ffpng | image-png | ratio |    N |
|-----------------|------:|----------:|------:|-----:|
| photo_wikipedia | 162.1 |     156.5 | 1.036 |   49 |
| textures_photo  | 153.5 |     147.7 | 1.040 |   20 |
| photo_tecnick   | 245.4 |     234.3 | 1.048 |  100 |
| pngimg          | 315.6 |     279.4 | 1.130 |  187 |
| photo_kodak     | 165.7 |     146.3 | 1.133 |   24 |
| screenshot_game | 336.8 |     293.8 | 1.146 |  618 |
| textures_plants | 257.2 |     222.0 | 1.159 |   60 |
| icon_64         | 266.2 |     224.9 | 1.184 |  213 |
| icon_512        | 465.0 |     389.5 | 1.194 |  213 |
| textures_pk02   | 187.0 |     155.3 | 1.203 |  235 |
| textures_pk01   | 226.9 |     187.9 | 1.208 |  113 |
| textures_pk     | 525.7 |     411.3 | 1.278 | 1002 |
| screenshot_web  | 824.5 |     437.6 | 1.884 |   14 |
| **overall**     | **357.0** | **297.5** | **1.200** | 2848 |

## The limit

Dense-literal data is limited by a serial recurrence: a symbol's position in the
bitstream is known only after the previous symbol's code length, so the Huffman
table-load addresses form a dependent chain dominated by L1 load-use latency.
Carrying shifted windows removes cumulative-count work from that chain, and
delaying the fourth lookup reduces live-range pressure, but neither removes the
load-use dependency. In the current boost-disabled Ryzen 9950X3D run, ffpng
reaches 245.4 MP/s on `photo_tecnick`, 104.8% of image-png's measured 234.3
MP/s, but that competitor ratio is not a hardware roofline. I have not
established a port-pressure or load-latency roofline, so this does not show that
the loop is at its hardware limit.

For small match-heavy data, a controlled 10 ms comparison on the same
boost-disabled Ryzen 9950X3D measured the same front end with libdeflate inflate
at 506.6 MP/s on `textures_pk`, against ffpng's 504.6. ffpng reaches 99.6% of
that measured implementation bound and is 2.9% ahead on the 4-to-32 KB set. The
remaining shortfall is concentrated in the 62 files below 4 KB that retain the
small-stream path: 409.5 MP/s against 471.2, or 86.9% of the implementation
bound. libdeflate provides an implementation bound, not a hardware roofline.

## Layout

```
ffpng.h             single-header decoder (libc + immintrin only)
ldpng.c             reference decoder: libdeflate's inflate, ffpng's front end
bench.c             benchmark driver: registers decoders, times, checks output
build.sh            builds the shim, then ldpng.o + bench
analyze.py          per-category ratios from a bench CSV
ext/image-png/      image-rs/image-png source, git submodule pinned at 4ab5484
ext/shim/           Rust staticlib wrapping image-png for the C benchmark
ext/stb_image.h     stb_image, third-party (another decoder the bench times)
images/             the corpus (not vendored; see below)
```

## The corpus

The benchmark images are the QOI benchmark suite, the same set image-png's post
measured: photographs, textures, screenshots, icons, and assorted PNGs across 13
categories. They are third-party and are not vendored here. The tarball stores
its files as `images/<category>/*.png` and unpacks into place from the repository
root:

```sh
curl -O https://qoiformat.org/benchmark/qoi_benchmark_suite.tar   # ~1.1 GB
tar xf qoi_benchmark_suite.tar                                    # creates images/
./bench --csv /tmp/r.csv images
python3 analyze.py /tmp/r.csv
```

`./bench images` recurses one level into the category directories, matching the
tarball layout. The suite is kept out of this repository; confirm its licensing
before redistributing it.
