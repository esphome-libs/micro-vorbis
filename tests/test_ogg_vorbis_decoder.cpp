// Copyright 2026 Kevin Ahrendt
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/* Unit tests for the OggVorbisDecoder wrapper.
 *
 * These tests target the wrapper's own logic (state machine, streaming
 * buffering, output-buffer recovery, reset, downmix and channel selection),
 * not the Tremor decode math, which is validated separately against ffmpeg.
 * Most tests are self-consistent: the all-at-once, full-buffer, native-channel
 * decode of a fixture serves as the reference the other configurations must
 * match, so intentional decoder changes don't invalidate golden data.
 *
 * Usage: test_ogg_vorbis_decoder <data_dir> [test_name]
 */

#include "micro_vorbis/ogg_vorbis_decoder.h"

// Tremor C API, for checks below the wrapper (vorbis_packet_blocksize)
#include "ivorbiscodec.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

using micro_vorbis::OggVorbisDecoder;
using micro_vorbis::OggVorbisResult;
using micro_vorbis::SpeakerRole;

static std::string g_data_dir;

// Counters for Tremor's own heap calls. tests/CMakeLists.txt builds micro_vorbis with
// MICRO_VORBIS_TEST_ALLOC_HOOKS, which routes Tremor's _ogg_* allocator macros to the
// functions below (src/tremor/custom_allocator.h). The demuxer and wrapper allocate
// elsewhere and are not counted.
static long g_tremor_live = 0;  // Allocations not yet freed
// Allocations made since count_tremor_allocs() started its window and not yet freed
static std::unordered_set<void*> g_tremor_window;
static size_t g_tremor_window_freed = 0;  // Window allocations freed inside the window
// When nonzero, the allocation this many calls from now fails (1 = the next one). With
// g_tremor_fail_one_only clear, so does every one after it until g_tremor_failing is
// cleared (memory ran out); with it set, only that one fails (one request too large
// for a fragmented heap).
static long g_tremor_fail_in = 0;
static bool g_tremor_fail_one_only = false;
static bool g_tremor_failing = false;

static bool tremor_alloc_fails() {
    if (g_tremor_fail_in > 0) {
        g_tremor_fail_in--;
        if (g_tremor_fail_in == 0) {
            if (g_tremor_fail_one_only) {
                return true;
            }
            g_tremor_failing = true;
        }
    }
    return g_tremor_failing;
}

static void note_tremor_alloc(void* p) {
    g_tremor_live++;
    g_tremor_window.insert(p);
}

extern "C" {
void* micro_vorbis_test_malloc(size_t size);
void* micro_vorbis_test_calloc(size_t count, size_t size);
void* micro_vorbis_test_realloc(void* ptr, size_t size);
void micro_vorbis_test_free(void* ptr);

void* micro_vorbis_test_malloc(size_t size) {
    if (tremor_alloc_fails()) {
        return nullptr;
    }
    void* p = std::malloc(size);
    if (p) {
        note_tremor_alloc(p);
    }
    return p;
}

void* micro_vorbis_test_calloc(size_t count, size_t size) {
    if (tremor_alloc_fails()) {
        return nullptr;
    }
    void* p = std::calloc(count, size);
    if (p) {
        note_tremor_alloc(p);
    }
    return p;
}

void* micro_vorbis_test_realloc(void* ptr, size_t size) {
    if (tremor_alloc_fails()) {
        return nullptr;
    }
    void* p = std::realloc(ptr, size);
    if (p && !ptr) {
        note_tremor_alloc(p);
    }
    return p;
}

void micro_vorbis_test_free(void* ptr) {
    if (ptr) {
        g_tremor_live--;
        if (g_tremor_window.erase(ptr) > 0) {
            g_tremor_window_freed++;
        }
    }
    std::free(ptr);
}
}

// Abort the current test on the first failed condition, reporting the line.
#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::printf("    CHECK failed: %s (line %d)\n", #cond, __LINE__); \
            return false;                                                     \
        }                                                                     \
    } while (0)

// Like CHECK(a == b) but reports both operands' values on failure. Use for
// integer comparisons where seeing the actual vs expected number is useful.
#define CHECK_EQ(a, b)                                                  \
    do {                                                                \
        const long long _va = static_cast<long long>(a);                \
        const long long _vb = static_cast<long long>(b);                \
        if (_va != _vb) {                                               \
            std::printf("    CHECK_EQ failed: %s == %s (%lld vs %lld) " \
                        "(line %d)\n",                                  \
                        #a, #b, _va, _vb, __LINE__);                    \
            return false;                                               \
        }                                                               \
    } while (0)

static std::vector<uint8_t> read_file(const std::string& name) {
    std::ifstream f(g_data_dir + "/" + name, std::ios::binary);
    if (!f) {
        std::printf("    cannot open fixture: %s\n", name.c_str());
        return {};
    }
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)),
                                std::istreambuf_iterator<char>());
}

// ============================================================================
// Decode harness
// ============================================================================

struct DecodeOutput {
    std::vector<int16_t> pcm;  // Interleaved samples across all output channels
    uint32_t sample_rate{0};
    uint32_t channels{0};
    bool header_ready{false};
    bool eos{false};
    bool errored{false};
    OggVorbisResult error{micro_vorbis::OGG_VORBIS_DECODER_SUCCESS};
    size_t success_events{0};
    size_t too_small_events{0};
};

// Drive a decoder over `data`, offering at most `chunk` input bytes per call
// (simulating streamed input; the window grows if the decoder makes no
// progress, as a real ring buffer would accumulate). If `tiny_buf_bytes` is
// nonzero, every call after STREAM_INFO_READY is offered that many output bytes,
// so packets go out across several calls. On ERROR_OUTPUT_BUFFER_TOO_SMALL the call
// is retried with the reported required size.
static DecodeOutput decode_stream(OggVorbisDecoder& dec, const uint8_t* data, size_t len,
                                  size_t chunk = SIZE_MAX, size_t tiny_buf_bytes = 0) {
    DecodeOutput out;
    std::vector<int16_t> buf;  // Full-size output buffer (sized after STREAM_INFO_READY)
    size_t off = 0;
    size_t window = chunk;
    bool retry_with_required = false;
    size_t required_bytes = 0;

    // Generous safety bound: chunk=1 feeding needs at least one call per byte.
    size_t max_calls = 64 * (len + 1024);
    for (size_t calls = 0; calls < max_calls; calls++) {
        size_t avail = std::min(window, len - off);
        uint8_t* out_ptr = reinterpret_cast<uint8_t*>(buf.data());
        size_t out_size = buf.size() * sizeof(int16_t);
        if (retry_with_required) {
            out_size = required_bytes;  // Exact byte count reported by the decoder
        } else if (tiny_buf_bytes != 0 && !buf.empty()) {
            out_size = tiny_buf_bytes;
        }

        size_t consumed = 0;
        size_t bytes_written = 0;
        OggVorbisResult result =
            dec.decode(data + off, avail, out_ptr, out_size, consumed, bytes_written);
        off += consumed;
        retry_with_required = false;

        if (result == micro_vorbis::OGG_VORBIS_DECODER_STREAM_INFO_READY) {
            out.header_ready = true;
            const auto& info = dec.get_pcm_format();
            out.sample_rate = info.sample_rate();
            out.channels = info.num_channels();
            buf.resize(info.max_output_bytes() / sizeof(int16_t));
            continue;
        }

        if (result == micro_vorbis::OGG_VORBIS_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL) {
            out.too_small_events++;
            required_bytes = dec.get_required_output_bytes();
            if (required_bytes == 0 || required_bytes > buf.size() * sizeof(int16_t)) {
                // the max_output_bytes() buffer promised this can't happen
                out.errored = true;
                out.error = result;
                return out;
            }
            retry_with_required = true;
            continue;
        }

        if (result < 0) {
            out.errored = true;
            out.error = result;
            return out;
        }

        if (result == micro_vorbis::OGG_VORBIS_DECODER_END_OF_STREAM) {
            out.eos = true;
            return out;
        }

        if (bytes_written > 0) {
            out.success_events++;
            const size_t elems = bytes_written / sizeof(int16_t);
            out.pcm.insert(out.pcm.end(), buf.data(), buf.data() + elems);
        }

        if (consumed == 0 && bytes_written == 0) {
            if (off >= len) {
                return out;  // Input exhausted without an EOS page (truncated stream)
            }
            // No progress on a partial window: offer more input next call.
            window += chunk;
        } else {
            window = chunk;
        }
    }
    out.errored = true;  // Loop bound exhausted: decoder made no progress
    return out;
}

static DecodeOutput decode_file(OggVorbisDecoder& dec, const std::string& name,
                                size_t chunk = SIZE_MAX, size_t tiny_buf_bytes = 0) {
    std::vector<uint8_t> data = read_file(name);
    if (data.empty()) {
        DecodeOutput out;
        out.errored = true;
        return out;
    }
    return decode_stream(dec, data.data(), data.size(), chunk, tiny_buf_bytes);
}

// Reference decode: whole file at once, full buffer, file's native channels.
static DecodeOutput reference_decode(const std::string& name) {
    OggVorbisDecoder dec;
    return decode_file(dec, name);
}

static bool outputs_equal(const DecodeOutput& a, const DecodeOutput& b) {
    return a.sample_rate == b.sample_rate && a.channels == b.channels && a.eos == b.eos &&
           a.pcm == b.pcm;
}

// ============================================================================
// Tests
// ============================================================================

static bool test_pcm_format_contract() {
    OggVorbisDecoder dec;
    const auto& info = dec.get_pcm_format();
    CHECK(!info.is_valid());
    CHECK_EQ(info.sample_rate(), 0);
    CHECK_EQ(info.num_channels(), 0);
    CHECK_EQ(info.max_output_bytes(), 0);
    CHECK_EQ(dec.get_required_output_bytes(), 0);

    DecodeOutput out = decode_file(dec, "stereo_44100.ogg");
    CHECK(!out.errored);
    CHECK(out.header_ready);
    CHECK(out.eos);
    CHECK_EQ(out.sample_rate, 44100);
    CHECK_EQ(out.channels, 2);
    // A packet outputs at most half a long block per channel; the long block is a power of two
    // in the Vorbis I legal range [64, 8192], so frames/channel is a power of two in [32, 4096].
    const uint32_t max_out = info.max_output_bytes();
    CHECK_EQ(max_out % (out.channels * info.bytes_per_sample()), 0);
    const uint32_t frames_per_channel = max_out / (out.channels * info.bytes_per_sample());
    CHECK(frames_per_channel >= 32);
    CHECK(frames_per_channel <= 4096);
    CHECK_EQ((frames_per_channel & (frames_per_channel - 1)), 0);
    CHECK(info.is_valid());
    CHECK_EQ(info.bits_per_sample(), 16);
    CHECK_EQ(info.bytes_per_sample(), 2);
    // ~2 seconds of stereo audio at 44.1 kHz, allow codec delay slack
    CHECK(out.pcm.size() > static_cast<size_t>(2 * 44100));
    return true;
}

