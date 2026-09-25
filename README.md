# ffpng

ffpng is distributed as one file: **`ffpng.h`**. Download or copy that file into
your project; no other file from this repository is needed.

ffpng is a from-scratch C PNG decoder for x86-64, optimized against
`image-rs/image-png`, the Rust decoder behind the 2026 ["fastest PNG decoder in the world" post](https://blog.image-rs.org/2026/06/18/png-adoption.html). Over the
whole QOI benchmark corpus it decodes about 1.12x faster than image-png by
geometric mean on a Ryzen 7950X and 1.20x faster on a Ryzen 9950X3D. Both
decoders use the same AVX2 instruction set (`x86-64-v3`), image-png's fastest
build on Zen 4 (see below). ffpng is faster in all 13 corpus categories; the
smallest ratios occur on the densest-entropy photographs, where decode is
almost entirely serial literal work (see Numbers).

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

**Inflate** accounts for most of the decode time. A 64-bit refill bit reader
feeds two size-specialized Huffman paths. Raw streams below 4 KB use compact
8-bit direct tables with a packed canonical fallback, a 128-entry code-length
table, arithmetic fixed-code decoding, and direct stored-block copying. Larger
streams build a 12-bit *combined* table whose every entry resolves in a single
load to one or two literals, a match length base, or end-of-block. The literal
path runs a four-deep speculative cascade: each lookup indexes an
already-shifted window and produces the shift count for the next window, so the
serial recurrence is one `shrx` and one L1 load per entry without
cumulative-count extraction or addition. Up to three literals are emitted
before one refill. This structure is modeled on `fdeflate`, image-png's inflate
backend. Each entry keeps its code length in the low byte so the packed entry
feeds `shrx` directly. On large streams whose raw-to-compressed ratio is below
2.5, the fourth speculative lookup is delayed until the first three entries
have proved to be literals. Delaying the lookup shortens its live range on dense
data without selecting by image category, dimensions, or name.

The combined table is built by incremental doubling: each symbol is placed once
at its codeword, adjacent literal pairs are fused, and the table is doubled with
one copy per added bit, instead of a strided per-symbol scatter. Sorting and
canonical-fallback construction share one pass, and codes covered by a direct
table do not populate the fallback arrays. Code-length histograms use two
interleaved accumulators for the 288-symbol combined tree and four for the
smaller trees, breaking the repeated-bin dependency before one final reduction.
Packed distance entries are formed once per symbol and written beside the fast
table during the same scatter. The large-path 9-bit builders maintain each next
canonical code in reversed form and advance it by carry propagation instead of
reversing every symbol. The match copy selects 32-byte AVX2, 16-byte SSE, 8-byte
overlap propagation, or `memset` according to distance; padding makes its
unconditional tail stores safe.

The 4 KB cutoff comes from measurements on the Ryzen 9950X3D. Lowering it from
64 KB improved the full corpus by 3.6% and `textures_pk` by 6.9%. The combined
table lost 2.2% on the exact 2-to-4 KB crossover set. The dedicated small path
uses two 1,220-byte Huffman tables instead of three 20,452-byte general tables;
its inflater frame is 3,008 bytes rather than 61,888. On the 62-image sub-4 KB
set it measures 485.2 MP/s against 480.9 MP/s for the same front end backed by
libdeflate.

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

The Ryzen 7950X table uses the command above without timing overrides: 50 ms per
image, at least 5 iterations and at most 2000 iterations. The Ryzen 9950X3D
table states its explicit 10 ms budget.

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

Ryzen 9950X3D, single thread at real-time priority, boost off, gcc 16.2.1,
image-png v0.18.1 at `target-cpu=x86-64-v3`, and the same 2848-image corpus. The
current header was measured on 2026-09-25 in a 10 ms interleaved run. Both
decoders passed every image.

| category        | ffpng | image-png | ratio |    N |
|-----------------|------:|----------:|------:|-----:|
| photo_wikipedia | 161.5 |     157.7 | 1.024 |   49 |
| textures_photo  | 153.1 |     149.4 | 1.025 |   20 |
| photo_tecnick   | 243.6 |     233.9 | 1.041 |  100 |
| photo_kodak     | 165.8 |     150.3 | 1.103 |   24 |
| pngimg          | 316.5 |     281.6 | 1.124 |  187 |
| textures_plants | 257.2 |     226.7 | 1.135 |   60 |
| screenshot_game | 335.3 |     293.0 | 1.144 |  618 |
| icon_512        | 466.5 |     395.4 | 1.180 |  213 |
| textures_pk02   | 187.4 |     158.8 | 1.180 |  235 |
| textures_pk01   | 227.3 |     191.7 | 1.186 |  113 |
| icon_64         | 266.8 |     224.7 | 1.187 |  213 |
| textures_pk     | 508.4 |     388.2 | 1.310 | 1002 |
| screenshot_web  | 798.4 |     436.9 | 1.827 |   14 |
| **overall**     | **352.6** | **292.8** | **1.204** | 2848 |

ffpng is faster in all 13 categories and by 20.4% overall. These are natural
single-header link results: neither implementation was positioned to favor a
particular instruction-cache or branch-predictor layout. Function placement can
move individual category ratios between separately linked binaries, so changes
to ffpng itself are evaluated with same-binary old/new A/B measurements rather
than differences between historical competitor tables.

## The limit

Dense-literal data is limited by a serial recurrence: a symbol's position in the
bitstream is known only after the previous symbol's code length, so the Huffman
table-load addresses form a dependent chain dominated by L1 load-use latency.
Carrying shifted windows removes cumulative-count work from that chain, and
delaying the fourth lookup reduces live-range pressure, but neither removes the
load-use dependency. In the current boost-disabled Ryzen 9950X3D run, ffpng
reaches 243.6 MP/s on `photo_tecnick`, 104.1% of image-png's measured 233.9
MP/s, but that competitor ratio is not a hardware roofline. I have not
established a port-pressure or load-latency roofline, so this does not show that
the loop is at its hardware limit.

For the 62 files below 4 KB, a controlled 50 ms comparison on the same
boost-disabled Ryzen 9950X3D measured 485.2 MP/s for ffpng and 480.9 MP/s for
the exact same front end backed by libdeflate. Ffpng reaches 100.9% of that
measured implementation bound: stored blocks are 1.4% ahead, dynamic blocks are
1.3% ahead, and the five fixed-block images remain 3.8% behind. Libdeflate
provides an implementation bound, not a hardware roofline.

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
