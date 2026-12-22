# ESP32 microVorbis Decode Benchmark

Benchmarks Vorbis decoding performance by decoding a 30-second Ogg Vorbis clip in a loop, reporting per-frame timing statistics (min/max/avg/stddev). Demonstrates concurrent decoding with independent decoder instances across up to 4 tasks (1 on the ESP32) pinned to alternating cores.

## Features

- Embedded 30-second test audio clip (public domain):
  - **MUSIC**: Stereo orchestral music, ~128kbit/s (~453KB)
- Per-frame timing with statistical analysis
- Concurrent decoding demonstration with 1, 2, 3, and 4 independent decode tasks (1 on the ESP32)
- Tasks pinned to alternating cores (task 0 on core 0, task 1 on core 1, etc.)
- Pre-configured for maximum performance (240MHz, 400MHz on the P4, PSRAM, integer-only decoding)

## Building and Flashing

### Prerequisites

- ESP-IDF v5.5 or v6.x (CI builds with v5.5 and v6.1)
- ESP32, ESP32-S3, or ESP32-P4 development board with PSRAM

### Build and Flash

The project takes the library from this repository through `EXTRA_COMPONENT_DIRS` in `CMakeLists.txt`. ESP-IDF names a component after its directory, so the repository checkout must be named micro-vorbis, the default git clone name. From this directory, with one build directory per target:

```bash
# ESP32, ESP32-S3 or ESP32-P4
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor

# ESP32-P4 before chip revision 3.0 (v0.x/v1.x, such as the early eval boards)
idf.py -B build/esp32p4_rev1 -DSDKCONFIG=build/esp32p4_rev1/sdkconfig \
    -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.esp32p4_rev1" set-target esp32p4 build
```

ESP-IDF adds the target's `sdkconfig.defaults.<target>` on its own. Each build keeps its `sdkconfig` in its build directory, so targets build side by side; after the first build, `-B` alone finds the right one.

ESP-IDF builds ESP32-P4 images for chip revision 3.1 or later by default, at 400 MHz, and supports older revisions only in separate images: the default build refuses to flash on an older chip ("requires chip revision in range [v3.1 - v3.99]"), and a `_rev1` build refuses to boot on a 3.x one. `esptool.py --port <port> chip_id`, run from the ESP-IDF environment, reports the revision. The `_rev1` build layers `sdkconfig.defaults.esp32p4_rev1` (revisions 0.0-1.99, 360 MHz) on the usual files; ESP-IDF still adds `sdkconfig.defaults.esp32p4` on its own.

### Configuration Options

The default configuration is optimized for maximum performance. To customize, edit `sdkconfig.defaults` (all targets) or `sdkconfig.defaults.<target>`, then delete that target's `build/<target>/sdkconfig` so the next build picks up the change.

The benchmark runs up to 4 concurrent tasks, or 1 on the ESP32. To set a different cap, pass `DECODE_BENCH_MAX_CONCURRENT_TASKS` when configuring:

```bash
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig -DDECODE_BENCH_MAX_CONCURRENT_TASKS=2 set-target esp32s3 build
```

The value stays in that build directory's CMake cache, so later builds there keep it. To return to the default, clear it (or delete the build directory):

```bash
idf.py -B build/esp32s3 -DDECODE_BENCH_MAX_CONCURRENT_TASKS= reconfigure
```

For the full ESP-IDF configuration:

```bash
idf.py -B build/esp32s3 menuconfig
```

Navigate to **Component config, microVorbis Decoder** to adjust:

- Memory preferences (PSRAM vs internal RAM for state/buffers)

## Expected Output

