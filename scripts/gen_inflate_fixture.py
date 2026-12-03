#!/usr/bin/env python3
"""Generate firmware/tests/fixtures/inflate_fixture.h for tests/test_inflate.c.

Raw DEFLATE streams (RFC 1951) for the firmware's decoder (firmware/src/util/inflate.c), each with the length it
declares and what decoding it must give: the output's CRC-32, or the error. Two kinds:
  - made by zlib with the firmware's window (9 bits, as scripts/fs2header.py packs): stored blocks, dynamic and
    fixed Huffman blocks, long runs (258-byte matches across the test's chunks), several blocks with empty stored
    ones between (full flushes), and declared lengths too short or too long;
  - written bit by bit here, for what zlib never makes: a one-code distance tree and an empty one (legal), and
    malformed streams (a distance past the window or before the first byte, an over-subscribed or incomplete
    literal code, block type 3, a stored block's wrong NLEN, a repeat with nothing to repeat, a code an incomplete
    tree does not have, literal/length symbol 286, too many literal/length codes, the input cut short).
Deterministic (seeded); stdlib only. The test checks the outcome, not these bytes, so another zlib version that
packs differently still gives a valid fixture.

    python3 scripts/gen_inflate_fixture.py [OUT.h]
"""
import random
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "firmware/tests/fixtures/inflate_fixture.h"

WINDOW_BITS = 9          # firmware/src/util/inflate.h INFLATE_WINDOW_BITS
WINDOW = 1 << WINDOW_BITS
SEED = 20261202

# RFC 1951 3.2.5 and 3.2.7, as in inflate.c
LEN_BASE = [3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163,
            195, 227, 258]
LEN_EXTRA = [0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0]
DIST_BASE = [1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049,
             3073, 4097, 6145, 8193, 12289, 16385, 24577]
DIST_EXTRA = [0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13]
CL_ORDER = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15]
FIXED_LIT = [8] * 144 + [9] * 112 + [7] * 24 + [8] * 8
FIXED_DIST = [5] * 30

# inflate.h inflate_err_t
OK, ERR_INPUT, ERR_BLOCK_TYPE, ERR_STORED_LEN, ERR_CODES, ERR_DIST, ERR_OUTPUT, ERR_SHORT = 0, -1, -2, -3, -4, -5, -6, -7


class Bits:
    """An LSB-first bit stream (3.1.1); Huffman codes go in from their top bit."""
    def __init__(self):
        self.out, self.acc, self.n = bytearray(), 0, 0

    def put(self, v, n):
        self.acc |= v << self.n
        self.n += n
        while self.n >= 8:
            self.out.append(self.acc & 0xFF)
            self.acc >>= 8
            self.n -= 8

    def code(self, c, n):
        for i in range(n - 1, -1, -1):
            self.put((c >> i) & 1, 1)

    def align(self):
        if self.n:
            self.put(0, 8 - self.n)

    def bytes(self):
        return bytes(self.out) + (bytes([self.acc]) if self.n else b"")


def canonical(lengths):
    """3.2.2: symbol -> (code, length)."""
    count = [0] * 16
    for l in lengths:
        if l:
            count[l] += 1
    nxt, code = [0] * 16, 0
    for b in range(1, 16):
        code = (code + count[b - 1]) << 1
        nxt[b] = code
    codes = {}
    for s, l in enumerate(lengths):
        if l:
            codes[s] = (nxt[l], l)
            nxt[l] += 1
    return codes


def tokens_out(bw, lit, dist, tokens):
    """('lit', bytes) or ('match', length, distance); then end of block."""
    for t in tokens:
        if t[0] == "lit":
            for b in t[1]:
                bw.code(*lit[b])
        else:
            _, length, d = t
            i = max(k for k in range(29) if LEN_BASE[k] <= length)
            bw.code(*lit[257 + i])
            bw.put(length - LEN_BASE[i], LEN_EXTRA[i])
            j = max(k for k in range(30) if DIST_BASE[k] <= d)
            bw.code(*dist[j])
            bw.put(d - DIST_BASE[j], DIST_EXTRA[j])
    bw.code(*lit[256])


