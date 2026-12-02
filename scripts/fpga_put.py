#!/usr/bin/env python3
"""Send an FPGA core to the scope's flash core store and, if asked, load it.

    python3 scripts/fpga_put.py DESIGN.fs|DESIGN.bin --family bus|can|capture [--entry N|auto] [--name NAME]
                                [--port PORT] [--load] [--boot]

The firmware side is `fpga cores ...` and `fpga reload ...`
(firmware/src/util/fpga_cores.h, fpga_reload() in fpga_boot.c). The design is a raw Gowin
configuration stream: a `.fs` file (ASCII bit lines, '//' comments ignored, packed MSB first)
or the same bytes as `.bin`. The store keeps several cores, each tagged with its family;
the Bus instrument loads the newest valid core of the family it needs.

  fpga cores put <entry|auto> <family> <len> <crc32hex> <name>   erase the entry, start an upload
  fpga cores data <off> <hex>              48 bytes per line at the next offset
  fpga cores end                           the device re-reads the flash, checks the CRC, commits

--entry auto (the default) lets the device pick: the family's oldest core once it has two, else
an entry holding no valid core, else it refuses (store full: clear an entry, or name one).
The store is written only on a unit whose flash claim is installed (`flash claim install CONFIRM`).

A new upload always clears the entry's boot flag; --boot sets it (on this entry only), so the
core also loads at power-on (`fpga cores boot N off` returns to the compiled-in design).

--load then sends `fpga reload core N`: the firmware power-cycles the FPGA (PC6) and
uploads the stored core. That only works when the design now in the FPGA lets it
power down (inputs without clamp diodes); otherwise the device says so and nothing
is changed. The CRC is the standard CRC-32 (zlib).
"""
import argparse
import re
import sys
import time
import zlib

CHUNK = 48
NAME_LEN = 32                      # FCORE_NAME_LEN (fpga_cores.h)
FAMILIES = ("bus", "can", "capture")   # fcore_family_t names (fpga_cores.h: its family table)
PREFIXES = (b"fpga cores:", b"fpga reload:")


def load_stream(path):
    """Bytes of a .fs (bit lines) or .bin (raw) configuration stream."""
    if path.lower().endswith(".fs"):
        bits = "".join(l.strip() for l in open(path) if l.strip() and not l.startswith("//"))
        if set(bits) - {"0", "1"} or len(bits) % 8:
            raise SystemExit("%s: not a byte-aligned Gowin .fs bit file" % path)
        return bytes(int(bits[i:i + 8], 2) for i in range(0, len(bits), 8))
    return open(path, "rb").read()


def command_lines(payload, name, family, entry="auto"):
    """Every line of an upload, in order."""
    yield "fpga cores put %s %s %d %08X %s" % (entry, family, len(payload), zlib.crc32(payload) & 0xFFFFFFFF, name)
    for off in range(0, len(payload), CHUNK):
        yield "fpga cores data %d %s" % (off, payload[off:off + CHUNK].hex().upper())
    yield "fpga cores end"


def committed_entry(reply):
    """The entry number in the device's `fpga cores: ok committed entry N seq S`."""
    m = re.search(r"committed entry (\d+)", reply)
    if not m:
        raise SystemExit("no entry in the commit reply: %r" % reply)
    return int(m.group(1))


def default_port():
    import glob
    ports = sorted(glob.glob("/dev/cu.usbmodem*")) + sorted(glob.glob("/dev/ttyACM*"))
    if len(ports) != 1:
        raise SystemExit("cannot pick a port (found %s): pass --port" % (ports or "none"))
    return ports[0]


class Shell:
    def __init__(self, port, stream=None, prefixes=PREFIXES):
        """port: a serial device; stream: an open one in its place (the host test's fake); prefixes: the starts of
        the reply lines this tool's commands answer with."""
        self.prefixes = prefixes
        if stream is None:
            import serial
            stream = serial.Serial(port, 115200, timeout=0.02)
        self.s = stream
        self.s.write(b"\r\n")
        time.sleep(0.2)
        self.s.reset_input_buffer()
        self.buf = b""

    def cmd(self, line, timeout=10.0):
        """Send one line and read its whole reply, up to the prompt line the shell prints after
        every command; return the reply's first line that starts with a known prefix.

        Reading to the prompt is what ties a reply to its command. A reply can have more than one
        line (`fpga cores` has several) and its lines can arrive in separate reads: returning at
        the first line left the second to be taken as the next command's reply. That turned an
        accepted put into a reported refusal after the device had erased the entry."""
        self.buf = b""
        self.s.reset_input_buffer()
        self.s.write(line.encode() + b"\r\n")
        t0 = time.time()
        first = None
        while True:
            while b"\n" in self.buf:
                reply, self.buf = self.buf.split(b"\n", 1)
                reply = reply.replace(b"\r", b"")
                if reply.strip() == b">":               # the prompt: the reply is complete
                    if first is not None:
                        return first
                    continue                            # a prompt left over from before this command
                reply = reply.lstrip(b"> ")
                if first is None and reply.startswith(self.prefixes):
                    first = reply.decode(errors="replace")
            if time.time() - t0 > timeout:
                raise SystemExit("no complete reply to %r within %.0f s%s" %
                                 (line[:40], timeout, "" if first is None else " (got %r, no prompt after it)" % first))
            self.buf += self.s.read(512)


def upload(sh, payload, name, family, entry="auto", log=print):
    """Store payload; return the entry it was committed to."""
    t0 = time.time()
    lines = list(command_lines(payload, name, family, entry))
    for i, line in enumerate(lines):
        r = sh.cmd(line, timeout=60.0 if i == 0 or i == len(lines) - 1 else 5.0)
        if " ok" not in r:
            raise SystemExit("device refused %r: %s" % (line[:48], r))
        if i and i % 400 == 0:
            log("  %d of %d bytes" % (min(i * CHUNK, len(payload)), len(payload)))
    log("stored %d bytes as '%s' (%s) in %.1f s: %s" % (len(payload), name, family, time.time() - t0, r))
    return committed_entry(r)


def entry_arg(s):
    if s == "auto":
        return s
    if not s.isdigit():
        raise argparse.ArgumentTypeError("an entry number or auto")
    return str(int(s))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("design")
    ap.add_argument("--family", required=True, choices=FAMILIES,
                    help="the core's family: bus, can (the family byte its E2 identity answers) or capture (fpga/core)")
    ap.add_argument("--entry", type=entry_arg, default="auto",
                    help="the store's entry to write, or auto (default): the family's oldest once it has two, else a free one")
    ap.add_argument("--name")
    ap.add_argument("--port")
    ap.add_argument("--load", action="store_true", help="then `fpga reload core N`")
    ap.add_argument("--boot", action="store_true",
                    help="also set the boot flag (a new upload always clears it): the core loads at power-on")
    a = ap.parse_args(argv)
    payload = load_stream(a.design)
    name = (a.name or a.design.rsplit("/", 1)[-1].rsplit(".", 1)[0]).replace(" ", "_")[:NAME_LEN]
    sh = Shell(a.port or default_port())
    print(sh.cmd("fpga cores", timeout=60.0))   # it checks every stored payload's CRC
    entry = upload(sh, payload, name, a.family, a.entry)
    if a.boot:
        r = sh.cmd("fpga cores boot %d on" % entry)
        print(r)
        if " ok" not in r:
            return 1
    if a.load:
        r = sh.cmd("fpga reload core %d" % entry, timeout=60.0)
        print(r)
        if " ok" not in r:
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
