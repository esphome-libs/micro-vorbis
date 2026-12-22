#!/usr/bin/env python3
"""Generate the wide-value fixtures in tests/data (see test_wide_lookup_values).

The decoder keeps a vector's quantized values packed in one 32-bit word, and
its first-level residue table shares that word with a codeword length. Values
too wide to leave room for the length must bypass the table. Real encoders use
narrow values, so these streams are crafted, with the helpers from
craft_zero_lookup.py.

The streams code the same residue through an 8-entry, dimension-2 book of
explicit values (lookup type 2). Its codewords are 3 bits long: a length whose
low bits are set, which would change a 30-bit leaf stored beside it.

  wide_lookup.ogg      14-bit values: 28 bits per vector
  wider_lookup.ogg     15-bit values: 30 bits per vector
  wide_lookup_ref.ogg  4-bit values: 8 bits per vector

Usage: python3 craft_wide_lookup.py [output_dir]  (default: data/)"""
import os
import random
import sys

import craft_zero_lookup as craft

VECTORS = [(a, b) for a in (0, 14) for b in (1, 2, 9, 13)]


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "data")
    rng = random.Random(2)
    floors = [(craft.LEVEL + rng.randrange(-20, 21), craft.LEVEL - 30 + rng.randrange(-20, 21))
              for _ in range(craft.PACKETS)]
    entries = [[rng.randrange(len(VECTORS)) for _ in range(craft.N_HALF // 2)]
               for _ in range(craft.PACKETS)]
    for name, bits in (("wide_lookup.ogg", 14), ("wider_lookup.ogg", 15), ("wide_lookup_ref.ogg", 4)):
        craft.write_stream(os.path.join(out_dir, name), -7, 1, entries, floors,
                           vectors=VECTORS, value_bits=bits)


if __name__ == "__main__":
    main()
