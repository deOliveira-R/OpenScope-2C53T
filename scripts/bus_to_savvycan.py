#!/usr/bin/env python3
"""Convert a bus_capture.py capture (.csv or the candump .log) to SavvyCAN's native CSV.

    bus_to_savvycan.py CAPTURE.csv|CAPTURE.log [--out FILE] [--absolute] [--no-dir]
    bus_to_savvycan.py --selftest

Output columns: Time Stamp,ID,Extended,Dir,Bus,LEN,D1..D8 -- SavvyCAN's native CSV as its own writer makes it
(framefileio.cpp saveNativeCSVFile, read 5 Dec 2026: ID as 8 hex digits, Extended true/false, Dir Rx, data bytes
as hex, unused data bytes 00, a comma after D8). --no-dir writes the older layout without the Dir column, which
SavvyCAN still reads. Time Stamp is in microseconds from the first frame, which gets
1000: the released SavvyCAN replaces a stamp of fewer than 4 digits with one of its own (--absolute: microseconds
on the capture's clock). The native layout has no remote-frame flag: SavvyCAN's writer puts a remote frame down with
LEN 0, and so does this tool (their number is printed). Only whole frames without errors are converted (the .csv
also holds broken ones and losses; the .log never does). Event marks cannot be carried: they are printed with
their offsets so they can be looked up in SavvyCAN's timeline.

SavvyCAN also reads bus_capture's candump .log as it is, and that keeps more: seen in the released V243_2
(5 Dec 2026), a remote frame stays a remote frame with its length and a data frame without data bytes is kept.
Use this CSV where the native layout is wanted. (The reader in SavvyCAN's master branch on that day is another
one: it leaves out data frames without data bytes and then does not recognise the file.)
"""
import argparse
import csv
import os
import re
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bus_compare  # noqa: E402  (reads the capture .csv)

US_PER_S = 1000000                  # SavvyCAN's time stamps are microseconds
BUS_NUMBER = 0                      # the scope has one CAN bus
REMOTE_LEN = 0                      # what SavvyCAN's own writer gives a remote frame (its payload is empty)
FIRST_STAMP_US = 1000               # SavvyCAN V243_2 (loadNativeCSVFile) takes a stamp only when it has more than 3
                                    # characters and invents one otherwise (seen on screen, 5 Dec 2026; its master
                                    # reads any number): the first frame gets the smallest stamp every version keeps
ROW_END = ""                        # SavvyCAN ends every data row with a comma: one empty last field
CAN_DATA_MAX = 8
EXT_ID_DIGITS = 8                   # candump writes 29-bit IDs with 8 hex digits, 11-bit with 3
LOG_LINE = re.compile(r"^\((\d+\.\d+)\)\s+\S+\s+([0-9A-Fa-f]+)#(R\d*|[0-9A-Fa-f]*)\s*$")


def load_log(path):
    """candump log -> frames in bus_compare's shape."""
    frames = []
    with open(path) as f:
        for line in f:
            m = LOG_LINE.match(line)
            if not m:
                continue
            t, ident, body = float(m.group(1)), m.group(2), m.group(3)
            rtr = body.startswith("R")
            data = [] if rtr else [int(body[i:i + 2], 16) for i in range(0, len(body), 2)]
            dlc = int(body[1:]) if rtr and len(body) > 1 else len(data)
            frames.append({"t": t, "id": ident.upper(), "ext": len(ident) == EXT_ID_DIGITS, "rtr": rtr,
                           "dlc": dlc, "data": data})
    return {"frames": frames, "marks": [], "losses": [], "errors": []}


def load(path):
    return load_log(path) if path.endswith(".log") else bus_compare.load_csv(path)


def rows(cap, absolute=False, with_dir=True):
    frames = cap["frames"]
    t0 = 0.0 if absolute or not frames else frames[0]["t"]
    head = ["Time Stamp", "ID", "Extended"] + (["Dir"] if with_dir else []) + ["Bus", "LEN"] + \
           ["D%d" % i for i in range(1, CAN_DATA_MAX + 1)]
    out = [head]
    first = 0 if absolute else FIRST_STAMP_US
    for f in frames:
        data = [] if f["rtr"] else f["data"][:CAN_DATA_MAX]
        length = REMOTE_LEN if f["rtr"] else min(f["dlc"], CAN_DATA_MAX)
        data = ["%02X" % b for b in data] + ["00"] * (CAN_DATA_MAX - len(data))
        out.append(["%d" % (round((f["t"] - t0) * US_PER_S) + first), "%08X" % int(f["id"], 16),
                    "true" if f["ext"] else "false"] + (["Rx"] if with_dir else []) +
                   [BUS_NUMBER, length] + data + [ROW_END])
    return out


