#!/usr/bin/env python3
"""Decode a bus capture's CAN frames with a CAN database (DBC): each frame of a message the database knows, with its
signals' values.

    bus_dbc.py CAR.dbc CAPTURE.csv [--csv]
    bus_dbc.py --selftest

Run as: uv run --quiet --with cantools python scripts/bus_dbc.py ... CAPTURE.csv is bus_capture.py's; only whole
frames without errors are decoded. Values are decoded by cantools and written exactly as the scope writes them
(dbc_compile.value_text: the value-table text, or the value with the decimals its factor needs, and the unit), over
the messages and signals the scope's table holds (dbc_compile.select): this is the reference the unit's decode is
checked against. A multiplexed signal is listed only in frames whose multiplexor selects it; a signal whose bits a
short frame did not carry is left out.

Text: one line per frame: time, ID, message, then name=value for each signal. --csv: one row per signal:
time_s, id, ext, message, signal, raw, text.
"""
import argparse
import csv
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dbc_compile as dc  # noqa: E402
from bus_capture import CSV_COLUMNS  # noqa: E402
from bus_compare import load_csv  # noqa: E402

OUT_COLUMNS = ("time_s", "id", "ext", "message", "signal", "raw", "text")


def decoder(db):
    """{(extended, id): (message, [signal, ...])} over what the table holds (its warnings are dbc_compile's)."""
    return {(m.is_extended_frame, m.frame_id): (m, sigs) for m, sigs in dc.select(db, lambda w: None)}


def decode(dec, frames):
    """Clean frames (bus_compare.load_csv) -> [(frame, message, [(signal, raw, text), ...])] for known messages."""
    out = []
    for f in frames:
        known = dec.get((f["ext"], int(f["id"], 16)))
        if known is None or f["rtr"]:
            continue
        m, sigs = known
        raw = m.decode(bytes(f["data"]), scaling=False, decode_choices=False, allow_truncated=True,
                       allow_excess=True, allow_unknown_mux=True)
        out.append((f, m, [(s, raw[s.name], dc.value_text(s, raw[s.name])) for s in sigs if s.name in raw]))
    return out


def text_lines(rows):
    for f, m, vals in rows:
        yield "%12.6f %s %s  %s" % (f["t"], f["id"], m.name, "  ".join("%s=%s" % (s.name, t) for s, _, t in vals))


def csv_rows(rows):
    for f, m, vals in rows:
        for s, raw, text in vals:
            yield {"time_s": "%.6f" % f["t"], "id": f["id"], "ext": int(f["ext"]), "message": m.name, "signal": s.name,
                   "raw": raw, "text": text}


SELFTEST_DBC = """VERSION ""
NS_ :
BS_:
BU_: A B
BO_ 256 Temps: 3 A
 SG_ Coolant : 0|8@1+ (1,-40) [0|0] "degC" B
 SG_ Mode : 8|2@1+ (1,0) [0|0] "" B
 SG_ Oil : 23|8@0+ (0.5,0) [0|0] "degC" B
BO_ 2148532224 Ext: 2 A
 SG_ Sel M : 0|8@1+ (1,0) [0|0] "" B
 SG_ A m0 : 8|8@1- (1,0) [0|0] "" B
 SG_ B m1 : 8|8@1+ (0.1,0) [0|0] "V" B
VAL_ 256 Mode 0 "Off" 2 "Auto" ;
"""


def selftest():
    fails = []

    def row(t, fid, ext, data, errors="", field="eof"):
        return {"time_s": "%.6f" % t, "ts_cycles": 0, "load": 1, "kind": "can", "id": fid, "ext": ext, "rtr": 0,
                "dlc": len(data), "data": " ".join("%02X" % b for b in data), "errors": errors, "field": field,
                "matched": 0, "detail": ""}

    rows = [row(1, "100", 0, [100, 2, 0x51]), row(2, "00100000", 1, [1, 0x7B]), row(3, "00100000", 1, [0, 0xFE]),
            row(4, "100", 1, [0, 0, 0]),                  # the same number as an extended ID: not in the database
            row(5, "200", 0, [1]),                        # not in the database
            row(6, "100", 0, [100, 2], "crc", "crc"),     # broken: not decoded
            row(7, "100", 0, [0, 1])]                     # short: Oil's byte did not come
    with tempfile.TemporaryDirectory(prefix="bus_dbc_") as d:
        dbc, cap = os.path.join(d, "t.dbc"), os.path.join(d, "c.csv")
        with open(dbc, "w") as f:
            f.write(SELFTEST_DBC)
        with open(cap, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=CSV_COLUMNS, restval="")
            w.writeheader()
            w.writerows(rows)
        got = decode(decoder(dc.load_dbc(dbc)), load_csv(cap)["frames"])
    want = [(1.0, [("Coolant", "60 degC"), ("Mode", "Auto"), ("Oil", "40.5 degC")]),
            (2.0, [("Sel", "1"), ("B", "12.3 V")]),
            (3.0, [("Sel", "0"), ("A", "-2")]),
            (7.0, [("Coolant", "-40 degC"), ("Mode", "1")])]
    have = [(f["t"], [(s.name, t) for s, _, t in vals]) for f, _, vals in got]
    if have != want:
        fails.append("decoded %r" % have)
    if not list(text_lines(got))[0].endswith("Temps  Coolant=60 degC  Mode=Auto  Oil=40.5 degC"):
        fails.append("text line %r" % list(text_lines(got))[0])
    c = list(csv_rows(got))
    if len(c) != 9 or set(c[0]) != set(OUT_COLUMNS) or c[3]["ext"] != 1 or c[4]["raw"] != 123:
        fails.append("csv rows %r" % c[:5])
    print("bus_dbc selftest: %s" % ("FAILED\n  " + "\n  ".join(fails) if fails else "OK"))
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("dbc", nargs="?")
    ap.add_argument("capture", nargs="?", help="bus_capture.py's .csv")
    ap.add_argument("--csv", action="store_true", help="one row per signal, as CSV")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.dbc or not a.capture:
        ap.error("give CAR.dbc and CAPTURE.csv")
    db = dc.load_dbc(a.dbc)
    dc.select(db, lambda w: print("warning: " + w, file=sys.stderr))
    rows = decode(decoder(db), load_csv(a.capture)["frames"])
    if a.csv:
        w = csv.DictWriter(sys.stdout, fieldnames=OUT_COLUMNS)
        w.writeheader()
        w.writerows(csv_rows(rows))
    else:
        for line in text_lines(rows):
            print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