static bool test_chunked_invariance() {
    struct Case {
        const char* file;
        size_t chunks[3];
    };
    // chunk=1 only on the smallest file to keep sanitizer runtime reasonable
    const Case cases[] = {
        {"stereo_8000.ogg", {1, 17, 4096}},
        {"stereo_44100.ogg", {17, 509, 4096}},
        {"mono_44100.ogg", {17, 4096, 0}},
        {"surround51_48000.ogg", {17, 4096, 0}},
    };
    for (const Case& c : cases) {
        DecodeOutput ref = reference_decode(c.file);
        CHECK(!ref.errored);
        CHECK(ref.eos);
        CHECK_EQ(ref.too_small_events, 0);  // Full-size buffer must always suffice
        for (size_t chunk : c.chunks) {
            if (chunk == 0) {
                continue;
            }
            OggVorbisDecoder dec;
            DecodeOutput out = decode_file(dec, c.file, chunk);
            if (out.errored || !outputs_equal(ref, out)) {
                std::printf("    mismatch: %s chunk=%zu (errored=%d, ref %zu vs %zu samples)\n",
                            c.file, chunk, out.errored ? 1 : 0, ref.pcm.size(), out.pcm.size());
                return false;
            }
        }
    }
    return true;
}

static bool test_small_output_buffer_recovery() {
    DecodeOutput ref = reference_decode("stereo_44100.ogg");
    CHECK(!ref.errored);

    // Offer every call a 64-byte buffer (16 stereo frames): smaller than any Vorbis
    // packet's output, so every packet goes out across several calls, including the
    // last one on the EOS packet. A buffer of at least one frame never reports TOO_SMALL.
    {
        OggVorbisDecoder dec;
        DecodeOutput out = decode_file(dec, "stereo_44100.ogg", SIZE_MAX, 64);
        CHECK(!out.errored);
        CHECK(out.eos);
        CHECK_EQ(out.too_small_events, 0);
        CHECK(out.success_events > ref.success_events);
        CHECK(outputs_equal(ref, out));
    }

    // Same again with small input chunks: partial output interleaved with
    // incremental input must still reproduce the reference exactly.
    {
        OggVorbisDecoder dec;
        DecodeOutput out = decode_file(dec, "stereo_44100.ogg", 17, 64);
        CHECK(!out.errored);
        CHECK(out.eos);
        CHECK_EQ(out.too_small_events, 0);
        CHECK(outputs_equal(ref, out));
    }
    return true;
}

static bool test_end_of_stream_sticky() {
    std::vector<uint8_t> data = read_file("stereo_8000.ogg");
    CHECK(!data.empty());

    OggVorbisDecoder dec;
    DecodeOutput out = decode_stream(dec, data.data(), data.size());
    CHECK(out.eos);

    // Any further call reports END_OF_STREAM and touches nothing
    std::vector<int16_t> buf(4096);
    for (int i = 0; i < 2; i++) {
        size_t consumed = 1;
        size_t bytes_written = 1;
        OggVorbisResult r =
            dec.decode(data.data(), data.size(), reinterpret_cast<uint8_t*>(buf.data()),
                       buf.size() * sizeof(int16_t), consumed, bytes_written);
        CHECK_EQ(r, micro_vorbis::OGG_VORBIS_DECODER_END_OF_STREAM);
        CHECK_EQ(consumed, 0);
        CHECK_EQ(bytes_written, 0);
    }
    return true;
}

static bool test_reset_reuse() {
    // Decode stream A, reset, decode stream B with different parameters; the
    // result must match a fresh decoder bit for bit.
    DecodeOutput ref_a = reference_decode("stereo_44100.ogg");
    DecodeOutput ref_b = reference_decode("stereo_8000.ogg");
    DecodeOutput ref_c = reference_decode("mono_44100.ogg");
    CHECK(!ref_a.errored);
    CHECK(!ref_b.errored);
    CHECK(!ref_c.errored);

    OggVorbisDecoder dec;
    DecodeOutput a = decode_file(dec, "stereo_44100.ogg");
    CHECK(outputs_equal(ref_a, a));

    dec.reset();
    CHECK(!dec.get_pcm_format().is_valid());
    CHECK_EQ(dec.get_pcm_format().sample_rate(), 0);
    CHECK_EQ(dec.get_required_output_bytes(), 0);

    DecodeOutput b = decode_file(dec, "stereo_8000.ogg");
    CHECK(outputs_equal(ref_b, b));

    dec.reset();
    DecodeOutput c = decode_file(dec, "mono_44100.ogg");
    CHECK(outputs_equal(ref_c, c));

    // Configuration survives reset: a mono-downmixing decoder still downmixes.
    OggVorbisDecoder mono_dec(1);
    DecodeOutput m1 = decode_file(mono_dec, "stereo_44100.ogg");
    mono_dec.reset();
    DecodeOutput m2 = decode_file(mono_dec, "stereo_44100.ogg");
    CHECK(!m1.errored);
    CHECK_EQ(m1.channels, 1);
    CHECK(outputs_equal(m1, m2));
    return true;
}

static bool test_reset_arena_reuse() {
    // reset() keeps Tremor's block and DSP arenas and replaces one only when the next
    // stream needs a larger one. Walk one decoder up and down the fixtures' arena sizes,
    // so streams alternately reuse a larger arena and outgrow a smaller one; each decode
    // must match a fresh decoder bit for bit.
    const char* const files[] = {"mono_44100.ogg", "surround71_48000.ogg", "stereo_8000.ogg",
                                 "quad_44100.ogg", "surround51_48000.ogg", "surround71_48000.ogg",
                                 "mono_44100.ogg"};
    OggVorbisDecoder dec;
    for (const char* file : files) {
        DecodeOutput ref = reference_decode(file);
        CHECK(!ref.errored);
        dec.reset();
        DecodeOutput out = decode_file(dec, file);
        CHECK(outputs_equal(ref, out));
    }

    // A stream abandoned partway through its audio leaves arenas holding stale state;
    // the next stream must not see it.
    {
        std::vector<uint8_t> partial = read_file("surround71_48000.ogg");
        CHECK(partial.size() > 2);
        partial.resize(partial.size() / 2);
        dec.reset();
        DecodeOutput cut = decode_stream(dec, partial.data(), partial.size());
        CHECK(cut.header_ready);
        CHECK(!cut.eos);
        dec.reset();
        DecodeOutput out = decode_file(dec, "surround51_48000.ogg");
        CHECK(outputs_equal(reference_decode("surround51_48000.ogg"), out));
    }

    // Raw channel selection sizes the DSP arena by the kept channels, so a selecting
    // decoder sees different arena sizes for the same files.
    const SpeakerRole roles[] = {SpeakerRole::FL, SpeakerRole::FR};
    OggVorbisDecoder sel(roles, 2);
    for (const char* file : files) {
        OggVorbisDecoder fresh(roles, 2);
        DecodeOutput ref = decode_file(fresh, file);
        CHECK(!ref.errored);
        sel.reset();
        DecodeOutput out = decode_file(sel, file);
        CHECK(outputs_equal(ref, out));
    }
    return true;
}

// Tremor allocations made while decoding `file` from its first page: those still
// live at the end (persistent) and those freed during the decode (transient)
struct TremorAllocs {
    size_t persistent{0};
    size_t transient{0};
};

static TremorAllocs count_tremor_allocs(OggVorbisDecoder& dec, const char* file, bool& ok) {
    g_tremor_window.clear();
    g_tremor_window_freed = 0;
    DecodeOutput out = decode_file(dec, file);
    ok = out.eos && !out.errored;
    TremorAllocs counts;
    counts.persistent = g_tremor_window.size();
    counts.transient = g_tremor_window_freed;
    g_tremor_window.clear();
    return counts;
}

static bool test_reset_arena_allocations() {
    // reset() keeps every reusable Tremor allocation: the block and DSP arenas, the
    // setup, codebook and residue table heaps, and the codebook scratch size. Each grows
    // only when a stream needs more, so once a decoder has seen a set of streams,
    // decoding any of them again allocates nothing that outlives the decode. Its
    // codebooks are unpacked in the kept DSP arena when that is big enough, so then
    // nothing is allocated at all.
    const char* const files[] = {"mono_44100.ogg", "stereo_44100.ogg", "surround51_48000.ogg",
                                 "surround71_48000.ogg", "stereo_8000.ogg"};
    const size_t n = sizeof(files) / sizeof(files[0]);
    bool ok = false;

    // A fresh decoder allocates what each stream needs to keep, plus the scratch
    for (const char* file : files) {
        OggVorbisDecoder dec;
        const TremorAllocs fresh = count_tremor_allocs(dec, file, ok);
        CHECK(ok);
        CHECK(fresh.persistent >= 4);
        CHECK(fresh.transient >= 1);
    }

    const long live_before = g_tremor_live;
    {
        OggVorbisDecoder dec;
        // Two rounds let every kept allocation reach the size the largest stream needs
        // (a heap that outgrew its chunk is merged into one chunk on the next reset())
        for (int round = 0; round < 2; round++) {
            for (const char* file : files) {
                dec.reset();
                count_tremor_allocs(dec, file, ok);
                CHECK(ok);
            }
        }
        // Every stream now fits what is kept, and every stream's codebook scratch fits
        // the kept DSP arena
        for (size_t i = n; i-- > 0;) {
            dec.reset();
            const TremorAllocs warm = count_tremor_allocs(dec, files[i], ok);
            CHECK(ok);
            CHECK_EQ(warm.persistent, 0);
            CHECK_EQ(warm.transient, 0);
        }
        // After reset() only the kept allocations remain: the block and DSP arenas and
        // one chunk each for the setup, codebook and residue table heaps
        dec.reset();
        CHECK_EQ(g_tremor_live, live_before + 5);
    }
    // Destroying the decoder frees everything Tremor allocated, the kept buffers included
    CHECK_EQ(g_tremor_live, live_before);

    // stereo_8000.ogg's codebooks need more scratch than its DSP arena holds, so a
    // repeated decode falls back to one heap scratch, allocated once at the kept size.
    // (Its second decode still merges the setup heaps; the third allocates nothing
    // else.)
    {
        OggVorbisDecoder dec;
        for (int round = 0; round < 2; round++) {
            dec.reset();
            count_tremor_allocs(dec, "stereo_8000.ogg", ok);
            CHECK(ok);
        }
        dec.reset();
        const TremorAllocs warm = count_tremor_allocs(dec, "stereo_8000.ogg", ok);
        CHECK(ok);
        CHECK_EQ(warm.persistent, 0);
        CHECK_EQ(warm.transient, 1);
    }
    CHECK_EQ(g_tremor_live, live_before);
    return true;
}

