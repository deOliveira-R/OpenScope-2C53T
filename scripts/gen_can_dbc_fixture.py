#!/usr/bin/env python3
"""Generate firmware/tests/fixtures/can_dbc_fixture.h for tests/test_can_dbc.c.

    gen_can_dbc_fixture.py [--check HEADER]

Run as: uv run --quiet --with cantools python scripts/gen_can_dbc_fixture.py. --check regenerates into memory and
fails when the committed header differs (make test-can-dbc-fixture).

The table is tests/fixtures/can_dbc_test.dbc compiled by dbc_compile.py. Everything the test expects comes from
cantools decoding that DBC directly, not from the table: per message its name and signal count; per signal its bit
mask (the bits whose flip changes the signal's raw value, one at a time); per test frame and signal whether its bits
are inside the frame, whether it is present (its multiplexor's value), its raw value and its text (the value-table
text, or the value as the unit works it out from the table's float32 factor and offset, dbc_compile.value_text), and
the test wants exactly that text. Each text is first checked against the DBC itself (agree): where the table holds
the DBC's own numbers, it must be the DBC's value in exact decimals, character for character.
"""
import argparse
import math
import os
import struct
import sys
from decimal import Decimal

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dbc_compile as dc  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DBC = os.path.join(ROOT, "firmware/tests/fixtures/can_dbc_test.dbc")
OUT = os.path.join(ROOT, "firmware/tests/fixtures/can_dbc_fixture.h")
# Pseudo-random frames: the LCG of the C standard's rand() example (ISO C 7.22.2.2), fixed seed: the same frames
# every run.
LCG_MUL, LCG_ADD, LCG_MASK, LCG_SHIFT, LCG_SEED = 1103515245, 12345, 0x7FFFFFFF, 16, 2026
RANDOM_FRAMES = 4                    # per message (and per multiplexor value)
TRUNCATE_BY = 3                      # a frame this many bytes short of its message: some signals outside it
# Float signal values: ordinary, negative, past CAN_DBC_PRINT_MAX, not a number, a negative zero.
FLOAT_VALUES = (1.5, -2.25, 3.14159, 1e10, float("nan"), -0.0)
# Keys the table must not find: a free standard ID, a standard ID asked for as extended, the largest of each.
ABSENT_KEYS = ("0x101u", "CAN_KEY_IDE | 0x100u", "CAN_ID_STD_MAX", "CAN_KEY_IDE | CAN_ID_EXT_MAX")
U64 = (1 << 64) - 1
# The signals whose factor or offset a float32 does not keep (the DBC's FloatSteps message): their text may drift from
# the DBC's own value. Named here, not worked out, so the check of every other text does not rest on the code it
# checks; the compiler's warnings must name exactly these.
LOSSY = {("FloatSteps", "SevenDigits"), ("FloatSteps", "HugeFactor"), ("FloatSteps", "HugeOffset"),
         ("FloatSteps", "NegHuge")}
# cantools scales in doubles: a few roundings, each within 2^-53 of the value; 2^-50 bounds them with room.
CANTOOLS_REL = 2.0 ** -50
F32 = struct.Struct("<f")


def lcg_bytes(state, n):
    out = []
    for _ in range(n):
        state[0] = (state[0] * LCG_MUL + LCG_ADD) & LCG_MASK
        out.append((state[0] >> LCG_SHIFT) & 0xFF)
    return bytes(out)


def raw_u64(sig, raw):
    """cantools' unscaled value as can_dbc_raw gives it: the bits, sign-extended to 64 (a float: its 32 bits)."""
    if sig.is_float:
        bits = struct.unpack("<I", F32.pack(raw))[0]
        return (bits - (1 << 32)) & U64 if sig.is_signed and bits >> 31 else bits
    return int(raw) & U64


def dbc_text(sig, raw):
    """The value in the DBC's own numbers: raw * factor + offset as the DBC writes them, in exact decimals, with the
    decimals the DBC's step needs (a float signal: up to DECIMALS_MAX, trailing zeros dropped)."""
    scale, offset = Decimal(repr(float(sig.scale))), Decimal(repr(float(sig.offset)))
    if sig.is_float:
        return dc.number_text(Decimal(raw) * scale + offset, dc.DECIMALS_MAX, True)
    ds, do = dc.step_decimals(sig.scale), dc.step_decimals(sig.offset)
    d = dc.DECIMALS_MAX if ds is None or do is None else max(ds, do)
    return dc.number_text(Decimal(int(raw)) * scale + offset, d, False)


