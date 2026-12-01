#!/usr/bin/env python3
"""Compare what a CAN bus does before and after an event mark, or in two captures (bus_capture.py's .csv).

    bus_compare.py CAPTURE.csv [--mark N ...] [--before S] [--after S] [--json]
    bus_compare.py BASELINE.csv CAPTURE.csv [--json]
    bus_compare.py --selftest

One capture: for each mark (all of them, or the numbers given), the window before it against the window after it
(marks are what you press when you act on the car: a switch, a pedal, a button). Two captures: the whole of the
first (the baseline) against the whole of the second.

Per comparison the report lists:
  new / gone IDs      seen in only one of the two windows.
  rate changes        IDs whose frames per second changed by more than RATE_CHANGE_FRACTION.
  changed bits        per ID and byte, the bits that were constant in the first window and differ in the second:
                      the likely effect of the action.
  noisy bits          bits that already changed by themselves in the first window (counters, checksums, live
                      values). They are listed apart and never counted as an effect.
  settled bits        noisy in the first window but constant in the second (a counter that stopped: a node that
                      went quiet or changed state).
Only whole frames without errors count as frames; frames with errors and lost records are counted per window, since
a gap can fake a gone ID or a rate change.
"""
import argparse
import csv
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bus_capture import CSV_COLUMNS  # noqa: E402  (the columns written by the capture tool)

# Window around a mark. 2 s holds at least two frames of a 1 Hz message and is short enough that the bus
# has not changed state again (the next action) inside it.
WINDOW_S = 2.0
# A rate counts as changed when it differs by more than this share of the larger of the two rates. Frame counts
# in a window jitter by one frame at the edges (5 % for a 10 Hz ID over 2 s); 30 % is well above that.
RATE_CHANGE_FRACTION = 0.3
# ... and only when the counts differ by at least this many frames: a 1 Hz ID gives 2 frames in 2 s, and one
# frame more or less is already 50 %.
RATE_MIN_DELTA_FRAMES = 3
# Fewer frames of an ID in the first window than this cannot show a counter changing, so the "noisy" split is
# unknown and the entry is flagged low confidence.
NOISE_MIN_FRAMES = 3
# Rates are per second; a window or capture shorter than this gives no rate comparison (a mark this close to the
# capture's start or end), so one frame does not read as a thousand per second.
MIN_DURATION_S = 1.0
FIELD_EOF = "eof"            # bus_capture's field name of a frame that ran to its end
KIND_CAN, KIND_BROKEN, KIND_MARK = "can", "can_broken", "mark"
KIND_LOSSES = ("lost_core", "lost_ring", "restart")


def load_csv(path):
    """bus_capture's .csv -> {"frames": [...], "marks": [...], "losses": [...], "errors": [...]} sorted by time.

    frames: clean CAN frames (t, id, ext, rtr, dlc, data); errors: times of frames with errors or broken ones;
    marks: (t, number, source); losses: (t, kind, count)."""
    frames, marks, losses, errors = [], [], [], []
    with open(path, newline="") as f:
        rd = csv.DictReader(f)
        missing = [c for c in CSV_COLUMNS if c not in (rd.fieldnames or [])]
        if missing:
            raise ValueError("%s: not a bus_capture csv (columns missing: %s)" % (path, ", ".join(missing)))
        for r in rd:
            t, kind = float(r["time_s"]), r["kind"]
            if kind == KIND_CAN and not r["errors"] and r["field"] == FIELD_EOF:
                data = [int(x, 16) for x in r["data"].split()]
                frames.append({"t": t, "id": r["id"], "ext": bool(int(r["ext"])), "rtr": bool(int(r["rtr"])),
                               "dlc": int(r["dlc"]), "data": data})
            elif kind in (KIND_CAN, KIND_BROKEN):
                errors.append(t)
            elif kind == KIND_MARK:
                parts = r["detail"].split()
                marks.append({"t": t, "n": int(parts[0]), "src": parts[1] if len(parts) > 1 else "",
                              "no_time": "no time" in r["detail"]})
            elif kind in KIND_LOSSES:
                losses.append((t, kind, int(r["detail"] or 1)))
    for lst in (frames, marks):
        lst.sort(key=lambda x: x["t"])
    errors.sort()
    losses.sort()
    return {"frames": frames, "marks": marks, "losses": losses, "errors": errors}


