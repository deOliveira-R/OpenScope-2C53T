#!/usr/bin/env python3
"""Convert a Gowin bitstream into the C header shape the firmware compiles in.

The firmware carries its built-in FPGA designs as `const uint8_t[]` arrays,
each defined once, in `fpga_builtin_cores.c`: OpenScope's capture core
(`firmware/src/drivers/fpga_bitstream_core.h`) and the released bus cores
(fpga/bus: the bus core and the CAN core, `fpga_bitstream_bus.h` and
`fpga_bitstream_can.h`).

Each stream is stored as raw DEFLATE (RFC 1951, no zlib header) made with a
512-byte window, and the firmware inflates it while it uploads
(firmware/src/util/inflate.h): a GW1N-2 stream is 74,678 bytes, packed it is
16 to 43 KB. The small window keeps the decoder's RAM small; against zlib's
largest (15 bits) it packs the capture core 1.8 % larger and the bus cores
no larger (measured 2026-12-02). Gowin's own compression (-c) is not used: it does not
shrink the bus cores' streams.

Input formats
-------------
  *.fs   Gowin ASCII bitstream — the format apicula writes and
         `~/gw1n2-apicula/tools/bin2fs.py` produces.  Each significant line is a
         run of '0'/'1' characters, MSB first, one command or frame per line;
         '//' comment lines and blank lines are ignored.  All bit lines are
         concatenated and packed MSB-first into bytes (total bits must be a
         multiple of 8 — a real Gowin stream is byte-aligned per line).
  *.bin  Raw bitstream bytes, already packed (use --raw, or let the .bin
         extension select it).

The output: the design's name, the stream's length (the bytes the FPGA
receives), the packed length, the window bits and the CRC-32 of the stream as
macros (named after --size-macro: X_SIZE, X_ZSIZE, X_WBITS, X_CRC32), an
`extern` declaration, and the packed `const uint8_t` array (16 bytes per line,
`0xNN` uppercase hex) compiled only where `<GUARD>_DEFINE` is defined
(fpga_builtin_cores.c), so the image holds one copy and any includer still
gets the name and the sizes. The banner's sha256 is the unpacked stream's.

The script checks its own output: it unpacks it again, one byte per call so
every back-reference must come from the 512-byte window (zlib refuses a
distance past it), and compares with the input.

Usage
-----
    python3 scripts/fs2header.py IN.fs OUT.h [options]

    --symbol NAME     array name        (default: fpga_bitstream_core)
    --size-macro NAME size macro name, ending _SIZE (default: FPGA_BITSTREAM_CORE_SIZE);
                      the other macros share its stem
    --name TEXT       human label baked in as FPGA_BITSTREAM_NAME
                      (default: input file basename)
    --name-macro NAME the label's macro (default: FPGA_BITSTREAM_NAME); each
                      compiled-in design has its own
    --guard NAME      include guard     (default: derived from OUT.h)
    --note TEXT       extra comment line in the header banner (repeatable)
    --notes-file F    file of extra comment lines, appended verbatim
    --placeholder     emit a `#warning` so a build that still carries the
                      stand-in payload says so at compile time
    --raw             force raw-bytes input regardless of extension

Sanity checks (warnings, not errors — an arbitrary diagnostic image is allowed
to look unusual): reports whether the Gowin sync word A5 C3 is present and what
IDCODE follows it (0x0120681B = GW1N-2 family, this board's GW1N-UV2).
"""

import argparse
import hashlib
import os
import sys
import zlib

# The packing: raw DEFLATE (negative wbits: no zlib header, RFC 1951 only).
WINDOW_BITS = 9        # 512-byte window: firmware/src/util/inflate.h INFLATE_WINDOW_BITS must match
PACK_LEVEL = 9         # zlib's best compression
PACK_MEM_LEVEL = 9     # zlib's largest match-finder state (packing time only, not the decoder's RAM)


def read_fs_bits(path):
    """Parse a Gowin ASCII .fs into raw bytes."""
    bits = []
    lines_used = 0
    with open(path, "r") as f:
        for lineno, raw in enumerate(f, 1):
            line = raw.strip()
            if not line or line.startswith("//") or line.startswith("#"):
                continue
            if set(line) - {"0", "1"}:
                bad = "".join(sorted(set(line) - {"0", "1"}))[:8]
                raise SystemExit(
                    f"{path}:{lineno}: not a bit line (unexpected chars {bad!r}). "
                    "Only '0'/'1' lines, '//' comments and blank lines are allowed."
                )
            if len(line) % 8:
                raise SystemExit(
                    f"{path}:{lineno}: {len(line)} bits is not a whole number of bytes"
                )
            bits.append(line)
            lines_used += 1
    joined = "".join(bits)
    if not joined:
        raise SystemExit(f"{path}: no bit lines found — is this really a .fs?")
    data = bytes(int(joined[i:i + 8], 2) for i in range(0, len(joined), 8))
    return data, lines_used


def describe(data):
    """Best-effort structural notes for the header banner."""
    notes = []
    sync = data.find(b"\xa5\xc3")
    if sync < 0:
        notes.append("NO a5c3 sync word found — not a recognisable Gowin bitstream.")
    else:
        notes.append(f"Gowin sync word a5c3 at offset 0x{sync:X}.")
        # bin2fs: sync is inside cmd_hdr; the IDCODE command (0x06) follows.
        idx = data.find(b"\x06\x00\x00\x00", sync)
        if idx >= 0 and idx + 8 <= len(data):
            idcode = int.from_bytes(data[idx + 4:idx + 8], "big")
            fam = " (GW1N-2 family — matches this board)" if idcode == 0x0120681B else ""
            notes.append(f"IDCODE 0x{idcode:08X}{fam}.")
        else:
            notes.append("IDCODE command (06 00 00 00) not located.")
    notes.append(f"sha256: {hashlib.sha256(data).hexdigest()}")
    return notes