def convert(path, out, absolute=False, with_dir=True):
    cap = load(path)
    with open(out, "w", newline="") as f:
        csv.writer(f, lineterminator="\n").writerows(rows(cap, absolute, with_dir))
    t0 = cap["frames"][0]["t"] if cap["frames"] and not absolute else 0.0
    for m in cap["marks"]:
        print("mark %d (%s) at %.6f s" % (m["n"], m["src"], m["t"] - t0))
    remote = sum(1 for f in cap["frames"] if f["rtr"])
    if remote:
        print("%d remote frames written with LEN %d (the layout has no remote flag)" % (remote, REMOTE_LEN))
    return len(cap["frames"])


def selftest():
    fails = []
    d = tempfile.mkdtemp(prefix="bus_savvy_")
    csv_path, log_path = os.path.join(d, "c.csv"), os.path.join(d, "c.log")
    spec = [(100.0, "123", False, False, [1, 2, 3], 3), (100.5, "18DAF110", True, True, [], 8),
            (101.25, "7FF", False, False, [0xFF] * 8, 8)]
    with open(csv_path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=bus_compare.CSV_COLUMNS, restval="")
        w.writeheader()
        for t, i, ext, rtr, data, dlc in spec:
            w.writerow({"time_s": "%.6f" % t, "kind": "can", "id": i, "ext": int(ext), "rtr": int(rtr), "dlc": dlc,
                        "data": " ".join("%02X" % b for b in data), "errors": "", "field": "eof", "load": 1})
        w.writerow({"time_s": "100.6", "kind": "can", "id": "123", "ext": 0, "rtr": 0, "dlc": 1, "data": "01",
                    "errors": "crc", "field": "crc", "load": 1})                     # must not be converted
        w.writerow({"time_s": "100.7", "kind": "mark", "load": 1, "detail": "1 key "})
    with open(log_path, "w") as f:
        for t, i, ext, rtr, data, dlc in spec:
            f.write("(%.6f) can0 %s#%s\n" % (t, i, ("R%d" % dlc) if rtr else "".join("%02X" % b for b in data)))
    out_c, out_l = os.path.join(d, "oc.csv"), os.path.join(d, "ol.csv")
    n_c, n_l = convert(csv_path, out_c), convert(log_path, out_l)
    got = list(csv.reader(open(out_c)))
    want = [["Time Stamp", "ID", "Extended", "Dir", "Bus", "LEN"] + ["D%d" % i for i in range(1, 9)],
            ["1000", "00000123", "false", "Rx", "0", "3", "01", "02", "03", "00", "00", "00", "00", "00", ""],
            ["501000", "18DAF110", "true", "Rx", "0", "0"] + ["00"] * 8 + [""],      # remote: LEN 0
            ["1251000", "000007FF", "false", "Rx", "0", "8"] + ["FF"] * 8 + [""]]
    raw = open(out_c).read().split("\n")
    if raw[0] != "Time Stamp,ID,Extended,Dir,Bus,LEN,D1,D2,D3,D4,D5,D6,D7,D8" or \
            raw[1] != "1000,00000123,false,Rx,0,3,01,02,03,00,00,00,00,00,":           # SavvyCAN's writer, byte for byte
        fails.append("csv text: %r" % raw[:2])
    if got != want:
        fails.append("csv conversion: %r" % got)
    if n_c != 3 or n_l != 3:
        fails.append("frame counts %d %d" % (n_c, n_l))
    got_l = list(csv.reader(open(out_l)))
    if got_l != want:
        fails.append("log conversion: %r" % got_l)
    if len(rows(load(csv_path), with_dir=False)[0]) != len(want[0]) - 1:
        fails.append("--no-dir")
    try:                                            # the .log parser against python-can's reader, when installed
        import can as pycan
        msgs = list(pycan.CanutilsLogReader(log_path))
        mine = load_log(log_path)["frames"]
        if [m.arbitration_id for m in msgs] != [int(f["id"], 16) for f in mine] or \
                [bytes(m.data) for m in msgs] != [bytes(f["data"]) for f in mine]:
            fails.append("python-can disagrees with the log parser")
        pc = "python-can cross-checks the log parser"
    except ImportError:
        pc = "python-can not installed: cross-check skipped"
    print("bus_to_savvycan selftest: %s: %s" % (pc, "FAILED\n  " + "\n  ".join(fails) if fails else "OK"))
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("capture", nargs="?")
    ap.add_argument("--out")
    ap.add_argument("--absolute", action="store_true", help="time stamps on the capture's clock, not from the first frame")
    ap.add_argument("--no-dir", action="store_true", help="leave out the Dir column (older SavvyCAN layout)")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.capture:
        ap.error("CAPTURE is needed")
    out = a.out or os.path.splitext(a.capture)[0] + "_savvycan.csv"
    n = convert(a.capture, out, a.absolute, not a.no_dir)
    print("%d frames written to %s" % (n, out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
