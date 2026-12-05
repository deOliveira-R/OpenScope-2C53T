#!/usr/bin/env python3
"""Capture the Bus instrument's records from the scope (protocol 1.4 BUSREC frames, docs/stream_protocol.md).

    bus_capture.py PORT [--out PREFIX] [--seconds N] [--fast]
    bus_capture.py --selftest

PORT is the scope's serial device or socket://127.0.0.1:7321 (scripts/scope_broker.py). The scope must be in Bus
(`set sys.instrument bus`). The tool sends `stream on bus` and writes, until Ctrl-C or N seconds:

  PREFIX.log  every whole CAN frame without errors in candump's log format (candump -l; read by python-can,
              cantools, SavvyCAN): "(seconds) can0 123#11223344". It cannot hold the rest, so:
  PREFIX.csv  every record: CAN frames (errors and broken ones too, with the field they broke in), the other buses'
              records as words, event marks, and losses (the core's REC_LOST, the ring's GAP, a decoder restart),
              in the order the scope took them.

Times are the bus core's clock (125 MHz, one base per core load) placed on this computer's clock at the first
record of each load. Press Enter for an event mark from here (`bus mark` on the same connection: it lands in the
records at the scope's time); the OK key on the Bus page does the same. Marks and losses print as they come.
"""
import argparse
import csv
import os
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scope_stream as ss  # noqa: E402

CAN_FIELD_IDE, CAN_FIELD_ID_B, CAN_FIELD_DATA, CAN_FIELD_CRC, CAN_FIELD_EOF = 4, 5, 10, 11, 15  # bus_pkg can_field_e
CAN_FIELDS = ("wait", "idle", "id_a", "srr", "ide", "id_b", "rtr", "r1", "r0", "dlc", "data", "crc", "crc_del", "ack",
              "ack_del", "eof", "ifs")
CAN_ERRS = ("stuff", "crc", "form", "ack")       # flags bits 0..3 (F_CAN_STUFF .. F_CAN_ACK)
CAN_F_MATCH = 0x10
CAN_DATA_MAX = 8
CSV_COLUMNS = ("time_s", "ts_cycles", "load", "kind", "id", "ext", "rtr", "dlc", "data", "errors", "field", "matched",
               "detail")


CAN_W2_HAS_NWHOLE = 1 << 9        # record word 2 bit 9: it carries the whole-bytes count (fpga/bus/rtl/bus_pkg.sv CAN_W2_*)
CAN_W2_NWHOLE_MASK = 0xF          # ... bits 3:0: the data bytes received whole