def pack(data):
    """Raw DEFLATE of data with the WINDOW_BITS window, checked by unpacking it."""
    c = zlib.compressobj(PACK_LEVEL, zlib.DEFLATED, -WINDOW_BITS, PACK_MEM_LEVEL)
    z = c.compress(data) + c.flush()
    # One output byte per call: every match must be copied from the decoder's
    # window, so a distance past 1 << WINDOW_BITS fails here ("invalid
    # distance too far back"), as it would in the firmware's decoder.
    d = zlib.decompressobj(-WINDOW_BITS)
    out = bytearray()
    rest = z
    while True:
        chunk = d.decompress(rest, 1)
        rest = d.unconsumed_tail
        if not chunk:
            break
        out += chunk
    out += d.flush()
    if bytes(out) != data or not d.eof:
        raise SystemExit("packing check failed: the packed stream does not unpack to the input")
    return z


def macro_stem(size_macro):
    if not size_macro.endswith("_SIZE"):
        raise SystemExit(f"--size-macro {size_macro}: must end in _SIZE (the other macros share its stem)")
    return size_macro[:-len("_SIZE")]


def emit(data, out_path, symbol, size_macro, name_macro, guard, name, banner, placeholder):
    z = pack(data)
    stem = macro_stem(size_macro)
    zsize_macro = f"{stem}_ZSIZE"
    with open(out_path, "w") as f:
        f.write("/* GENERATED FILE — do not edit by hand.\n")
        f.write(" * Produced by scripts/fs2header.py; regenerate rather than patching.\n")
        for line in banner:
            f.write(f" * {line}\n" if line.strip() else " *\n")
        f.write(" */\n\n")
        f.write(f"#ifndef {guard}\n#define {guard}\n\n")
        f.write("#include <stdint.h>\n\n")
        if placeholder:
            f.write(
                "#warning \"FPGA payload is the PLACEHOLDER bitstream — "
                "regenerate this header from the real .fs before flashing\"\n\n"
            )
        f.write(f"#define {name_macro}  \"{name}\"\n")
        f.write(f"#define {size_macro}  {len(data)}u   /* the stream the FPGA receives */\n")
        f.write(f"#define {zsize_macro}  {len(z)}u   /* packed: raw DEFLATE, RFC 1951 */\n")
        f.write(f"#define {stem}_WBITS  {WINDOW_BITS}u   /* the packing's window: 1 << {WINDOW_BITS} bytes */\n")
        f.write(f"#define {stem}_CRC32  0x{zlib.crc32(data):08X}u   /* CRC-32 (IEEE) of the stream */\n\n")
        f.write(f"extern const uint8_t {symbol}[{zsize_macro}];\n\n")
        # The bytes only in the one translation unit that asks for them
        # (fpga_builtin_cores.c): one copy in the image; every other
        # includer gets the name, the sizes and the declaration.
        f.write(f"#ifdef {guard}_DEFINE\n")
        f.write(f"const uint8_t {symbol}[{zsize_macro}] = {{\n")
        for i in range(0, len(z), 16):
            row = ", ".join(f"0x{b:02X}" for b in z[i:i + 16])
            f.write(f"    {row},\n")
        f.write("};\n")
        f.write(f"#endif /* {guard}_DEFINE */\n\n")
        f.write(f"#endif /* {guard} */\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("infile")
    ap.add_argument("outfile")
    ap.add_argument("--symbol", default="fpga_bitstream_core")
    ap.add_argument("--size-macro", default="FPGA_BITSTREAM_CORE_SIZE")
    ap.add_argument("--name", default=None)
    ap.add_argument("--name-macro", default="FPGA_BITSTREAM_NAME",
                    help="the name's macro (one per compiled-in design)")
    ap.add_argument("--guard", default=None)
    ap.add_argument("--note", action="append", default=[])
    ap.add_argument("--notes-file", default=None,
                    help="file whose lines are appended to the header banner verbatim")
    ap.add_argument("--placeholder", action="store_true")
    ap.add_argument("--raw", action="store_true")
    args = ap.parse_args()

    raw = args.raw or args.infile.lower().endswith(".bin")
    if raw:
        data = open(args.infile, "rb").read()
        lines_used = 0
    else:
        data, lines_used = read_fs_bits(args.infile)

    name = args.name or os.path.basename(args.infile)
    guard = args.guard or (
        os.path.basename(args.outfile).upper().replace(".", "_").replace("-", "_")
    )

    banner = [f"Source: {os.path.basename(args.infile)}"
              f"{'' if raw else f' ({lines_used} bit lines)'}",
              f"Size: {len(data)} bytes (0x{len(data):X})."]
    banner += describe(data)
    banner += list(args.note)
    if args.notes_file:
        with open(args.notes_file) as nf:
            banner += [l.rstrip("\n") for l in nf]

    emit(data, args.outfile, args.symbol, args.size_macro, args.name_macro, guard, name,
         banner, args.placeholder)

    print(f"wrote {args.outfile}: {len(data)} bytes, packed {len(pack(data))}", file=sys.stderr)
    for line in describe(data):
        print("  " + line, file=sys.stderr)


if __name__ == "__main__":
    main()
