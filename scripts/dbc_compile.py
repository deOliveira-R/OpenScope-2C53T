#!/usr/bin/env python3
"""Compile a CAN database (DBC) into the table the scope decodes CAN signals with (firmware/src/dsp/can_dbc.h).

    dbc_compile.py IN.dbc -o OUT.bin [--report]
    dbc_compile.py --check TABLE.bin          read a table back and print it (the reference reader)
    dbc_compile.py --selftest

The DBC is parsed with cantools (run as: uv run --quiet --with cantools python scripts/dbc_compile.py ...). The
table is little-endian; the layout is described in can_dbc.h and mirrored by the constants below. What the table
cannot hold is left out with a warning, never silently:
  messages with more than 8 data bytes (CAN FD), IDs wider than their frame format allows;
  64-bit float (double) signals, signals of extended multiplexing (several multiplexors, SG_MUL_VAL_ ranges);
  value-table entries of signals wider than 32 bits whose raw value needs more than 32 bits, value tables of float
  signals.
Names, units and value texts longer than NAME_MAX bytes are cut, with a warning. A factor or offset is held as a float32:
when the unit cannot read the DBC's decimal back from it (12345.67891 reads as 12345.679), a warning says what it reads.
value_text is the text the unit shows, worked out with the same arithmetic as can_dbc.c.
"""
import argparse
import math
import os
import struct
import sys
import tempfile
import types
from decimal import Decimal, ROUND_HALF_UP

# The table layout (can_dbc.h: CAN_DBC_*): keep the two in step.
MAGIC = 0x3142444F                 # "ODB1" read as a little-endian u32
VERSION = 1
HDR_FMT = "<IHHIIIIIIII"           # magic, version, n_msgs, n_sigs, off_msgs, off_sigs, off_vals, n_vals, off_strs,
                                   # len_strs, reserved
MSG_FMT = "<IIHHBBBB"              # id, name, first_sig, n_sigs, dlc, flags, mux, reserved
SIG_FMT = "<IIffHBBHHHHI"          # name, unit, factor, offset, start, len, flags, mux_val, val_first, val_n, 2 reserved
VAL_FMT = "<II"                    # raw, text
HDR_SIZE, MSG_SIZE, SIG_SIZE, VAL_SIZE = (struct.calcsize(f) for f in (HDR_FMT, MSG_FMT, SIG_FMT, VAL_FMT))
MSG_EXT = 0x01
SIG_BIG_ENDIAN, SIG_SIGNED, SIG_FLOAT, SIG_MUXER, SIG_MUXED = 0x01, 0x02, 0x04, 0x08, 0x10
MUX_NONE = 0xFF
NAME_MAX = 31                      # CAN_DBC_NAME_MAX: the longest name the screen's rows have room for
DECIMALS_MAX = 4                   # CAN_DBC_DECIMALS_MAX
PRINT_MAX = 10 ** 9                # CAN_DBC_PRINT_MAX: a value this large or larger reads "big"
U16_MAX, U32_MAX = 0xFFFF, 0xFFFFFFFF
INT64_MIN, INT64_MAX = -(1 << 63), (1 << 63) - 1
EXACT_MAX = 2 ** 53                # can_dbc.c: doubles hold every whole number below 2^53
ROUND_HALF = 0.5
F32 = struct.Struct("<f")
CLASSIC_DATA_MAX = 8               # data bytes of a classic CAN frame
FLOAT_BITS = 32                    # SIG_VALTYPE_ 1: an IEEE single
STD_ID_MAX, EXT_ID_MAX = 0x7FF, 0x1FFFFFFF


def clip(text):
    """text cut to NAME_MAX bytes of UTF-8 (never splitting a character)."""
    return (text or "").encode()[:NAME_MAX].decode(errors="ignore")


def cut(text, what, warn):
    """text as the table's bytes: clipped, with a warning when that cut it."""
    short = clip(text)
    if short != (text or ""):
        warn("%s '%s' cut to %d bytes: '%s'" % (what, text, NAME_MAX, short))
    return short.encode()


