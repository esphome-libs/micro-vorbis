#!/usr/bin/env python3
"""Generate tests/data/start_trim_44100.ogg (see test_partial_output_trimmed_streams).

Copies stereo_44100.ogg and lowers the granule position of its first audio page
by TRIM samples, then recomputes that page's CRC. The page then claims fewer
samples than its packets decode to, so Tremor's vorbis_synthesis_blockin trims
the excess off the front of that page's last packet (out_begin += TRIM): its
output starts partway into the packet. The EOS page still trims the end. No
encoder writes this from a plain WAV, so generate_test_data.sh cannot make it.

Usage: python3 craft_start_trim.py [input.ogg] [output.ogg]
       (default: data/stereo_44100.ogg -> data/start_trim_44100.ogg)"""
import os
import struct
import sys

# Fewer samples than any packet of the source outputs, so the trim leaves the
# packet's readout window open partway in rather than empty
TRIM = 300


def ogg_crc(data):
    # Ogg CRC-32: polynomial 0x04c11db7, MSB-first, initial value 0, no final XOR
    crc = 0
    for byte in data:
        crc ^= byte << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) if crc & 0x80000000 else (crc << 1)
            crc &= 0xFFFFFFFF
    return crc


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    src = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "data", "stereo_44100.ogg")
    dst = sys.argv[2] if len(sys.argv) > 2 else os.path.join(here, "data", "start_trim_44100.ogg")
    data = bytearray(open(src, "rb").read())

    offset = 0
    while offset < len(data):
        if data[offset:offset + 4] != b"OggS":
            sys.exit("not an Ogg page at offset %d" % offset)
        granule = struct.unpack_from("<q", data, offset + 6)[0]
        segments = data[offset + 26]
        page_len = 27 + segments + sum(data[offset + 27:offset + 27 + segments])
        # Header pages have granule 0; the first page with a positive one is audio
        if granule > 0:
            if granule <= TRIM:
                sys.exit("first audio page granule %d is too small to trim" % granule)
            struct.pack_into("<q", data, offset + 6, granule - TRIM)
            struct.pack_into("<I", data, offset + 22, 0)
            struct.pack_into("<I", data, offset + 22, ogg_crc(data[offset:offset + page_len]))
            open(dst, "wb").write(data)
            print("%s: first audio page granule %d -> %d" % (dst, granule, granule - TRIM))
            return
        offset += page_len
    sys.exit("no audio page found")


if __name__ == "__main__":
    main()