class Profile:
    """What one window of a capture shows: per ID the frame count, the DLCs, and per byte the bits seen as 1
    ever (or_mask) and as 1 always (and_mask). A bit is constant when it is 1 in both masks or 0 in both;
    the bits in or_mask but not in and_mask changed within the window."""

    def __init__(self, duration, errors=0, lost=0):
        self.duration, self.errors, self.lost, self.ids = duration, errors, lost, {}

    def add(self, f):
        e = self.ids.setdefault(f["id"], {"n": 0, "dlcs": set(), "bytes": {}})
        e["n"] += 1
        e["dlcs"].add(f["dlc"])
        for i, b in enumerate(f["data"]):
            m = e["bytes"].setdefault(i, {"or": 0, "and": 0xFF, "n": 0})
            m["or"] |= b
            m["and"] &= b
            m["n"] += 1


def capture_span(cap):
    """The first and last record's times; (None, None) for an empty capture."""
    ts = [f["t"] for f in cap["frames"]] + cap["errors"] + [t for t, _, _ in cap["losses"]]
    return (min(ts), max(ts)) if ts else (None, None)


def window_profile(cap, t0, t1):
    """Frames with t0 <= t < t1, the window cut to the capture's span (a mark near its start or end has a shorter
    window: its rates are over the time there is, not the time asked for)."""
    first, last = capture_span(cap)
    if first is not None:
        t0, t1 = max(t0, first), min(t1, last)
    p = Profile(max(t1 - t0, 0),
                errors=sum(1 for t in cap["errors"] if t0 <= t < t1),
                lost=sum(n for t, _, n in cap["losses"] if t0 <= t < t1))
    for f in cap["frames"]:
        if t0 <= f["t"] < t1:
            p.add(f)
    return p


def whole_profile(cap):
    """All of a capture, its duration the span of its records."""
    ts = [f["t"] for f in cap["frames"]] + cap["errors"] + [t for t, _, _ in cap["losses"]]
    p = Profile((max(ts) - min(ts)) if ts else 0, errors=len(cap["errors"]), lost=sum(n for _, _, n in cap["losses"]))
    for f in cap["frames"]:
        p.add(f)
    return p


def compare(a, b):
    """Profile a (first window / baseline) against profile b -> dict (all plain types, ready for JSON)."""
    out = {"new": sorted(set(b.ids) - set(a.ids)), "gone": sorted(set(a.ids) - set(b.ids)), "rates": [],
           "ids": [], "errors": [a.errors, b.errors], "lost": [a.lost, b.lost],
           "frames": [sum(e["n"] for e in a.ids.values()), sum(e["n"] for e in b.ids.values())]}
    for fid in sorted(set(a.ids) & set(b.ids)):
        ea, eb = a.ids[fid], b.ids[fid]
        if a.duration < MIN_DURATION_S or b.duration < MIN_DURATION_S:
            out["short"] = True                        # a window (cut by the capture's start or end) too short for rates
            continue
        ra, rb = ea["n"] / a.duration, eb["n"] / b.duration
        if abs(ra - rb) > RATE_CHANGE_FRACTION * max(ra, rb) and abs(ea["n"] - eb["n"]) >= RATE_MIN_DELTA_FRAMES:
            out["rates"].append({"id": fid, "before_hz": round(ra, 2), "after_hz": round(rb, 2),
                                 "n_before": ea["n"], "n_after": eb["n"]})
        entry = {"id": fid, "changed": [], "noisy": [], "settled": [], "dlc": None, "low_confidence": False}
        if ea["dlcs"] != eb["dlcs"]:
            entry["dlc"] = [sorted(ea["dlcs"]), sorted(eb["dlcs"])]
        for i in sorted(set(ea["bytes"]) & set(eb["bytes"])):
            ma, mb = ea["bytes"][i], eb["bytes"][i]
            noisy_a = ma["or"] & ~ma["and"] & 0xFF
            if noisy_a:
                entry["noisy"].append({"byte": i, "mask": "%02X" % noisy_a})
            if ma["n"] < NOISE_MIN_FRAMES or mb["n"] < NOISE_MIN_FRAMES:
                entry["low_confidence"] = True             # too few frames on either side to tell moving bits
            noisy_b = mb["or"] & ~mb["and"] & 0xFF
            settled = noisy_a & ~noisy_b & 0xFF
            if settled:
                entry["settled"].append({"byte": i, "mask": "%02X" % settled, "value": "%02X" % (mb["and"] & settled)})
            # constant before (not noisy), different after: it reads 1 somewhere after if it was 0, 0 if it was 1
            changed = ((~ma["or"] & mb["or"]) | (ma["and"] & ~mb["and"])) & ~noisy_a & 0xFF
            if changed:
                entry["changed"].append({
                    "byte": i, "mask": "%02X" % changed,
                    "before": "%02X" % (ma["and"] & changed),
                    "after": "%02X" % (mb["and"] & changed) if not (noisy_b & changed) else "toggles",
                    "byte_before": "%02X" % ma["and"] if not noisy_a else "varies",
                    "byte_after": "%02X" % mb["and"] if not noisy_b else "varies"})
        out["ids"].append(entry)
    out["ids"] = [e for e in out["ids"] if e["changed"] or e["noisy"] or e["settled"] or e["dlc"]]
    return out