def select(db, warn):
    """The messages and signals the table holds: [(message, [signal, ...])], messages sorted by (extended, id),
    a message's multiplexor first, then its other signals in the DBC's order."""
    out, seen = [], set()
    for m in sorted(db.messages, key=lambda m: (m.is_extended_frame, m.frame_id)):
        tag = "message %s (0x%X)" % (m.name, m.frame_id)
        if m.length > CLASSIC_DATA_MAX:
            warn("%s skipped: %d data bytes (CAN FD)" % (tag, m.length))
            continue
        if m.frame_id > (EXT_ID_MAX if m.is_extended_frame else STD_ID_MAX):
            warn("%s skipped: the ID does not fit its frame format" % tag)
            continue
        if (m.is_extended_frame, m.frame_id) in seen:
            warn("%s skipped: another message has the same ID" % tag)
            continue
        seen.add((m.is_extended_frame, m.frame_id))
        tops = [s for s in m.signals if s.is_multiplexer and s.multiplexer_signal is None]
        top = tops[0] if len(tops) == 1 else None             # the one multiplexor single-level multiplexing has
        sigs = []
        for s in m.signals:
            why = None
            if not 1 <= s.length <= 8 * CLASSIC_DATA_MAX:
                why = "%d bits" % s.length
            elif s.is_float and s.length != FLOAT_BITS:
                why = "a %d-bit float (double)" % s.length
            elif s.is_multiplexer and s is not top:
                why = "a multiplexor of extended multiplexing"
            elif s.multiplexer_signal is not None and (top is None or s.multiplexer_signal != top.name
                                                       or len(s.multiplexer_ids or []) != 1):
                why = "extended multiplexing (SG_MUL_VAL_)"
            elif s.multiplexer_signal is not None and s.multiplexer_ids[0] > U16_MAX:
                why = "multiplexor value %d does not fit 16 bits" % s.multiplexer_ids[0]
            if why:
                warn("%s: signal %s skipped: %s" % (tag, s.name, why))
                continue
            sigs.append(s)
        sigs.sort(key=lambda s: not s.is_multiplexer)          # stable: the multiplexor first, the rest in order
        out.append((m, sigs))
    return out


def raw_bits(value, length):
    """A raw value as its unsigned bits (a negative value-table key of a signed signal: two's complement)."""
    return int(value) & ((1 << length) - 1)


def table_values(sig, warn=lambda w: None):
    """The signal's value-table entries the table holds: [(raw bits, text)] sorted by raw. None for a float signal
    (its value is not a raw count), none whose raw needs more than 32 bits; warn says what was left out."""
    if sig.is_float:
        if sig.choices:
            warn("value table skipped (a float signal's value is not a raw count)")
        return []
    out = []
    for k, text in sorted((sig.choices or {}).items(), key=lambda kv: raw_bits(kv[0], sig.length)):
        r = raw_bits(k, sig.length)
        if r > U32_MAX:
            warn("value-table entry %d skipped (more than 32 bits)" % k)
            continue
        out.append((r, str(text)))
    return out


def f32(x):
    """x as the table holds it: the nearest float32."""
    return F32.unpack(F32.pack(x))[0]


def round_half_away(v):
    """can_dbc.c's round_half_away, for |v| < EXACT_MAX."""
    i = int(v)
    frac = v - float(i)
    if frac >= ROUND_HALF:
        i += 1
    elif frac <= -ROUND_HALF:
        i -= 1
    return i


def held_step(x):
    """can_dbc.c's held_step: (d, w), the fewest decimals d whose whole number w = x * 10^d (rounded) stores back as
    the same float32 x, or None (a finer step, one too large to tell, a NaN or an infinity). The same IEEE double
    operations as the C, so the same answer."""
    for d in range(DECIMALS_MAX + 1):
        s = x * float(10 ** d)
        if not abs(s) < EXACT_MAX:
            return None
        w = round_half_away(s)
        if f32(float(w) / float(10 ** d)) == x:
            return d, w
    return None


