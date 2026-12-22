# microVorbis - Embedded Ogg Vorbis Decoder

[![CI](https://github.com/esphome-libs/micro-vorbis/actions/workflows/ci.yml/badge.svg)](https://github.com/esphome-libs/micro-vorbis/actions/workflows/ci.yml)
[![Component Registry](https://components.espressif.com/components/esphome/micro-vorbis/badge.svg)](https://components.espressif.com/components/esphome/micro-vorbis)

An Ogg Vorbis audio decoder optimized for embedded devices. Fixed-point decoder forked from Tremor (libvorbisidec): the `master` tree with the `lowmem` branch's codebook and MDCT subsystems ported in, plus an arena allocator for decode-path allocation. Designed as an ESP-IDF component with PSRAM support and Xtensa assembly optimizations. For internal architecture see [src/README.md](src/README.md); for the fork's changes relative to upstream Tremor see [src/tremor/CHANGES.md](src/tremor/CHANGES.md).

[![A project from the Open Home Foundation](https://www.openhomefoundation.org/badges/ohf-project.png)](https://www.openhomefoundation.org/)

## Features

- **Fixed-point decoding**: Uses a forked Tremor (libvorbisidec); no FPU required
- **Arena allocator**: Single pre-sized arena per decode block eliminates per-frame heap allocations
- **PSRAM support**: Configurable memory placement with automatic fallback
- **Streaming decode**: Minimal internal buffering; reduces per-stream memory footprint
- **Zero-copy Ogg parsing**: Most Ogg packets parsed without copying via [microOggDemuxer](https://github.com/esphome-libs/micro-ogg-demuxer)
- **Channel output**: Smart-downmix to mono or stereo (ITU-R BS.775), or raw per-role selection of up to 8 channels

## Quick Start

### ESP-IDF Component

Requires ESP-IDF v5.0 or later. Add via the ESP Component Registry by listing it in your project's `idf_component.yml`:

```yaml
dependencies:
  esphome/micro-vorbis: "^0.1.0"
```

Then configure via `menuconfig` (Component config, microVorbis Decoder).

### PlatformIO

Add to `platformio.ini`:

```ini
[env:esp32dev]
platform = espressif32
framework = espidf
lib_deps =
    esphome/micro-vorbis
```

### Host Build (Linux/macOS)

```bash
cd host_examples/vorbis_to_wav
cmake -B build && cmake --build build
./build/vorbis_to_wav input.ogg output.wav
```

## Usage Example

### Basic Decoding

```cpp
#include "micro_vorbis/ogg_vorbis_decoder.h"
#include "esp_log.h"

#include <cinttypes>  // PRIu32 for the uint32_t PcmFormat fields

static const char *TAG = "vorbis_example";

void vorbis_decode_example(const uint8_t *ogg_data, size_t ogg_size) {
    micro_vorbis::OggVorbisDecoder decoder;

    int16_t pcm_buffer[4096 * 2];  // Large enough for any stereo stream (see max_output_bytes())

    const uint8_t *input_ptr = ogg_data;
    size_t input_len = ogg_size;

    // Keep calling after the input is used up while output is pending: a file with more
    // than two channels can have packets larger than pcm_buffer, which go out across calls
    while (input_len > 0 || decoder.get_pending_bytes() > 0) {
        size_t bytes_consumed, bytes_written;

        micro_vorbis::OggVorbisResult result = decoder.decode(
            input_ptr, input_len,
            reinterpret_cast<uint8_t*>(pcm_buffer), sizeof(pcm_buffer),
            bytes_consumed, bytes_written
        );

        // result < 0 is an error; result >= 0 is success/informational (see Small Output Buffers)
        if (result < 0) {
            ESP_LOGE(TAG, "Decode error: %d", result);
            break;
        }

        // Process any decoded PCM first (bytes_written is the total across all channels)
        if (bytes_written > 0) {
            const auto& fmt = decoder.get_pcm_format();
            ESP_LOGI(TAG, "Decoded %zu bytes at %" PRIu32 " Hz, %" PRIu32 " channels",
                     bytes_written,
                     fmt.sample_rate(),
                     fmt.num_channels());
            // Send to I2S DAC, save to file, etc.
        }

        // ...then handle end-of-stream
        if (result == micro_vorbis::OGG_VORBIS_DECODER_END_OF_STREAM) {
            break;  // Stream fully decoded
        }

        input_ptr += bytes_consumed;
        input_len -= bytes_consumed;
    }
}
```

See the [decode benchmark example](examples/decode_benchmark) for a complete ESP-IDF example with performance measurements.

### Small Output Buffers

The output buffer may be smaller than a packet's output, down to one frame (`num_channels() * 2` bytes). `decode()` then outputs as many whole frames as fit and returns `OGG_VORBIS_DECODER_SUCCESS`. The following calls output the rest of that packet, consuming no input (`bytes_consumed` is 0), until `get_pending_bytes()` is 0; then decoding continues with the next packet. A call never starts the next packet, so each call that outputs either fills the buffer or finishes the packet. Each packet is decoded once; the later calls only window and overlap-add the next part of it. `OGG_VORBIS_DECODER_NEED_MORE_DATA` and `OGG_VORBIS_DECODER_END_OF_STREAM` are returned only once nothing is pending.

**Drain after the last input.** The last packet's input is consumed by the call that decodes it, so a loop that stops as soon as its input runs out loses whatever part of that packet did not fit. Once all input has been fed, keep calling with no new input (`input_len` 0; `input` may be null) until `decode()` returns `OGG_VORBIS_DECODER_NEED_MORE_DATA` or `OGG_VORBIS_DECODER_END_OF_STREAM`. While input remains, `NEED_MORE_DATA` only means the call produced no audio (a header or a packet that outputs nothing), so keep feeding:

```cpp
// A 256-frame stereo buffer, whatever the stream's block size
int16_t pcm_buffer[256 * 2];

// Feed the input; each call returns at most 256 frames
while (true) {
    size_t bytes_consumed = 0, bytes_written = 0;
    auto result = decoder.decode(input_ptr, input_len,
                                 reinterpret_cast<uint8_t*>(pcm_buffer), sizeof(pcm_buffer),
                                 bytes_consumed, bytes_written);
    input_ptr += bytes_consumed;
    input_len -= bytes_consumed;
    if (result < 0) {
        break;  // handle the error; some errors consume no input, so don't just loop again
    }
    write_pcm(pcm_buffer, bytes_written);
    if (result == micro_vorbis::OGG_VORBIS_DECODER_END_OF_STREAM) {
        break;  // everything decoded and written
    }
    if (result == micro_vorbis::OGG_VORBIS_DECODER_NEED_MORE_DATA && input_len == 0) {
        break;  // all input fed and nothing pending; when streaming, refill and continue
    }
}
```

With a buffer of `get_pcm_format().max_output_bytes()`, nothing is ever pending, and loops written for earlier versions need no change.

### Host Platform Usage

See the [vorbis_to_wav example](host_examples/vorbis_to_wav) for a complete working example that converts Ogg Vorbis files to WAV format.

## API Reference

### `OggVorbisDecoder`

| Method | Description |
| ------ | ----------- |
| `OggVorbisDecoder(uint8_t channels = 0, bool enable_crc = false)` | Smart-downmix decoder. `channels`: 0 = stream default, 1 = mono, 2 = stereo; any other value uses the stream's channel count. |
| `OggVorbisDecoder(const SpeakerRole* roles, uint8_t count, bool enable_crc = false)` | Raw channel-selecting decoder; output channel `i` is fed by the source channel matching `roles[i]`. |
| `OggVorbisResult decode(const uint8_t* input, size_t input_len, uint8_t* output, size_t output_size_bytes, size_t& bytes_consumed, size_t& bytes_written)` | Decode input bytes to interleaved 16-bit PCM; returns an informational code (`>= 0`) or an error (`< 0`). `input` may be null when `input_len` is 0. `output_size_bytes` is at least one frame, recommended `max_output_bytes()`; see [Small Output Buffers](#small-output-buffers). |
| `void reset()` | Reset decoder state for a new stream. Configuration and every reusable buffer are kept (the demuxer buffer, Tremor's block and DSP arenas, and the heaps holding the parsed setup and codebook tables); a buffer is replaced only when a later stream needs a larger one. A stream that fits what is kept makes no setup allocations except a short-lived codebook-unpack scratch, and none at all when the kept DSP arena is big enough to unpack the codebooks in. A setup heap that overflowed is merged into one chunk on the next stream, so a stream decoded repeatedly gets there by its third decode. Codebooks with more than 32 dimensions (no known encoder produces them) also allocate a short-lived vector on every decode call, so `decode()` can still return `ERROR_ALLOCATION_FAILED`. After a stream that failed before audio decoding, or any `ERROR_ALLOCATION_FAILED`, Tremor's memory is freed instead. Destroy the decoder to release all memory. |
| `size_t get_required_output_bytes() const` | Byte count (all channels) of the last audio packet's whole output, the buffer size that takes it in one call; 0 before the first audio packet. |
| `size_t get_pending_bytes() const` | Decoded output not yet written, in bytes (all channels); nonzero only with a buffer smaller than a packet's output. |
| `const PcmFormat& get_pcm_format() const` | Output PCM format (sample rate, channels, bit depth) after `OGG_VORBIS_DECODER_STREAM_INFO_READY`. |

Both constructors defer all allocations to `decode()`. The OggDemuxer buffer is allocated on the first `decode()` call; the Tremor decoder state and codebook tables are allocated as the three header packets are processed, which can span several `decode()` calls when input arrives in small chunks. The smart-downmix constructor folds surround layouts to stereo per ITU-R BS.775: center/surround at -3 dB relative to the fronts, LFE dropped, and the mix normalized so a full-scale fold cannot clip (4.6-9.9 dB of attenuation, depending on the source layout). The raw channel-selecting constructor feeds each output channel unmixed at unity gain; `count` is 1-8 (an invalid count falls back to the stream's channel count), and a role absent from the file's layout emits silence.

Buffer sizing is expressed in bytes, matching the `uint8_t*` output buffer: `output_size_bytes` and `bytes_written` share that unit directly. `bytes_written` is the total across all channels (a stereo block of 1024 frames yields 2048 samples => 4096 bytes). The output buffer must hold at least one frame (`num_channels() * 2` bytes) once decoding begins; a smaller one returns `OGG_VORBIS_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL` and consumes nothing. A buffer of `get_pcm_format().max_output_bytes()` bytes takes every packet's whole output in one call. Use `get_pcm_format().is_valid()` to check whether the format has been parsed.

`OggVorbisDecoder` is not thread-safe. Use each instance from a single task, or add external synchronization.

### `PcmFormat`

Describes the decoder's output (after any downmix or channel selection), available once `decode()` returns `OGG_VORBIS_DECODER_STREAM_INFO_READY` via `decoder.get_pcm_format()`:

| Method | Description |
| ------ | ----------- |
| `bits_per_sample()` | Output bit depth (always 16; Tremor emits 16-bit signed PCM) |
| `bytes_per_sample()` | Output bytes per sample (always 2) |
| `max_output_bytes()` | Output buffer size, in bytes (all channels), that takes any packet's whole output in one `decode()` call; the recommended size |
| `num_channels()` | Output channel count (1 = mono, 2 = stereo, etc.) |
| `sample_rate()` | Sample rate in Hz (e.g., 44100, 48000) |
| `is_valid()` | Whether the format has been parsed |

### `OggVorbisResult`

Non-negative values (>= 0) are success/informational states; negative values are errors. Check `result < 0` to detect errors. One error, `OGG_VORBIS_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL`, is recoverable: pass a buffer of at least one frame and retry.

| Code | Value | Description |
| ---- | ----- | ----------- |
| `OGG_VORBIS_DECODER_SUCCESS` | `0` | Audio was output: a whole packet, or with a smaller buffer, the part that fit. Check `bytes_written` for the byte count. |
| `OGG_VORBIS_DECODER_STREAM_INFO_READY` | `1` | All three Vorbis headers parsed; the PCM format (sample rate, channels) is available. |
| `OGG_VORBIS_DECODER_NEED_MORE_DATA` | `2` | No audio produced this call and none pending; call again with the rest of the input, or more input once it is used up. |
| `OGG_VORBIS_DECODER_END_OF_STREAM` | `3` | Stream fully decoded and output; no more audio. |
| `OGG_VORBIS_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL` | `-1` | Output buffer smaller than one frame (recoverable). Nothing was consumed; retry with a larger buffer. |
| `OGG_VORBIS_DECODER_ERROR_INPUT_INVALID` | `-2` | Invalid Ogg or Vorbis stream structure, or a null `input` with a nonzero `input_len`. |
| `OGG_VORBIS_DECODER_ERROR_ALLOCATION_FAILED` | `-3` | Memory allocation failed. |
| `OGG_VORBIS_DECODER_ERROR_DECODE_FAILED` | `-4` | Vorbis decode failed (corrupted or invalid packet). |

Only `ERROR_OUTPUT_BUFFER_TOO_SMALL` is recoverable in place. After any other error, call `reset()` and feed the stream again from its first page.

## Configuration

```bash
idf.py menuconfig
# Navigate to: Component config, microVorbis Decoder
```

### Memory Placement

Each memory type can be configured independently with four placement options:

- `Prefer PSRAM`: Try PSRAM first, fall back to internal RAM
- `Prefer internal RAM`: Try internal RAM first, fall back to PSRAM
- `PSRAM only`: Strict PSRAM placement, fails if unavailable
- `Internal only`: Strict internal RAM placement, fails if unavailable

| Memory Type | Kconfig Choice | Default | Notes |
| ----------- | -------------- | ------- | ----- |
| `Decoder state` | `MICRO_VORBIS_STATE_MEMORY_PREFERENCE` | Prefer PSRAM | Tremor decoder state and persistent buffers |
| `Demuxer buffers` | `MICRO_VORBIS_OGG_DECODER_MEMORY_PREFERENCE` | Prefer PSRAM | Ogg packet assembly (most packets use zero-copy) |
| `Codebook tables` | `MICRO_VORBIS_CODEBOOK_MEMORY_PREFERENCE` | Prefer internal RAM | Huffman decode trees; random-access in the decode hot path, so internal RAM is recommended |

The defaults above apply when PSRAM is enabled (`CONFIG_SPIRAM=y`). Without PSRAM, the PSRAM-related options are hidden and every choice defaults to `Internal only`.

## Performance

Decoding 48 kHz stereo Ogg Vorbis (~128 kbit/s VBR), single stream:

| Chip | Clock | Working buffers | Wall-clock (30s audio) | Per-task RTF | Throughput |
| ---- | ----- | --------------- | ---------------------- | ------------ | ---------- |
| ESP32 | 240 MHz | Internal RAM | 4.7s | 0.156 | 6.4x real-time |
| ESP32-S3 | 240 MHz | PSRAM | 1.9s | 0.063 | 15.8x real-time |
| ESP32-P4 (rev < 3.0) | 360 MHz | PSRAM | 1.9s | 0.062 | 16.1x real-time |

The ESP32 and ESP32-P4 rows were measured on v0.2.2, before the decoding changes that the ESP32-S3 row includes.

On the original ESP32, PSRAM access is much slower than internal SRAM, so the benchmark places decoder state and demuxer buffers in internal RAM (`CONFIG_MICRO_VORBIS_STATE_PREFER_INTERNAL=y`, `CONFIG_MICRO_VORBIS_OGG_DECODER_PREFER_INTERNAL=y`); the ESP32-S3 and ESP32-P4 leave them in PSRAM (the default) with negligible penalty.

The dual-core ESP32-S3 also scales across concurrent streams, each decoder instance on its own task and core:

| Concurrent tasks | Wall-clock (30s audio) | Per-task RTF | Throughput |
| ---------------- | ---------------------- | ------------ | ---------- |
| 1 | 1.9s | 0.063 | 15.8x real-time |
| 2 (one per core) | 2.0s | 0.068 | 14.8x real-time each |
| 3 | 3.9s | 0.130 | 7.7x real-time |
| 4 | 5.4s | 0.179 | 5.6x real-time |

Each stream decodes on a single thread. Running a second stream on the other core raises combined throughput to about 30x real-time, but the two cores share one PSRAM bus, so each task slows down under contention: two concurrent streams take 2.0s against 1.9s for one. See [examples/decode_benchmark/README.md](examples/decode_benchmark/README.md) for per-frame timing statistics, the test clip details, and instructions for running your own benchmark.

## Memory Usage

Heap use depends heavily on the encoded file: sample rate, channel count, and the codebooks the encoder chose all move it. As a reference point, the 48kHz stereo ~128kbit/s clip in the [benchmark example](examples/decode_benchmark/README.md) draws about 42KB total (roughly 25KB internal RAM and 17KB PSRAM) for decoder state, codebook tables, demuxer buffers, and the output buffer combined. Smaller streams use less. Use PSRAM when internal RAM is insufficient.

| Allocation | Size | Notes |
| ---------- | ---- | ----- |
| `Decoder state` | ~7-51KB | Tremor state: block/setup decode arenas, including the per-channel synthesis buffers (blocksize/2 int32 per source channel, plus blocksize/4 int32 per decoded channel: every channel natively, only the output channels when downmixing, only the distinct source channels selected when selecting). ~6.7KB mono, ~13.1KB 44.1/48kHz stereo, ~51.3KB 7.1; scales with block size and channels |
| `Demuxer buffers` | ~5-10KB typical | Ogg packet assembly (zero-copy when possible); starts at 1KB, grows on demand to a 128KB cap |
| `Codebook tables` | ~8-25KB typical | Compact Huffman decode trees, a 256-byte lookup table per residue value book, and quantized value arrays; scales with codebook complexity. Placed separately via `MICRO_VORBIS_CODEBOOK_MEMORY_PREFERENCE` |
| `Output buffer` | User-provided | Typically 2-8KB for stereo |

## Advanced Features

### Raw Channel Selection

The default constructor smart-downmixes surround streams to mono or stereo per ITU-R BS.775 (center/surround at -3 dB relative to the fronts, LFE dropped, normalized against clipping). To instead route specific source channels to the output unmixed at unity gain, construct the decoder with an array of `SpeakerRole` values, one per output channel:

```cpp
// Extract the unmixed front pair from a surround stream
micro_vorbis::SpeakerRole roles[] = {micro_vorbis::SpeakerRole::FL,
                                     micro_vorbis::SpeakerRole::FR};
micro_vorbis::OggVorbisDecoder decoder(roles, 2);
```

Output channel `i` is fed by the source channel matching `roles[i]`, resolved against the file's Vorbis channel layout; e.g., quad has no center; 7.1 uses the side channels `SL`/`SR`. A role absent from the file's layout emits silence, except that mono sources route all three front roles (`FL`, `FR`, `FC`) to their single channel. The selected count becomes the channel count reported by `get_pcm_format().num_channels()`. Available roles: `FL`, `FR`, `FC`, `LFE`, `RL`, `RR`, `SL`, `SR`, `BC`.

This is useful for sound systems where each device plays one channel of a multichannel stream, or for skipping the downmix when feeding an external mixer.

## Testing

The wrapper is covered by a ctest suite (`tests/`) that decodes oggenc-generated fixtures and checks output against self-consistent references: chunked streaming at adversarial chunk sizes, output across calls with small output buffers, reset, smart-downmix, raw channel selection, error codes, and CRC validation.

```bash
cd tests
cmake -DENABLE_SANITIZERS=ON -B build && cmake --build build
ctest --test-dir build --output-on-failure
```

Fixtures are checked into `tests/data/`; regenerate them with `tests/generate_test_data.sh` (needs ffmpeg and oggenc). The host decoder can also be run directly under AddressSanitizer and UBSan:

```bash
cd host_examples/vorbis_to_wav
cmake -DENABLE_SANITIZERS=ON -B build && cmake --build build
./build/vorbis_to_wav input.ogg output.wav
```

`--output-frames <n>` gives `decode()` an output buffer of `n` frames (1 to 4096) instead of a whole packet's, and `--chunk-size <bytes>` sets how much input each call is fed. `test_partial_output.py` decodes every fixture with a range of both and checks that the WAV files match the whole-buffer decode byte for byte:

```bash
python3 test_partial_output.py --decoder build/vorbis_to_wav
```

Add `-DENABLE_WERROR=ON` to either cmake command to treat warnings as errors (off by default). A libFuzzer harness lives in [tests/fuzz/](tests/fuzz/) for fuzzing the streaming decoder; see its README for build and run instructions.

## Known Limitations

- **No seeking support**: Decoder is designed for streaming, not random access
- **No metadata retrieval**: Vorbis comment tags (title, artist, and similar) are parsed and discarded, not exposed through the API
- **No concatenated streams**: Only the first logical bitstream is decoded; chained Ogg streams (multiple bitstreams in one file) are not supported

## License

- **microVorbis wrapper code** (examples, OggVorbisDecoder, host tools): [Apache License 2.0](LICENSE)
- **Tremor fork** (in `src/tremor/`): BSD-3-Clause license; see [src/tremor/COPYING](src/tremor/COPYING). Modifications relative to upstream are summarized in [src/tremor/CHANGES.md](src/tremor/CHANGES.md).
- See [NOTICE](NOTICE) for third-party attributions and downstream redistribution obligations.

## Links

- [Tremor](https://gitlab.xiph.org/xiph/tremor): Fixed-point Vorbis decoder (libvorbisidec), forked into `src/tremor/` with arena allocator and Xtensa optimizations
- [microOggDemuxer](https://github.com/esphome-libs/micro-ogg-demuxer): Zero-copy Ogg page parser
- [Vorbis Official Site](https://xiph.org/vorbis/)
- [Tremor Documentation](https://wiki.xiph.org/Tremor)
- [Ogg Container Format](https://xiph.org/ogg/)