// Zero the last byte of a stream's setup header (its third packet), so the whole
// header parses (and allocates) and then fails its final framing check. Walks the Ogg
// page lacing; returns false if the packet can't be found.
static bool break_setup_header_end(std::vector<uint8_t>& data) {
    size_t pos = 0;
    int packet = 0;
    while (pos + 27 <= data.size()) {
        const size_t segments = data[pos + 26];
        size_t body = pos + 27 + segments;
        if (body > data.size()) {
            return false;
        }
        for (size_t i = 0; i < segments; i++) {
            const uint8_t lace = data[pos + 27 + i];
            body += lace;
            if (lace < 255) {
                if (packet == 2) {
                    if (body == 0 || body > data.size()) {
                        return false;
                    }
                    data[body - 1] = 0;
                    return true;
                }
                packet++;
            }
        }
        pos = body;
    }
    return false;
}

static bool test_reset_after_failure_releases() {
    // reset() keeps Tremor's buffers only after a stream that reached audio decoding.
    // After one that failed earlier, or any allocation failure, it frees them all, so a
    // bad stream can't size what is kept or leave memory pinned that the next stream
    // needs, and reset() recovers the decoder.
    std::vector<uint8_t> bad = read_file("surround51_48000.ogg");
    CHECK(break_setup_header_end(bad));
    const DecodeOutput ref = reference_decode("stereo_44100.ogg");
    CHECK(!ref.errored);

    const long live_before = g_tremor_live;
    {
        OggVorbisDecoder dec;
        CHECK(outputs_equal(ref, decode_file(dec, "stereo_44100.ogg")));
        dec.reset();
        CHECK(g_tremor_live > live_before);  // a decoded stream's buffers are kept

        // A setup header that fails at its very end, after everything in it parsed
        DecodeOutput out = decode_stream(dec, bad.data(), bad.size());
        CHECK(out.errored);
        CHECK(!out.header_ready);
        dec.reset();
        CHECK_EQ(g_tremor_live, live_before);
        CHECK(outputs_equal(ref, decode_file(dec, "stereo_44100.ogg")));

        // Running out of memory: every Tremor allocation of a stream fails
        dec.reset();
        CHECK(g_tremor_live > live_before);
        g_tremor_fail_in = 1;
        out = decode_file(dec, "stereo_44100.ogg");
        g_tremor_fail_in = 0;
        g_tremor_failing = false;
        CHECK(out.errored);
        dec.reset();
        CHECK_EQ(g_tremor_live, live_before);
        CHECK(outputs_equal(ref, decode_file(dec, "stereo_44100.ogg")));

        // Abandoning a stream partway through its headers is not a failure: nothing
        // kept is freed (the stream may add to what is kept)
        dec.reset();
        const long kept = g_tremor_live;
        std::vector<uint8_t> partial = read_file("stereo_44100.ogg");
        CHECK(partial.size() > 200);
        out = decode_stream(dec, partial.data(), 200);
        CHECK(!out.errored);
        dec.reset();
        CHECK(g_tremor_live >= kept);
    }
    CHECK_EQ(g_tremor_live, live_before);
    return true;
}

static bool test_allocation_failure_sweep() {
    // For every k a stream reaches, fail Tremor's k-th allocation, either alone (one
    // request too large for a fragmented heap) or with every one after it (memory ran
    // out). The decode must either fail cleanly or, where a kept buffer or a fallback
    // absorbed the failure, decode bit-exact. After a failure reset() must free
    // everything, and the decoder must then decode bit-exact again. Covered on a fresh
    // decoder (nothing kept) and on one warmed by stereo_8000.ogg, whose kept arenas the
    // stream outgrows, whose DSP arena is too small to lend as codebook scratch, and
    // whose setup heaps overflowed, so the stream first allocates their merged chunks.
    const char* const file = "stereo_44100.ogg";
    const DecodeOutput ref = reference_decode(file);
    CHECK(!ref.errored);
    size_t total = 0;
    {
        OggVorbisDecoder dec;
        bool ok = false;
        const TremorAllocs counts = count_tremor_allocs(dec, file, ok);
        CHECK(ok);
        total = counts.persistent + counts.transient;
    }

    const long live_before = g_tremor_live;
    for (int one_only = 0; one_only < 2; one_only++) {
        for (int warm = 0; warm < 2; warm++) {
            for (size_t k = 1; k <= total; k++) {
                OggVorbisDecoder dec;
                if (warm) {
                    CHECK(!decode_file(dec, "stereo_8000.ogg").errored);
                    dec.reset();
                }
                g_tremor_fail_in = static_cast<long>(k);
                g_tremor_fail_one_only = one_only != 0;
                const DecodeOutput out = decode_file(dec, file);
                g_tremor_fail_in = 0;
                g_tremor_fail_one_only = false;
                g_tremor_failing = false;
                if (out.errored) {
                    // The warmed stream's first two allocations are its merged setup
                    // chunk (codec_setup) and merged codebook chunk (book_param). When
                    // either alone fails, the heap falls back to separate blocks and
                    // the stream still decodes.
                    if (one_only && warm && k <= 2) {
                        std::printf("    merged chunk %zu failed alone: decode failed\n", k);
                        return false;
                    }
                    dec.reset();
                    if (g_tremor_live != live_before) {
                        std::printf("    one_only %d, warm %d, failing at allocation %zu: "
                                    "%ld allocations kept\n",
                                    one_only, warm, k, g_tremor_live - live_before);
                        return false;
                    }
                } else {
                    CHECK(outputs_equal(ref, out));
                    dec.reset();
                }
                CHECK(outputs_equal(ref, decode_file(dec, file)));
            }
        }
    }
    CHECK_EQ(g_tremor_live, live_before);
    return true;
}

static bool test_residue_tables_optional() {
    // The residue lookup tables are the last thing Tremor allocates for a stream, and
    // decoding itself allocates nothing, so running out of memory at any table must
    // leave a decoder that still decodes bit-exact. wide_vector.ogg has a book of more
    // than 32 values per codeword.
    for (const char* file : {"stereo_44100.ogg", "wide_vector.ogg"}) {
        const DecodeOutput ref = reference_decode(file);
        CHECK(!ref.errored);
        size_t total = 0;
        {
            OggVorbisDecoder dec;
            bool ok = false;
            const TremorAllocs counts = count_tremor_allocs(dec, file, ok);
            CHECK(ok);
            total = counts.persistent + counts.transient;
        }

        // Fail every allocation from the k-th on, from the last one back to the first
        // that decoding needs
        size_t left_out = 0;
        for (size_t k = total; k > 0; k--) {
            OggVorbisDecoder dec;
            g_tremor_fail_in = static_cast<long>(k);
            const DecodeOutput out = decode_file(dec, file);
            g_tremor_fail_in = 0;
            g_tremor_failing = false;
            if (out.errored) {
                break;
            }
            CHECK(outputs_equal(ref, out));
            left_out++;
        }
        // At least one residue value book has a table
        CHECK(left_out > 0);
    }
    return true;
}

static bool test_kept_tables_give_way() {
    // reset() keeps the residue tables for the next stream, but they are optional: when
    // memory runs out while the next stream is set up, Tremor frees them and tries
    // again. So with tables kept, any one failed setup allocation is absorbed.
    const char* const first = "stereo_8000.ogg";
    const char* const second = "stereo_44100.ogg";  // needs more of every kept buffer
    const DecodeOutput ref = reference_decode(second);
    CHECK(!ref.errored);

    // Two decodes leave the tables merged into one kept chunk
    const auto warm = [&](OggVorbisDecoder& dec) {
        for (int i = 0; i < 2; i++) {
            if (decode_file(dec, first).errored) {
                return false;
            }
            dec.reset();
        }
        return true;
    };
    size_t total = 0;
    {
        OggVorbisDecoder dec;
        CHECK(warm(dec));
        bool ok = false;
        const TremorAllocs counts = count_tremor_allocs(dec, second, ok);
        CHECK(ok);
        total = counts.persistent + counts.transient;
    }
    CHECK(total > 0);

    const long live_before = g_tremor_live;
    for (size_t k = 1; k <= total; k++) {
        OggVorbisDecoder dec;
        CHECK(warm(dec));
        g_tremor_fail_in = static_cast<long>(k);
        g_tremor_fail_one_only = true;
        const DecodeOutput out = decode_file(dec, second);
        g_tremor_fail_in = 0;
        g_tremor_fail_one_only = false;
        g_tremor_failing = false;
        CHECK(!out.errored);
        CHECK(outputs_equal(ref, out));
        // The decoder is as good as before, and still settles at no allocations
        for (int i = 0; i < 2; i++) {
            dec.reset();
            CHECK(outputs_equal(ref, decode_file(dec, second)));
        }
        dec.reset();
        bool ok = false;
        const TremorAllocs counts = count_tremor_allocs(dec, second, ok);
        CHECK(ok);
        CHECK_EQ(counts.persistent, 0);
        CHECK_EQ(counts.transient, 0);
    }
    CHECK_EQ(g_tremor_live, live_before);
    return true;
}