def agree(m, sig, raw, phys, text):
    """value_text (the unit's text) against the DBC itself: the value-table text; dbc_text exactly, but for a LOSSY
    signal cantools' scaled decode within the last decimal shown plus what float32 changed of its factor and offset."""
    where = "%s.%s raw %r" % (m.name, sig.name, raw)
    if not isinstance(phys, (int, float)):                      # a value-table name
        if text != dc.clip(str(phys)):
            raise SystemExit("%s: text %r, cantools %r" % (where, text, str(phys)))
        return
    if (m.name, sig.name) not in LOSSY:
        want = dbc_text(sig, raw) + (" " + dc.clip(sig.unit) if dc.clip(sig.unit) else "")
        if text != want:
            raise SystemExit("%s: text %r, the DBC's value %r" % (where, text, want))
        return
    num = text.split(" ")[0]
    drift = abs(float(raw)) * abs(float(sig.scale) - dc.f32(sig.scale)) + abs(float(sig.offset) - dc.f32(sig.offset))
    if num in ("big", "nan"):
        if (num == "nan") != math.isnan(phys) or (num == "big" and abs(phys) + drift < dc.PRINT_MAX):
            raise SystemExit("%s: text %r, cantools %r" % (where, text, phys))
        return
    decimals = dc.DECIMALS_MAX if sig.is_float else (len(num.split(".")[1]) if "." in num else 0)
    if abs(Decimal(num) - Decimal(phys)) > Decimal(10) ** -decimals / 2 + Decimal(drift * (1 + CANTOOLS_REL)) \
            + Decimal(abs(phys) * CANTOOLS_REL):
        raise SystemExit("%s: text %r, cantools %r" % (where, text, phys))


def c_str(s):
    return '"%s"' % s.replace("\\", "\\\\").replace('"', '\\"')


def frames_for(m, sigs, state):
    """The test frames of a message: all zeros, all ones, random bytes (a multiplexor value the message does not
    use, often), values encoded through cantools (each multiplexor value; the float values), and one random frame
    cut short."""
    n = m.length
    out = [bytes(n), bytes([0xFF] * n)] + [lcg_bytes(state, n) for _ in range(RANDOM_FRAMES)]
    mux = next((s for s in sigs if s.is_multiplexer), None)
    ids = sorted({s.multiplexer_ids[0] for s in sigs if s.multiplexer_signal is not None})
    for page in (ids if mux else [None]):
        for _ in range(RANDOM_FRAMES):
            vals = {}
            for s in m.signals:
                r = int.from_bytes(lcg_bytes(state, 8), "little") & ((1 << s.length) - 1)
                if s.is_signed and r >> (s.length - 1):
                    r -= 1 << s.length
                vals[s.name] = FLOAT_VALUES[r % len(FLOAT_VALUES)] if s.is_float else r
            if mux:
                vals[mux.name] = page
            out.append(m.encode(vals, scaling=False, strict=False, padding=False))
    if any(s.is_float for s in sigs):
        for v in FLOAT_VALUES:
            out.append(m.encode({s.name: (v if s.is_float else 0) for s in m.signals}, scaling=False, strict=False))
    cut = max(n - TRUNCATE_BY, 1)
    out.append(lcg_bytes(state, n)[:cut])
    return out


