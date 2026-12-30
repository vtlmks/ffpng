# Benchmarks

The [README chart](README.md#ffpng-vs-image-png) shows ffpng's throughput advantage over image-png.
The [numerical results](#throughput-by-category) include both decoders' throughput in all 13 categories and the overall geometric mean.
Implementation details are in [TECHNICAL.md](TECHNICAL.md).

## Current image-png comparison

All three machines ran the same executable on 2026-12-30 with boost and SMT
enabled, the performance governor, glibc 2.44, and one thread under
`SCHED_OTHER`. The two Ryzen processors used amd-pstate-epp and the Core i5
used intel_pstate. The corpus was identical on all three machines.

| CPU | Logical CPU | SMT sibling | Shared L3 | Linux | Microcode |
|-----|------------:|------------:|----------:|-------|-----------|
| Ryzen 9 9950X3D | 9 | 25 | 32 MiB | 7.3.4-arch1-1 | 0xb404023 |
| Ryzen 9 7950X | 5 | 21 | 32 MiB | 7.3.10-arch1-1 | 0xa60120c |
| Core i5-11500 | 3 | 9 | 12 MiB | 7.3.10-arch1-1 | 0x66 |

| Setting | Value |
|---------|-------|
| Corpus | QOI benchmark suite, 2,848 PNGs in 13 categories |
| ffpng | `fd498d0` |
| C compiler | GCC 16.2.0 |
| Rust compiler | 1.98.0-nightly (`c1b22f44c`, 2026-06-17) |
| image-png | Unmodified 0.18.1, submodule commit `4ab5484` |
| Rust configuration | `unstable` portable SIMD, `target-cpu=x86-64-v3`, release optimization, LTO, one codegen unit |
| Timing budget | 50 ms per decoder per image, minimum 5 and maximum 2,000 iterations |
| Correctness | 2,848 passed and zero failed for each decoder on each CPU |

The [build script](build.sh) compiles the C decoder with
`-std=c99 -O2 -march=x86-64-v3 -mbmi -mbmi2 -mpclmul`, function and loop
alignment, loop unrolling, and its existing code-generation and linking flags.
The Rust shim uses [its Cargo configuration](ext/shim/.cargo/config.toml).
All three CPUs ran the same AVX2, BMI2 and PCLMULQDQ implementation.
Disassembly of the executable and both C objects showed no AVX-512 instructions.

Both decoders produce native-channel eight-bit output with `EXPAND | STRIP_16`
semantics. The timer includes parsing, checksums, inflate, filtering, expansion
and per-call output allocation. The image-png shim reads the header, queries
`output_buffer_size()`, allocates a vector and calls `next_frame()`.
ffpng uses `ffpng_decode()` and can reuse thread-local scratch across calls.
Neither benchmark entry receives preallocated output. Final output destruction
and conversion to canonical RGBA8 are outside the timed region.

The harness loads each input once and checks each decoder against the
image-png oracle before timing. For each image, image-png completes its
iterations before ffpng starts. The timer is `CLOCK_MONOTONIC`. Per-image
throughput uses the median decode time. Category and overall throughput are
geometric means of per-image rates, giving each image equal weight in the
overall result. Ratios are geometric means of per-image throughput ratios.
The harness also records minimum times.

### Throughput by category

Throughput is in megapixels per second. Each ratio is ffpng throughput divided
by image-png throughput on the same CPU. The ratios use unrounded geometric
means. ffpng had a lower median decode time on all 2,848 images on each CPU.

| Category | Images | 9950X3D ffpng | image-png | Ratio | 7950X ffpng | image-png | Ratio | i5-11500 ffpng | image-png | Ratio |
|----------|-------:|--------------:|----------:|------:|------------:|----------:|------:|--------------:|----------:|------:|
| **Overall** | **2848** | **800.8** | **393.8** | **2.034** | **734.1** | **398.7** | **1.841** | **523.0** | **297.1** | **1.760** |
| photo_tecnick | 100 | 478.2 | 310.1 | 1.542 | 443.3 | 270.4 | 1.640 | 312.2 | 231.4 | 1.349 |
| textures_pk | 1002 | 841.1 | 535.0 | 1.572 | 731.1 | 483.0 | 1.514 | 546.5 | 369.6 | 1.478 |
| textures_photo | 20 | 320.5 | 198.0 | 1.618 | 310.3 | 195.7 | 1.585 | 232.6 | 151.0 | 1.540 |
| photo_wikipedia | 49 | 347.5 | 208.7 | 1.665 | 339.8 | 207.6 | 1.637 | 248.1 | 161.5 | 1.536 |
| icon_64 | 213 | 553.4 | 297.9 | 1.858 | 487.4 | 299.0 | 1.630 | 351.2 | 224.3 | 1.566 |
| textures_pk01 | 113 | 536.4 | 254.3 | 2.110 | 504.5 | 269.3 | 1.873 | 340.6 | 198.6 | 1.715 |
| textures_plants | 60 | 634.9 | 298.7 | 2.126 | 600.8 | 325.8 | 1.844 | 445.5 | 242.4 | 1.838 |
| photo_kodak | 24 | 445.2 | 197.0 | 2.260 | 403.9 | 192.3 | 2.101 | 300.5 | 152.2 | 1.974 |
| textures_pk02 | 235 | 486.8 | 209.6 | 2.323 | 449.1 | 222.4 | 2.019 | 335.0 | 168.3 | 1.990 |
| pngimg | 187 | 928.3 | 370.5 | 2.505 | 882.9 | 412.2 | 2.142 | 623.8 | 300.5 | 2.076 |
| screenshot_game | 618 | 990.7 | 390.8 | 2.535 | 929.2 | 433.1 | 2.145 | 664.3 | 310.8 | 2.138 |
| screenshot_web | 14 | 1530.9 | 589.8 | 2.596 | 1396.9 | 560.3 | 2.493 | 936.2 | 496.9 | 1.884 |
| icon_512 | 213 | 1715.4 | 527.6 | 3.251 | 1807.8 | 647.1 | 2.794 | 972.8 | 431.0 | 2.257 |

Run `python3 chart.py` with Matplotlib installed to regenerate both README
charts from this table.

### Historical comparison with boost disabled

Measured 2026-11-30 with boost disabled, the performance governor, and one
thread pinned to logical CPU 9 under SCHED_OTHER. CPU 9 has 32 MiB of shared L3
and SMT sibling 25 on both machines. Both used amd-pstate-epp and the identical
benchmark executable. The Ryzen 9 9950X3D ran Linux 7.3.4-arch1-1 with microcode
0xb404023. The Ryzen 9 7950X ran Linux 7.3.5-arch1-1 with microcode 0xa60120c.

| Setting | Value |
|---------|-------|
| Corpus | QOI benchmark suite, 2,848 PNGs in 13 categories |
| ffpng | Compact code-length table, up to three literals per lookup in literal-only blocks, complemented-byte Average, and four-pixel RGB/RGBA Paeth with a zero-residual shortcut |
| C compiler | GCC 16.2.1 20260810 |
| Rust compiler | 1.98.0-nightly (`c1b22f44c`, 2026-06-17) |
| image-png | Unmodified 0.18.1, submodule commit `4ab5484` |
| Rust configuration | `unstable` portable SIMD, `target-cpu=x86-64-v3`, release optimization, LTO, one codegen unit |
| Timing budget | 50 ms per decoder per image; minimum 5, maximum 2,000 iterations |
| Ryzen 9 9950X3D | ffpng 459.6 MP/s, image-png 297.6 MP/s, ratio 1.544 |
| Ryzen 9 7950X | ffpng 474.6 MP/s, image-png 327.7 MP/s, ratio 1.448 |
| Correctness | 2,848 passed and zero failed for each decoder on each CPU |

| Category | Images | 9950X3D ffpng | image-png | Ratio | 7950X ffpng | image-png | Ratio |
|----------|-------:|--------------:|----------:|------:|------------:|----------:|------:|
| **Overall** | **2848** | **459.6** | **297.6** | **1.544** | **474.6** | **327.7** | **1.448** |
| textures_photo | 20 | 181.2 | 148.9 | 1.217 | 197.8 | 157.5 | 1.256 |
| photo_kodak | 24 | 186.2 | 148.2 | 1.257 | 195.8 | 156.5 | 1.251 |
| photo_tecnick | 100 | 298.3 | 234.2 | 1.274 | 312.2 | 220.2 | 1.418 |
| photo_wikipedia | 49 | 200.3 | 156.2 | 1.282 | 221.6 | 168.1 | 1.318 |
| textures_pk | 1002 | 531.4 | 405.8 | 1.309 | 514.6 | 413.5 | 1.245 |
| textures_pk02 | 235 | 227.7 | 157.6 | 1.445 | 242.4 | 180.0 | 1.347 |
| textures_pk01 | 113 | 286.0 | 190.3 | 1.503 | 309.0 | 217.7 | 1.419 |
| textures_plants | 60 | 346.9 | 223.5 | 1.552 | 366.2 | 260.9 | 1.403 |
| icon_64 | 213 | 355.8 | 225.6 | 1.577 | 354.7 | 240.1 | 1.477 |
| pngimg | 187 | 479.4 | 281.1 | 1.706 | 511.5 | 330.2 | 1.549 |
| screenshot_game | 618 | 532.9 | 295.9 | 1.801 | 566.7 | 348.1 | 1.628 |
| screenshot_web | 14 | 978.3 | 446.3 | 2.192 | 942.3 | 447.2 | 2.107 |
| icon_512 | 213 | 970.9 | 395.1 | 2.458 | 1145.2 | 512.9 | 2.233 |

## Paired QOI and PNG benchmark

The seven-image comparison in `ffqoi/pairs.c` measures a different workload.
It checks each decoder against the same premultiplied 32-bit reference.
Each timed call includes decode, conversion to PRGB32 when needed, and
output release. The ffpng entry calls `ffpng_decode()`. The harness converts
RGBA in place and allocates a separate PRGB32 destination for RGB. Blend2D
0.21.3 decodes directly to its native 32-bit format.

Each entry below is the mean elapsed time in milliseconds over five calls.
The machines, compiler and boost settings match the [boost-enabled comparison](#current-image-png-comparison).

| Image | 9950X3D ffpng | Blend2D | 7950X ffpng | Blend2D | i5-11500 ffpng | Blend2D |
|-------|--------------:|--------:|------------:|--------:|--------------:|--------:|
| dice | 0.9413 | 1.7962 | 0.9254 | 1.5145 | 1.3218 | 2.1642 |
| edgecase | 0.0069 | 0.0336 | 0.0075 | 0.0295 | 0.0126 | 0.0340 |
| kodim10 | 1.1649 | 1.9193 | 1.2172 | 1.7291 | 1.7238 | 2.3973 |
| kodim23 | 1.0353 | 1.6544 | 1.0788 | 1.6439 | 1.4713 | 2.2474 |
| qoi_logo | 0.0469 | 0.0793 | 0.0519 | 0.0712 | 0.0782 | 0.1004 |
| testcard | 0.0340 | 0.0666 | 0.0376 | 0.0558 | 0.0600 | 0.0821 |
| wikipedia_008 | 2.2214 | 3.3100 | 2.3388 | 3.1880 | 3.3702 | 4.4884 |

The total is the sum of the seven means. Cycles per pixel are summed
user-mode core cycles divided by all pixels across the five iterations.
User cycles per elapsed nanosecond exclude kernel cycles but include time
in the kernel in the denominator. This ratio can fall during page faults
even at constant core frequency.

| CPU | Decoder | Total ms | Cycles/pixel | User cycles/ns |
|-----|---------|---------:|-------------:|---------------:|
| 9950X3D | ffpng | 5.4506 | 12.768 | 5.705 |
| 9950X3D | Blend2D-PNG | 8.8594 | 20.278 | 5.574 |
| 7950X | ffpng | 5.6573 | 13.007 | 5.599 |
| 7950X | Blend2D-PNG | 8.2320 | 18.455 | 5.460 |
| i5-11500 | ffpng | 8.0380 | 15.146 | 4.589 |
| i5-11500 | Blend2D-PNG | 11.5139 | 20.871 | 4.414 |

### Allocation behavior on the Kodak images

Both RGB images have 393,216 pixels. Previously ffpng allocated a 1,048,576-byte IDAT
buffer before allocating 1,179,648 bytes for RGB. Its thread-local filtered
buffer was already warm. The decoder released IDAT just before returning, while
the RGB buffer remained live. The caller then needed 1,572,864 contiguous
bytes for PRGB32. The freed IDAT block below RGB was too small for that request.
Releasing both outputs let glibc trim the heap, so the next call had to
grow it again.

The in-place path reserves 1,180,448 bytes for `kodim10` and 1,180,192 bytes
for `kodim23`. It reuses thread-local storage for the 593,333 and 557,466
compressed bytes, respectively. The caller still allocates its PRGB32 buffer.
On the 9950X3D the earlier layout caused 20 `brk` calls and 19,005,440
bytes of cumulative heap growth per five-call Kodak batch. With the new
layout, both batches completed with zero `brk` calls and zero minor faults.
The diagnostic run counted system calls and read the process minor-fault
counter at the benchmark's cycle-read boundaries. Traced timings are excluded.
These counts depend on the surrounding heap layout.

To reproduce the paired run with the two projects side by side, run these
commands from the ffqoi directory. Use CPU 5 on the 7950X and 3 on the i5-11500.

```sh
PAIRS=1 ./build.sh
chrt --other 0 taskset -c 9 ./build/pairs
```

The harness reports a MagicQOI mismatch on `edgecase.qoi`, skips only that
timing and exits nonzero after completing the other measurements. All PNG
entries passed on all three machines.

## Literal and length fusion

The [mixed-block inflater](TECHNICAL.md#huffman-decoding) can decode a literal
and a match length together when their Huffman codes fit in 12 bits. Across
the corpus, 43.0 million of 153.2 million fast-path matches qualified. A
single lookup then supplies the literal, the length base and the bit counts
needed to start decoding the distance.

The original fusion experiment used the [full PNG benchmark](#current-image-png-comparison) with two builds
that differed only in fusion and the associated changes to Huffman table
construction, including skipping empty code-length groups. Both passed
all 2,848 images. Changes below use unrounded geometric means.

| CPU | Before (MP/s) | Fused (MP/s) | Change | Categories with lower throughput |
|-----|--------------:|-------------:|-------:|----------------------------------|
| 9950X3D | 685.9 | 700.8 | +2.17% | screenshot_web −1.97%, icon_64 −0.02% |
| 7950X | 647.6 | 655.8 | +1.27% | screenshot_web −2.25%, icon_512 −0.46%, textures_pk01 −0.38% |
| i5-11500 | 452.2 | 469.6 | +3.87% | photo_tecnick −0.25%, screenshot_web −0.15%, icon_64 −0.07% |

Kodak gained 9.69%, 8.67% and 10.96% respectively. Game screenshots gained
on all three CPUs, though individual files slowed down. In separate runs
on the 7950X, `TowerFall_Flight.png` went from 436 to 462 µs in both build
orders.

An isolated comparison on the 9950X3D used the concatenated IDAT data from
all 2,848 images. Each inflater decoded into preallocated storage with three
warm-ups and 16 measured calls per stream. All output bytes matched. This
test excludes PNG parsing, filtering and pixel conversion. The two ffpng
variants used the standard GCC build flags. The third used libdeflate 1.27
built with GCC 16.2.0 at `-O2` and the [ldpng wrapper](ldpng.c).

| Inflater | Sum of mean times (ms) | Cycles/output byte | Cycles/pixel | User cycles/ns |
|----------|-----------------------:|-------------------:|-------------:|---------------:|
| ffpng before fusion | 1,978.50 | 2.496 | 5.634 | 5.704 |
| ffpng with fusion | 1,852.35 | 2.391 | 5.399 | 5.696 |
| libdeflate 1.27 | 1,927.09 | 2.619 | 5.914 | 5.705 |

Cycles per byte and per pixel are geometric means of per-image user-mode
counts normalized by output size. User cycles per nanosecond use summed
counts and elapsed times. The isolated run used logical CPU 9 with boost
enabled. Across all output bytes, branch misses per 1,000 bytes fell from
31.65 to 27.38 even as instructions per byte rose from 6.53 to 6.61.
On `kodim16.png`, roughly 52,800 fewer branch misses per decode accompanied
a drop from 1.040 to 0.799 ms.

The extra store and output-position update also execute on matches without
a leading literal. Only 3% of fast-path matches qualified on web screenshots.
On `TowerFall_Flight.png` the share was 0.6%. Selecting a separate loop by
compression ratio recovered time on these game screenshots but reduced the
gain on the larger texture and game samples.

## Dynamic Huffman table setup

The large inflater decodes each dynamic block’s code lengths and builds its literal and distance tables. The baseline used the general nine-bit decoder for the code-length alphabet. The compact variant reused the small inflater’s seven-bit, 128-byte table. The distance variant validated the distance tree on literal-only blocks and skipped constructing its unused lookup tables. The combined variant applied both changes.

After an image-png oracle decode and an ffpng correctness check, each image had one counted ffpng decode. A pinned user-mode hardware core-cycle counter bracketed dynamic-table construction, from the first header field through the completed tables. Serialized RDPMC reads used the median of 1,024 empty intervals for overhead correction. The hardware counter ran without multiplexing. A tree with any length symbol counts as mixed. Blocks are grouped by bytes actually inflated. Fixed and stored blocks and the separate inflater for streams below 4 KiB are outside this measurement.

The table reports mean core cycles per dynamic block with boost disabled on both CPUs.

| CPU | Block type | Inflated KiB | Blocks | Mean KiB | Baseline | Skip distance | Compact | Both |
|-----|------------|-------------:|-------:|---------:|---------:|--------------:|--------:|-----:|
| 9950X3D | Mixed | <4 | 755 | 2.7 | 13,024 | 13,062 | 12,330 | 12,321 |
| 9950X3D | Mixed | 4 to <16 | 913 | 10.6 | 11,450 | 11,466 | 10,722 | 10,921 |
| 9950X3D | Mixed | 16 to <64 | 25,172 | 33.1 | 14,406 | 14,396 | 13,659 | 14,006 |
| 9950X3D | Mixed | ≥64 | 16,327 | 194.4 | 15,590 | 15,483 | 14,732 | 14,964 |
| 9950X3D | Literal-only | <4 | 4 | 1.4 | 11,429 | 10,748 | 11,568 | 10,574 |
| 9950X3D | Literal-only | 4 to <16 | 22 | 15.4 | 12,962 | 12,026 | 12,775 | 11,808 |
| 9950X3D | Literal-only | 16 to <64 | 15,282 | 32.0 | 14,470 | 13,632 | 14,296 | 13,288 |
| 7950X | Mixed | <4 | 755 | 2.7 | 13,525 | 13,562 | 13,107 | 12,767 |
| 7950X | Mixed | 4 to <16 | 913 | 10.6 | 12,727 | 12,848 | 12,415 | 12,090 |
| 7950X | Mixed | 16 to <64 | 25,172 | 33.1 | 15,373 | 15,469 | 14,843 | 14,583 |
| 7950X | Mixed | ≥64 | 16,327 | 194.4 | 16,109 | 16,151 | 15,471 | 15,211 |
| 7950X | Literal-only | <4 | 4 | 1.4 | 12,551 | 10,823 | 11,501 | 10,482 |
| 7950X | Literal-only | 4 to <16 | 22 | 15.4 | 14,313 | 13,132 | 13,893 | 12,586 |
| 7950X | Literal-only | 16 to <64 | 15,282 | 32.0 | 15,754 | 14,548 | 15,248 | 13,932 |

The 755 mixed blocks under 4 KiB averaged 2.7 KiB. Reusing the compact table saved 0.25 setup cycles per inflated byte on the 9950X3D in that group. The 16,327 mixed blocks of at least 64 KiB averaged 194.4 KiB and saved 0.004 cycles per byte. On the 7950X the corresponding savings were 0.151 and 0.003 cycles per byte. Only four literal-only blocks were smaller than 4 KiB. Across all 58,475 counted blocks, mean setup cost with both changes fell from 14,689 to 14,015 cycles on the 9950X3D and from 15,612 to 14,525 on the 7950X.

The uninstrumented throughput comparison used 10 ms per decoder per image across all 2,848 images with boost disabled. Percentages are changes from the baseline geometric mean.

| CPU | Skip distance | Compact | Both |
|-----|--------------:|--------:|-----:|
| 9950X3D | -0.12% | +0.51% | -0.05% |
| 7950X | +0.11% | +0.32% | +1.12% |

The integrated decoder uses the compact code-length table. It improved full-corpus throughput on both processors and reduced mean setup cost from 14,689 to 14,062 cycles per dynamic block on the 9950X3D and from 15,612 to 15,063 on the 7950X. Skipping distance-table construction saved setup cycles on literal-only blocks, but adding it to the compact variant lowered overall throughput on the 9950X3D.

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
chrt --other 0 taskset -c 9 ./bench --decoder image-png,ffpng --min-time-ms 50 --csv results.csv images
python3 analyze.py results.csv
```

The corpus archive expands into `images/<category>/*.png`; the harness scans
that layout. The current comparison uses boost and explicit CPU affinity.
Use logical CPU 9 on the 9950X3D, 5 on the 7950X and 3 on the i5-11500.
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