static bool test_downmix_mono_from_stereo() {
    DecodeOutput ref = reference_decode("stereo_44100.ogg");
    CHECK(!ref.errored);

    OggVorbisDecoder dec(1);
    DecodeOutput out = decode_file(dec, "stereo_44100.ogg");
    CHECK(!out.errored);
    CHECK(out.eos);
    CHECK_EQ(out.channels, 1);
    CHECK_EQ(out.sample_rate, ref.sample_rate);
    CHECK_EQ(out.pcm.size(), ref.pcm.size() / 2);

    // A stereo source folds to mono as the half-sum of L and R, mixed in the spectral domain at
    // full precision and then rounded once to int16. The reference averages the two rounded native
    // planes (each up to 0.5 LSB off) and rounds the half-sum again, so the two may differ by at
    // most 1 LSB.
    for (size_t i = 0; i < out.pcm.size(); i++) {
        int expected = (ref.pcm[2 * i] + ref.pcm[2 * i + 1] + 1) >> 1;
        if (std::abs(out.pcm[i] - expected) > 1) {
            std::printf("    frame %zu: mono=%d expected~%d (L=%d R=%d)\n", i, out.pcm[i], expected,
                        ref.pcm[2 * i], ref.pcm[2 * i + 1]);
            return false;
        }
    }
    return true;
}

static bool test_upmix_stereo_from_mono() {
    DecodeOutput ref = reference_decode("mono_44100.ogg");
    CHECK(!ref.errored);

    OggVorbisDecoder dec(2);
    DecodeOutput out = decode_file(dec, "mono_44100.ogg");
    CHECK(!out.errored);
    CHECK_EQ(out.channels, 2);
    CHECK_EQ(out.pcm.size(), ref.pcm.size() * 2);

    for (size_t i = 0; i < ref.pcm.size(); i++) {
        // A mono source must be duplicated identically to both channels
        CHECK_EQ(out.pcm[2 * i], out.pcm[2 * i + 1]);
        // The duplicated plane takes the same rounded copy as a native decode,
        // so it is bit-exact.
        if (out.pcm[2 * i] != ref.pcm[i]) {
            std::printf("    frame %zu: L=%d native=%d\n", i, out.pcm[2 * i], ref.pcm[i]);
            return false;
        }
    }
    return true;
}

// Check the smart downmix of every multichannel fixture to out_channels (1 or 2)
// against a fold of the rounded native planes. Per-source-layout weights are in
// the Vorbis I channel order (spec section 4.3.9), restated independently from
// build_spectral_mix(): fronts at unity, center/surrounds at -3 dB, LFE dropped,
// and the whole fold scaled by the ITU-R BS.775 normalization gain
// 1/(row weight sum) so a full-scale mix cannot clip. Mono is the half-sum of the
// stereo pair. Error budget vs the decoder: the rounded int16 native planes are
// each up to 0.5 LSB off, and the gain scales their weighted sum back to at most
// 0.5; the decoder mixes the spectra at full precision and rounds once to int16
// (0.5), plus a negligible Q31 weight-rounding term. That is just over 1 LSB in
// the worst case, so the tolerance is 2.
static bool check_multichannel_fold(int out_channels) {
    constexpr double M = 0.7071067811865476;
    constexpr int TOLERANCE = 2;
    // Fields ordered pointer, 8-byte-aligned arrays, then the 4-byte int to
    // avoid struct padding (the channel count for each row is also noted in the
    // comment above it).
    struct FoldCase {
        const char* file;
        double wl[8];  // Left-output weight per source plane
        double wr[8];  // Right-output weight per source plane
        uint32_t channels;
    };
    const FoldCase cases[] = {
        // 3: L C R
        {"surround30_44100.ogg", {1, M, 0}, {0, M, 1}, 3},
        // 4: FL FR RL RR
        {"quad_44100.ogg", {1, 0, M, 0}, {0, 1, 0, M}, 4},
        // 5: FL C FR RL RR
        {"surround50_44100.ogg", {1, M, 0, M, 0}, {0, M, 1, 0, M}, 5},
        // 6: FL C FR RL RR LFE (LFE dropped)
        {"surround51_48000.ogg", {1, M, 0, M, 0, 0}, {0, M, 1, 0, M, 0}, 6},
        // 6 again, with short blocks and long/short transitions
        {"surround51_transients_48000.ogg", {1, M, 0, M, 0, 0}, {0, M, 1, 0, M, 0}, 6},
        // 7: FL C FR SL SR RC LFE (RC to both sides; LFE dropped)
        {"surround61_48000.ogg", {1, M, 0, M, 0, M, 0}, {0, M, 1, 0, M, M, 0}, 7},
        // 8: FL C FR SL SR RL RR LFE (LFE dropped)
        {"surround71_48000.ogg", {1, M, 0, M, 0, M, 0, 0}, {0, M, 1, 0, M, 0, M, 0}, 8},
    };

    for (const FoldCase& c : cases) {
        DecodeOutput ref = reference_decode(c.file);
        CHECK(!ref.errored);
        CHECK_EQ(ref.channels, c.channels);

        OggVorbisDecoder dec(static_cast<uint8_t>(out_channels));
        DecodeOutput out = decode_file(dec, c.file);
        CHECK(!out.errored);
        CHECK(out.eos);
        CHECK_EQ(out.channels, static_cast<uint32_t>(out_channels));
        size_t frames = ref.pcm.size() / c.channels;
        CHECK_EQ(out.pcm.size(), frames * static_cast<size_t>(out_channels));

        // Normalization gain from the weight row sum (symmetric across L/R).
        double row_sum = 0;
        for (uint32_t ch = 0; ch < c.channels; ch++) {
            row_sum += c.wl[ch];
        }
        const double gain = 1.0 / row_sum;

        for (size_t i = 0; i < frames; i++) {
            const int16_t* f = &ref.pcm[i * c.channels];
            double exp_l = 0;
            double exp_r = 0;
            for (uint32_t ch = 0; ch < c.channels; ch++) {
                exp_l += c.wl[ch] * f[ch];
                exp_r += c.wr[ch] * f[ch];
            }
            exp_l *= gain;
            exp_r *= gain;
            // The unclipped reconstruction is only valid while the fold stays
            // inside int16 range; the normalization gain guarantees that for
            // in-range planes, but keep the guard so a future weight change
            // fails here explicitly, not as a bogus mismatch against the
            // decoder's clipped output.
            CHECK(std::abs(exp_l) < INT16_MAX);
            CHECK(std::abs(exp_r) < INT16_MAX);
            if (out_channels == 1) {
                const double exp_m = (exp_l + exp_r) / 2;
                if (std::abs(out.pcm[i] - exp_m) > TOLERANCE) {
                    std::printf("    %s frame %zu: M=%d expected~%.1f\n", c.file, i, out.pcm[i],
                                exp_m);
                    return false;
                }
            } else if (std::abs(out.pcm[2 * i] - exp_l) > TOLERANCE ||
                       std::abs(out.pcm[2 * i + 1] - exp_r) > TOLERANCE) {
                std::printf("    %s frame %zu: L=%d R=%d expected~(%.1f, %.1f)\n", c.file, i,
                            out.pcm[2 * i], out.pcm[2 * i + 1], exp_l, exp_r);
                return false;
            }
        }
    }
    return true;
}

static bool test_downmix_stereo_from_multichannel() {
    return check_multichannel_fold(2);
}

static bool test_downmix_mono_from_multichannel() {
    return check_multichannel_fold(1);
}

static bool test_selection_planes_bit_exact() {
    DecodeOutput ref = reference_decode("surround51_48000.ogg");
    CHECK(!ref.errored);
    CHECK_EQ(ref.channels, 6);
    size_t frames = ref.pcm.size() / 6;

    // {FL, FR} from 5.1 selects planes 0 and 2 of the Vorbis order (FL C FR RL
    // RR LFE). Both paths use the same rounded copy, and the keep-mask passed
    // to Tremor must not perturb kept planes, so this is bit-exact.
    {
        const SpeakerRole roles[] = {SpeakerRole::FL, SpeakerRole::FR};
        OggVorbisDecoder dec(roles, 2);
        DecodeOutput out = decode_file(dec, "surround51_48000.ogg");
        CHECK(!out.errored);
        CHECK(out.eos);
        CHECK_EQ(out.channels, 2);
        CHECK_EQ(out.pcm.size(), frames * 2);
        for (size_t i = 0; i < frames; i++) {
            if (out.pcm[2 * i] != ref.pcm[6 * i + 0] || out.pcm[2 * i + 1] != ref.pcm[6 * i + 2]) {
                std::printf("    frame %zu: got (%d, %d) want (%d, %d)\n", i, out.pcm[2 * i],
                            out.pcm[2 * i + 1], ref.pcm[6 * i + 0], ref.pcm[6 * i + 2]);
                return false;
            }
        }
    }

    // Single-role selection drops five of six planes via the keep-mask; the
    // surviving center plane must still match the full decode exactly.
    {
        const SpeakerRole roles[] = {SpeakerRole::FC};
        OggVorbisDecoder dec(roles, 1);
        DecodeOutput out = decode_file(dec, "surround51_48000.ogg");
        CHECK(!out.errored);
        CHECK_EQ(out.channels, 1);
        CHECK_EQ(out.pcm.size(), frames);
        for (size_t i = 0; i < frames; i++) {
            if (out.pcm[i] != ref.pcm[6 * i + 1]) {
                std::printf("    frame %zu: got %d want %d\n", i, out.pcm[i], ref.pcm[6 * i + 1]);
                return false;
            }
        }
    }
    return true;
}

static bool test_selection_absent_role_silence() {
    DecodeOutput ref = reference_decode("stereo_44100.ogg");
    CHECK(!ref.errored);
    size_t frames = ref.pcm.size() / 2;

    // BC doesn't exist in a stereo layout: pure silence, but frame count and
    // stream progress must match a normal decode.
    const SpeakerRole roles[] = {SpeakerRole::FL, SpeakerRole::BC};
    OggVorbisDecoder dec(roles, 2);
    DecodeOutput out = decode_file(dec, "stereo_44100.ogg");
    CHECK(!out.errored);
    CHECK(out.eos);
    CHECK_EQ(out.channels, 2);
    CHECK_EQ(out.pcm.size(), frames * 2);
    for (size_t i = 0; i < frames; i++) {
        CHECK_EQ(out.pcm[2 * i], ref.pcm[2 * i]);  // FL passes through bit-exact
        CHECK_EQ(out.pcm[2 * i + 1], 0);           // BC absent: silence
    }
    return true;
}