def mask_of(m, sig):
    """The signal's bits: those whose flip, one at a time from a frame where it is present, changes its raw value."""
    vals = {s.name: 0 for s in m.signals}
    if sig.multiplexer_signal is not None:
        vals[sig.multiplexer_signal] = sig.multiplexer_ids[0]
    base = m.encode(vals, scaling=False, strict=False)
    ref = raw_u64(sig, m.decode(base, scaling=False, decode_choices=False)[sig.name])
    mask = [0] * dc.CLASSIC_DATA_MAX
    for b in range(8 * m.length):
        flipped = bytearray(base)
        flipped[b // 8] ^= 1 << (b % 8)
        got = m.decode(bytes(flipped), scaling=False, decode_choices=False, allow_unknown_mux=True)
        if sig.name in got and raw_u64(sig, got[sig.name]) != ref:
            mask[b // 8] |= 1 << (b % 8)
    return mask


def generate():
    warns = []
    db = dc.load_dbc(DBC)
    blob = dc.compile_db(db, warns.append)
    lossy = {tuple(w.split(":")[0].split(" ")[1::2]) for w in warns if " reads as " in w}
    if lossy != LOSSY:
        raise SystemExit("the compiler warns of float32 factors or offsets in %r, LOSSY names %r" % (lossy, LOSSY))
    sel = dc.select(db, lambda w: None)
    state = [LCG_SEED]
    msgs, sig_rows, frame_rows, case_rows = [], [], [], []
    for m, sigs in sel:
        key = ("CAN_KEY_IDE | 0x%08Xu" % m.frame_id) if m.is_extended_frame else ("0x%03Xu" % m.frame_id)
        masks = [mask_of(m, s) for s in sigs]
        msgs.append("    { %s, %s, %d, %d, %d }," % (key, c_str(dc.clip(m.name)), len(sigs), m.length, len(sig_rows)))
        for s, mk in zip(sigs, masks):
            sig_rows.append("    { %s, %s, { %s } }," % (c_str(dc.clip(s.name)), c_str(dc.clip(s.unit)),
                                                        ", ".join("0x%02X" % b for b in mk)))
        for data in frames_for(m, sigs, state):
            dec = m.decode(data, scaling=False, decode_choices=False, allow_truncated=True, allow_unknown_mux=True)
            phys = m.decode(data, scaling=True, decode_choices=True, allow_truncated=True, allow_unknown_mux=True)
            if any(s.is_float and s.name in dec and math.isnan(dec[s.name]) for s in sigs) and \
                    m.encode(dec, scaling=False, strict=False) != data:
                continue        # a NaN cantools may not hand back bit for bit: only one that re-encodes to the frame
            frame_rows.append("    { %s, %d, { %s }, %d }," % (key, len(data), ", ".join("0x%02X" % b for b in data),
                                                              len(case_rows)))
            for s, mk in zip(sigs, masks):
                inside = all(mk[i] == 0 for i in range(len(data), dc.CLASSIC_DATA_MAX))
                if s.multiplexer_signal is None:
                    active = True
                else:
                    mux = dec.get(s.multiplexer_signal)
                    active = mux is not None and mux == s.multiplexer_ids[0]
                if inside and active:
                    if s.name not in dec:
                        raise SystemExit("cantools did not decode %s.%s from %s" % (m.name, s.name, data.hex()))
                    raw = dec[s.name]
                    text = dc.value_text(s, raw)
                    agree(m, s, raw, phys[s.name], text)
                    case_rows.append("    { true, true, 0x%016Xull, %s }," % (raw_u64(s, raw), c_str(text)))
                else:
                    case_rows.append("    { %s, %s, 0, NULL }," % ("true" if inside else "false",
                                                                  "true" if active else "false"))
    table = ",\n".join("    " + ", ".join("0x%02X" % b for b in blob[i:i + 16]) for i in range(0, len(blob), 16))
    out = ["/* GENERATED by scripts/gen_can_dbc_fixture.py from tests/fixtures/can_dbc_test.dbc -- do not edit.",
           " * The table dbc_compile.py makes of it, and what cantools decodes (see the script). Compiler warnings:"]
    out += [" *   " + w for w in warns] + [" */"]
    out += ["static const uint8_t FX_TABLE[%d] = {" % len(blob), table, "};", "",
            "/* key, name, signals, dlc, first FX_SIGS row */",
            "static const fx_msg_t FX_MSGS[] = {"] + msgs + ["};", "",
            "/* name, unit, mask: in the table's order */", "static const fx_sig_t FX_SIGS[] = {"] + sig_rows + \
          ["};", "", "/* key, ndata, data, first FX_CASES row (one per signal of the message) */",
           "static const fx_frame_t FX_FRAMES[] = {"] + frame_rows + \
          ["};", "", "/* bits inside the frame, present, raw, text */", "static const fx_case_t FX_CASES[] = {"] + \
          case_rows + ["};", "", "static const uint32_t FX_ABSENT[] = { %s };" % ", ".join(ABSENT_KEYS), ""]
    return "\n".join(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--check", metavar="HEADER", help="fail when HEADER differs from what would be generated")
    a = ap.parse_args()
    text = generate()
    if a.check:
        if open(a.check).read() != text:
            print("%s is stale: run scripts/gen_can_dbc_fixture.py" % a.check, file=sys.stderr)
            return 1
        print("%s: up to date" % a.check)
        return 0
    with open(OUT, "w") as f:
        f.write(text)
    print("wrote %s" % OUT)
    return 0


if __name__ == "__main__":
    sys.exit(main())