def held_text(x):
    """A factor or offset as the unit reads it from its float32 (the decimal held_step finds, else the float32's own
    value)."""
    h = held_step(f32(x))
    return str(Decimal(h[1]).scaleb(-h[0])) if h else repr(f32(x))


def compile_db(db, warn):
    """cantools database -> table bytes."""
    strs = bytearray(b"\0")                                    # offset 0: the empty string
    offs = {b"": 0}

    def string(b):
        if b not in offs:
            offs[b] = len(strs)
            strs.extend(b + b"\0")
        return offs[b]

    msgs, sigs, vals = [], [], []
    for m, ss in select(db, warn):
        if len(sigs) + len(ss) > U16_MAX:
            raise SystemExit("too many signals for the table (first_sig is 16 bits)")
        first = len(sigs)
        for s in ss:
            tag = "message %s signal %s" % (m.name, s.name)
            entries = [(r, string(cut(text, "value text", warn)))
                       for r, text in table_values(s, lambda w, tag=tag: warn("%s: %s" % (tag, w)))]
            for what, x in (("factor", s.scale), ("offset", s.offset)):
                held = held_step(f32(x))
                if not s.is_float and (held or step_decimals(x) is not None) \
                        and (not held or Decimal(held[1]).scaleb(-held[0]) != Decimal(repr(float(x)))):
                    warn("%s: %s %r reads as %s on the unit (a float32 keeps about 7 digits)"
                         % (tag, what, float(x), held_text(x)))
            if len(vals) + len(entries) > U16_MAX:
                raise SystemExit("too many value-table entries for the table (val_first is 16 bits)")
            flags = ((SIG_BIG_ENDIAN if s.byte_order == "big_endian" else 0) | (SIG_SIGNED if s.is_signed else 0)
                     | (SIG_FLOAT if s.is_float else 0) | (SIG_MUXER if s.is_multiplexer else 0)
                     | (SIG_MUXED if s.multiplexer_signal is not None else 0))
            mux_val = s.multiplexer_ids[0] if s.multiplexer_signal is not None else 0
            sigs.append(struct.pack(SIG_FMT, string(cut(s.name, "signal name", warn)), string(cut(s.unit, "unit", warn)),
                                    float(s.scale), float(s.offset), s.start, s.length, flags, mux_val, len(vals),
                                    len(entries), 0, 0))
            vals.extend(struct.pack(VAL_FMT, r, t) for r, t in entries)
        mux = next((i for i, s in enumerate(ss) if s.is_multiplexer), MUX_NONE)
        msgs.append(struct.pack(MSG_FMT, m.frame_id, string(cut(m.name, "message name", warn)), first, len(ss),
                                m.length, MSG_EXT if m.is_extended_frame else 0, mux, 0))
    if len(msgs) > U16_MAX:
        raise SystemExit("too many messages for the table (n_msgs is 16 bits)")
    off_msgs = HDR_SIZE
    off_sigs = off_msgs + MSG_SIZE * len(msgs)
    off_vals = off_sigs + SIG_SIZE * len(sigs)
    off_strs = off_vals + VAL_SIZE * len(vals)
    hdr = struct.pack(HDR_FMT, MAGIC, VERSION, len(msgs), len(sigs), off_msgs, off_sigs, off_vals, len(vals), off_strs,
                      len(strs), 0)
    return hdr + b"".join(msgs) + b"".join(sigs) + b"".join(vals) + bytes(strs)