static bool test_selection_mono_routing() {
    DecodeOutput ref = reference_decode("mono_44100.ogg");
    CHECK(!ref.errored);

    // A mono source routes FL, FR, and FC to its single plane; LFE does not.
    const SpeakerRole roles[] = {SpeakerRole::FL, SpeakerRole::FR, SpeakerRole::FC,
                                 SpeakerRole::LFE};
    OggVorbisDecoder dec(roles, 4);
    DecodeOutput out = decode_file(dec, "mono_44100.ogg");
    CHECK(!out.errored);
    CHECK_EQ(out.channels, 4);
    CHECK_EQ(out.pcm.size(), ref.pcm.size() * 4);
    for (size_t i = 0; i < ref.pcm.size(); i++) {
        CHECK_EQ(out.pcm[4 * i], ref.pcm[i]);
        CHECK_EQ(out.pcm[4 * i + 1], ref.pcm[i]);
        CHECK_EQ(out.pcm[4 * i + 2], ref.pcm[i]);
        CHECK_EQ(out.pcm[4 * i + 3], 0);
    }
    return true;
}

static bool test_selection_invalid_fallback() {
    DecodeOutput ref = reference_decode("stereo_44100.ogg");
    CHECK(!ref.errored);

    // Null roles, zero count, and oversized count all fall back to the file's
    // own channel count, identical to a default-constructed decoder.
    {
        OggVorbisDecoder dec(nullptr, 2);
        DecodeOutput out = decode_file(dec, "stereo_44100.ogg");
        CHECK(outputs_equal(ref, out));
    }
    {
        const SpeakerRole roles[] = {SpeakerRole::FL};
        OggVorbisDecoder dec(roles, 0);
        DecodeOutput out = decode_file(dec, "stereo_44100.ogg");
        CHECK(outputs_equal(ref, out));
    }
    {
        const SpeakerRole roles[9] = {};
        OggVorbisDecoder dec(roles, 9);
        DecodeOutput out = decode_file(dec, "stereo_44100.ogg");
        CHECK(outputs_equal(ref, out));
    }
    // Out-of-range downmix request gets the same fallback
    {
        OggVorbisDecoder dec(5);
        DecodeOutput out = decode_file(dec, "stereo_44100.ogg");
        CHECK(outputs_equal(ref, out));
    }
    return true;
}

static bool test_error_contract() {
    std::vector<uint8_t> data = read_file("stereo_44100.ogg");
    CHECK(!data.empty());
    // Sanity-check the fixture layout the corruptions below rely on:
    // byte 5 = header type (BOS), bytes 6-13 = granule position, byte 26 =
    // segment count (1), byte 28 = packet type 0x01, byte 29 = 'v' of "vorbis".
    // The single-segment first page is a libvorbis encoder artifact, not a
    // spec guarantee; these checks fail loudly if the fixtures are regenerated
    // with an encoder that lays out the first page differently.
    CHECK_EQ(std::memcmp(data.data(), "OggS", 4), 0);
    CHECK_EQ(data[5], 0x02);
    CHECK_EQ(data[26], 0x01);
    CHECK_EQ(data[28], 0x01);
    CHECK_EQ(data[29], 'v');

    size_t consumed = 0;
    size_t bytes_written = 0;
    std::vector<int16_t> buf(4096);

    // Null input is rejected outright
    {
        OggVorbisDecoder dec;
        OggVorbisResult r = dec.decode(nullptr, 16, reinterpret_cast<uint8_t*>(buf.data()),
                                       buf.size() * sizeof(int16_t), consumed, bytes_written);
        CHECK_EQ(r, micro_vorbis::OGG_VORBIS_DECODER_ERROR_INPUT_INVALID);
    }

    // Missing BOS flag on the identification page (spec 4.2.1)
    {
        std::vector<uint8_t> bad = data;
        bad[5] = 0x00;
        OggVorbisDecoder dec;
        DecodeOutput out = decode_stream(dec, bad.data(), bad.size());
        CHECK(out.errored);
        CHECK_EQ(out.error, micro_vorbis::OGG_VORBIS_DECODER_ERROR_INPUT_INVALID);
    }

    // Non-zero granule position on the identification page (spec 4.2.2)
    {
        std::vector<uint8_t> bad = data;
        bad[6] = 0x01;
        OggVorbisDecoder dec;
        DecodeOutput out = decode_stream(dec, bad.data(), bad.size());
        CHECK(out.errored);
        CHECK_EQ(out.error, micro_vorbis::OGG_VORBIS_DECODER_ERROR_INPUT_INVALID);
    }

    // Corrupted "vorbis" magic in the identification packet
    {
        std::vector<uint8_t> bad = data;
        bad[29] = 'x';
        OggVorbisDecoder dec;
        DecodeOutput out = decode_stream(dec, bad.data(), bad.size());
        CHECK(out.errored);
        CHECK_EQ(out.error, micro_vorbis::OGG_VORBIS_DECODER_ERROR_INPUT_INVALID);
    }

    // Once decoding, a null output pointer is invalid and a zero-byte buffer
    // reports TOO_SMALL (per the documented decode() contract)
    {
        OggVorbisDecoder dec;
        size_t off = 0;
        // Run header parsing until STREAM_INFO_READY. is_valid() alone would not
        // prove it: that turns true after the identification header, before
        // the decoder reaches STATE_DECODING, which is the state under test.
        bool header_ready = false;
        for (int i = 0; i < 1000 && !header_ready; i++) {
            OggVorbisResult r = dec.decode(data.data() + off, data.size() - off,
                                           reinterpret_cast<uint8_t*>(buf.data()),
                                           buf.size() * sizeof(int16_t), consumed, bytes_written);
            off += consumed;
            CHECK(r >= 0);
            header_ready = (r == micro_vorbis::OGG_VORBIS_DECODER_STREAM_INFO_READY);
        }
        CHECK(header_ready);

        OggVorbisResult r =
            dec.decode(data.data() + off, data.size() - off, nullptr, 0, consumed, bytes_written);
        CHECK_EQ(r, micro_vorbis::OGG_VORBIS_DECODER_ERROR_INPUT_INVALID);
        CHECK_EQ(consumed, 0);

        r = dec.decode(data.data() + off, data.size() - off, reinterpret_cast<uint8_t*>(buf.data()),
                       0, consumed, bytes_written);
        CHECK_EQ(r, micro_vorbis::OGG_VORBIS_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL);
        CHECK_EQ(consumed, 0);
    }
    return true;
}

static bool test_crc_validation() {
    DecodeOutput ref = reference_decode("stereo_44100.ogg");
    CHECK(!ref.errored);

    // A pristine stream with CRC checking enabled decodes identically
    {
        OggVorbisDecoder dec(0, true);
        DecodeOutput out = decode_file(dec, "stereo_44100.ogg");
        CHECK(outputs_equal(ref, out));
    }

    // A corrupted byte in a later page must fail the page CRC
    {
        std::vector<uint8_t> bad = read_file("stereo_44100.ogg");
        CHECK(bad.size() > 200);
        bad[bad.size() - 100] ^= 0x55;
        OggVorbisDecoder dec(0, true);
        DecodeOutput out = decode_stream(dec, bad.data(), bad.size());
        CHECK(out.errored);
        CHECK(out.error < 0);
    }
    return true;
}

static bool test_corrupt_audio_packet_survives() {
    // With CRC validation off (the default), one bad audio packet must not kill
    // the stream. handle_audio_packet() skips a packet that vorbis_synthesis()
    // rejects (returns NEED_MORE_DATA) and decoding continues to EOS. The fuzz
    // harness covers memory safety on malformed input; this covers the wrapper
    // continuing past the bad packet.
    DecodeOutput ref = reference_decode("stereo_44100.ogg");
    CHECK(!ref.errored);
    CHECK(ref.eos);
    CHECK(!ref.pcm.empty());

    std::vector<uint8_t> bad = read_file("stereo_44100.ogg");
    CHECK(bad.size() > 1024);

    // Walk the Ogg page + segment structure to record the byte offset where each
    // Vorbis packet starts. A packet is a run of segments ending at the first
    // lacing value < 255, and may span pages. Page header layout: "OggS"(4)
    // ver(1) flags(1) granule(8) serial(4) seq(4) crc(4) nsegs(1) lacing(nsegs).
    std::vector<size_t> packet_starts;
    {
        bool in_packet = false;
        for (size_t pos = 0; pos + 27 <= bad.size() && std::memcmp(&bad[pos], "OggS", 4) == 0;) {
            const uint8_t nsegs = bad[pos + 26];
            const size_t seg_table = pos + 27;
            if (seg_table + nsegs > bad.size()) {
                break;
            }
            size_t off = seg_table + nsegs;  // start of this page's body
            for (uint8_t s = 0; s < nsegs; s++) {
                if (!in_packet) {
                    packet_starts.push_back(off);
                    in_packet = true;
                }
                const uint8_t lacing = bad[seg_table + s];
                off += lacing;
                if (lacing < 255) {
                    in_packet = false;  // packet ends on this segment
                }
            }
            pos = off;
        }
    }
    // Packets 0-2 are the id/comment/setup headers; 3+ are audio. Target the
    // audio packet nearest the audio midpoint (not the file midpoint: the header
    // packets sit at the front of the file), so decoded audio sits on both sides.
    CHECK(packet_starts.size() > 3);
    const size_t audio_mid = (packet_starts[3] + bad.size()) / 2;
    size_t target = 0;
    size_t best = SIZE_MAX;
    for (size_t i = 3; i < packet_starts.size(); i++) {
        const size_t s = packet_starts[i];
        const size_t d = (s > audio_mid) ? (s - audio_mid) : (audio_mid - s);
        if (s < bad.size() && d < best) {
            best = d;
            target = s;
        }
    }
    CHECK(target != 0);

    // Flip the low bit of that packet's first byte. Tremor reads bit 0 of an
    // audio packet as 0; setting it to 1 makes vorbis_synthesis() return
    // OV_ENOTAUDIO, so handle_audio_packet() skips the packet (NEED_MORE_DATA).
    // Page framing is untouched, so the demuxer and other packets stay valid.
    bad[target] |= 0x01;

    OggVorbisDecoder dec;  // default: CRC off, so the damage reaches Tremor
    DecodeOutput out = decode_stream(dec, bad.data(), bad.size());

    // The stream survives the bad packet: no fatal error, headers parsed, and
    // the EOS page is still reached.
    CHECK(!out.errored);
    CHECK(out.header_ready);
    CHECK(out.eos);
    CHECK_EQ(out.sample_rate, ref.sample_rate);
    CHECK_EQ(out.channels, ref.channels);

    // Only one packet was dropped, so nearly all of the audio is still produced.
    CHECK(out.pcm.size() >= ref.pcm.size() * 9 / 10);

    // Output before the damaged packet is unchanged. The packet sits near the
    // audio midpoint, so the first quarter of samples predates it even under VBR
    // and must match the reference exactly.
    const size_t prefix = ref.pcm.size() / 4;
    for (size_t i = 0; i < prefix; i++) {
        CHECK_EQ(out.pcm[i], ref.pcm[i]);
    }
    return true;
}

