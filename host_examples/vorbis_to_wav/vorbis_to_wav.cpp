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

/* Ogg Vorbis to WAV Converter
 * Converts .ogg files to .wav format using microVorbis
 */

#include "micro_vorbis/ogg_vorbis_decoder.h"
#include "wav_writer.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <vector>

// Smallest --output-frames: the smallest output buffer decode() accepts
constexpr size_t MIN_OUTPUT_FRAMES = 1;
// Largest --output-frames: a packet outputs at most half a long block per channel, and
// the largest legal long block is 8192, so a bigger buffer never helps
constexpr size_t MAX_OUTPUT_FRAMES = 4096;
// Default and largest --chunk-size (input bytes read per chunk)
constexpr size_t DEFAULT_CHUNK_SIZE = 4096;
constexpr size_t MAX_CHUNK_SIZE = size_t{1} << 30;
constexpr int DECIMAL_BASE = 10;

struct Options {
    const char* input_file = nullptr;
    const char* output_file = nullptr;
    size_t output_frames = 0;  // Output buffer size in frames; 0 = max_output_bytes()
    size_t chunk_size = DEFAULT_CHUNK_SIZE;
};

// Vorbis decodes multichannel audio in its own native channel order (Vorbis I
// spec section 4.3.9), which differs from the canonical WAV/SMPTE order for 3
// and 5-8 channels. A plain PCM WAV carries no layout info, so a player would
// have to guess; for >2 channels we instead emit WAVE_FORMAT_EXTENSIBLE with a
// speaker mask, and reorder the interleaved samples into WAV order so the mask
// is actually truthful.
struct ChannelLayout {
    uint32_t mask = 0;               // WAVE_FORMAT_EXTENSIBLE speaker mask (0 => plain PCM)
    std::array<uint8_t, 8> order{};  // WAV output channel i <- Vorbis source order[i]
};

// WAVE_FORMAT_EXTENSIBLE speaker-position bits (Microsoft dwChannelMask).
enum Speaker : uint16_t {
    FL = 0x1,    // front left
    FR = 0x2,    // front right
    FC = 0x4,    // front center
    LFE = 0x8,   // low-frequency effects
    BL = 0x10,   // back left
    BR = 0x20,   // back right
    BC = 0x100,  // back center
    SL = 0x200,  // side left
    SR = 0x400,  // side right
};

static ChannelLayout vorbis_channel_layout(unsigned channels) {
    // `order` maps each WAV output slot (canonical ascending-bit order) back to
    // the index Vorbis placed that speaker at (Vorbis I spec section 4.3.9).
    switch (channels) {
        case 3:  // Vorbis L C R          -> WAV FL FR FC
            return {FL | FR | FC, {0, 2, 1}};
        case 4:  // Vorbis FL FR BL BR    -> WAV FL FR BL BR (already aligned)
            return {FL | FR | BL | BR, {0, 1, 2, 3}};
        case 5:  // Vorbis FL FC FR BL BR -> WAV FL FR FC BL BR
            return {FL | FR | FC | BL | BR, {0, 2, 1, 3, 4}};
        case 6:  // Vorbis FL FC FR BL BR LFE      -> WAV FL FR FC LFE BL BR
            return {FL | FR | FC | LFE | BL | BR, {0, 2, 1, 5, 3, 4}};
        case 7:  // Vorbis FL FC FR SL SR BC LFE   -> WAV FL FR FC LFE BC SL SR
            return {FL | FR | FC | LFE | BC | SL | SR, {0, 2, 1, 6, 5, 3, 4}};
        case 8:  // Vorbis FL FC FR SL SR BL BR LFE -> WAV FL FR FC LFE BL BR SL SR
            return {FL | FR | FC | LFE | BL | BR | SL | SR, {0, 2, 1, 7, 5, 6, 3, 4}};
        default:  // mono/stereo (unambiguous as plain PCM) or undefined layouts
            return {};
    }
}