def read_table(blob):
    """The reference reader: table bytes -> {"msgs": [...]} with every offset and length checked, as can_dbc.c does.
    Raises ValueError on a table it would refuse."""
    if len(blob) < HDR_SIZE:
        raise ValueError("shorter than its header")
    (magic, version, n_msgs, n_sigs, off_msgs, off_sigs, off_vals, n_vals, off_strs, len_strs,
     _) = struct.unpack_from(HDR_FMT, blob)
    if magic != MAGIC or version != VERSION:
        raise ValueError("not a version %d table (magic %08X version %d)" % (VERSION, magic, version))
    for what, off, n, size in (("messages", off_msgs, n_msgs, MSG_SIZE), ("signals", off_sigs, n_sigs, SIG_SIZE),
                               ("values", off_vals, n_vals, VAL_SIZE), ("strings", off_strs, len_strs, 1)):
        if off + n * size > len(blob):
            raise ValueError("%s outside the table" % what)

    def string(off):
        if off >= len_strs:
            raise ValueError("string offset %d outside the string area" % off)
        end = blob.find(b"\0", off_strs + off, off_strs + len_strs)
        return blob[off_strs + off:end if end >= 0 else off_strs + len_strs].decode(errors="replace")

    msgs = []
    for i in range(n_msgs):
        fid, name, first, n, dlc, flags, mux, _ = struct.unpack_from(MSG_FMT, blob, off_msgs + i * MSG_SIZE)
        if first + n > n_sigs or (mux != MUX_NONE and mux >= n):
            raise ValueError("message %d: signals outside the table" % i)
        sigs = []
        for j in range(first, first + n):
            (sname, unit, factor, offset, start, length, sflags, mux_val, val_first, val_n, _,
             _) = struct.unpack_from(SIG_FMT, blob, off_sigs + j * SIG_SIZE)
            if not 1 <= length <= 64 or val_first + val_n > n_vals or ((sflags & SIG_MUXED) and mux == MUX_NONE):
                raise ValueError("signal %d: malformed" % j)
            values = [struct.unpack_from(VAL_FMT, blob, off_vals + k * VAL_SIZE) for k in range(val_first, val_first + val_n)]
            sigs.append({"name": string(sname), "unit": string(unit), "factor": factor, "offset": offset,
                         "start": start, "len": length, "flags": sflags, "mux_val": mux_val,
                         "values": [(r, string(t)) for r, t in values]})
        msgs.append({"id": fid, "ext": bool(flags & MSG_EXT), "name": string(name), "dlc": dlc,
                     "mux": None if mux == MUX_NONE else mux, "sigs": sigs})
    return {"msgs": msgs, "len": len(blob)}


def step_decimals(x):
    """Decimals the DBC's own step needs: the fewest d (at most DECIMALS_MAX) with x * 10^d whole, else None (a finer
    step). x as the DBC writes it (repr of the parsed float); what the unit holds is held_step's."""
    d = Decimal(repr(float(x)))
    for n in range(DECIMALS_MAX + 1):
        if (d.scaleb(n)) == d.scaleb(n).to_integral_value():
            return n
    return None


def number_text(value, decimals, trim):
    """A Decimal as the unit prints it: rounded half away from zero to decimals, never "-0", "big" from PRINT_MAX
    on; trim drops trailing zeros (a float signal's value)."""
    if value.is_nan():
        return "nan"
    if not value.is_finite() or abs(value) >= PRINT_MAX:
        return "big"
    q = value.quantize(Decimal(1).scaleb(-decimals), rounding=ROUND_HALF_UP)
    if abs(q) >= PRINT_MAX:
        return "big"
    if q == 0:
        q = abs(q)
    s = "{:f}".format(q)
    if trim and "." in s:
        s = s.rstrip("0").rstrip(".")
    return s


def unit_number(sig, raw):
    """raw * factor + offset as can_dbc.c's number_text works it out, from the float32 factor and offset the table
    holds: in whole units of the last decimal when both have a decimal step (held_step), else in doubles."""
    factor, offset = f32(sig.scale), f32(sig.offset)
    hf, ho = (None, None) if sig.is_float else (held_step(factor), held_step(offset))
    if hf and ho:
        d = max(hf[0], ho[0])
        f, o = hf[1] * 10 ** (d - hf[0]), ho[1] * 10 ** (d - ho[0])
        if INT64_MIN <= f <= INT64_MAX and INT64_MIN <= o <= INT64_MAX:
            scaled = int(raw) * f
            if not INT64_MIN <= scaled <= INT64_MAX or not INT64_MIN <= scaled + o <= INT64_MAX \
                    or abs(scaled + o) >= PRINT_MAX * 10 ** d:
                return "big"
            return number_text(Decimal(scaled + o).scaleb(-d), d, False)
    v = float(raw) if sig.is_float else float(int(raw))
    v = v * factor
    v = v + offset
    if math.isnan(v):
        return "nan"
    limit = PRINT_MAX * 10 ** DECIMALS_MAX
    scaled = v * float(10 ** DECIMALS_MAX)
    whole = round_half_away(scaled) if abs(scaled) < limit else limit
    if abs(whole) >= limit:
        return "big"
    return number_text(Decimal(whole).scaleb(-DECIMALS_MAX), DECIMALS_MAX, sig.is_float)