static bool test_out_of_range_mode_rejected() {
    // modes3_badmode.ogg is a hand-crafted fixture: a minimal Vorbis stream
    // (mono, 8 kHz, blocksize 256, floor0 + residue0) with THREE modes -- a
    // non-power-of-two count, so the packet mode field is read with
    // ilog(3) = 2 bits and can encode mode == 3, one past the last valid
    // index. Its first audio packet does exactly that; two valid mode-0
    // packets follow (granulepos 128). codec_setup_info's mode_param table is
    // right-sized to ci->modes, so without the bound in synthesis.c the bad
    // packet is a heap OOB read (regression: setup-struct right-sizing).
    // The guard must reject it as a bad packet and decoding must continue.
    std::vector<uint8_t> data = read_file("modes3_badmode.ogg");
    CHECK(data.size() > 100);

    OggVorbisDecoder dec;
    DecodeOutput out = decode_stream(dec, data.data(), data.size());

    CHECK(!out.errored);
    CHECK(out.header_ready);
    CHECK_EQ(out.sample_rate, 8000);
    CHECK_EQ(out.channels, 1);
    CHECK(out.eos);
    // The two valid packets produce one 256-sample block overlap: 128 samples.
    CHECK_EQ(out.pcm.size(), static_cast<size_t>(128));
    return true;
}

// Splits an Ogg file into its packets. No CRC or serial checks: only for the
// hand-crafted single-stream fixtures.
static std::vector<std::vector<uint8_t>> ogg_packets(const std::vector<uint8_t>& data) {
    std::vector<std::vector<uint8_t>> packets;
    std::vector<uint8_t> cur;
    size_t off = 0;
    while (off + 27 <= data.size() && std::memcmp(&data[off], "OggS", 4) == 0) {
        const size_t nsegs = data[off + 26];
        size_t body = off + 27 + nsegs;
        for (size_t i = 0; i < nsegs && body <= data.size(); i++) {
            const size_t lace = data[off + 27 + i];
            if (body + lace > data.size()) {
                return packets;
            }
            cur.insert(cur.end(), data.begin() + static_cast<long>(body),
                       data.begin() + static_cast<long>(body + lace));
            body += lace;
            if (lace < 255) {
                packets.push_back(cur);
                cur.clear();
            }
        }
        off = body;
    }
    return packets;
}

static bool test_packet_blocksize_mode_width() {
    // vorbis_packet_blocksize must read the packet mode field with
    // ilog(modes - 1) bits (Vorbis I section 4.3.1), the width vorbis_synthesis
    // uses. modes3_badmode.ogg has 3 modes (2-bit field); its first audio
    // packet encodes mode 3, which is out of range, and the next two encode
    // mode 0. Reading 1 bit (floor(log2(modes))) would see mode 1 and accept
    // the bad packet.
    std::vector<uint8_t> data = read_file("modes3_badmode.ogg");
    std::vector<std::vector<uint8_t>> packets = ogg_packets(data);
    CHECK_EQ(packets.size(), 6);

    vorbis_info vi{};
    vorbis_info_init(&vi);
    bool ok = true;
    for (size_t i = 0; i < packets.size() && ok; i++) {
        ogg_packet op{};
        op.packet = packets[i].data();
        op.bytes = static_cast<long>(packets[i].size());
        op.b_o_s = i == 0 ? 1 : 0;
        op.packetno = static_cast<ogg_int64_t>(i);
        if (i < 3) {
            ok = vorbis_synthesis_headerin(&vi, &op) == 0;
            if (i == 2) {
                // A header packet is not audio
                ok = ok && vorbis_packet_blocksize(&vi, &op) == OV_ENOTAUDIO;
            }
            continue;
        }
        const long expected = i == 3 ? OV_EBADPACKET : 256;
        const long got = vorbis_packet_blocksize(&vi, &op);
        if (got != expected) {
            std::printf("    packet %zu: vorbis_packet_blocksize %ld, expected %ld\n", i, got,
                        expected);
            ok = false;
        }
    }
    vorbis_info_clear(&vi);
    CHECK(ok);
    return true;
}

static bool test_zero_lookup_values() {
    // Codebook lookup minimum or delta of exactly 0.0 (a zero-mantissa Vorbis
    // float, which Tremor unpacks with a -9999 exponent). The value is 0 at any
    // scale, so the book must decode, not be refused as an out-of-range shift.
    // Each pair, crafted by craft_zero_lookup.py, decodes the same residue
    // values through a book whose minimum and delta are both nonzero.
    const char* pairs[][2] = {
        {"zero_min_lookup.ogg", "zero_min_lookup_ref.ogg"},
        {"zero_delta_lookup.ogg", "zero_delta_lookup_ref.ogg"},
    };
    for (const auto& pair : pairs) {
        DecodeOutput out = reference_decode(pair[0]);
        DecodeOutput ref = reference_decode(pair[1]);
        CHECK(!out.errored);
        CHECK(!ref.errored);
        CHECK(out.eos);
        CHECK(!out.pcm.empty());
        // A refused book decodes its residue to 0: silence
        int peak = 0;
        for (int16_t s : ref.pcm) {
            peak = std::max(peak, std::abs(static_cast<int>(s)));
        }
        CHECK(peak > 1000);
        CHECK(outputs_equal(out, ref));
    }
    return true;
}

static bool test_wide_lookup_values() {
    // Residue books whose packed values leave little or no room beside them in the
    // decoder's first-level table. craft_wide_lookup.py codes the same values with a
    // narrow book as the reference.
    DecodeOutput ref = reference_decode("wide_lookup_ref.ogg");
    CHECK(!ref.errored);
    int peak = 0;
    for (int16_t s : ref.pcm) {
        peak = std::max(peak, std::abs(static_cast<int>(s)));
    }
    CHECK(peak > 1000);
    for (const char* file : {"wide_lookup.ogg", "wider_lookup.ogg"}) {
        DecodeOutput out = reference_decode(file);
        CHECK(!out.errored);
        CHECK(out.eos);
        CHECK(outputs_equal(out, ref));
    }
    return true;
}

static bool test_wide_vector() {
    // A residue book of 40 values per codeword, which the decoder dequantizes in
    // pieces. craft_wide_vector.py codes the same residue one value at a time as the
    // reference.
    DecodeOutput out = reference_decode("wide_vector.ogg");
    DecodeOutput ref = reference_decode("wide_vector_ref.ogg");
    CHECK(!out.errored);
    CHECK(!ref.errored);
    CHECK(out.eos);
    int peak = 0;
    for (int16_t s : ref.pcm) {
        peak = std::max(peak, std::abs(static_cast<int>(s)));
    }
    CHECK(peak > 1000);
    CHECK(outputs_equal(out, ref));
    return true;
}

// ============================================================================
// Partial output
// ============================================================================

// Decoder configuration for the partial-output tests. OggVorbisDecoder is neither
// copyable nor movable, so each run builds its own from this.
struct DecoderConfig {
    uint8_t channels{0};                // downmix target: 0 = the file's channel count
    const SpeakerRole* roles{nullptr};  // raw channel selection, used when count > 0
    uint8_t count{0};
};

static std::unique_ptr<OggVorbisDecoder> make_decoder(const DecoderConfig& cfg) {
    if (cfg.count > 0) {
        return std::make_unique<OggVorbisDecoder>(cfg.roles, cfg.count);
    }
    return std::make_unique<OggVorbisDecoder>(cfg.channels);
}

// How big an output buffer each call of a partial-output decode is offered
struct PartialPlan {
    size_t frames{1};       // fixed buffer size in frames (unless below_max or vary)
    bool below_max{false};  // one frame less than max_output_bytes(): splits long packets by one
    bool vary{false};       // a different size every call, 1 to max + 8 frames
    bool odd_bytes{true};   // on odd calls, add frame_bytes - 1 bytes that hold no whole frame
    bool null_when_pending{false};  // pass a null input with no bytes while output is pending
};

// Pseudo-random sequence for the varying buffer sizes (deterministic across runs)
static uint32_t next_random(uint32_t& state) {
    state = state * 1664525U + 1013904223U;
    return state >> 8;
}