def fixed_block(bw, tokens, final=1):
    bw.put(final, 1)
    bw.put(1, 2)
    tokens_out(bw, canonical(FIXED_LIT), canonical(FIXED_DIST), tokens)


def dynamic_header(bw, lit_lens, dist_lens, cl_lens=None, final=1, seq=None):
    """A dynamic block's header. cl_lens: the code length code's 19 lengths (default: 0..15 four bits each,
    complete); seq: the code length symbols to send (default: the lengths themselves, one symbol each)."""
    cl_lens = cl_lens or [4] * 16 + [0] * 3
    bw.put(final, 1)
    bw.put(2, 2)
    bw.put(len(lit_lens) - 257, 5)
    bw.put(len(dist_lens) - 1, 5)
    bw.put(19 - 4, 4)
    for s in CL_ORDER:
        bw.put(cl_lens[s], 3)
    cl = canonical(cl_lens)
    for item in (seq if seq is not None else [(l, 0, 0) for l in lit_lens + dist_lens]):
        sym, extra, nextra = item
        bw.code(*cl[sym])
        bw.put(extra, nextra)


def zpack(data, level=9, strategy=zlib.Z_DEFAULT_STRATEGY, flush_every=None):
    c = zlib.compressobj(level, zlib.DEFLATED, -WINDOW_BITS, 9, strategy)
    if flush_every:
        z = b"".join(c.compress(data[i:i + flush_every]) + c.flush(zlib.Z_FULL_FLUSH)
                     for i in range(0, len(data), flush_every))
        return z + c.flush()
    return c.compress(data) + c.flush()


def first_btype(z):
    return (z[0] >> 1) & 3


def text(rng, n):
    words = ("the scope reads the bus core and the capture core window match literal distance stored fixed "
             "dynamic block code length symbol trigger level sample record frame").split()
    out = []
    while sum(len(w) + 1 for w in out) < n:
        out.append(rng.choice(words))
    return (" ".join(out)).encode()[:n]