def value_text(sig, raw):
    """The text the unit shows for a signal's raw value (cantools Signal, raw as cantools decodes it unscaled): the
    value-table text of an entry the table holds, else the value as the unit works it out (unit_number), with the
    unit."""
    for r, text in table_values(sig):
        if r == raw_bits(raw, sig.length):
            return clip(text)
    unit = clip(sig.unit)
    return unit_number(sig, raw) + (" " + unit if unit else "")


def table_text(t):
    lines = ["table: %d bytes, %d messages" % (t["len"], len(t["msgs"]))]
    for m in t["msgs"]:
        lines.append("%s %s  dlc %d%s" % (("%08Xx" % m["id"]) if m["ext"] else ("%03X" % m["id"]), m["name"], m["dlc"],
                                          "" if m["mux"] is None else "  mux %s" % m["sigs"][m["mux"]]["name"]))
        for s in m["sigs"]:
            f = s["flags"]
            kind = ("@0" if f & SIG_BIG_ENDIAN else "@1") + ("-" if f & SIG_SIGNED else "+") + \
                (" float" if f & SIG_FLOAT else "") + (" M" if f & SIG_MUXER else "") + \
                (" m%d" % s["mux_val"] if f & SIG_MUXED else "")
            lines.append("    %-31s %2d|%-2d%s (%g,%g) \"%s\"%s" % (
                s["name"], s["start"], s["len"], kind, s["factor"], s["offset"], s["unit"],
                "" if not s["values"] else "  " + ", ".join("%d=%s" % v for v in s["values"])))
    return "\n".join(lines)


def by_key(db):
    """{(extended, id): message}: cantools' own lookup by frame ID does not tell the two formats apart."""
    return {(m.is_extended_frame, m.frame_id): m for m in db.messages}


def load_dbc(path):
    import cantools
    return cantools.database.load_file(path, database_format="dbc", strict=False)


SELFTEST_DBC = """VERSION ""
NS_ :
BS_:
BU_: A B
BO_ 100 Plain: 8 A
 SG_ Lo : 3|12@1+ (0.1,-40) [0|0] "degC" B
 SG_ Hi : 21|11@0- (1,0) [0|0] "" B
BO_ 2147484160 Ext: 8 A
 SG_ F : 0|32@1- (1,0) [0|0] "bar" B
 SG_ D : 0|64@1- (1,0) [0|0] "" B
BO_ 200 Mux: 8 A
 SG_ Sel M : 0|8@1+ (1,0) [0|0] "" B
 SG_ Inner m1M : 8|8@1+ (1,0) [0|0] "" B
 SG_ Leaf m2 : 16|8@1+ (1,0) [0|0] "" B
 SG_ Deep m3 : 24|8@1+ (1,0) [0|0] "" B
 SG_ Plain : 56|8@1+ (1,0) [0|0] "" B
BO_ 300 Fd: 64 A
 SG_ X : 0|8@1+ (1,0) [0|0] "" B
BO_ 400 NameLongerThanThirtyOneCharactersHere: 8 A
 SG_ Wide : 0|40@1+ (1,0) [0|0] "" B
BO_ 500 Steps: 8 A
 SG_ Odd : 0|16@1+ (12345.67891,0) [0|0] "" B
 SG_ Sna : 16|40@1- (1,0) [0|0] "" B
VAL_ 100 Hi -1 "minus one" 5 "five" ;
VAL_ 400 Wide 1 "one" 4294967296 "too wide" ;
VAL_ 500 Sna -1 "SNA" 5 "five" ;
VAL_ 2147484160 F 0 "zero" ;
SIG_VALTYPE_ 2147484160 F : 1;
SIG_VALTYPE_ 2147484160 D : 2;
SG_MUL_VAL_ 200 Inner Sel 1-1;
SG_MUL_VAL_ 200 Leaf Sel 2-2;
SG_MUL_VAL_ 200 Deep Inner 3-3;
"""