// Decode `data` offering at most `chunk` input bytes per call and the output sizes of
// `plan`, checking the partial-output contract on every call:
// - every call writes whole frames, never more than the buffer holds, and nothing past it
// - a call with output pending returns SUCCESS, consumes nothing and writes
//   min(pending, room), leaving exactly the rest pending
// - a call that outputs either fills the buffer or finishes the packet, and never
//   writes more than one packet's output (get_required_output_bytes())
// - NEED_MORE_DATA and END_OF_STREAM come only with nothing pending
// After the last input, the loop keeps calling with a null input and no bytes,
// exercising the drain path, until NEED_MORE_DATA or END_OF_STREAM.
static bool decode_partial(OggVorbisDecoder& dec, const std::vector<uint8_t>& data, size_t chunk,
                           const PartialPlan& plan, DecodeOutput& out) {
    std::vector<uint8_t> buf;  // sized after STREAM_INFO_READY
    size_t frame_bytes = 0;
    size_t max_bytes = 0;
    size_t off = 0;
    size_t window = chunk;
    uint32_t rng = 12345;

    const size_t max_calls = 64 * (data.size() + 1024) + size_t{4} * 1024 * 1024;
    for (size_t call = 0; call < max_calls; call++) {
        const size_t pending_before = dec.get_pending_bytes();

        // Input: the next window, or a null input with no bytes once the input is used up
        // (and, if the plan asks, whenever output is pending)
        const uint8_t* in = nullptr;
        size_t in_len = 0;
        if (off < data.size() && (!plan.null_when_pending || pending_before == 0)) {
            in = data.data() + off;
            in_len = std::min(window, data.size() - off);
        }

        // Output: nothing during header parsing, then the plan's size
        uint8_t* out_ptr = nullptr;
        size_t out_size = 0;
        if (frame_bytes != 0) {
            size_t frames = plan.frames;
            if (plan.below_max) {
                frames = max_bytes / frame_bytes - 1;
            } else if (plan.vary) {
                frames = 1 + next_random(rng) % (max_bytes / frame_bytes + 8);
            }
            out_size = frames * frame_bytes;
            if (plan.odd_bytes && (call & 1) != 0) {
                out_size += frame_bytes - 1;
            }
            out_ptr = buf.data();
        }
        // Canary past the output size: catches writes beyond output_size_bytes that
        // bytes_written does not report
        constexpr size_t CANARY_BYTES = 64;
        constexpr uint8_t CANARY_BYTE = 0xA5;
        if (buf.size() < out_size + CANARY_BYTES) {
            buf.resize(out_size + CANARY_BYTES);
            out_ptr = frame_bytes != 0 ? buf.data() : nullptr;
        }
        std::memset(buf.data() + out_size, CANARY_BYTE, CANARY_BYTES);

        size_t consumed = 0;
        size_t written = 0;
        const OggVorbisResult result = dec.decode(in, in_len, out_ptr, out_size, consumed, written);
        off += consumed;
        const size_t pending_after = dec.get_pending_bytes();

        for (size_t i = 0; i < CANARY_BYTES; i++) {
            CHECK_EQ(buf[out_size + i], CANARY_BYTE);
        }
        CHECK(consumed <= in_len);
        CHECK(written <= out_size);
        if (frame_bytes == 0) {
            CHECK_EQ(written, 0);
        } else {
            CHECK_EQ(written % frame_bytes, 0);
        }
        // No buffer below is smaller than one frame
        CHECK(result != micro_vorbis::OGG_VORBIS_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL);

        const size_t room = frame_bytes == 0 ? 0 : (out_size / frame_bytes) * frame_bytes;
        if (pending_before > 0) {
            // Leftovers first: no input read, exactly min(pending, room) written
            CHECK_EQ(result, micro_vorbis::OGG_VORBIS_DECODER_SUCCESS);
            CHECK_EQ(consumed, 0);
            CHECK_EQ(written, std::min(pending_before, room));
            CHECK_EQ(pending_after, pending_before - written);
        } else if (written > 0) {
            // A new packet: its whole output is what was written plus what is pending
            CHECK_EQ(written + pending_after, dec.get_required_output_bytes());
        }
        if (written > 0) {
            const bool filled_or_finished = (written == room) || (pending_after == 0);
            CHECK(filled_or_finished);  // fills the buffer or ends the packet
            CHECK(written <= dec.get_required_output_bytes());
            out.success_events++;
            const int16_t* pcm = reinterpret_cast<const int16_t*>(buf.data());
            const size_t samples = written / sizeof(int16_t);
            out.pcm.insert(out.pcm.end(), pcm, pcm + samples);
        }
        if (result == micro_vorbis::OGG_VORBIS_DECODER_NEED_MORE_DATA ||
            result == micro_vorbis::OGG_VORBIS_DECODER_END_OF_STREAM) {
            CHECK_EQ(pending_after, 0);
            CHECK_EQ(written, 0);
        }

        if (result == micro_vorbis::OGG_VORBIS_DECODER_STREAM_INFO_READY) {
            out.header_ready = true;
            const auto& info = dec.get_pcm_format();
            out.sample_rate = info.sample_rate();
            out.channels = info.num_channels();
            frame_bytes = static_cast<size_t>(info.num_channels()) * info.bytes_per_sample();
            max_bytes = info.max_output_bytes();
            continue;
        }
        if (result < 0) {
            out.errored = true;
            out.error = result;
            return true;
        }
        if (result == micro_vorbis::OGG_VORBIS_DECODER_END_OF_STREAM) {
            out.eos = true;
            return true;
        }
        if (result == micro_vorbis::OGG_VORBIS_DECODER_NEED_MORE_DATA && consumed == 0) {
            if (off >= data.size()) {
                return true;  // Drained, and the input ended without an EOS page
            }
            window += chunk;  // No progress on a partial window: offer more input next call
        } else {
            window = chunk;
        }
    }
    std::printf("    no progress after %zu calls\n", max_calls);
    return false;
}

// Decode `file` with `cfg` and `plan` and compare it with the whole-buffer, all-at-once
// decode of the same configuration, byte for byte
static bool check_partial_matches(const char* file, const DecoderConfig& cfg, size_t chunk,
                                  const PartialPlan& plan, const DecodeOutput& ref) {
    std::vector<uint8_t> data = read_file(file);
    CHECK(!data.empty());
    std::unique_ptr<OggVorbisDecoder> dec = make_decoder(cfg);
    DecodeOutput out;
    if (!decode_partial(*dec, data, chunk, plan, out) || out.errored || !outputs_equal(ref, out)) {
        std::printf("    mismatch: %s channels=%u roles=%u chunk=%zu frames=%zu below_max=%d "
                    "vary=%d (errored=%d, ref %zu vs %zu samples)\n",
                    file, cfg.channels, cfg.count, chunk, plan.frames, plan.below_max ? 1 : 0,
                    plan.vary ? 1 : 0, out.errored ? 1 : 0, ref.pcm.size(), out.pcm.size());
        return false;
    }
    // A buffer smaller than every packet (under 64 frames, the smallest packet's output)
    // splits each packet across calls
    if (plan.frames < 64 && !plan.below_max && !plan.vary) {
        CHECK(out.success_events > ref.success_events);
    }
    return true;
}

static DecodeOutput reference_decode_config(const char* file, const DecoderConfig& cfg) {
    std::unique_ptr<OggVorbisDecoder> dec = make_decoder(cfg);
    return decode_file(*dec, file);
}

// Buffer sizes in frames for the fixed-size runs; 0 stands for one frame less than
// max_output_bytes()
static const size_t PARTIAL_FRAMES[] = {1, 7, 64, 65, 100, 0};

static PartialPlan fixed_plan(size_t frames) {
    PartialPlan plan;
    plan.frames = frames;
    plan.below_max = (frames == 0);
    return plan;
}

static bool test_partial_output_native() {
    struct Case {
        const char* file;
        bool byte_at_a_time;  // 1-byte feeding only on the small files, for sanitizer runtime
    };
    const Case cases[] = {
        {"mono_44100.ogg", true},        {"stereo_8000.ogg", true},
        {"stereo_44100.ogg", false},     {"quad_44100.ogg", false},
        {"surround51_48000.ogg", false}, {"surround71_48000.ogg", false},
        {"transients_44100.ogg", false},
    };
    const DecoderConfig native;
    for (const Case& c : cases) {
        DecodeOutput ref = reference_decode_config(c.file, native);
        CHECK(!ref.errored);
        CHECK(ref.eos);
        for (size_t frames : PARTIAL_FRAMES) {
            const PartialPlan plan = fixed_plan(frames);
            CHECK(check_partial_matches(c.file, native, SIZE_MAX, plan, ref));
            CHECK(check_partial_matches(c.file, native, 37, plan, ref));
            if (c.byte_at_a_time) {
                CHECK(check_partial_matches(c.file, native, 1, plan, ref));
            }
        }
    }
    return true;
}

static bool test_partial_output_varying_buffer() {
    const char* files[] = {"stereo_44100.ogg", "surround51_48000.ogg", "stereo_8000.ogg",
                           "transients_44100.ogg"};
    const DecoderConfig native;
    PartialPlan plan;
    plan.vary = true;
    for (const char* file : files) {
        DecodeOutput ref = reference_decode_config(file, native);
        CHECK(!ref.errored);
        CHECK(check_partial_matches(file, native, SIZE_MAX, plan, ref));
        CHECK(check_partial_matches(file, native, 37, plan, ref));
        // Pending output is drained with a null input even while input remains
        PartialPlan null_plan = plan;
        null_plan.null_when_pending = true;
        CHECK(check_partial_matches(file, native, 37, null_plan, ref));
    }
    CHECK(check_partial_matches("stereo_8000.ogg", native, 1, plan,
                                reference_decode_config("stereo_8000.ogg", native)));
    return true;
}

static bool test_partial_output_downmix_selection() {
    const SpeakerRole fronts[] = {SpeakerRole::FL, SpeakerRole::FR};
    // LFE is present in 5.1 but BC is not: one channel copies a plane, one is silence
    const SpeakerRole lfe_bc[] = {SpeakerRole::LFE, SpeakerRole::BC, SpeakerRole::FC};
    struct Case {
        const char* file{nullptr};
        DecoderConfig cfg;
    };
    const Case cases[] = {
        {"surround51_48000.ogg", {1, nullptr, 0}},  // downmix to mono
        {"surround71_48000.ogg", {2, nullptr, 0}},  // downmix to stereo
        {"stereo_44100.ogg", {1, nullptr, 0}},      // stereo to mono
        {"mono_44100.ogg", {2, nullptr, 0}},        // mono to stereo
        {"transients_44100.ogg", {1, nullptr, 0}},  // short blocks and transitions, to mono
        {"surround51_transients_48000.ogg", {2, nullptr, 0}},  // 5.1 short blocks, to stereo
        {"surround51_48000.ogg", {0, fronts, 2}},              // role selection
        {"surround51_48000.ogg", {0, lfe_bc, 3}},              // role selection with an absent role
    };
    for (const Case& c : cases) {
        DecodeOutput ref = reference_decode_config(c.file, c.cfg);
        CHECK(!ref.errored);
        CHECK(ref.eos);
        for (size_t frames : PARTIAL_FRAMES) {
            CHECK(check_partial_matches(c.file, c.cfg, SIZE_MAX, fixed_plan(frames), ref));
        }
        CHECK(check_partial_matches(c.file, c.cfg, 37, fixed_plan(7), ref));
        PartialPlan vary;
        vary.vary = true;
        CHECK(check_partial_matches(c.file, c.cfg, 37, vary, ref));
    }
    return true;
}

// Last granule position in an Ogg file: the stream's length in frames when it starts at 0
static int64_t last_granule(const std::vector<uint8_t>& data) {
    int64_t granule = -1;
    size_t off = 0;
    while (off + 27 <= data.size() && std::memcmp(data.data() + off, "OggS", 4) == 0) {
        int64_t g = 0;
        std::memcpy(&g, data.data() + off + 6, sizeof(g));  // little-endian hosts only
        granule = g;
        const size_t segments = data[off + 26];
        size_t body = 0;
        for (size_t i = 0; i < segments && off + 27 + i < data.size(); i++) {
            body += data[off + 27 + i];
        }
        off += 27 + segments + body;
    }
    return granule;
}

