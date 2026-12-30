# Implementation notes

ffpng's public API is documented in [README.md](README.md). Current results,
build configurations, and measurement methods are in
[BENCHMARKS.md](BENCHMARKS.md).

## Decode pipeline

The decoder validates the PNG signature, chunk bounds, dimensions, and critical
chunk CRCs, inflates the IDAT stream, reverses the scanline filters,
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

At 4 KiB and above, a 12-bit lookup indexes a 16 KiB table. Literal-only
blocks can return up to three bytes per lookup. Mixed blocks can return
one or two literals, a match length with an optional leading literal, or
end-of-block. A literal and a length fit together when their Huffman codes
total at most 12 bits. The extra length bits come from the bit reader.

Storing the length base minus three maps 3 through 258 to a byte. That
leaves the high byte of a 32-bit entry for the preceding literal. The fast
loop writes that byte before the copy and advances the destination only
when the prefix flag is set. This lets a distance-one match repeat the
literal immediately. Without a prefix, the match overwrites the store.
The single-symbol tail consumes just the literal and leaves the length
code in the bit reader.

For literal entries, `BEXTR` extracts the next key while `SHRX` advances the
window. The fast loop looks ahead through four entries. A match sets bit 7
of the start position so a speculative `BEXTR` returns zero. The actual
distance lookup masks out that flag and uses a nine-bit key.

Table construction places symbols and eligible pairs at their codewords
before doubling the table by copying. It skips empty length groups. Canonical
fallback construction shares sorting work and omits codes served directly.
Interleaved histograms reduce repeated-bin dependencies. Reversed canonical
codes advance by carry propagation rather than reversing every symbol.
Packed distance entries combine the base distance and extra-bit information.

The compact Huffman structures occupy 1,220 bytes each; the general structures
occupy 20,452 bytes each. The small and general inflater entry points have
explicit 512-byte alignment because changes in code placement affected the
throughput of otherwise unchanged decoding code.

## Match copying

At distances of eight bytes or more, four ordered eight-byte copies cover
the first 32 bytes. Each copy can read a word produced by the previous one.
Longer matches continue with AVX2 at distances of at least 32 bytes and
eight-byte copies otherwise. Distance one uses `memset`.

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

RGB/RGBA Average keeps the complemented left pixel. Rounding the average of
two complemented bytes upward gives the complement of the floor average.
Subtracting the residual in byte lanes produces the next complemented pixel.
The RGB tail extracts the preceding pixel from the existing SIMD state and
shifts its three bytes through the scalar loop. The initial all-ones state
represents a zero left predictor, so a one-pixel row needs no read before
the row or per-byte boundary check.

RGB and RGBA Paeth process four pixels per group. With `a` the reconstructed
left pixel, `b` the pixel above, and `c` the pixel above-left, Paeth selects
`a` outside the open interval between `b` and `3*c - 2*b`. Inside the interval
a threshold selects `b` or `c`, with ties going to `b`. The decoder prepares
the thresholds and adds residuals to both candidates before `a` is available.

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
The first three advance by 48, 32 and 16 bytes in parallel before being
XORed with the fourth. The remaining full vectors feed the reflected
reduction to a 32-bit CRC. A fixed table handles the final bytes.

## Allocation and streaming

`ffpng_get_size()` shares the decoder's chunk parser and checked size
calculations. IHDR alone cannot determine the output layout. For example,
a later tRNS chunk can add an alpha channel, and the total size of split IDAT
payloads affects workspace placement. The query skips IDAT CRCs and stops
before allocation. Both decode functions check critical CRCs and calculate
capacity independently of any earlier query.

`ffpng_decode()` allocates the destination. `ffpng_decode_into()` uses the
caller's destination after checking its capacity. Internal allocations use
the configured allocator. The library never retains the destination.

For non-interlaced eight-bit images with unchanged channel count and at least
256 KiB of filtered data, inflate can write directly into the destination.
The required capacity is the packed pixel count in bytes plus one filter byte
per row and one 32-byte pad for the entire stream. After reversing a row's
filter, `memmove` shifts it left over the filter bytes. The next filter
reads the previous row at its packed address. This avoids keeping an entire
second image in thread-local storage.

A single nonempty IDAT payload is consumed directly from the input. For split
payloads, the parser totals their sizes before any allocation. The in-place
path gathers the compressed bytes into thread-local scratch if they fit within
the filtered size. Larger split payloads take the separate inflate path.

With separate inflate storage, the destination needs exactly `pixel_size`
bytes. When inflate finishes before output begins, split IDAT data can occupy
the end of the destination until filtering starts. If the payload does not fit
or output begins during inflate, a temporary allocation of the compressed
size is released immediately after inflate. Filtered data below 256 KiB uses
a per-call allocation. Larger streams reuse the same thread-local cache used
for compressed bytes on the in-place path. Each thread retains at most one
such buffer until `ffpng_free_thread_cache()`.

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