def cases():
    rng = random.Random(SEED)
    rnd = bytes(rng.getrandbits(8) for _ in range(3000))
    txt = text(rng, 6000)
    runs = b"\x00" * 3000 + bytes(range(256)) * 3 + b"\xff" * 2000 + b"ab" * 700
    out = []

    def ok(name, z, data, want_btype=None):
        assert zlib.decompress(z, -WINDOW_BITS) == data, name
        if want_btype is not None:
            assert first_btype(z) == want_btype, (name, first_btype(z))
        out.append((name, z, len(data), OK, zlib.crc32(data)))

    def bad(name, z, declared, err):
        out.append((name, z, declared, err, 0))

    ok("stored", zpack(rnd, level=0), rnd, 0)
    ok("dynamic_text", zpack(txt), txt, 2)
    ok("fixed_text", zpack(txt, strategy=zlib.Z_FIXED), txt, 1)
    ok("long_runs", zpack(runs), runs)
    ok("flushed_blocks", zpack(txt + rnd[:700], flush_every=999), txt + rnd[:700])
    ok("empty", zpack(b""), b"")

    # one distance code of one bit (legal, incomplete), used by a match
    lit = [8] * 254 + [9] * 4                     # 0..253 eight bits, 254..257 nine: complete
    bw = Bits()
    dynamic_header(bw, lit, [1])
    tokens_out(bw, canonical(lit), canonical([1]), [("lit", b"abc"), ("match", 3, 1), ("lit", b"x")])
    ok("one_dist_code", bw.bytes(), b"abccccx")

    # no distance codes at all: literals only
    bw = Bits()
    dynamic_header(bw, lit, [0])                  # the literal code as above, its length symbol unused
    tokens_out(bw, canonical(lit), {}, [("lit", b"literals only")])
    ok("no_dist_codes", bw.bytes(), b"literals only")

    # malformed
    zt = zpack(txt)
    bad("truncated", zt[:len(zt) // 2], len(txt), ERR_INPUT)
    bad("declared_short", zt, len(txt) - 10, ERR_OUTPUT)
    bad("declared_long", zt, len(txt) + 10, ERR_SHORT)

    bw = Bits()
    fixed_block(bw, [("lit", b"w" * 600), ("match", 3, WINDOW + 1)])
    bad("dist_past_window", bw.bytes(), 603, ERR_DIST)

    bw = Bits()
    fixed_block(bw, [("lit", b"a"), ("match", 3, 2)])
    bad("dist_before_start", bw.bytes(), 4, ERR_DIST)

    bw = Bits()
    dynamic_header(bw, [1, 1, 1] + [0] * 253 + [1], [1])
    bw.put(0, 16)
    bad("oversubscribed", bw.bytes(), 16, ERR_CODES)

    bw = Bits()
    dynamic_header(bw, [2] + [0] * 255 + [2], [1])
    bw.put(0, 16)
    bad("incomplete_literals", bw.bytes(), 16, ERR_CODES)

    bw = Bits()
    bw.put(1, 1)
    bw.put(3, 2)
    bw.put(0, 16)
    bad("block_type_3", bw.bytes(), 16, ERR_BLOCK_TYPE)

    bw = Bits()
    bw.put(1, 1)
    bw.put(0, 2)
    bw.align()
    z = bw.bytes() + bytes([5, 0, 0x00, 0x00]) + b"hello"   # NLEN must be 0xFFFA
    bad("stored_nlen", z, 5, ERR_STORED_LEN)

    bw = Bits()
    cl = [4] * 15 + [0] + [4] + [0, 0]            # 0..14 and 16: four bits each, complete
    dynamic_header(bw, lit, [1], cl_lens=cl, seq=[(16, 0, 2)])
    bw.put(0, 16)
    bad("repeat_first", bw.bytes(), 16, ERR_CODES)

    bw = Bits()
    dynamic_header(bw, lit, [1])
    l = canonical(lit)
    for b in b"abc":
        bw.code(*l[b])
    bw.code(*l[257])                              # length 3
    bw.put(1, 1)                                  # distance code '1': not in the one-code tree
    bw.put(0, 16)
    bad("code_not_in_tree", bw.bytes(), 16, ERR_CODES)

    bw = Bits()
    bw.put(1, 1)
    bw.put(1, 2)
    bw.code(*canonical(FIXED_LIT)[286])
    bw.put(0, 16)
    bad("symbol_286", bw.bytes(), 16, ERR_CODES)

    bw = Bits()
    bw.put(1, 1)
    bw.put(2, 2)
    bw.put(30, 5)                                 # HLIT 30: 287 codes, past 286
    bw.put(0, 32)
    bad("too_many_lengths", bw.bytes(), 16, ERR_CODES)
    return out


def emit(path, cs):
    lines = ["/* GENERATED by scripts/gen_inflate_fixture.py: do not edit; run it again. */",
             "#ifndef INFLATE_FIXTURE_H", "#define INFLATE_FIXTURE_H", "", "#include <stdint.h>", ""]
    for name, z, _, _, _ in cs:
        lines.append(f"static const uint8_t fx_{name}[{max(len(z), 1)}] = {{")
        for i in range(0, len(z), 16):
            lines.append("    " + ", ".join(f"0x{b:02X}" for b in z[i:i + 16]) + ",")
        lines.append("};")
    lines += ["", "typedef struct { const char *name; const uint8_t *z; uint32_t zlen; uint32_t out_len; "
              "int32_t result; uint32_t crc; } inflate_case_t;", "",
              "/* result: 0 decodes to out_len bytes of CRC-32 crc; else the inflate_err_t it must end in */",
              "static const inflate_case_t inflate_cases[] = {"]
    for name, z, declared, err, crc in cs:
        lines.append(f'    {{ "{name}", fx_{name}, {len(z)}u, {declared}u, {err}, 0x{crc:08X}u }},')
    lines += ["};", "", "#endif", ""]
    Path(path).write_text("\n".join(lines))


if __name__ == "__main__":
    emit(sys.argv[1] if len(sys.argv) > 1 else OUT, cases())
