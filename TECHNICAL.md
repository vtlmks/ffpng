# Implementation notes

ffpng's public API is documented in [README.md](README.md). Current results,
build configurations, and measurement methods are in
[BENCHMARKS.md](BENCHMARKS.md).

## Decode pipeline

The decoder validates the PNG signature, chunk bounds, dimensions, and critical
chunk CRCs, gathers IDAT data, inflates the scanlines, reverses their PNG filters,
and expands samples into the native channel layout. Size calculations
are checked before allocation. Ancillary CRC failures are tolerated to match
image-png's default behavior.

Output follows `EXPAND | STRIP_16`: palettes become RGB or RGBA, low-bit-depth
grayscale expands to eight bits, transparency keys become alpha, and 16-bit
samples retain their high byte. Adam7 images are reconstructed pass by pass.

## Huffman decoding

A 64-bit bit reader feeds two size-specialized paths. Inflated streams below
4 KiB use two compact Huffman tables, an eight-bit direct lookup with packed
canonical fallback, and a 128-entry code-length table. Fixed blocks decode
codes arithmetically; stored blocks copy directly. Avoiding the general tables
reduces setup work on small images.

At 4 KiB and above, the decoder builds a 12-bit combined table. Each entry
contains a code length and resolves to one or two literals, a match-length
base, or end-of-block. Code length occupies the low byte so a loaded entry can
feed the next `shrx` directly. The fast loop speculates through four entries
and can emit three entries' literals before refilling the bit reader.

Each lookup uses an already-shifted window. This removes cumulative bit-count
addition from the serial table-address recurrence. For raw-to-compressed ratios
below approximately 2.5, the fourth lookup is delayed until the preceding
entries are known to be literals, reducing its live range on dense input.

Table construction uses incremental doubling: place each symbol at its codeword,
fuse eligible literal pairs, then replicate the table by copying. Canonical
fallback construction shares sorting work and omits codes served directly.
Interleaved histograms reduce repeated-bin dependencies. Reversed canonical
codes advance by carry propagation rather than reversing every symbol.
Packed distance entries combine the base distance and extra-bit information.

The compact Huffman structures occupy 1,220 bytes each; the general structures
occupy 20,452 bytes each. The small and general inflater entry points have
explicit 512-byte alignment because changes in code placement affected the
throughput of otherwise unchanged decoding code.

## Match copying

Copy width depends on match distance: AVX2 for distances of at least 32 bytes,
SSE for at least 16, eight-byte propagation for distances eight through fifteen,
and `memset` for distance one.

At distances two through seven, matches of at least 32 bytes build a repeating
AVX2 pattern once. Each store advances by the largest multiple of the distance
that fits in 32 bytes: 28, 30, or 32 bytes. Overlapping stores preserve the
repeat phase and reuse the register instead of loading from the preceding
store. Shorter matches retain overlapping word propagation. A 32-byte
allocation pad keeps the final stores within the allocated buffer.

## PNG filters

Up is a 32-byte AVX2 vertical add.

RGB/RGBA Sub computes prefix sums for four pixels in parallel. RGB uses byte
shifts of three and six; RGBA uses four and eight. These sums are independent
of the preceding group. The final addition supplies that group's last pixel
to all four new pixels, keeping the prefix scan off the feedback chain.
RGBA stores 16 bytes; RGB stores exactly 12 and stops its 16-byte loads before
the row boundary. Short rows and remaining pixels use the per-pixel tail.

RGB/RGBA Average computes the floor average in byte lanes as
`avg_epu8(left, above) - ((left ^ above) & 1)`, then adds filtered bytes with
wrapping arithmetic. Each reconstructed pixel feeds the next prediction.
The RGB tail extracts the preceding pixel from the existing SIMD state and
shifts its three bytes through the scalar loop. That state is initialized to
zero, so a one-pixel row receives the required zero left predictor without
reading before the row or adding a per-byte boundary condition.

RGB and RGBA Paeth process four pixels per group. With `a` the reconstructed
left pixel, `b` the pixel above, and `c` the pixel above-left, the predictor
precomputes `d = 3*c - b`. Its remaining work uses `d - a`, `min(a,b)`,
`max(a,b)`, comparisons, and blends. Predictions use 16-bit lanes; byte additions
provide wrapping arithmetic without a separate mask on the feedback path.

The reconstructed pixel stays in the low lanes throughout the four predictions.
The independent above-row operands and filtered bytes are shifted into position
instead. This avoids inserting lane shuffles into the serial recurrence.
Loads, widening, packing, and stores are shared across each group.

RGBA writes 16 bytes per group. RGB writes exactly 12 bytes, and its bulk
loads stop before the row boundary. Tails preserve unread input and handle
one-pixel rows without accessing a nonexistent left pixel. Counter measurements
in [BENCHMARKS.md](BENCHMARKS.md#instructions-and-ipc) show why the final schedule
wins even though it executes more instructions than the initial grouped loop.

## CRC-32

Four independent XMM accumulators fold 64-byte groups with `PCLMULQDQ`.
The reflected reduction combines them into a 32-bit CRC; a table handles the
remaining bytes. The CRC table is fixed data, avoiding shared initialization.

## Allocation and streaming

Returned pixels belong to the caller. Allocation uses the configurable
`FFPNG_MALLOC`, `FFPNG_REALLOC`, and `FFPNG_FREE` macros.

Raw buffers of at least 256 KiB use a grow-only thread-local scratch allocation.
Concurrent decoding calls use independent scratch state. Workers can release
retained scratch through `ffpng_free_thread_cache()`.

For non-interlaced images whose raw stream exceeds 16 MiB, inflate, unfilter,
and expansion are streamed in 128 KiB chunks. A row can be modified once it
lies a full 32 KiB DEFLATE window behind the write position. This preserves
match sources while allowing recently written scanlines to be consumed before
a separate cold pass. Smaller images use the complete inflated buffer.

## Remaining dependency chains

Dense literal streams retain a serial Huffman table-load chain: each symbol's
code length determines the following lookup address. Paeth retains a dependency
on the reconstructed left pixel. Packing work and moving independent operations
off those chains improves overlap without eliminating the dependencies.

Linked code placement also affects instruction-cache and branch-predictor
behavior. Within-run comparisons hold each binary's layout fixed; they do not
make separately linked implementations share an identical layout.