Each iteration tests 1, 2, 3, and 4 concurrent tasks (only 1 on the ESP32). The sample run below is on an ESP32-S3 (240 MHz, octal PSRAM, decoder state in PSRAM). Per-target numbers are in the [Performance Scaling](#performance-scaling) tables.

```text
I (747) DECODE_BENCH: --- VORBIS (Vorbis) - 1 concurrent task ---
I (747) DECODE_BENCH: Task 0 starting VORBIS decode...
I (2647) DECODE_BENCH: Task 0 finished (1894 ms)
I (2647) DECODE_BENCH: Task 0: Frame (us): min=201 max=1537 avg=1324.5 sd=95.5 (n=1415)
I (2647) DECODE_BENCH: Task 0: Total: 1894 ms (setup: 13 ms, decode: 1880 ms), 30.0s audio, RTF: 0.063 (15.8x), decode RTF: 0.063 (16.0x), core 0
I (2667) DECODE_BENCH: Task 0: Decoder footprint: 42348 bytes (internal: 25108, PSRAM: 17240) (arena + PCM buffer)

I (2677) DECODE_BENCH: --- VORBIS (Vorbis) - 2 concurrent tasks ---
I (2677) DECODE_BENCH: Task 0 starting VORBIS decode...
I (2687) DECODE_BENCH: Task 1 starting VORBIS decode...
I (4717) DECODE_BENCH: Task 0 finished (2031 ms)
I (4717) DECODE_BENCH: Task 1 finished (2030 ms)
I (4717) DECODE_BENCH: Task 0: Frame (us): min=211 max=1618 avg=1420.7 sd=113.1 (n=1415)
I (4727) DECODE_BENCH: Task 0: Total: 2031 ms (setup: 14 ms, decode: 2016 ms), 30.0s audio, RTF: 0.068 (14.8x), decode RTF: 0.067 (14.9x), core 0
I (4737) DECODE_BENCH: Task 1: Frame (us): min=200 max=1590 avg=1420.6 sd=115.5 (n=1415)
I (4747) DECODE_BENCH: Task 1: Total: 2030 ms (setup: 14 ms, decode: 2016 ms), 30.0s audio, RTF: 0.068 (14.8x), decode RTF: 0.067 (14.9x), core 1

...

I (14207) DECODE_BENCH: --- Summary ---
I (14207) DECODE_BENCH: VORBIS (Vorbis):
I (14217) DECODE_BENCH:   1 task:     1899 ms
I (14217) DECODE_BENCH:   2 tasks:    2040 ms
I (14217) DECODE_BENCH:   3 tasks:    3931 ms
I (14227) DECODE_BENCH:   4 tasks:    5367 ms
I (14227) DECODE_BENCH: All decodes successful: YES
I (14237) DECODE_BENCH: Free heap: 8717516 bytes
I (14237) DECODE_BENCH: Min free heap ever:     8416488 bytes
I (14247) DECODE_BENCH: Min free internal ever: 99304 bytes
I (14247) DECODE_BENCH: Min free PSRAM ever:    8317184 bytes
```

### Output Fields

- **Frame (us)**: Per-frame decode time statistics (min/max/avg/sd in microseconds, n = frame count)
- **Total**: Wall-clock time to process all audio, split into one-time `setup` (decoder init) and `decode`
- **RTF**: Real-Time Factor (total_time / audio_duration). RTF < 1 means faster than real-time
- **decode RTF**: Same factor with setup time excluded, so it reflects decode speed alone
- **Nx**: How many times faster than real-time playback (1/RTF)
- **Decoder footprint**: Bytes held by the decoder while running (arena + PCM buffer), split by internal RAM vs PSRAM
- **core N**: Which CPU core the task ran on

### Performance Scaling

The benchmark shows how performance scales with concurrent tasks on the dual-core ESP32-S3 (octal PSRAM, 240 MHz), where the numbers below were measured.

**VORBIS (stereo ~128kbit/s)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.9s | 0.063 (15.8x) | Single task on one core |
| 2 | 2.0s | 0.068 (14.8x) | One task per core |
| 3 | 3.9s | 0.130 (7.7x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 5.4s | 0.179 (5.6x) | Two tasks per core |

Each stream decodes on a single thread. A second stream on the other core raises combined throughput to about 30x real-time, but the two cores share one PSRAM bus, so each task slows down under contention.

The dual-core ESP32-P4 (rev < 3.0, hex PSRAM, 360 MHz) scales nearly linearly to two tasks (one per core). Three and four tasks share the two cores, so each takes about twice as long, with little added bus contention. These numbers are from v0.2.2 and do not include the later decoding changes that the ESP32-S3 table does:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.9s | 0.062 (16.1x) | Single task on one core |
| 2 | 1.9s | 0.063 (15.9x) | One task per core, ~32x combined |
| 3 | 3.8s | 0.125 (8.0x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 3.8s | 0.126 (7.9x) | Two tasks per core |

The benchmark stops at one task on the plain ESP32 (quad PSRAM WROVER, 240 MHz; `DECODE_BENCH_MAX_CONCURRENT_TASKS` defaults to 1 when `CONFIG_IDF_TARGET_ESP32` is set), and its `sdkconfig.defaults.esp32` places decoder state and demuxer buffers in internal RAM because PSRAM is much slower on the original ESP32. This number is also from v0.2.2:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 4.7s | 0.156 (6.4x) | Single task, working buffers in internal RAM |

`sdkconfig.defaults.esp32` runs flash at 80 MHz in DIO mode, which ESP-IDF requires before it allows 80 MHz PSRAM (at 40 MHz flash, `CONFIG_SPIRAM_SPEED_80M` silently falls back to 40 MHz). Before using these clocks in an application, note that some ESP32-WROVER-B and -E batches run flash at 80 MHz but PSRAM only at 40 MHz, and fail at boot with "PSRAM chip not found or not supported". Set `CONFIG_SPIRAM_SPEED_40M=y` on those boards.

## Concurrent Decoding

This example runs multiple independent decoder instances in parallel. Each FreeRTOS task:

- Creates its own `OggVorbisDecoder` instance
- Gets its own decoder state, allocated through the component's PSRAM-aware `heap_caps` allocators (placement set by Kconfig, PSRAM by default)
- Is pinned to a specific core (alternating 0, 1, 0, 1)
- Decodes independently without interference

All tasks decode simultaneously with correct results, confirming that separate instances do not interfere. A single instance is still not thread-safe: never share one across tasks. To decode multiple streams at once, give each task its own decoder.

**Memory usage with concurrent tasks:**

- Each task needs its own decoder footprint (~42KB for this clip; varies by file)
- With 4 concurrent tasks: roughly 169KB total
- Plus 32KB FreeRTOS stack per task

## Configuration

The default configuration uses 240MHz and enables PSRAM with `CONFIG_SPIRAM=y` and `CONFIG_SPIRAM_USE_CAPS_ALLOC=y`. The component does not rely on `CONFIG_SPIRAM_USE_MALLOC`: it overrides Tremor's allocation macros with `heap_caps`-based functions and places each allocation by Kconfig preference (decoder state prefers PSRAM, codebook tables prefer internal RAM).

To reduce PSRAM usage or improve performance, adjust memory preferences via menuconfig:

- **Decoder state**: Prefer PSRAM (default with PSRAM enabled), prefer internal, PSRAM only, internal only
- **Ogg decoder buffers**: Prefer PSRAM (default with PSRAM enabled), prefer internal, PSRAM only, internal only
- **Codebook tables**: Prefer internal RAM (default with PSRAM enabled), prefer PSRAM, PSRAM only, internal only. Codebook lookups are random-access in the decode hot path, so moving them to PSRAM frees internal RAM (codebooks are typically 8-25KB per decoder) at a decode-speed cost.

The per-target `sdkconfig.defaults.esp32` overrides the first two to internal RAM (`CONFIG_MICRO_VORBIS_STATE_PREFER_INTERNAL=y`, `CONFIG_MICRO_VORBIS_OGG_DECODER_PREFER_INTERNAL=y`) because PSRAM access is much slower on the original ESP32; codebook tables already default to internal RAM on all targets. The ESP32-S3 keeps the PSRAM default, where the placement penalty is negligible.

## Regenerating Test Audio

The included test audio uses public domain recordings. To regenerate or use different audio:

```bash
# Download source (e.g., from Musopen Collection on Archive.org)
curl -L -o source.flac "https://archive.org/download/MusopenCollectionAsFlac/..."

# Extract 30 seconds and encode to Vorbis
ffmpeg -i source.flac -ss 60 -t 30 -c:a libvorbis -q:a 5 main/clip.ogg
```

`main/CMakeLists.txt` links `main/clip.ogg` into flash with `EMBED_FILES`, so the next build picks up the new clip with no conversion step.

Keep clips ~30 seconds to fit in flash.

**Note**: Vorbis quality is set with `-q:a` (0-10, 3-6 typical for music). Use `-b:a` for constant bitrate encoding.

## Memory Usage

| Type | Size | Notes |
| ---- | ---- | ----- |
| Flash | ~747KB | ~294KB code + 453KB music |
| Task stack | 32KB each | Per FreeRTOS task |
| Decoder footprint | 42,348 bytes per stream (25,108 internal + 17,240 PSRAM) | Measured for this clip (48kHz stereo, ~128kbit/s). Covers Tremor decoder state, codebook tables, Ogg demuxer buffers, and the output PCM buffer. The benchmark logs this per single-task run as "Decoder footprint" |
| Static RAM | ~15.5KB | Global variables |

These bytes are specific to this clip. A different file can need more or less: the figure scales with sample rate, channel count, and the codebooks the encoder used.

With 4 concurrent decode tasks the decoder footprint is roughly 4x the single-stream number, about 169KB total (~100KB internal, ~69KB PSRAM), plus a 32KB stack per task. In this run free internal RAM bottomed out at 99,304 bytes. Decoder allocations land in PSRAM by default through the component's `heap_caps` allocators.

## Troubleshooting

| Problem | Solution |
| ------- | -------- |
| Watchdog timeout | Disable in menuconfig: Component config, ESP System Settings, Task Watchdog |
| Stack overflow | Increase task stack size (32KB default) |
| Allocation failures | Check PSRAM is enabled (`CONFIG_SPIRAM=y`); this example uses `CONFIG_SPIRAM_USE_CAPS_ALLOC=y` so PSRAM is reachable through `heap_caps` |
| Concurrent decode fails | Check each task has sufficient heap for decoder state |

## Technical Details

**Music Audio**: Beethoven Symphony No. 3 "Eroica", Op. 55, Movement I, 30s extract.

- Performer: Czech National Symphony Orchestra
- Source: [Musopen Collection](https://archive.org/details/MusopenCollectionAsFlac) on Archive.org
- License: Public Domain
- Format: Ogg Vorbis 48kHz stereo ~128kbit/s VBR
- Size: 452,876 bytes

**Decoder**: Tremor (integer-only Vorbis decoder from Xiph.Org Foundation)

- Uses fixed-point arithmetic throughout (no floating-point operations)
- Designed for embedded systems without FPU
- Lower memory footprint than reference libvorbis

**Timing**: Uses `esp_timer_get_time()` for microsecond precision. Only measures `decoder.decode()` calls that produce samples.

## Performance Notes

- **Integer-only decoding**: Tremor uses fixed-point math exclusively. No floating-point option available.
- **PSRAM configuration**: The component overrides Tremor's allocation macros (see `src/tremor/custom_allocator.h`) with `heap_caps`-based functions, so memory placement is explicit and set by Kconfig rather than the libc malloc heap. With PSRAM enabled, decoder state defaults to PSRAM; codebook tables, which are hit with random access in the decode hot path, default to faster internal RAM. This example enables PSRAM with `CONFIG_SPIRAM_USE_CAPS_ALLOC=y`, which keeps PSRAM out of the regular malloc heap and reachable only through `heap_caps`.
- **Xtensa optimizations**: Uses funnel-shift bit reads on ESP32/ESP32-S2/ESP32-S3. Enabled automatically on Xtensa targets (compile-time `#ifdef __XTENSA__`).
- **Decoder-only**: Tremor is a decoder library only. No encoder equivalent exists.