def can_frame(pay, flags):
    """A CAN record's payload -> dict (dsp/can_catalog.c can_frame_from_rec)."""
    ide, rtr = bool(pay[0] & 0x8000), bool(pay[0] & 0x4000)
    fid = ((pay[0] & 0x1FFF) << 16) | pay[1]
    dlc, field = pay[2] >> 12, (pay[2] >> 4) & 0x1F
    nd = 0 if rtr else min(dlc, CAN_DATA_MAX)
    if pay[2] & CAN_W2_HAS_NWHOLE:                     # a core that counts the bytes that came whole (B2 on):
        nd = min(nd, pay[2] & CAN_W2_NWHOLE_MASK)      # a frame that broke carries no stale bytes
    nd = min(nd, 2 * (len(pay) - 3))
    data = []
    for i in range(nd):
        w = pay[3 + i // 2]
        low = (i & 1) or i + 1 == nd                  # an odd last byte is its word's low byte
        data.append(w & 0xFF if low else w >> 8)
    errs = [CAN_ERRS[k] for k in range(4) if flags & (1 << k)]
    whole = field > (CAN_FIELD_ID_B if ide else CAN_FIELD_IDE)
    return {"id": fid, "ext": ide, "rtr": rtr, "dlc": dlc, "data": data, "field": field, "errs": errs,
            "matched": bool(flags & CAN_F_MATCH), "id_whole": whole,
            "clean": not errs and field == CAN_FIELD_EOF}


def candump_line(t, iface, f):
    ident = ("%08X" % f["id"]) if f["ext"] else ("%03X" % f["id"])
    # a remote frame carries its length ("R8", can-utils' lib.c): SavvyCAN's reader looks for that digit, and
    # python-can and can-utils read it too
    body = ("R%d" % min(f["dlc"], CAN_DATA_MAX)) if f["rtr"] else "".join("%02X" % b for b in f["data"])
    return "(%.6f) %s %s#%s" % (t, iface, ident, body)


class Capture:
    """BUSREC frames in, candump lines and CSV rows out; continuity, losses and marks counted."""

    def __init__(self, log=None, csvw=None, say=print, now=time.time, iface="can0"):
        self.log, self.csv, self.say, self.now, self.iface = log, csvw, say, now, iface
        self.anchor = {}               # load -> (host seconds, core cycles) of its first record
        self.next = {}                 # (load, epoch) -> the next record number expected
        self.records = self.frames = self.can = self.can_logged = self.marks = 0
        self.lost_core = self.lost_ring = self.restarts = self.missing = self.repeated = 0

    def seconds(self, load, ts):
        if load not in self.anchor:
            self.anchor[load] = (self.now(), ts)
        h, c = self.anchor[load]
        return h + (ts - c) / ss.BUS_CLK_HZ

    def batch(self, d):
        self.frames += 1
        key = (d["load"], d["epoch"])
        exp = self.next.get(key)
        if exp is not None and d["first"] != exp:
            if d["first"] > exp:
                self.missing += d["first"] - exp
                self.say("capture: %d records missing between batches (load %d epoch %d)" % (d["first"] - exp, *key))
            else:
                self.repeated += 1
        self.next[key] = d["first"] + d["n"]
        for r in d["recs"]:
            self.record(d["load"], r)

    def row(self, t, r, load, kind, **kv):
        if self.csv:
            base = {"time_s": "%.6f" % t, "ts_cycles": r["ts"], "load": load, "kind": kind}
            base.update(kv)
            self.csv.writerow(base)

    def record(self, load, r):
        self.records += 1
        t, typ, pay = self.seconds(load, r["ts"]), r["type"], r["pay"]
        if typ == ss.BUS_CAN:
            self.can += 1
            f = can_frame(pay, r["flags"])
            if f["clean"]:
                self.can_logged += 1
                if self.log:
                    self.log.write(candump_line(t, self.iface, f) + "\n")
            self.row(t, r, load, "can" if f["id_whole"] else "can_broken",
                     id=("%08X" % f["id"] if f["ext"] else "%03X" % f["id"]) if f["id_whole"] else "",
                     ext=int(f["ext"]), rtr=int(f["rtr"]), dlc=f["dlc"], data=" ".join("%02X" % b for b in f["data"]),
                     errors=" ".join(f["errs"]), field=CAN_FIELDS[f["field"]] if f["field"] < len(CAN_FIELDS) else f["field"],
                     matched=int(f["matched"]))
        elif typ == ss.BUS_MARK:
            self.marks += 1
            src = {1: "key", 2: "shell"}.get(pay[1], str(pay[1]))
            note = "time estimated" if r["flags"] & ss.BUS_MARK_F_EST else ""
            if r["flags"] & ss.BUS_MARK_F_NOBASE:
                note = "no time (no record yet)"
            self.say("capture: MARK %d (%s) at %.6f %s" % (pay[0], src, t, note))
            self.row(t, r, load, "mark", detail="%d %s %s" % (pay[0], src, note))
        elif typ == ss.BUS_LOST:
            self.lost_core += pay[0]
            self.say("capture: the bus core dropped %d records here" % pay[0])
            self.row(t, r, load, "lost_core", detail=str(pay[0]))
        elif typ == ss.BUS_GAP:
            n = pay[1] | (pay[2] << 16)
            if pay[0] == ss.BUS_GAP_RING_FULL:
                self.lost_ring += n
                self.say("capture: the scope's ring was full: %d records lost here" % n)
                self.row(t, r, load, "lost_ring", detail=str(n))
            else:
                self.restarts += 1
                self.say("capture: the decoder restarted here (a setting or a level capture): records may be missing")
                self.row(t, r, load, "restart")
        else:
            self.row(t, r, load, "type%d" % typ, data=" ".join("%04X" % p for p in pay),
                     detail="flags %02X" % r["flags"])

    def summary(self):
        return ("capture: %d batches, %d records, %d CAN frames (%d in the log), %d marks; lost: core %d, ring %d, "
                "between batches %d; decoder restarts %d" % (self.frames, self.records, self.can, self.can_logged,
                                                             self.marks, self.lost_core, self.lost_ring, self.missing,
                                                             self.restarts))


def run(port, prefix, seconds, fast):
    import serial                                    # pyserial
    dev = serial.serial_for_url(port, 115200, timeout=0.05)
    lock = threading.Lock()

    def send(line):
        with lock:
            dev.write((line + "\r\n").encode())

    with open(prefix + ".log", "w") as log, open(prefix + ".csv", "w", newline="") as fc:
        w = csv.DictWriter(fc, fieldnames=CSV_COLUMNS)
        w.writeheader()
        cap = Capture(log, w)
        dmx = ss.Demuxer()
        send("stream on bus" + (" fast" if fast else ""))
        stop = threading.Event()

        def keys():
            for _ in sys.stdin:
                if stop.is_set():
                    break
                send("bus mark")
        threading.Thread(target=keys, daemon=True).start()
        print("capture: writing %s.log and %s.csv; Enter = mark, Ctrl-C = stop" % (prefix, prefix))
        t_end = time.monotonic() + seconds if seconds else None
        try:
            while t_end is None or time.monotonic() < t_end:
                for ev in dmx.feed(dev.read(65536)):
                    if ev[0] == "frame" and ev[1] == ss.T_BUSREC:
                        cap.batch(ss.decode(ss.T_BUSREC, ev[4]))
                    elif ev[0] == "text":
                        txt = ev[1].decode("utf-8", "replace").strip()
                        if txt and "bus: ok mark" not in txt and txt != ">":
                            print("scope: " + txt.replace("\r\n", " | "))
                    elif ev[0] == "bad":
                        print("capture: a frame failed its check (%s): the next batch number tells what is missing"
                              % ev[1])
        except KeyboardInterrupt:
            pass
        stop.set()
        send("stream off")
        time.sleep(0.3)
        for ev in dmx.feed(dev.read(65536), final=True):
            if ev[0] == "frame" and ev[1] == ss.T_BUSREC:
                cap.batch(ss.decode(ss.T_BUSREC, ev[4]))
        print(cap.summary())
    dev.close()


def selftest():
    fails = []
    clock = [1000.0]
    said = []

    def frame(seq, load, epoch, first, recs):
        d = {"type": ss.T_BUSREC, "version": 1, "load": load, "epoch": epoch, "first": first, "base": recs[0]["ts"],
             "t_ms": 0, "recs": recs}
        return ss.encode_frame(ss.T_BUSREC, seq, ss.encode_payload(d))

    def can(ts, fid, data, ext=False, flags=0, field=CAN_FIELD_EOF, rtr=False, dlc=None):
        dlc = len(data) if dlc is None else dlc
        words = [((0x8000 if ext else 0) | (0x4000 if rtr else 0) | (fid >> 16)), fid & 0xFFFF, (dlc << 12) | (field << 4)]
        for i in range(0, len(data), 2):
            words.append((data[i] << 8) | data[i + 1] if i + 1 < len(data) else data[i])
        return {"type": ss.BUS_CAN, "flags": flags, "ts": ts, "pay": words}

    MS = ss.BUS_CLK_HZ // 1000
    b1 = [can(5 * MS, 0x123, [1, 2, 3]),                                      # odd length
          can(15 * MS, 0x18DAF110, [], ext=True, rtr=True, dlc=8),            # remote, extended
          can(16 * MS, 0x123, [9, 9], flags=0x02),                            # CRC error: CSV only
          can(17 * MS, 0x7FF, [], flags=0x01, field=CAN_FIELD_IDE),           # broken before the ID
          {"type": ss.BUS_MARK, "flags": ss.BUS_MARK_F_EST, "ts": 20 * MS, "pay": [1, 2]}]
    b2 = [{"type": ss.BUS_GAP, "flags": 0, "ts": 30 * MS, "pay": [ss.BUS_GAP_RING_FULL, 2, 1]},
          {"type": ss.BUS_LOST, "flags": 0, "ts": 31 * MS, "pay": [7]}]
    b3 = [can(1 << 33, 0x456, [0xAA] * 8),                                   # two wraps of the 32-bit clock later
          can((1 << 33) + MS, 0x456, [0xAB] * 8)]
    stream = (b"> stream on bus fast\r\n" + frame(1, 4, 1, 0, b1) + b"bus: ok mark 1\r\n> " + frame(2, 4, 1, 5, b2) +
              frame(3, 4, 1, 10, b3))                                           # 10, not 7: three records missing
    log, rows = [], []

    class L:
        def write(self, s):
            log.append(s)

    class W:
        def writerow(self, r):
            rows.append(r)
    cap = Capture(L(), W(), say=said.append, now=lambda: clock[0])
    for ev in ss.Demuxer().feed(stream, final=True):
        if ev[0] == "frame":
            cap.batch(ss.decode(ev[1], ev[4]))
    want_log = ["(1000.000000) can0 123#010203\n", "(1000.010000) can0 18DAF110#R8\n",
                "(1068.714477) can0 456#AAAAAAAAAAAAAAAA\n", "(1068.715477) can0 456#ABABABABABABABAB\n"]
    if log != want_log:
        fails.append("candump lines: %r" % log)
    kinds = [r["kind"] for r in rows]
    if kinds != ["can", "can", "can", "can_broken", "mark", "lost_ring", "lost_core", "can", "can"]:
        fails.append("csv kinds: %r" % kinds)
    if rows[2]["errors"] != "crc" or rows[3]["id"] != "" or rows[3]["field"] != "ide":
        fails.append("csv errors: %r %r" % (rows[2], rows[3]))
    if (cap.lost_ring, cap.lost_core, cap.missing, cap.marks) != (65538, 7, 3, 1):
        fails.append("counts: %s" % cap.summary())
    if not any("MARK 1 (shell)" in s for s in said):
        fails.append("mark not told: %r" % said)
    try:                                            # the log through python-can's reader, when it is installed
        import can as pycan
        import tempfile
        with tempfile.NamedTemporaryFile("w", suffix=".log", delete=False) as f:
            f.writelines(want_log)
        msgs = list(pycan.CanutilsLogReader(f.name))
        os.unlink(f.name)
        if ([m.arbitration_id for m in msgs] != [0x123, 0x18DAF110, 0x456, 0x456] or not msgs[1].is_remote_frame
                or not msgs[1].is_extended_id or msgs[1].dlc != 8 or bytes(msgs[0].data) != b"\x01\x02\x03"):
            fails.append("python-can read: %r" % msgs)
        pc = "python-can reads the log"
    except ImportError:
        pc = "python-can not installed: its reader skipped"
    print("bus_capture selftest: %s: %s" % (pc, "FAILED\n  " + "\n  ".join(fails) if fails else "OK"))
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("port", nargs="?")
    ap.add_argument("--out", default="bus_capture")
    ap.add_argument("--seconds", type=float, default=0)
    ap.add_argument("--fast", action="store_true",
                    help="spin-paced packets (holds off the scope's display while a batch goes; the plain stream "
                         "kept up with a full 500 kbit/s bus on the bench)")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.port:
        ap.error("PORT is needed")
    run(a.port, a.out, a.seconds, a.fast)
    return 0


if __name__ == "__main__":
    sys.exit(main())