static bool test_partial_output_trimmed_streams() {
    // stereo_44100.ogg's EOS granule cuts its last packet short (end trim).
    // start_trim_44100.ogg (craft_start_trim.py) is the same stream with its first audio
    // page's granule lowered by 300, so Tremor also trims the front of that page's last
    // packet and its output starts partway into the packet.
    const DecoderConfig native;
    DecodeOutput plain = reference_decode_config("stereo_44100.ogg", native);
    DecodeOutput trimmed = reference_decode_config("start_trim_44100.ogg", native);
    CHECK(!plain.errored);
    CHECK(!trimmed.errored);

    // The end trim makes the output exactly the EOS granule long
    std::vector<uint8_t> data = read_file("stereo_44100.ogg");
    CHECK_EQ(plain.pcm.size() / plain.channels, last_granule(data));
    // The start trim removes 300 frames, and the end trim is 300 frames shorter to match
    CHECK_EQ(trimmed.pcm.size(), plain.pcm.size());
    CHECK(trimmed.pcm != plain.pcm);

    for (const char* file : {"stereo_44100.ogg", "start_trim_44100.ogg"}) {
        const DecodeOutput& ref = (std::strcmp(file, "stereo_44100.ogg") == 0) ? plain : trimmed;
        for (size_t frames : PARTIAL_FRAMES) {
            CHECK(check_partial_matches(file, native, SIZE_MAX, fixed_plan(frames), ref));
            CHECK(check_partial_matches(file, native, 37, fixed_plan(frames), ref));
        }
        PartialPlan vary;
        vary.vary = true;
        CHECK(check_partial_matches(file, native, 37, vary, ref));
    }
    return true;
}

// Feed `data` with a `frames`-frame buffer until some output is pending, then return.
// off is advanced past the consumed input.
static bool decode_until_pending(OggVorbisDecoder& dec, const std::vector<uint8_t>& data,
                                 size_t frames, size_t& off, std::vector<uint8_t>& buf) {
    for (int i = 0; i < 100000; i++) {
        const auto& info = dec.get_pcm_format();
        const size_t size = info.is_valid() ? frames * info.num_channels() * 2 : 0;
        buf.resize(std::max<size_t>(buf.size(), size));
        size_t consumed = 0;
        size_t written = 0;
        OggVorbisResult r = dec.decode(data.data() + off, data.size() - off,
                                       size ? buf.data() : nullptr, size, consumed, written);
        off += consumed;
        CHECK(r >= 0);
        CHECK(r != micro_vorbis::OGG_VORBIS_DECODER_END_OF_STREAM);
        if (dec.get_pending_bytes() > 0) {
            return true;
        }
    }
    return false;
}

static bool test_partial_output_reset_pending() {
    const DecodeOutput ref = reference_decode("stereo_44100.ogg");
    const DecodeOutput ref_mono = reference_decode("mono_44100.ogg");
    CHECK(!ref.errored);
    CHECK(!ref_mono.errored);
    std::vector<uint8_t> data = read_file("stereo_44100.ogg");
    CHECK(!data.empty());

    OggVorbisDecoder dec;
    CHECK_EQ(dec.get_pending_bytes(), 0);
    std::vector<uint8_t> buf;
    size_t off = 0;
    CHECK(decode_until_pending(dec, data, 7, off, buf));
    CHECK(dec.get_pending_bytes() > 0);
    CHECK_EQ(dec.get_pending_bytes() % 4, 0);

    // reset() drops the pending output: nothing is reported or written afterwards
    dec.reset();
    CHECK_EQ(dec.get_pending_bytes(), 0);
    CHECK_EQ(dec.get_required_output_bytes(), 0);

    // The same decoder then decodes a different stream from its start, exactly
    DecodeOutput mono = decode_file(dec, "mono_44100.ogg");
    CHECK(outputs_equal(ref_mono, mono));

    // ...and, after another reset with output pending, the first stream again with a
    // small buffer
    dec.reset();
    off = 0;
    CHECK(decode_until_pending(dec, data, 65, off, buf));
    dec.reset();
    CHECK_EQ(dec.get_pending_bytes(), 0);
    DecodeOutput again;
    CHECK(decode_partial(dec, data, 37, fixed_plan(65), again));
    CHECK(outputs_equal(ref, again));
    return true;
}

static bool test_partial_output_buffer_under_one_frame() {
    std::vector<uint8_t> data = read_file("stereo_44100.ogg");
    CHECK(!data.empty());
    OggVorbisDecoder dec;
    std::vector<uint8_t> buf(16384);
    size_t off = 0;
    size_t consumed = 0;
    size_t written = 0;

    // Run the headers, then offer 3 bytes, less than one stereo frame (4 bytes): TOO_SMALL
    // before any input is read, whether or not output is pending
    OggVorbisResult r = micro_vorbis::OGG_VORBIS_DECODER_NEED_MORE_DATA;
    for (int i = 0; i < 1000 && r != micro_vorbis::OGG_VORBIS_DECODER_STREAM_INFO_READY; i++) {
        r = dec.decode(data.data() + off, data.size() - off, nullptr, 0, consumed, written);
        off += consumed;
        CHECK(r >= 0);
    }
    CHECK_EQ(r, micro_vorbis::OGG_VORBIS_DECODER_STREAM_INFO_READY);
    for (int pass = 0; pass < 2; pass++) {
        const size_t pending = dec.get_pending_bytes();
        CHECK_EQ(pending > 0, pass == 1);
        consumed = 99;
        written = 99;
        r = dec.decode(data.data() + off, data.size() - off, buf.data(), 3, consumed, written);
        CHECK_EQ(r, micro_vorbis::OGG_VORBIS_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL);
        CHECK_EQ(consumed, 0);
        CHECK_EQ(written, 0);
        CHECK_EQ(dec.get_pending_bytes(), pending);

        // A null input with bytes is rejected and changes nothing either
        r = dec.decode(nullptr, 16, buf.data(), buf.size(), consumed, written);
        CHECK_EQ(r, micro_vorbis::OGG_VORBIS_DECODER_ERROR_INPUT_INVALID);
        CHECK_EQ(consumed, 0);
        CHECK_EQ(written, 0);
        CHECK_EQ(dec.get_pending_bytes(), pending);

        if (pass == 0) {
            CHECK(decode_until_pending(dec, data, 1, off, buf));
        }
    }

    // Exactly one frame is enough
    const size_t pending = dec.get_pending_bytes();
    r = dec.decode(nullptr, 0, buf.data(), 4, consumed, written);
    CHECK_EQ(r, micro_vorbis::OGG_VORBIS_DECODER_SUCCESS);
    CHECK_EQ(written, 4);
    CHECK_EQ(dec.get_pending_bytes(), pending - 4);

    // Before the headers, a null input with no bytes is valid and needs more data
    OggVorbisDecoder fresh;
    r = fresh.decode(nullptr, 0, nullptr, 0, consumed, written);
    CHECK_EQ(r, micro_vorbis::OGG_VORBIS_DECODER_NEED_MORE_DATA);
    CHECK_EQ(consumed, 0);
    return true;
}

// ============================================================================
// Runner
// ============================================================================

struct TestCase {
    const char* name;
    bool (*fn)();
};

static const TestCase TESTS[] = {
    {"pcm_format_contract", test_pcm_format_contract},
    {"chunked_invariance", test_chunked_invariance},
    {"small_output_buffer_recovery", test_small_output_buffer_recovery},
    {"end_of_stream_sticky", test_end_of_stream_sticky},
    {"reset_reuse", test_reset_reuse},
    {"reset_arena_reuse", test_reset_arena_reuse},
    {"reset_arena_allocations", test_reset_arena_allocations},
    {"reset_after_failure_releases", test_reset_after_failure_releases},
    {"allocation_failure_sweep", test_allocation_failure_sweep},
    {"residue_tables_optional", test_residue_tables_optional},
    {"kept_tables_give_way", test_kept_tables_give_way},
    {"downmix_mono_from_stereo", test_downmix_mono_from_stereo},
    {"upmix_stereo_from_mono", test_upmix_stereo_from_mono},
    {"downmix_stereo_from_multichannel", test_downmix_stereo_from_multichannel},
    {"downmix_mono_from_multichannel", test_downmix_mono_from_multichannel},
    {"selection_planes_bit_exact", test_selection_planes_bit_exact},
    {"selection_absent_role_silence", test_selection_absent_role_silence},
    {"selection_mono_routing", test_selection_mono_routing},
    {"selection_invalid_fallback", test_selection_invalid_fallback},
    {"error_contract", test_error_contract},
    {"crc_validation", test_crc_validation},
    {"corrupt_audio_packet_survives", test_corrupt_audio_packet_survives},
    {"out_of_range_mode_rejected", test_out_of_range_mode_rejected},
    {"packet_blocksize_mode_width", test_packet_blocksize_mode_width},
    {"zero_lookup_values", test_zero_lookup_values},
    {"wide_lookup_values", test_wide_lookup_values},
    {"wide_vector", test_wide_vector},
    {"partial_output_native", test_partial_output_native},
    {"partial_output_varying_buffer", test_partial_output_varying_buffer},
    {"partial_output_downmix_selection", test_partial_output_downmix_selection},
    {"partial_output_trimmed_streams", test_partial_output_trimmed_streams},
    {"partial_output_reset_pending", test_partial_output_reset_pending},
    {"partial_output_buffer_under_one_frame", test_partial_output_buffer_under_one_frame},
};

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <data_dir> [test_name]\n", argv[0]);
        return 2;
    }
    g_data_dir = argv[1];
    const char* filter = (argc > 2) ? argv[2] : nullptr;

    int ran = 0;
    int failed = 0;
    for (const TestCase& t : TESTS) {
        if (filter && std::strcmp(filter, t.name) != 0) {
            continue;
        }
        ran++;
        std::printf("[ RUN  ] %s\n", t.name);
        bool ok = t.fn();
        std::printf("[ %s ] %s\n", ok ? "PASS" : "FAIL", t.name);
        if (!ok) {
            failed++;
        }
    }
    if (ran == 0) {
        std::fprintf(stderr, "no test matches '%s'\n", filter);
        return 2;
    }
    std::printf("%d/%d tests passed\n", ran - failed, ran);
    return failed == 0 ? 0 : 1;
}
