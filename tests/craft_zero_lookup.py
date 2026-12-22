#!/usr/bin/env python3
"""Generate the zero-lookup fixtures in tests/data (see test_zero_lookup_values).

A codebook with lookup type 1 or 2 stores its minimum and delta as Vorbis
float32 values. A value of exactly 0.0 has a zero mantissa, which Tremor's
_float32_unpack gives a -9999 exponent. Its dequantization shift is then far
out of range even though the scaled value is just 0. No mainstream encoder
writes such a book, but the streams are spec-valid and libvorbis decodes them.

Each stream is minimal: mono, 8 kHz, 512-sample long blocks only, one floor 1,
one residue 1 whose single classification decodes every coefficient with a
16-entry, dimension-1 value book (lookup type 1). Every pair below decodes to
the same residue values through a different book, so the two decodes must
match sample for sample:

  zero_min_lookup.ogg        minimum 0.0, delta 1, values 0..14
  zero_min_lookup_ref.ogg    minimum -1, delta 1, the same values
  zero_delta_lookup.ogg      minimum 3, delta 0.0, random entries (all 3)
  zero_delta_lookup_ref.ogg  minimum 3, delta 1, entry 0 everywhere (all 3)

Usage: python3 craft_zero_lookup.py [output_dir]  (default: data/)"""
import os
import random
import struct
import sys

RATE = 8000
SHORT_EXP = 8  # 256
LONG_EXP = 9  # 512
N_HALF = (1 << LONG_EXP) // 2
PACKETS = 32
VALUE_BITS = 4  # value book: 16 entries
LEVEL = 140  # floor Y around which amplitudes vary


