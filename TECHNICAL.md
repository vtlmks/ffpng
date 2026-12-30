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

Output follows `EXPAND | STRIP_16`. Palettes become RGB or RGBA, low-bit-depth
grayscale expands to eight bits, transparency keys become alpha, and 16-bit
samples retain their high byte. For Adam7 images, each pass has its own
filter history. The decoder expands full-width rows directly into the output.
For sparse rows it scatters eight-bit RGBA pixels directly and expands other
formats into a temporary row before scattering.

## Huffman decoding

A 64-bit bit reader feeds two inflaters. The expected size of the filtered
scanlines, including one filter byte per row, determines which one runs.
Both copy stored blocks directly and use a [128-entry code-length table](BENCHMARKS.md#dynamic-huffman-table-setup)
to read dynamic block headers.

Below 4 KiB, the small inflater decodes fixed literal and length codes
arithmetically and looks up fixed distances in a 32-entry table. Dynamic
blocks use eight-bit lookups with a packed canonical fallback. For each
direct code length, the builder reverses the first code and propagates
carries from the high bit to generate the rest.

At 4 KiB and above, the large inflater normally uses 12-bit keys. It reuses
fixed tables until a dynamic block replaces them. If that block produces
less than 4 KiB, the next fixed block uses the small fixed decoder to
avoid rebuilding the tables. This continues while fixed blocks stay short.

### Table construction and storage

Interleaved histograms reduce dependencies between increments to the same
bin. The literal/length builder scans 32 code lengths at a time with AVX2.
It extracts a mask of active literals and uses `TZCNT` to enumerate them
in symbol order within each length bucket. The canonical fallback shares
this ordering. As the key width grows, the builder copies the initialized
half of the table into the next half and fills in newly eligible codes
and combinations. This avoids scanning all 4,096 entries for pairs.

The large inflater uses three layouts for the 12-bit lookup.

| Block | What a direct lookup can produce | Lookup storage |
|---|---|---:|
| Dynamic, no length codes | One to three literals | 16 KiB |
| Ordinary mixed | One or two literals, a length with an optional preceding literal, or end-of-block | 16 KiB |
| Dynamic, favoring short matches | One or two literals, a short match, or a length requiring a separate distance lookup | 4 KiB controls + 32 KiB entries |

Fixed tables use the ordinary mixed layout. The shortest fixed literal
and length codes take eight and seven bits, so no pair fits in 12 bits.

On x86-64, the small inflater uses two 1,220-byte Huffman structures.
The large inflater uses two 4,080-byte structures plus a 37,968-byte
union. One layout holds the ordinary 16 KiB table and a second 16 KiB
array used to build literal triples. The other holds the controls, entries
and construction data for combined matches. Both inflater entry points
have 512-byte alignment because code placement affected throughput.

### Literal and mixed blocks

For tables with four-byte entries, the bit reader reserves two low bits.
After advancing by the current entry's bit count, `bits & 0x3ffc` gives
the next byte offset directly. The literal count is explicit, so any byte
value can occupy the second slot. The literal-only loop processes three
entries per iteration, up to nine bytes. A zero entry consumes no bits or
output bytes and leaves a long code or end-of-block for canonical decoding.

The ordinary mixed loop looks ahead through four entries and can emit the
first three before refilling. It can [combine a literal and a length](BENCHMARKS.md#literal-and-length-fusion)
when the two Huffman codes total at most 12 bits. The extra length bits
come from the bit reader.

Storing the length base minus three maps 3 through 258 to a byte. That
leaves the high byte of a 32-bit entry for the preceding literal. The fast
loop writes that byte before the copy and advances the destination only
when the prefix flag is set. This lets a distance-one match repeat the
literal immediately. Without a prefix, the match overwrites the store.
The single-symbol tail consumes just the literal and leaves the length
code in the bit reader.

For a match, `BEXTR` extracts the nine-bit distance key from the saved
window. The distance entry supplies the base, code width and total bit
count. If the distance needs more than nine code bits, the loop restores
the window before the combined entry and resumes one symbol at a time.

### Combined length and distance codes

The wider table replaces a dependent distance lookup with a single entry
for lengths 3 through 16 and distances of at least 17. The length code,
its extra bit if present, and the distance code must fit in 12 bits.
The entry supplies the length, distance base, shift and mask. Up to 13
extra distance bits come from the saved window.

The builder estimates coverage from the Huffman trees before paying for
the wider table. An active code of width `n` contributes `4096 >> n` slots.
Let `S` count slots for length symbols 257 through 267, `L` for the
remaining length symbols, and `D` for distance symbols 8 through 29.
The product `S * D` must reach both `2560 * (S + L)` and `256 * 4096`.
For streams below 128 KiB of filtered output the second threshold rises
to `768 * 4096`.

The decoder also requires at least 32 KiB of output remaining and an
overall expansion ratio of about 1.25 or more. The exact integer test is
`outsize / 5 >= inlen / 4`. If a dynamic block advances the input
pointer by less than 1,536 bytes, the next dynamic block skips the wider
table. These checks limit setup work on short blocks.

A separate control byte gives the number of bits to consume. The next
lookup can start before the current eight-byte entry has supplied the
copy operands. Two direct steps consume at most 50 bits, leaving room
for the next 12-bit key in the 64-bit window. For a split match the
control byte gives the advance to the separate distance code.

Literal and short-match entries share the same stores. The loop writes
two bytes, then copies 16 bytes from history after any literals. For a
match, the copy overwrites the initial store. For literals, the copy
lands beyond the logical output and uses a distance of 128 or 129.
The loop starts only once 129 bytes of history are available. Each step
advances the output by its actual byte count.

## Match copying

For matches outside the combined copy loop, distance one uses `memset`.
At distances of eight bytes or more, four ordered eight-byte copies cover
the first 32 bytes. Each copy can read a word produced by the previous one.
Longer matches continue with AVX2 at distances of at least 32 bytes and
eight-byte copies otherwise.

At distances two through seven, a byte shuffle builds a repeating AVX2
pattern for every match length. Each store advances by the largest multiple
of the distance that fits in 32 bytes. For example, a seven-byte pattern
advances by 28 bytes, so the four overlapping bytes have the same phase.
Even a three-byte match can use one full store. A single 32-byte pad at
the end of the inflate buffer accommodates these stores. Only the logical
match length counts toward the decoded size.

## PNG filters

Filters operate on bytes before sample expansion. For packed grayscale and
indexed images the left neighbor is the preceding byte, even when that
byte contains several pixels. Up adds 32 bytes from the previous row at
a time with AVX2.

### Sub

For pixel strides of 1, 2, 4 and 8 bytes, Sub computes prefix sums within
16 bytes by shifting and adding at successively doubled strides. RGB uses
shifts of three and six bytes for a group of four pixels. The decoder
broadcasts the last local sum and adds it to the incoming carry to form
the next carry. A separate add applies the incoming carry to all pixels
in the group. The prefix scan stays off the carry dependency chain.

Each RGB group consumes 12 bytes. When [row compaction](#allocation-and-streaming)
puts the destination at least four bytes behind the source, a 16-byte
store ends before the next unread byte. The next group or tail overwrites
the extra four bytes. With less space, the decoder stores exactly 12 bytes.
Both loops require 16 readable bytes in the row.

### Average

RGB/RGBA Average keeps the complemented left pixel. Rounding the average of
two complemented bytes upward gives the complement of the floor average.
Subtracting the residual in byte lanes produces the next complemented pixel.
The RGB tail extracts the preceding pixel from the existing SIMD state and
shifts its three bytes through the scalar loop. The initial all-ones state
represents a zero left predictor, so a one-pixel row needs no read before
the row or per-byte boundary check.

### Paeth

RGB and RGBA Paeth process four pixels per group. With `a` the reconstructed
left pixel, `b` the pixel above, and `c` the pixel above-left, Paeth selects
`a` outside the open interval between `b` and `3*c - 2*b`. Inside the interval
a threshold selects `b` or `c`, with ties going to `b`. The decoder prepares
the thresholds and adds residuals to both candidates before `a` is available.

The reconstructed pixel stays in the low lanes throughout the four predictions.
The independent above-row operands and filtered bytes are shifted into position
instead. This avoids inserting lane shuffles into the serial recurrence.
Loads, widening, packing, and stores are shared across each group.

Two cases bypass the recurrence for a group of zero residuals. If the
incoming left pixel equals the upper-left pixel, the predictor selects
the pixel above and the equality holds for the next pixel. RGBA can
extend this copy 32 bytes at a time while the residuals remain zero.
If the row above is constant across the group including the upper-left
pixel, the predictor selects the left pixel throughout the group.

RGBA writes 16 bytes per group. RGB writes exactly 12 bytes, and its bulk
loads stop before the row boundary. Tails preserve unread input and handle
one-pixel rows without accessing a nonexistent left pixel. Counter measurements
in [BENCHMARKS.md](BENCHMARKS.md#instructions-and-ipc) show why the final schedule
wins even though it executes more instructions than the initial grouped loop.

## Sample and palette expansion

For 1-, 2- and 4-bit grayscale, SIMD unpacks 16 samples at a time and
replicates each sample's bits across a byte. With a `tRNS` key, comparing
against the equally scaled key produces the transparency mask. The decoder
interleaves gray and alpha bytes. For 16-bit grayscale and RGB, the key
comparison uses the full samples even though only the high bytes reach
the output.

At the same packed bit depths, a palette has at most 16 entries. The
parser separates the RGB triples into three 16-byte tables and fills
missing alpha entries with 255 when `tRNS` is present. Each `PSHUFB`
looks up one channel for 16 indices. The decoder packs the results into
three 16-byte stores for RGB or four for RGBA. A scalar tail handles any
remaining pixels.

Eight-bit indices use a 256-entry table of 32-bit pixels. RGBA takes
one four-byte store per pixel. For RGB, AVX2 shuffles insert a zero high
byte in every table entry. Shifting the second lookup left by 24 bits
and ORing it with the first packs two pixels into six bytes. The loop
stores eight bytes only when a third pixel remains to absorb the overlap.
The last store writes exactly three bytes.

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
This path needs `pixel_size + height + 32` writable bytes. The extra space
holds one filter byte per row and one match-copy pad for the entire stream.

For zero-based row `y` with `R` bytes of pixels, the residuals start at
`y * (R + 1) + 1` and the packed row starts at `y * R`. The destination
therefore precedes the source by `y + 1` bytes. Filters reconstruct forward
directly into the packed row, reading the previous row at its packed
address. Only unfiltered rows and a first row using Up need `memmove`.

A single nonempty IDAT payload is consumed directly from the input. For split
payloads, the parser totals their sizes before any allocation. The in-place
path gathers the compressed bytes into thread-local scratch if they fit within
the filtered size. Larger split payloads take the separate inflate path.

With separate inflate storage, the destination needs exactly `pixel_size`
bytes. The decoder reverses filters in the raw buffer so that the next
row can still read its predecessor in the original sample format.
When inflate finishes before output begins, split IDAT data can occupy
the end of the destination until filtering starts. If the payload does not fit
or output begins during inflate, a temporary allocation of the compressed
size is released immediately after inflate. Filtered data below 256 KiB uses
a per-call allocation. Larger streams reuse the same thread-local cache used
for compressed bytes on the in-place path. Each thread retains at most one
such buffer until `ffpng_free_thread_cache()`.

For non-interlaced images with more than 16 MiB of filtered data, the
inflate loops target 128 KiB of output between calls to the row consumer.
The consumer can modify a row once its end lies at least 32 KiB behind the
write position. This preserves every possible DEFLATE match source while
allowing reconstruction before a separate cold pass. After inflate, the
consumer processes all remaining rows without reserving a history window.
Streaming changes when rows are consumed. The inflate buffer still spans
the full filtered image.

## Remaining dependency chains

On dense literal streams, each entry's bit count determines the following
lookup address. Packing several literals into an entry reduces the number
of dependent loads. The wider match table moves that dependency to the
control bytes. Paeth still depends on the reconstructed left pixel wherever
the zero-residual shortcuts do not apply.

Linked code placement also affects instruction-cache and branch-predictor
behavior. Within-run comparisons hold each binary's layout fixed. Separately
linked builds can place identical loops at different addresses.