def mark_windows(cap, numbers, before_s, after_s):
    """[(label, result)] for the chosen marks (all when numbers is empty)."""
    res = []
    for m in cap["marks"]:
        if numbers and m["n"] not in numbers:
            continue
        label = "mark %d (%s) at %.3f s" % (m["n"], m["src"], m["t"])
        if m["no_time"]:
            res.append((label, {"error": "the mark has no time (no record had been taken yet)"}))
            continue
        r = compare(window_profile(cap, m["t"] - before_s, m["t"]), window_profile(cap, m["t"], m["t"] + after_s))
        r["mark"] = m["n"]
        res.append((label, r))
    return res


def text_report(label, r):
    if "error" in r:
        return "== %s\n  %s\n" % (label, r["error"])
    L = ["== %s" % label,
         "  frames %d -> %d; frames with errors %d -> %d; lost records %d -> %d"
         % (r["frames"][0], r["frames"][1], r["errors"][0], r["errors"][1], r["lost"][0], r["lost"][1])]
    if r["lost"][0] or r["lost"][1]:
        L.append("  WARNING: records were lost in a window: new/gone IDs and rates may be false")
    if r.get("short"):
        L.append("  rates: a window is cut short by the capture's start or end (under %.0f s): not compared" % MIN_DURATION_S)
    L.append("  new IDs:  " + (" ".join(r["new"]) or "-"))
    L.append("  gone IDs: " + (" ".join(r["gone"]) or "-"))
    for x in r["rates"]:
        L.append("  rate %s: %.1f Hz -> %.1f Hz (%d -> %d frames)" % (x["id"], x["before_hz"], x["after_hz"],
                                                                     x["n_before"], x["n_after"]))
    for e in r["ids"]:
        L.append("  ID %s%s" % (e["id"], "  (few frames before: noise unknown)" if e["low_confidence"] else ""))
        if e["dlc"]:
            L.append("    DLC %s -> %s" % tuple(e["dlc"]))
        for c in e["changed"]:
            L.append("    CHANGED byte %d bits %s: %s -> %s (byte %s -> %s)"
                     % (c["byte"], c["mask"], c["before"], c["after"], c["byte_before"], c["byte_after"]))
        for c in e["settled"]:
            L.append("    settled byte %d bits %s: stopped changing at %s" % (c["byte"], c["mask"], c["value"]))
        if e["noisy"]:
            L.append("    noisy (changed by themselves before): " + ", ".join("byte %d bits %s" % (n["byte"], n["mask"])
                                                                              for n in e["noisy"]))
    return "\n".join(L) + "\n"