def selftest():
    fails = []
    with tempfile.TemporaryDirectory(prefix="dbc_compile_") as d:
        path = os.path.join(d, "t.dbc")
        with open(path, "w") as f:
            f.write(SELFTEST_DBC)
        db = load_dbc(path)
        warns = []
        blob = compile_db(db, warns.append)
        out = os.path.join(d, "t.bin")
        main([path, "-o", out], warn=lambda w: None)
        if open(out, "rb").read() != blob:
            fails.append("the command line wrote other bytes")
    t = read_table(blob)
    for want in ("message Fd (0x12C) skipped", "signal D skipped: a 64-bit float", "signal Inner skipped",
                 "signal Deep skipped", "'NameLongerThanThirtyOneCharactersHere' cut", "entry 4294967296 skipped",
                 "signal F: value table skipped", "signal Sna: value-table entry -1 skipped",
                 "signal Odd: factor 12345.67891 reads as 12345.679"):
        if not any(want in w for w in warns):
            fails.append("no warning '%s' in %r" % (want, warns))
    got = [(m["ext"], m["id"]) for m in t["msgs"]]
    msgs = by_key(db)
    if got != [(False, 100), (False, 200), (False, 400), (False, 500), (True, 512)]:
        fails.append("messages %r" % got)
    for m in t["msgs"]:
        cm = msgs[(m["ext"], m["id"])]
        if cm.is_extended_frame != m["ext"] or cm.length != m["dlc"] or clip(cm.name) != m["name"]:
            fails.append("message %s: %r" % (cm.name, m))
        for s in m["sigs"]:
            cs = cm.get_signal_by_name(s["name"])
            f = s["flags"]
            if (cs.start, cs.length, cs.byte_order == "big_endian", cs.is_signed, cs.is_float, cs.unit or "") != \
                    (s["start"], s["len"], bool(f & SIG_BIG_ENDIAN), bool(f & SIG_SIGNED), bool(f & SIG_FLOAT), s["unit"]):
                fails.append("signal %s: %r" % (cs.name, s))
            if struct.unpack("<ff", struct.pack("<ff", cs.scale, cs.offset)) != (s["factor"], s["offset"]):
                fails.append("signal %s scaling: %r" % (cs.name, s))
            if s["values"] != table_values(cs):
                fails.append("signal %s values: %r" % (cs.name, s["values"]))
            if bool(f & SIG_MUXED) and (m["mux"] is None or s["mux_val"] != cs.multiplexer_ids[0]):
                fails.append("signal %s mux: %r" % (cs.name, s))
    mux = next(m for m in t["msgs"] if m["id"] == 200)
    if [s["name"] for s in mux["sigs"]] != ["Sel", "Leaf", "Plain"] or mux["mux"] != 0:
        fails.append("multiplexed message: %r" % mux)
    for bad, why in ((blob[:HDR_SIZE - 1], "short"), (b"X" + blob[1:], "magic"), (blob[:-1], "strings cut")):
        try:
            read_table(bad)
            fails.append("a table with a bad %s read" % why)
        except ValueError:
            pass
    sig = msgs[(False, 100)].get_signal_by_name("Hi")
    for raw, want in ((-1, "minus one"), (2047, "minus one"), (5, "five"), (-3, "-3")):
        if value_text(sig, raw) != want:
            fails.append("value_text(Hi, %d) = %r" % (raw, value_text(sig, raw)))
    lo = msgs[(False, 100)].get_signal_by_name("Lo")
    for raw, want in ((0, "-40.0 degC"), (405, "0.5 degC"), (400, "0.0 degC")):
        if value_text(lo, raw) != want:
            fails.append("value_text(Lo, %d) = %r" % (raw, value_text(lo, raw)))
    for v, d, trim, want in (("-0.00004", 4, False, "0.0000"), ("-0.00005", 4, False, "-0.0001"), ("2.5", 0, False, "3"),
                             ("-2.5", 0, False, "-3"), ("999999999.4", 0, False, "999999999"),
                             ("999999999.5", 0, False, "big"), ("1.5000", 4, True, "1.5"), ("NaN", 4, True, "nan")):
        if number_text(Decimal(v), d, trim) != want:
            fails.append("number_text(%s, %d) = %r" % (v, d, number_text(Decimal(v), d, trim)))
    for x, want in ((0.1, 1), (0.25, 2), (1, 0), (0.03125, None), (-40.5, 1), (100, 0)):
        if step_decimals(x) != want:
            fails.append("step_decimals(%r) = %r" % (x, step_decimals(x)))
    # what the table's float32 holds: a step it still tells apart is never taken as whole
    for x, want in ((0.1, (1, 1)), (1, (0, 1)), (0.03125, None), (-40.5, (1, -405)), (200000.1, (1, 2000001)),
                    (600000.5, (1, 6000005)), (12345.67891, (3, 12345679)), (1e16, None), (float("nan"), None)):
        if held_step(f32(x)) != want:
            fails.append("held_step(%r) = %r" % (x, held_step(f32(x))))
    wide, sna = msgs[(False, 400)].get_signal_by_name("Wide"), msgs[(False, 500)].get_signal_by_name("Sna")
    for sig, raw, want in ((wide, 1, "one"), (wide, 4294967296, "big"), (wide, 2, "2"), (sna, -1, "-1"), (sna, 5, "five")):
        if value_text(sig, raw) != want:
            fails.append("value_text(%s, %d) = %r" % (sig.name, raw, value_text(sig, raw)))
    # the unit's arithmetic: a decimal step exactly, past int64 the double path, "big" only for a large value
    for scale, offset, raw, want in ((1, 600000.5, 0, "600000.5"), (1, 200000.1, 0, "200000.1"),
                                     (600000.5, 0, 1, "600000.5"), (12345.67891, 0, 1, "12345.679"),
                                     (0.5, 0, 3, "1.5"), (1e15, 0.0001, 0, "0.0001"), (-1e15, 0.0001, 0, "0.0001"),
                                     (1e15, 0.0001, 1, "big"), (1e16, 0, 0, "0.0000")):
        sig = types.SimpleNamespace(is_float=False, is_signed=False, choices=None, scale=scale, offset=offset,
                                    unit="", length=16)
        if value_text(sig, raw) != want:
            fails.append("value_text(%r, %r, %d) = %r" % (scale, offset, raw, value_text(sig, raw)))
    print("dbc_compile selftest: %s" % ("FAILED\n  " + "\n  ".join(fails) if fails else "OK"))
    return 1 if fails else 0


def main(argv=None, warn=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("dbc", nargs="?")
    ap.add_argument("-o", "--out", help="the table file to write")
    ap.add_argument("--report", action="store_true", help="print the table as read back")
    ap.add_argument("--check", metavar="TABLE", help="read a table back and print it")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args(argv)
    if a.selftest:
        return selftest()
    if a.check:
        try:
            print(table_text(read_table(open(a.check, "rb").read())))
        except ValueError as e:
            print("%s: %s" % (a.check, e), file=sys.stderr)
            return 1
        return 0
    if not a.dbc or not a.out:
        ap.error("give IN.dbc and -o OUT.bin (or --check TABLE, --selftest)")
    warn = warn or (lambda w: print("warning: " + w, file=sys.stderr))
    blob = compile_db(load_dbc(a.dbc), warn)
    with open(a.out, "wb") as f:
        f.write(blob)
    if a.report:
        print(table_text(read_table(blob)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