static void print_usage(const char* program_name) {
    std::cerr << "Usage: " << program_name
              << " [--output-frames <n>] [--chunk-size <bytes>] <input.ogg> <output.wav>\n";
    std::cerr << "\nConverts an Ogg Vorbis file to WAV format.\n";
    std::cerr << "\nOptions:\n";
    std::cerr << "  --output-frames <n>    Output buffer size in frames, " << MIN_OUTPUT_FRAMES
              << " to " << MAX_OUTPUT_FRAMES
              << ". A buffer smaller than a packet's\n"
                 "                         output receives it across several decode() calls.\n"
                 "                         Default: max_output_bytes(), a whole packet.\n";
    std::cerr << "  --chunk-size <bytes>   Input bytes read and fed per chunk, 1 to "
              << MAX_CHUNK_SIZE << ". Default: " << DEFAULT_CHUNK_SIZE << ".\n";
}

/// Parse a decimal count in [min_value, max_value]. Rejects a sign, leading
/// whitespace, trailing characters and overflow: strtoull() alone would turn
/// "-1" into its maximum value.
static bool parse_count(const char* text, size_t min_value, size_t max_value, size_t& value) {
    if (text[0] < '0' || text[0] > '9') {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(text, &end, DECIMAL_BASE);
    if (errno == ERANGE || *end != '\0' || parsed < min_value || parsed > max_value) {
        return false;
    }
    value = static_cast<size_t>(parsed);
    return true;
}

/// Parse the command line. Returns false (after printing why) on a bad argument.
static bool parse_args(int argc, const char* const argv[], Options& options) {
    const char* files[2] = {nullptr, nullptr};
    size_t file_count = 0;
    for (int arg = 1; arg < argc; arg++) {
        const char* name = argv[arg];
        if (std::strncmp(name, "--", 2) != 0) {
            if (file_count == 2) {
                return false;  // Too many file arguments
            }
            files[file_count++] = name;
            continue;
        }
        if (std::strcmp(name, "--output-frames") != 0 && std::strcmp(name, "--chunk-size") != 0) {
            std::cerr << "Error: unknown option " << name << "\n";
            return false;
        }
        if (arg + 1 >= argc) {
            std::cerr << "Error: " << name << " requires a value\n";
            return false;
        }
        const char* text = argv[++arg];
        if (std::strcmp(name, "--output-frames") == 0) {
            if (!parse_count(text, MIN_OUTPUT_FRAMES, MAX_OUTPUT_FRAMES, options.output_frames)) {
                std::cerr << "Error: invalid frame count '" << text << "' (must be "
                          << MIN_OUTPUT_FRAMES << " to " << MAX_OUTPUT_FRAMES << ")\n";
                return false;
            }
        } else if (!parse_count(text, 1, MAX_CHUNK_SIZE, options.chunk_size)) {
            std::cerr << "Error: invalid chunk size '" << text << "' (must be 1 to "
                      << MAX_CHUNK_SIZE << ")\n";
            return false;
        }
    }
    if (file_count != 2) {
        return false;
    }
    options.input_file = files[0];
    options.output_file = files[1];
    return true;
}

static void print_error_description(micro_vorbis::OggVorbisResult result) {
    switch (result) {
        case micro_vorbis::OGG_VORBIS_DECODER_ERROR_INPUT_INVALID:
            std::cerr << " (OGG_VORBIS_DECODER_ERROR_INPUT_INVALID - Invalid Ogg/Vorbis stream)";
            break;
        case micro_vorbis::OGG_VORBIS_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL:
            std::cerr << " (OGG_VORBIS_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL)";
            break;
        case micro_vorbis::OGG_VORBIS_DECODER_ERROR_ALLOCATION_FAILED:
            std::cerr << " (OGG_VORBIS_DECODER_ERROR_ALLOCATION_FAILED - Memory allocation failed)";
            break;
        case micro_vorbis::OGG_VORBIS_DECODER_ERROR_DECODE_FAILED:
            std::cerr << " (OGG_VORBIS_DECODER_ERROR_DECODE_FAILED - Decode failed)";
            break;
        default:
            break;
    }
}

int main(int argc, char* argv[]) {
    try {
        Options options;
        if (!parse_args(argc, argv, options)) {
            print_usage(argv[0]);
            return 1;
        }
        const char* input_file = options.input_file;
        const char* output_file = options.output_file;

        // Open input file
        std::ifstream input(input_file, std::ios::binary);
        if (!input) {
            std::cerr << "Error: Could not open input file: " << input_file << "\n";
            return 1;
        }

        // Create Ogg Vorbis decoder
        micro_vorbis::OggVorbisDecoder decoder;

        // Input buffer - read chunks sequentially, decoder handles buffering internally
        std::vector<uint8_t> input_buffer(options.chunk_size);
        size_t input_len = 0;     // Bytes of the current chunk
        size_t input_offset = 0;  // Bytes of the current chunk already consumed
        bool input_ended = false;

        // Output PCM buffer. No audio is produced until the headers are parsed,
        // so start small and size it once the decoder reports STREAM_INFO_READY
        std::vector<int16_t> pcm_buffer(2048);
        size_t output_bytes = pcm_buffer.size() * sizeof(int16_t);

        std::unique_ptr<WavWriter> wav_writer;
        ChannelLayout layout;                 // resolved once the channel count is known
        std::vector<int16_t> reorder_buffer;  // Vorbis -> WAV channel reordering scratch
        size_t total_packets = 0;
        size_t total_bytes_read = 0;
        size_t total_bytes_consumed = 0;
        size_t decode_calls = 0;

        // Decode until the end of the stream. Once the file is read, keep calling with no
        // new input (a null input with length 0): that drains output still pending from
        // the last packet, which a buffer smaller than a packet's output leaves behind.
        while (true) {
            // Refill once the current chunk is used up
            if (input_offset == input_len && !input_ended) {
                input.read(reinterpret_cast<char*>(input_buffer.data()),
                           static_cast<std::streamsize>(input_buffer.size()));
                input_len = static_cast<size_t>(input.gcount());
                input_offset = 0;
                total_bytes_read += input_len;
                input_ended = (input_len == 0);
            }
            const uint8_t* in =
                input_offset < input_len ? input_buffer.data() + input_offset : nullptr;
            const size_t in_len = input_len - input_offset;

            size_t consumed = 0;
            size_t bytes_written = 0;
            decode_calls++;
            micro_vorbis::OggVorbisResult result =
                decoder.decode(in, in_len, reinterpret_cast<uint8_t*>(pcm_buffer.data()),
                               output_bytes, consumed, bytes_written);

            total_bytes_consumed += consumed;
            input_offset += consumed;

            // All three Vorbis headers parsed; PCM format is now available
            if (result == micro_vorbis::OGG_VORBIS_DECODER_STREAM_INFO_READY) {
                const auto& pcm_format = decoder.get_pcm_format();
                uint32_t sample_rate = pcm_format.sample_rate();
                uint8_t channels = static_cast<uint8_t>(pcm_format.num_channels());

                std::cout << "Vorbis PCM format:\n";
                std::cout << "  Sample rate: " << sample_rate << " Hz\n";
                std::cout << "  Channels: " << static_cast<int>(channels)
                          << (channels == 1   ? " (mono)"
                              : channels == 2 ? " (stereo)"
                                              : "")
                          << "\n";

                // Size the PCM buffer: by default for the worst-case packet of this
                // stream, so each call outputs a whole packet; with --output-frames,
                // that many frames, so packets go out across several calls.
                output_bytes = options.output_frames > 0
                                   ? options.output_frames * channels * sizeof(int16_t)
                                   : pcm_format.max_output_bytes();
                if (options.output_frames > 0) {
                    std::cout << "  Output buffer: " << options.output_frames << " frames\n";
                }
                pcm_buffer.resize(output_bytes / sizeof(int16_t));

                // For >2 channels, emit WAVE_FORMAT_EXTENSIBLE with a speaker
                // mask and reorder samples into WAV order (see helper above).
                layout = vorbis_channel_layout(channels);
                if (layout.mask != 0) {
                    reorder_buffer.resize(pcm_buffer.size());
                }

                // Create WAV writer with decoder's format
                wav_writer = std::make_unique<WavWriter>(output_file, sample_rate, channels, 16,
                                                         layout.mask);

                if (!wav_writer->isOpen()) {
                    std::cerr << "Error: Could not create output file: " << output_file << "\n";
                    return 1;
                }
            }

            // Error checking: result < 0 means error (informational codes are >= 0). Stop
            // here: some errors consume no input, so calling again would only repeat them.
            if (result < 0) {
                std::cerr << "Error at byte position " << total_bytes_consumed << " in file\n";
                std::cerr << "Decode call #" << decode_calls << ", consumed=" << consumed
                          << ", bytes=" << bytes_written << "\n";
                std::cerr << "Error: Decoding failed with error code: " << static_cast<int>(result);
                print_error_description(result);
                std::cerr << "\n";
                return 1;
            }

            // OGG_VORBIS_DECODER_SUCCESS yields audio; bytes_written is the total across
            // all channels. WavWriter wants the per-channel sample count.
            if (bytes_written > 0) {
                // A packet's output is complete once nothing of it is pending
                if (decoder.get_pending_bytes() == 0) {
                    total_packets++;
                }

                // Write decoded samples to WAV file
                if (wav_writer) {
                    const uint32_t channels = decoder.get_pcm_format().num_channels();
                    size_t samples_per_channel = bytes_written / sizeof(int16_t) / channels;

                    const int16_t* out = pcm_buffer.data();
                    if (layout.mask != 0) {
                        // Reorder each interleaved frame from Vorbis channel
                        // order into the canonical WAV order the mask declares.
                        for (size_t frame = 0; frame < samples_per_channel; frame++) {
                            const int16_t* src = pcm_buffer.data() + frame * channels;
                            int16_t* dst = reorder_buffer.data() + frame * channels;
                            for (uint32_t ch = 0; ch < channels; ch++) {
                                dst[ch] = src[layout.order[ch]];
                            }
                        }
                        out = reorder_buffer.data();
                    }

                    if (!wav_writer->writeSamples(out, samples_per_channel)) {
                        std::cerr << "Error: Failed to write samples to WAV file\n";
                        return 1;
                    }
                }
            }

            // Stream fully decoded, and every sample written (nothing is pending)
            if (result == micro_vorbis::OGG_VORBIS_DECODER_END_OF_STREAM) {
                break;
            }

            // NEED_MORE_DATA means nothing is pending. With no input left, the file ended
            // without an end-of-stream page: stop with what was decoded.
            if (result == micro_vorbis::OGG_VORBIS_DECODER_NEED_MORE_DATA && input_ended) {
                break;
            }
            // A call that neither consumed nor wrote anything with input left, and is not
            // the end of the headers, made no progress and would repeat forever
            if (consumed == 0 && bytes_written == 0 && in_len > 0 &&
                result != micro_vorbis::OGG_VORBIS_DECODER_STREAM_INFO_READY) {
                std::cerr << "Error: decoder made no progress at byte position "
                          << total_bytes_consumed << "\n";
                return 1;
            }
        }

        // Clean up
        if (wav_writer) {
            std::cout << "\nConversion complete!\n";
            std::cout << "Total decode() calls: " << decode_calls << "\n";
            std::cout << "Total bytes read from file: " << total_bytes_read << "\n";
            std::cout << "Total bytes consumed by decoder: " << total_bytes_consumed << "\n";
            std::cout << "Average bytes per packet: "
                      << (total_bytes_consumed / (total_packets > 0 ? total_packets : 1)) << "\n";
            std::cout << "Total packets decoded: " << total_packets << "\n";
            std::cout << "Total samples written: " << wav_writer->getSamplesWritten() << "\n";
            std::cout << "Duration: "
                      << (static_cast<double>(wav_writer->getSamplesWritten()) /
                          static_cast<double>(decoder.get_pcm_format().sample_rate()))
                      << " seconds\n";
            std::cout << "Output file: " << output_file << "\n";
        } else {
            std::cerr << "Error: No Vorbis stream found in input file\n";
            return 1;
        }

        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