def selftest():
    fails = []
    SEC = 100                                          # synthetic frames per second of the fastest ID

    def gen(t0, secs, post):
        rows = []
        for k in range(int(secs * SEC)):
            t = t0 + k / SEC
            c = int(round(t * SEC))
            can = [(0x100, [c & 255, 5 if post else 0, (c & 255) ^ 0xFF, 0x11], 1),   # counter, checksum, a byte that moves
                   (0x400, [7], 2 if post else 10),                                     # 10 Hz -> 50 Hz
                   (0x500, [1, 2, 3], 10)]
            if not post:
                can.append((0x300, [1, 2], 5))                                          # 20 Hz, gone after
            else:
                can.append((0x200, [0xAA], 10))                                         # 10 Hz, new after
            for fid, data, every in can:
                if k % every == 0:
                    rows.append({"time_s": "%.6f" % t, "ts_cycles": 0, "load": 1, "kind": "can", "id": "%03X" % fid,
                                 "ext": 0, "rtr": 0, "dlc": len(data), "data": " ".join("%02X" % b for b in data),
                                 "errors": "", "field": "eof", "matched": 0, "detail": ""})
        return rows

    def write_csv(path, rows):
        with open(path, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=CSV_COLUMNS, restval="")
            w.writeheader()
            w.writerows(rows)

    mark = {"time_s": "10.000000", "kind": "mark", "load": 1, "ts_cycles": 0, "detail": "1 key "}
    err = {"time_s": "10.500000", "kind": "can", "id": "123", "ext": 0, "rtr": 0, "dlc": 1, "data": "01",
           "errors": "crc", "field": "crc", "load": 1, "ts_cycles": 0}
    lost = {"time_s": "11.000000", "kind": "lost_core", "load": 1, "ts_cycles": 0, "detail": "4"}
    d = tempfile.mkdtemp(prefix="bus_compare_")
    one, a_path, b_path = (os.path.join(d, n) for n in ("one.csv", "a.csv", "b.csv"))
    write_csv(one, gen(0, 10, False) + [mark] + gen(10, 10, True) + [err, lost])
    write_csv(a_path, gen(0, 10, False))
    write_csv(b_path, gen(0, 10, True))

    def check(r, tag):
        if r["new"] != ["200"] or r["gone"] != ["300"]:
            fails.append("%s new/gone: %r %r" % (tag, r["new"], r["gone"]))
        if [x["id"] for x in r["rates"]] != ["400"]:
            fails.append("%s rates: %r" % (tag, r["rates"]))
        ids = {e["id"]: e for e in r["ids"]}
        if sorted(ids) != ["100"]:
            fails.append("%s ids with findings: %r" % (tag, sorted(ids)))
            return
        e = ids["100"]
        if [(c["byte"], c["mask"], c["before"], c["after"]) for c in e["changed"]] != [(1, "05", "00", "05")]:
            fails.append("%s changed: %r" % (tag, e["changed"]))
        if [(n["byte"], n["mask"]) for n in e["noisy"]] != [(0, "FF"), (2, "FF")]:
            fails.append("%s noisy: %r" % (tag, e["noisy"]))

    cap = load_csv(one)
    res = mark_windows(cap, [], WINDOW_S, WINDOW_S)
    if len(res) != 1:
        fails.append("marks found: %d" % len(res))
    else:
        check(res[0][1], "mark")
        if res[0][1]["errors"] != [0, 1] or res[0][1]["lost"] != [0, 4]:
            fails.append("errors/lost per window: %r %r" % (res[0][1]["errors"], res[0][1]["lost"]))
        json.loads(json.dumps(res[0][1]))
        if "CHANGED byte 1" not in text_report(*res[0]):
            fails.append("text report lacks the change")
    if mark_windows(cap, [2], WINDOW_S, WINDOW_S):
        fails.append("mark filter")
    check(compare(whole_profile(load_csv(a_path)), whole_profile(load_csv(b_path))), "two files")
    print("bus_compare selftest: %s" % ("FAILED\n  " + "\n  ".join(fails) if fails else "OK"))
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("captures", nargs="*", help="CAPTURE.csv, or BASELINE.csv CAPTURE.csv")
    ap.add_argument("--mark", type=int, action="append", default=[], help="mark number (repeatable; default all)")
    ap.add_argument("--before", type=float, default=WINDOW_S, help="seconds before the mark (default %(default)s)")
    ap.add_argument("--after", type=float, default=WINDOW_S, help="seconds after the mark (default %(default)s)")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if len(a.captures) not in (1, 2):
        ap.error("give one capture, or a baseline and a capture")
    if len(a.captures) == 2:
        results = [("%s (baseline) -> %s" % tuple(a.captures),
                    compare(whole_profile(load_csv(a.captures[0])), whole_profile(load_csv(a.captures[1]))))]
    else:
        results = mark_windows(load_csv(a.captures[0]), a.mark, a.before, a.after)
        if not results:
            print("no matching marks in %s" % a.captures[0], file=sys.stderr)
            return 1
    if a.json:
        print(json.dumps([dict(r, label=label) for label, r in results], indent=2))
    else:
        print("\n".join(text_report(label, r) for label, r in results))
    return 0


if __name__ == "__main__":
    sys.exit(main())