class BitWriter:  # oggpack: LSB-first
    def __init__(self):
        self.bits = []

    def w(self, value, nbits):
        for i in range(nbits):
            self.bits.append((value >> i) & 1)

    def code(self, codeword, length):
        # Huffman codewords are read one bit at a time, most significant first
        for i in range(length - 1, -1, -1):
            self.bits.append((codeword >> i) & 1)

    def bytes(self):
        out = bytearray((len(self.bits) + 7) // 8)
        for i, b in enumerate(self.bits):
            out[i >> 3] |= b << (i & 7)
        return bytes(out)


def ilog(v):
    n = 0
    while v > 0:
        n += 1
        v >>= 1
    return n


def vorbis_float(v):
    """Vorbis float32_pack for small integers: mantissa * 2^(exp - 788).
    0 packs as all zero bits: a zero mantissa."""
    sign = 1 if v < 0 else 0
    m = abs(int(v))
    if m == 0:
        return 0
    exp = 788
    while m & 1 == 0:
        m >>= 1
        exp += 1
    return m | (exp << 21) | (sign << 31)


def id_header():
    w = BitWriter()
    w.w(0x01, 8)
    for c in b"vorbis":
        w.w(c, 8)
    w.w(0, 32)  # version
    w.w(1, 8)  # channels
    w.w(RATE, 32)
    w.w(0, 32)
    w.w(0, 32)
    w.w(0, 32)  # bitrates
    w.w(SHORT_EXP, 4)
    w.w(LONG_EXP, 4)
    w.w(1, 1)  # framing
    return w.bytes()


def comment_header():
    w = BitWriter()
    w.w(0x03, 8)
    for c in b"vorbis":
        w.w(c, 8)
    w.w(0, 32)  # vendor length
    w.w(0, 32)  # comment count
    w.w(1, 1)  # framing
    return w.bytes()


def setup_header(value_min, value_delta, vectors=None, value_bits=VALUE_BITS):
    """vectors: the value book's explicit vectors (lookup type 2), one per entry;
    None for the default dimension-1 lattice (lookup type 1)."""
    w = BitWriter()
    w.w(0x05, 8)
    for c in b"vorbis":
        w.w(c, 8)

    # Codebooks: 0 = residue classbook (2 entries, length 1, no lookup),
    # 1 = residue value book, all codewords the same length
    w.w(1, 8)
    w.w(0x564342, 24)
    w.w(1, 16)
    w.w(2, 24)
    w.w(0, 1)
    w.w(0, 1)
    w.w(0, 5)
    w.w(0, 5)
    w.w(0, 4)

    entries = len(vectors) if vectors else 1 << VALUE_BITS
    w.w(0x564342, 24)
    w.w(len(vectors[0]) if vectors else 1, 16)  # dimension
    w.w(entries, 24)
    w.w(0, 1)  # not ordered
    w.w(0, 1)  # not sparse
    for _ in range(entries):
        w.w(ilog(entries - 1) - 1, 5)
    w.w(2 if vectors else 1, 4)  # lookup type
    w.w(vorbis_float(value_min), 32)
    w.w(vorbis_float(value_delta), 32)
    w.w(value_bits - 1, 4)
    w.w(0, 1)  # not sequence_p
    for vector in vectors or [(v,) for v in range(entries)]:
        for v in vector:
            w.w(v, value_bits)

    # Time domain transforms: one placeholder
    w.w(0, 6)
    w.w(0, 16)

    # Floor 1: one partition of class 0 (dimension 1, no subclasses, subclass
    # book -1); multiplier 1 (range 256); posts X = 0, N_HALF, N_HALF / 2
    w.w(0, 6)
    w.w(1, 16)
    w.w(1, 5)  # partitions
    w.w(0, 4)  # partition 0 -> class 0
    w.w(0, 3)  # class 0 dimension - 1
    w.w(0, 2)  # class 0 subclasses
    w.w(0, 8)  # subclass book + 1 = 0 -> -1
    w.w(0, 2)  # multiplier - 1
    rangebits = ilog(N_HALF - 1)
    w.w(rangebits, 4)
    w.w(N_HALF // 2, rangebits)

    # Residue 1 over the whole spectrum, 16-value partitions, one
    # classification whose pass 0 uses book 1
    w.w(0, 6)
    w.w(1, 16)
    w.w(0, 24)  # begin
    w.w(N_HALF, 24)  # end
    w.w(15, 24)  # partition size - 1
    w.w(0, 6)  # classifications - 1
    w.w(0, 8)  # classbook
    w.w(1, 3)  # cascade low bits: pass 0
    w.w(0, 1)  # no high bits
    w.w(1, 8)  # book for pass 0

    # Mapping 0: one submap, no coupling
    w.w(0, 6)
    w.w(0, 16)
    w.w(0, 1)
    w.w(0, 1)
    w.w(0, 2)
    w.w(0, 8)
    w.w(0, 8)
    w.w(0, 8)

    # One mode: long block, mapping 0
    w.w(0, 6)
    w.w(1, 1)
    w.w(0, 16)
    w.w(0, 16)
    w.w(0, 8)
    w.w(1, 1)  # framing
    return w.bytes()


def audio_packet(y0, y1, entries, code_bits):
    w = BitWriter()
    w.w(0, 1)  # audio
    # one mode: 0 mode bits; long block: previous and next window flags
    w.w(1, 1)
    w.w(1, 1)
    w.w(1, 1)  # floor nonzero
    w.w(y0, 8)
    w.w(y1, 8)
    # Residue 1, pass 0: per partition, the classword (entry 0, code '0'),
    # then the value book entries for its 16 values
    per_partition = len(entries) // (N_HALF // 16)
    for p in range(N_HALF // 16):
        w.code(0, 1)
        for e in entries[p * per_partition:(p + 1) * per_partition]:
            w.code(e, code_bits)
    return w.bytes()


def ogg_crc(data):
    # Ogg CRC-32: polynomial 0x04c11db7, MSB-first, initial value 0, no final XOR
    crc = 0
    for byte in data:
        crc ^= byte << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) if crc & 0x80000000 else (crc << 1)
            crc &= 0xFFFFFFFF
    return crc


def ogg_page(packets, seq, granule, bos=False, eos=False):
    lacing = bytearray()
    body = bytearray()
    for p in packets:
        n = len(p)
        while n >= 255:
            lacing.append(255)
            n -= 255
        lacing.append(n)
        body += p
    assert len(lacing) <= 255
    hdr = b"OggS" + bytes([0, (2 if bos else 0) | (4 if eos else 0)])
    hdr += struct.pack("<q", granule) + struct.pack("<I", 0x5A45524F)  # 'ZERO'
    hdr += struct.pack("<I", seq) + b"\x00\x00\x00\x00"
    hdr += bytes([len(lacing)]) + bytes(lacing)
    page = bytearray(hdr + body)
    page[22:26] = struct.pack("<I", ogg_crc(page))
    return bytes(page)


def write_stream(path, value_min, value_delta, packet_entries, floors, **book):
    pages = [ogg_page([id_header()], 0, 0, bos=True)]
    pages.append(ogg_page([comment_header(), setup_header(value_min, value_delta, **book)], 1, 0))
    vectors = book.get("vectors")
    code_bits = ilog(len(vectors) - 1) if vectors else VALUE_BITS
    audio = [audio_packet(y0, y1, e, code_bits) for (y0, y1), e in zip(floors, packet_entries)]
    seq = 2
    for start in range(0, len(audio), 8):
        group = audio[start:start + 8]
        done = start + len(group)
        # The first packet only primes the overlap: every later block adds N_HALF
        pages.append(ogg_page(group, seq, (done - 1) * N_HALF, eos=done == len(audio)))
        seq += 1
    with open(path, "wb") as f:
        for p in pages:
            f.write(p)
    print(path)


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "data")
    rng = random.Random(1)
    floors = [(LEVEL + rng.randrange(-20, 21), LEVEL - 30 + rng.randrange(-20, 21))
              for _ in range(PACKETS)]

    # Minimum 0.0: values 0..14 straight from entries 0..14; the reference book
    # (minimum -1) reaches the same values through entries 1..15
    values = [[rng.randrange(15) for _ in range(N_HALF)] for _ in range(PACKETS)]
    write_stream(os.path.join(out_dir, "zero_min_lookup.ogg"), 0, 1, values, floors)
    write_stream(os.path.join(out_dir, "zero_min_lookup_ref.ogg"), -1, 1,
                 [[v + 1 for v in p] for p in values], floors)

    # Delta 0.0: every entry decodes to the minimum; the reference book
    # (delta 1) gives the minimum only for entry 0
    noise = [[rng.randrange(1 << VALUE_BITS) for _ in range(N_HALF)] for _ in range(PACKETS)]
    write_stream(os.path.join(out_dir, "zero_delta_lookup.ogg"), 3, 0, noise, floors)
    write_stream(os.path.join(out_dir, "zero_delta_lookup_ref.ogg"), 3, 1,
                 [[0] * N_HALF for _ in range(PACKETS)], floors)


if __name__ == "__main__":
    main()
