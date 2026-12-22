#!/usr/bin/env python3
"""Generate the wide-vector fixtures in tests/data (see test_wide_vector and
test_residue_tables_optional).

A codebook can code more than 32 values with one codeword. No known encoder
writes such a book, but the streams are spec-valid. The decoder dequantizes
those vectors in pieces of 32 values, so these streams check that the pieces
join up: across a sequence_p book's running sum, and where a partition ends
inside a vector.

Both streams code the same residue in two passes. The first pass is the same
narrow book in both. The second differs:

  wide_vector.ogg      a 40-value book with sequence_p set
  wide_vector_ref.ogg  a 1-value book coding the sums that book's vectors reach

Built with the helpers from craft_zero_lookup.py.

Usage: python3 craft_wide_vector.py [output_dir]  (default: data/)"""
import os
import random
import sys

import craft_zero_lookup as craft

DIM = 40
PARTITION = 64  # one whole vector, then 24 values of the next
NARROW = [(a, b) for a in (0, 5, 9, 14) for b in (2, 11)]
MAX_SUM = 31  # what a 32-entry reference book can code


def value_book(w, vectors, value_bits, value_min, sequence):
    """Codebook with lookup type 2 and codewords of one length"""
    w.w(0x564342, 24)
    w.w(len(vectors[0]), 16)
    w.w(len(vectors), 24)
    w.w(0, 1)  # not ordered
    w.w(0, 1)  # not sparse
    for _ in vectors:
        w.w(craft.ilog(len(vectors) - 1) - 1, 5)
    w.w(2, 4)  # lookup type
    w.w(craft.vorbis_float(value_min), 32)
    w.w(craft.vorbis_float(1), 32)  # delta
    w.w(value_bits - 1, 4)
    w.w(sequence, 1)
    for vector in vectors:
        for v in vector:
            w.w(v, value_bits)


def setup_header(second_book):
    w = craft.BitWriter()
    w.w(0x05, 8)
    for c in b"vorbis":
        w.w(c, 8)

    # Codebooks: 0 = residue classbook (2 entries, length 1, no lookup),
    # 1 = first pass, 2 = second pass
    w.w(2, 8)
    w.w(0x564342, 24)
    w.w(1, 16)
    w.w(2, 24)
    w.w(0, 1)
    w.w(0, 1)
    w.w(0, 5)
    w.w(0, 5)
    w.w(0, 4)
    value_book(w, NARROW, 4, -7, 0)
    value_book(w, *second_book)

    # Time domain transforms: one placeholder
    w.w(0, 6)
    w.w(0, 16)

    # Floor 1, as in craft_zero_lookup.py
    rangebits = craft.ilog(craft.N_HALF - 1)
    w.w(0, 6)
    w.w(1, 16)
    w.w(1, 5)
    w.w(0, 4)
    w.w(0, 3)
    w.w(0, 2)
    w.w(0, 8)
    w.w(0, 2)
    w.w(rangebits, 4)
    w.w(craft.N_HALF // 2, rangebits)

    # Residue 1, one classification with passes 0 and 1
    w.w(0, 6)
    w.w(1, 16)
    w.w(0, 24)
    w.w(craft.N_HALF, 24)
    w.w(PARTITION - 1, 24)
    w.w(0, 6)
    w.w(0, 8)
    w.w(3, 3)
    w.w(0, 1)
    w.w(1, 8)
    w.w(2, 8)

    # Mapping 0: one submap, no coupling. One mode: long block, mapping 0
    w.w(0, 6)
    w.w(0, 16)
    w.w(0, 1)
    w.w(0, 1)
    w.w(0, 2)
    w.w(0, 8)
    w.w(0, 8)
    w.w(0, 8)
    w.w(0, 6)
    w.w(1, 1)
    w.w(0, 16)
    w.w(0, 16)
    w.w(0, 8)
    w.w(1, 1)  # framing
    return w.bytes()


def audio_packet(floor, first, second):
    """first and second: per partition, the (codeword, length) pairs of a pass"""
    w = craft.BitWriter()
    w.w(0, 1)  # audio
    w.w(1, 1)  # long block: previous and next window flags
    w.w(1, 1)
    w.w(1, 1)  # floor nonzero
    w.w(floor[0], 8)
    w.w(floor[1], 8)
    for codes in first:
        w.code(0, 1)  # classword
        for code in codes:
            w.code(*code)
    for codes in second:
        for code in codes:
            w.code(*code)
    return w.bytes()


def write_stream(path, second_book, packets):
    pages = [craft.ogg_page([craft.id_header()], 0, 0, bos=True),
             craft.ogg_page([craft.comment_header(), setup_header(second_book)], 1, 0)]
    for start in range(0, len(packets), 8):
        group = packets[start:start + 8]
        done = start + len(group)
        pages.append(craft.ogg_page(group, 2 + start // 8, (done - 1) * craft.N_HALF,
                                    eos=done == len(packets)))
    with open(path, "wb") as f:
        f.write(b"".join(pages))
    print(path)


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "data")
    rng = random.Random(3)

    # Steps of 0 or 1 whose sums still grow in the second piece of the vector
    wide = [tuple(int(rng.random() < 0.6) for _ in range(DIM)) for _ in range(8)]
    sums = [[sum(v[:i + 1]) for i in range(DIM)] for v in wide]
    assert all(s[31] < s[-1] <= MAX_SUM for s in sums)

    partitions = craft.N_HALF // PARTITION
    wide_packets = []
    ref_packets = []
    for _ in range(craft.PACKETS):
        floor = (craft.LEVEL + rng.randrange(-20, 21), craft.LEVEL - 30 + rng.randrange(-20, 21))
        first = [[(rng.randrange(len(NARROW)), 3) for _ in range(PARTITION // 2)]
                 for _ in range(partitions)]
        picks = [[rng.randrange(len(wide)) for _ in range(-(-PARTITION // DIM))]
                 for _ in range(partitions)]
        wide_packets.append(audio_packet(floor, first, [[(e, 3) for e in p] for p in picks]))
        values = [[s for e in p for s in sums[e]][:PARTITION] for p in picks]
        ref_packets.append(audio_packet(floor, first, [[(v, 5) for v in p] for p in values]))

    write_stream(os.path.join(out_dir, "wide_vector.ogg"), (wide, 1, 0, 1), wide_packets)
    write_stream(os.path.join(out_dir, "wide_vector_ref.ogg"),
                 ([(v,) for v in range(MAX_SUM + 1)], 5, 0, 0), ref_packets)


if __name__ == "__main__":
    main()
