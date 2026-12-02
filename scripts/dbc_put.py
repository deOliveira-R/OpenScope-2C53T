#!/usr/bin/env python3
"""Send a CAN database to the scope: compile a DBC (or take a compiled table) and upload it over the serial shell.

    python3 scripts/dbc_put.py CAR.dbc|TABLE.bin [--name NAME] [--port PORT] [--dry-run]
    python3 scripts/dbc_put.py --selftest

A .dbc is compiled with scripts/dbc_compile.py first, which needs cantools (uv run --quiet --with cantools python
scripts/dbc_put.py CAR.dbc); a .bin made by dbc_compile.py is sent as it is. The table goes into the unit's bus data
store, which keeps it in the external flash under its name (the DBC's file name by default):

  bus data put auto dbc <len> <crc32hex> <name>   pick an entry, erase it, start an upload
  bus data data <off> <hex>                       48 bytes per line at the next offset
  bus data end                                    the device re-reads the flash, checks the CRC, commits

Every reply starts "bus data:" and says ok or err; the commit's is "bus data: ok committed entry N seq S". The CRC is
the standard CRC-32 (zlib). --dry-run prints the lines instead of sending them.
"""
import argparse
import os
import sys
import time
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from fpga_put import CHUNK, Shell, committed_entry, default_port  # noqa: E402  (the same shell protocol)

PREFIXES = (b"bus data:",)
NAME_LEN = 32                      # the bus data store's longest entry name
KIND = "dbc"                       # the store's kind of entry for a CAN database


def command_lines(table, name):
    """Every line of an upload, in order."""
    yield "bus data put auto %s %d %08X %s" % (KIND, len(table), zlib.crc32(table) & 0xFFFFFFFF, name)
    for off in range(0, len(table), CHUNK):
        yield "bus data data %d %s" % (off, table[off:off + CHUNK].hex().upper())
    yield "bus data end"


def table_of(path):
    """The table bytes: a .dbc compiled, anything else read as a compiled table (and checked with the reader)."""
    import dbc_compile
    if path.lower().endswith(".dbc"):
        return dbc_compile.compile_db(dbc_compile.load_dbc(path), lambda w: print("warning: " + w, file=sys.stderr))
    table = open(path, "rb").read()
    try:
        dbc_compile.read_table(table)
    except ValueError as e:
        raise SystemExit("%s: not a CAN database table (%s)" % (path, e))
    return table


def entry_name(path, name=None):
    """The store's name: given, or the file's stem; no spaces (the shell splits on them), at most NAME_LEN."""
    return (name or os.path.splitext(os.path.basename(path))[0]).replace(" ", "_")[:NAME_LEN]


def upload(sh, table, name, log=print):
    """Store the table; return the entry it was committed to."""
    t0 = time.time()
    lines = list(command_lines(table, name))
    for i, line in enumerate(lines):
        r = sh.cmd(line, timeout=60.0 if i == 0 or i == len(lines) - 1 else 5.0)
        if " ok" not in r:
            raise SystemExit("device refused %r: %s" % (line[:48], r))
    log("stored %d bytes as '%s' in %.1f s: %s" % (len(table), name, time.time() - t0, r))
    return committed_entry(r)


def selftest():
    fails = []
    table = bytes((i * 29 + 3) & 0xFF for i in range(1000))
    lines = list(command_lines(table, "car"))
    if lines[0] != "bus data put auto dbc 1000 %08X car" % (zlib.crc32(table) & 0xFFFFFFFF) or lines[-1] != "bus data end":
        fails.append("first/last line: %r %r" % (lines[0], lines[-1]))
    got = b""
    for line in lines[1:-1]:
        _, _, _, off, hx = line.split()
        if int(off) != len(got) or len(hx) > 2 * CHUNK:
            fails.append("data line %r" % line[:40])
        got += bytes.fromhex(hx)
    if got != table:
        fails.append("the data lines do not rebuild the table")
    if entry_name("/x/My Car 2024 with a long description.dbc") != "My_Car_2024_with_a_long_descript":
        fails.append("name: %r" % entry_name("/x/My Car 2024 with a long description.dbc"))

    class FakeSerial:
        """Answers every command with ok, the end with a commit, each reply followed by the prompt."""
        def __init__(self):
            self.out, self.sent = b"", []
        def write(self, b):
            line = b.decode().strip()
            if line:
                self.sent.append(line)
                reply = "bus data: ok committed entry 2 seq 7" if line == "bus data end" else "bus data: ok"
                self.out += ("%s\r\n> \r\n" % reply).encode()
        def read(self, n):
            b, self.out = self.out[:n], self.out[n:]
            return b
        def reset_input_buffer(self):
            pass

    fake = FakeSerial()
    entry = upload(Shell(None, stream=fake, prefixes=PREFIXES), table, "car", log=lambda s: None)
    if entry != 2 or fake.sent != lines:
        fails.append("upload through the fake device: entry %r, %d lines sent" % (entry, len(fake.sent)))
    print("dbc_put selftest: %s" % ("FAILED\n  " + "\n  ".join(fails) if fails else "OK"))
    return 1 if fails else 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("database", nargs="?", help="a .dbc file, or a table dbc_compile.py made")
    ap.add_argument("--name", help="the name in the store (default: the file's stem)")
    ap.add_argument("--port")
    ap.add_argument("--dry-run", action="store_true", help="print the command lines, send nothing")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args(argv)
    if a.selftest:
        return selftest()
    if not a.database:
        ap.error("give a .dbc or a table")
    table = table_of(a.database)
    name = entry_name(a.database, a.name)
    if a.dry_run:
        print("\n".join(command_lines(table, name)))
        return 0
    sh = Shell(a.port or default_port(), prefixes=PREFIXES)
    upload(sh, table, name)
    return 0


if __name__ == "__main__":
    sys.exit(main())
