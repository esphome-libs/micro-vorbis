# microVorbis - Internal Architecture

Internal documentation for developers working on the decoder internals. For the public API and usage guide, see the [root README](../README.md). For the full file-by-file changelog of the Tremor fork, see [tremor/CHANGES.md](tremor/CHANGES.md).

## Origins

The decode core is a fork of [Tremor](https://gitlab.xiph.org/xiph/tremor) (`libvorbisidec`), Xiph.Org's fixed-point Vorbis decoder, modified directly in `src/tremor/` (no submodule, no patch step). The fork combines two upstream branches: the codebook subsystem and the synthesis/MDCT subsystem use the design from the **lowmem** branch, hardened and optimized further, while the remaining tree structure and files come from **master** (see [Tremor Fork Changes](#tremor-fork-changes)). The decode-only subset of `bitwise.c` plus two headers were folded in from [libogg](https://gitlab.xiph.org/xiph/ogg), so no external libogg dependency exists. The `OggVorbisDecoder` wrapper and Vorbis header parser are original to this project.

## File Organization

### Public API

- `include/micro_vorbis/ogg_vorbis_decoder.h` - Public API: `OggVorbisDecoder` class, `PcmFormat`, `SpeakerRole`, result codes

### Wrapper

- `ogg_vorbis_decoder.cpp` - `OggVorbisDecoder` implementation: header state machine, Ogg demuxing glue, Tremor lifecycle (pimpl in `TremorState`), PCM output conversion (native copy, upmix, raw channel selection; a smart downmix is mixed inside Tremor and then takes the native copy)
- `vorbis_header.{h,cpp}` - Standalone identification-header parser and packet-type checks (`0x01`/`0x03`/`0x05` + `"vorbis"` magic), used for validation and stream-info extraction before packets are handed to Tremor

### Tremor Fork (`tremor/`)

- `bitwise.c`, `ogg/ogg.h`, `ogg/os_types.h` - Ogg bitstream reader folded in from libogg (decode-only subset; Xtensa funnel-shift fast path)
- `info.c` - Header-packet unpacking (`vorbis_info`, codec setup), comment-packet skip
- `codebook.{h,c}` - Lowmem single-step codebook unpack, compact decode tables, vector decode helpers
- `block.{h,c}` - Block/DSP lifecycle, both arena allocators, `ARENA_STACK`, channel-keep mask, overlap-add state
- `synthesis.c` - Packet-to-block synthesis entry points
- `mapping0.c` - Mapping decode: drives floor/residue/coupling/iMDCT per channel
- `floor0.c`, `floor1.c` - Floor curve reconstruction
- `res012.c` - Residue decode (all three residue types)
- `mdct.c`, `window.c` (+ `*_lookup.h`) - Inverse MDCT and window overlap
- `registry.{c,h}`, `backends.h`, `codec_internal.h` - Backend vtables and internal codec-setup structures
- `symbol_prefix.h` - Renames every external Tremor symbol (see [Symbol Prefix](#symbol-prefix))
- `custom_allocator.h` - ESP-IDF `heap_caps_*` allocator overrides with Kconfig placement policies
- `os.h`, `misc.h` - Toolchain glue and fixed-point math primitives

## Decode Flow

### Wrapper State Machine

`OggVorbisDecoder::decode()` feeds input through `micro_ogg::OggDemuxer` and dispatches packets by state:

```text
STATE_EXPECT_IDENTIFICATION ──→ STATE_EXPECT_COMMENT ──→ STATE_STREAMING_COMMENT ──→ STATE_EXPECT_SETUP ──→ STATE_DECODING
```

- **STATE_EXPECT_IDENTIFICATION**: Validates BOS placement and granule position, parses the identification header with `parse_vorbis_identification()`, feeds it to Tremor, and resolves the output channel count (selection > downmix request > file's count)
- **STATE_EXPECT_COMMENT**: Waits for the comment header. On the first decode call that supplies comment-packet data, the magic accumulator is reset and the state advances to STATE_STREAMING_COMMENT
- **STATE_STREAMING_COMMENT**: The comment packet (which can carry arbitrarily large embedded data, e.g. cover art) is streamed past via the demuxer's `get_next_data()` without ever buffering it. Only the 7-byte magic is accumulated for validation; a 16-byte synthetic empty comment packet is then fed to Tremor to satisfy its header-ordering check
- **STATE_EXPECT_SETUP**: Feeds the setup header to Tremor, builds the channel-keep mask when raw selection or a smart downmix is active, initializes the DSP state and block, and hands a downmix's weight matrix to Tremor (`vorbis_synthesis_set_mix()`). Returns `STREAM_INFO_READY`
- **STATE_DECODING**: Each audio packet runs `vorbis_synthesis()`, then `vorbis_synthesis_blockin()`, then drains PCM via `vorbis_synthesis_pcmavail()`/`vorbis_synthesis_lapout()` in fixed-size chunks, and the wrapper converts each chunk from fixed-point to interleaved `int16_t`

All resource allocation is deferred to `decode()` (demuxer buffers on the first call, Tremor state during header processing), so construction never fails; an allocation failure surfaces as `ERROR_ALLOCATION_FAILED` and is recovered with `reset()`. `reset()` keeps the demuxer buffer and the block and DSP arena allocations (`vorbis_block_clear_retain`/`vorbis_dsp_clear_retain`); the next stream's init reuses an arena that is large enough and replaces a smaller one, so the arenas track the largest stream seen until the decoder is destroyed. `vorbis_info_clear_retain` keeps the setup heaps that hold the parsed setup structs and codebook tables, and the size of the codebook unpack scratch. A heap whose stream fit its chunk keeps that chunk; one that overflowed into extra blocks is replaced, at the next stream's first allocation, by one chunk the size of everything that stream used. The codebook unpack scratch borrows the kept DSP arena (`vorbis_info_lend_scratch`), which is idle until `vorbis_synthesis_init_ex()` runs after the setup header; only when that is too small (or absent, on a decoder's first stream) is a heap scratch allocated, once, at the size kept from earlier streams. So a stream that fits what is kept, with codebooks that fit the lent arena, makes no setup allocations; a stream decoded repeatedly gets there on its third decode (the first allocates individual blocks, the second the merged chunks). Decoding itself allocates only for codebooks with more than 32 dimensions, which no known encoder produces: `vorbis_book_decodev*` then takes a short-lived heap vector per call instead of its 32-value stack buffer. Only a stream that reached audio decoding sizes what is kept: `decode()` flags a stream that fails before then, or any `ERROR_ALLOCATION_FAILED`, and the following `reset()` frees everything Tremor holds instead (the plain `_clear` calls), so a crafted header can't pin memory and recovery starts from a fresh decoder's memory. Output is written on demand, so a call writes `min(pending frames, whole frames that fit)` and leaves the rest of the packet in Tremor's readout window (`out_begin`/`out_end`); the next calls write it first, without reading input, and `get_pending_bytes()` reads its size from that window. Pending output never depends on the packet's bytes, which may point into a previous call's input: `vorbis_synthesis()` has already decoded the packet into `vd->work`. Start priming and end-of-stream granule trimming happen inside Tremor; the wrapper keeps no granule bookkeeping.

### Tremor Synthesis Pipeline

```text
packet ──→ vorbis_synthesis ──────→ vorbis_synthesis_blockin ──→ vorbis_synthesis_lapout
           (block arena reset,       (bookkeeping only: lW/W,      (per readout chunk:
            mode/window select,       granulepos/sample_count,      mdct_unroll_lap windows
            mapping0_inverse:         opens the out_begin/          and overlap-adds
            floor ─ residue ─         out_end readout window)       vd->work against the
            coupling ─ half-block                                   saved vd->mdctright
            iMDCT into vd->work)                                    tail, s7.24 fixed point)
```

## Output Conversion

Tremor reconstructs 32-bit PCM in s7.24 fixed point (full scale ±1.0 = ±2^24, so `>> 9` lands in int16 range) on demand via `vorbis_synthesis_lapout()`; the wrapper pulls each channel's samples in fixed-size strips (`LAPOUT_CHUNK`, 64 samples) rather than grabbing a whole-packet plane pointer, and produces interleaved 16-bit PCM in `output_pcm()`:

- **Native copy** (output channels == stream channels, or a smart downmix): per-plane 4-sample unrolled loop; adds a half-LSB bias before the truncating `>> 9` so conversion rounds to nearest, then saturates with `clip_to_16()`
- **Smart downmix** (constructor `channels` = 1 or 2, fewer than the stream has): mixed inside Tremor, before the iMDCT, so the wrapper only copies the output planes. `build_spectral_mix()` builds the matrix for any 2-8 channel Vorbis layout (spec channel order, section 4.3.9) per ITU-R BS.775: fronts weighted 1.0, center/surround 0.7071 (-3 dB), LFE dropped, and a per-layout normalization gain `1/(sum of one output's weights)` folded into each Q31 weight so a full-scale mix cannot clip. Mono is the half-sum of the stereo rows; streams over 8 channels fall back to their first two planes. Tremor's `mapping0_spectral_mix()` applies the weights to the floor-applied spectra, accumulating in 64 bits and rounding once, and writes the result into planes 0..out-1, the only planes it then transforms and overlap-adds (see "Spectral downmix" below)
- **Upmix** (a mono stream with `channels` = 2): the single plane is reconstructed once and written to both output channels
- **Raw channel selection** (role-array constructor): each output channel copies exactly one source plane at unity gain via `role_to_plane()`, emitting silence for roles absent from the file's layout. Selection also feeds a channel-keep mask into Tremor so unkept planes are never synthesized or allocated (see below)
- **16-bit saturation** (`clip_to_16()`): uses the `clamps` instruction on Xtensa targets (single-cycle), a compare/branch fallback elsewhere

## Tremor Fork Changes

Summary of the fork's changes relative to upstream; [tremor/CHANGES.md](tremor/CHANGES.md) has the complete file-by-file accounting.

### Symbol Prefix

Other decoders built from Tremor or libogg, such as Espressif's `esp_audio_codec`, export the same names, and a firmware holding both would not link. The build force-includes `symbol_prefix.h`, which renames every external Tremor symbol to `mvorbis_*`. The sources keep their upstream names, so upstream fixes still apply cleanly; map files and backtraces show the prefixed ones. Code that calls Tremor's C API directly, such as the unit tests, needs the same include (`tremor_use_symbol_prefix()` in `cmake/functions.cmake`). The `symbol_prefix` test fails on a symbol missing from the header.

### Lowmem Codebook Subsystem

Upstream master unpacks codebooks in two steps: a heap `static_codebook` first, then a `codebook` with a precomputed `valuelist` and first-table acceleration. The fork instead uses the lowmem-branch design, because codebooks dominate the decoder's long-lived heap footprint:

- `vorbis_book_unpack` parses the header and builds the final decode structures in a single pass; `static_codebook` and `sharedbook.c` are gone, and the bitstream `lengthlist` exists only transiently during unpack
- The Huffman tree is a packed `dec_table` with per-book node size (1/2/4 bytes), decoded by a tree walk. There is no counterpart to master's `dec_firsttable`; only residue value books get a small lookup table (see [Performance](#performance))
- There is no precomputed `valuelist`; quantized values are dequantized on the fly during residue decode from `q_min`/`q_del`/`q_bits`/`q_pack` computed once at unpack

### Lowmem Synthesis Subsystem

Upstream master's backward MDCT produces a full block directly, and synthesis holds two full-block PCM copies (`vb->pcm` in the block arena, `v->pcm[i]` history in the DSP arena) for overlap-add. The fork instead uses the lowmem branch's half-block transform and buffer scheme, because persistent PCM state is the other dominant piece of long-lived decoder RAM:

- `mdct_backward` transforms `n/2` values in place; the final deinterleave, windowing, and overlap-add are deferred to `mdct_unroll_lap()`, run once per readout chunk instead of once per decoded block
- Persistent state per kept channel drops to `work[i]` (`blocksizes[1]/2` int32s, all channels - residue/coupling touch every channel) plus `mdctright[i]` (`blocksizes[1]/4` int32s, kept channels only): `3/4 * blocksizes[1]` versus the old `2 * blocksizes[1]`, e.g. 6 KB vs 16 KB per channel at blocksize 2048
- `vorbis_synthesis_pcmout` (plane passback) is replaced by `vorbis_synthesis_pcmavail`/`_lapout` (non-consuming, per-channel, reconstructs on demand); the wrapper strip-mines readout instead of grabbing a whole-packet plane pointer
- Two upstream-lowmem bugs were fixed while porting: a truncation-order bug in the cross-lap window/overlap-add, and an off-by-one in the MDCT's last cross-product that corrupted every 4th sample of blocksize-8192 streams (see [tremor/CHANGES.md](tremor/CHANGES.md))

### Memory Architecture

Upstream Tremor does hundreds of small heap allocations per stream and more per frame. The fork consolidates the decoder into three memory pools, each with its own ESP-IDF placement policy (`custom_allocator.h` + Kconfig):

1. **Block arena** (`vorbis_block`): a single pre-sized arena (`arena_data`/`arena_capacity`/`arena_used`) replaces upstream's chained per-frame allocator. `_vorbis_arena_compute_size()` in `block.c` sizes it once from the codec setup; `_vorbis_block_ripcord()` resets it each frame by zeroing `arena_used`. The `ARENA_STACK` macro replaces decode-path `alloca` use in `mapping0.c` and `res012.c`. No PCM sample storage lives here: the per-channel half-transform and overlap-tail buffers moved to the DSP setup arena when the synthesis subsystem switched to the lowmem buffer scheme (see item 2). The alloc/ripcord helpers are `static inline` in `block.h` so the hot path inlines them
2. **DSP setup arena** (`vorbis_dsp_state`): upstream's original DSP init performed ~240 separate allocations on a typical stereo stream (private state, pointer arrays, per-channel PCM history, and a `*_look` per floor/residue/mapping backend - a residue `decodemap` alone was `partitions^groupbook_dim` allocations). The fork computes the total up front through an `arena_size()` callback on each backend vtable that mirrors its `*_look` allocations exactly, then carves everything from one allocation: `private_state`, the `work`/`mdctright`/`channel_keep` pointer arrays, `b->mode` (one entry per mode), and the persistent per-channel synthesis state - `work[i]` (`blocksizes[1]/2` int32s, the half-transform plane `mapping0_inverse` writes into and `mdct_backward` transforms in place) is allocated for every channel, since residue decode and channel coupling touch every channel regardless of selection, while `mdctright[i]` (`blocksizes[1]/4` int32s, the overlap tail `mdct_unroll_lap` reads at readout) is allocated only for kept channels. A kept channel therefore costs `3/4 * blocksizes[1]` int32s of persistent state - 6 KB at blocksize 2048, versus 16 KB under the old two-buffer scheme (a full-block `vb->pcm` in the block arena plus a full-block `v->pcm` history in the DSP arena). floor1, residue, and mapping0 no longer have a real `*_look`: their decode-time precompute was moved into the parsed setup structs at header-unpack time (`vorbis_info_floor1`/`vorbis_info_residue0`/`vorbis_info_mapping0` in `backends.h` - see [tremor/CHANGES.md](tremor/CHANGES.md)'s look-layer-elimination entries), so their `look()` is now an identity returning the info pointer and their `arena_size()` is `0`. floor0 is the only backend whose look still allocates (`linearmap`/`lsp_look`, which depend on the mode's blocksize as well as the floor definition - not amenable to the same unpack-time precompute), cached per blockflag directly on `vorbis_info_floor0` rather than in a separate lookup struct. Net effect: the arena now holds essentially fixed per-stream bookkeeping plus the persistent `work`/`mdctright` planes, not a lookup struct per floor/residue/mapping submap; measured on the host test fixtures, eliminating mapping0's own lookup struct (the last of the three) saved a further 192 bytes per stream (mono/stereo/7.1 alike - the term is `O(modes)`, not `O(channels)`), on top of the much larger residue/floor1 savings from the same look-layer-elimination work. `vorbis_dsp_clear` is a single free; allocation failure is one checkable point
3. **Setup heaps** (`vorbis_info`): everything the headers parse into comes from two bump heaps instead of individual allocations. `info_heap` holds `codec_setup` and the mode, mapping, floor, and residue structs; `book_heap` holds the codebook array and its decode tables, allocated through `_ogg_codebook_malloc` with an independent Kconfig placement policy defaulting to prefer-internal-RAM, because the tables are read with random-access patterns on the hot path. The setup size is unknown until the header is parsed, so an allocation bumps the heap's chunk when it fits and otherwise gets its own block of exactly its size; between streams the blocks are merged into one chunk sized to what the stream used (see the reset notes above). The codebook unpack scratch (`vorbis_info::book_scratch`: each book's lengthlist, quantized values, and decode-tree work array) is one buffer that grows as books need and is freed after the codebooks are unpacked. Everything else defaults to prefer-PSRAM (without `CONFIG_SPIRAM`, all pools default to internal-only)

Four related decoder-slimming changes:

- **Right-sized setup structs**: the spec-maximum fixed arrays in the parsed setup structs (`codec_setup_info`'s eight `[64]` mode/map/time/floor/residue tables, `vorbis_info_mapping0`'s channel and coupling arrays, `vorbis_info_residue0`'s stage and book lists) are heap-allocated to the parsed counts, each validated against a compile-time cap equal to the old fixed size. Because the tables no longer carry spec-max slack, the packet-supplied mode index is bounds-checked in `synthesis.c` before use (see `tremor/CHANGES.md`)
- **Comment machinery removed**: the `vorbis_comment` struct, its init/clear/query API, and its per-stream allocations are gone. The decoder validates and skips the comment packet; the wrapper streams the real packet past without buffering (see the state machine above). Comment retrieval is intentionally unsupported
- **Per-channel decode mask**: `vorbis_synthesis_init_ex()` fixes a channel-keep mask before the arena is sized, so when the wrapper's raw channel selection or smart downmix is active, unkept channels skip the half-block iMDCT (the dominant cost), the overlap-tail save (`mdct_shift_right`), and the window/overlap-add reconstruction at readout (`vorbis_synthesis_lapout` rejects a non-kept channel with `OV_EINVAL`). Only their `mdctright` overlap-tail buffer is skipped - their `work` plane is still allocated, since residue decode and coupling write into every channel's plane. Entropy decode and channel coupling still run for all channels (residue bits are interleaved and coupling mixes channel pairs, so neither is skippable), which keeps kept channels bit-exact versus a full decode under raw selection (under a smart downmix the kept planes hold the mix instead). Unkept channels also skip floor-apply, except a smart downmix's weighted sources (see below)
- **Spectral downmix**: with a smart downmix, the keep mask holds only the output planes 0..out-1, and `vorbis_synthesis_set_mix()` stores the weight matrix in the DSP state. `mapping0_inverse` then applies the floor to every source with a nonzero weight (so the LFE skips it), folds the spectra into planes 0..out-1 in place, and runs the iMDCT on those planes only. The iMDCT, windowing and overlap-add are linear and every channel of a packet shares one block size and window, so this matches folding the decoded PCM to within rounding. A 5.1 to stereo decode runs 2 iMDCTs instead of 6 and keeps 2 overlap tails instead of 6

### Bitstream Hardening

The lowmem branch trusts the bitstream in places where a crafted setup packet can smash the stack, overflow, or hang, which would be fatal on a 4-8 KB embedded task stack. The fork (in part porting upstream libvorbis fixes from May 2026):

- Eliminates all setup-path `alloca`s in `vorbis_book_unpack` (the transient `lengthlist` can reach nearly 8 MB from a 24-bit entries field) in favor of one checked heap scratch buffer per setup header (`vorbis_info::book_scratch`), grown when a book needs more and freed after the codebooks are unpacked
- Replaces the decode-path `alloca(4*dim)` vector scratch (up to 256 KB from a crafted `dim`) with a fixed 32-value stack buffer plus checked heap fallback; real encoders emit `dim <= 8`
- NULL-checks every codebook allocation and fails through `vorbis_book_clear`/the header-error path, since a hostile header can legally demand multi-megabyte tables that fail to allocate on embedded targets
- Validates the bitstream up front: `dim < 1` rejected, ordered-codebook length/count plausibility checks, `_make_words` bounds-checked against its work-buffer size, `_book_maptype1_quantvals` saturated against overflow-driven hangs, and floor 0 setup fields range-checked
- Emulates `oggpack_eop()` (which the lowmem codebook code expects from its chained-buffer bitreader) as a `static inline` over the flat-buffer reader's overrun signal (`b->ptr == NULL`); a read landing exactly on the last bit is not flagged as an error, matching upstream semantics

### Undefined-Behavior Cleanups

- Left shifts of negative fixed-point values (well-defined on every supported target, but UB per the C standard and flagged by UBSan) were rewritten as unsigned shifts cast back; the result is bit-identical on two's-complement machines. Fixed in `misc.h` (`MULT31`), `codebook.c`, `floor0.c`, and `floor1.c`
- Bitstream-derived shift counts are bounds-checked before use: dequantization shifts rejected when `|shift| >= 32` (checked once per vector batch, not per vector), `q_pack * dim > 32` rejected at unpack, floor 0 `ampbits` confined to `[1, 31]` at setup, and `vorbis_invsqlook_i` guards its computed exponent shift

### Performance

- **Hoisted dequantization invariants**: upstream lowmem recomputes the add/shift/mask constants for every decoded vector. The fork splits this into `decode_map_ctx_init` (once per `vorbis_book_decodev*` call; also where the shift validation lives) and `decode_map_apply` (the per-vector hot path), with the byte-vs-short branch hoisted out of the inner loop
- **Packed-value residue path** (`codebook.c`): residue books with values packed in the leaf decode in `_add_packed`, one loop that keeps the bit position in a register and adds `add + q*del` straight to the output planes. A 64-entry table per such book (`packed_first`, 256 bytes in the book heap) resolves codewords of up to 6 bits without a tree walk. The last words of a packet, and all other books, use `decode_map_apply`
- **Inlined arena helpers**: block-arena alloc/reset are `static inline` rather than upstream's extern functions

### Portability and Housekeeping

`<math.h>` and float helpers dropped; `ogg/os_types.h`'s legacy-compiler ladder replaced with `<stdint.h>`; `CLIP_TO_15` removed (saturation lives in the wrapper); const-correctness restored on the `LOOKUP_T` tables.

## Xtensa Optimizations

Built on Xtensa targets (ESP32 / ESP32-S2 / ESP32-S3). The assembly paths are guarded by the compiler-defined `#ifdef __XTENSA__`:

- **Funnel-shift bit reads** (`tremor/bitwise.c`, `tremor/codebook.c`): `oggpack_read`, `oggpack_look`, and the residue path's `_packed_look` use two aligned 32-bit loads plus the `SRC` funnel-shift instruction, in `bitwise.c` on the fast path (`endbyte < storage - 7`), replacing upstream's cascading if-chain of byte loads. The `- 7` margin (vs the scalar path's `- 4`) keeps the fast path's read of up to `ptr + 7` within `storage - 1`
- **Saturating clip** (`ogg_vorbis_decoder.cpp`): `clip_to_16()` uses the `clamps` instruction for single-cycle 16-bit saturation

## References

- [Vorbis I Specification](https://xiph.org/vorbis/doc/Vorbis_I_spec.html)
- [Tremor (upstream)](https://gitlab.xiph.org/xiph/tremor)
- [libogg (upstream)](https://gitlab.xiph.org/xiph/ogg)
- [Xtensa ISA Reference](https://www.cadence.com/content/dam/cadence-www/global/en_US/documents/tools/ip/tensilica-ip/isa-summary.pdf)
