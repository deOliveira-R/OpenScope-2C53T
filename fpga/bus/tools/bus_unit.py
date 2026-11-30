#!/usr/bin/env python3
"""The bus core on the unit, by hand, through the shell's raw SPI commands (no driver): identity, a forced waveform
of both converters, the UART decoder on a known square. The design must already be loaded (scripts/fpga_put.py
build/top.fs --load); `fpga reload builtin` returns to the scope core.
  bus_unit.py ident
  bus_unit.py wave [SHIFT]          forced capture, REG_WAVE_SH = SHIFT (default 15: 3.8 kS/s, 1024 samples = 268 ms)
  bus_unit.py uart CH BAUD LO HI [edge]   UART on converter CH (A|B), thresholds LO..HI (codes), reads the FIFO;
                                    edge: UART_CFG_AT_EDGE (a stream with no idle frame, as a square, needs it)
  PORT=/dev/... picks the scope's serial port (default: the only /dev/cu.usbmodem* or /dev/ttyACM*).
Run with pyserial: uv run --quiet --with pyserial python fpga/bus/tools/bus_unit.py ...
Protocol numbers from rtl/bus_pkg.sv (pkg.py, as the bench)."""
import glob, os, re, sys, time
import serial
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'bench'))
from pkg import K                                    # bus_pkg.sv's numbers

CLK_HZ = K['CLK_HZ']
WAVE_SETTLE_S = 0.4                                  # REG_EN on -> the ring full at shift 15 (268 ms) and some
UART_SEN_SH = 4                                      # sample tick for the UART test: 7.8 MHz
UART_RUN_S = 0.2                                     # traffic collected before the FIFO is read (1024 words: 256 bytes)
FIFO_READ_WORDS = 1024                               # one read takes at most this many (the 1024-word FIFO)

def port():
    if os.environ.get('PORT'): return os.environ['PORT']
    ports = sorted(glob.glob('/dev/cu.usbmodem*')) + sorted(glob.glob('/dev/ttyACM*'))
    if len(ports) != 1: raise SystemExit('cannot pick a port (found %s): set PORT' % (ports or 'none'))
    return ports[0]
s = serial.Serial(port(), 115200, timeout=0.2)
def xact(cmd, idle=0.6, maxt=20):
    s.reset_input_buffer(); s.write((cmd + '\r\n').encode()); s.flush()
    buf = b''; last = t0 = time.time()
    while time.time() - t0 < maxt:
        d = s.read(65536)
        if d: buf += d; last = time.time()
        elif time.time() - last > idle: break
    return buf.decode('ascii', 'replace')

def xfer(*b):
    r = xact('spi3 xfer ' + ' '.join('%02X' % x for x in b))
    m = re.search(r'MISO:([0-9A-F ]+)', r)
    if not m or 'timeouts(0xEE): 0' not in r: raise SystemExit('spi3 xfer failed:\n' + r)
    return [int(x, 16) for x in m.group(1).split()]

def reg(name, v): xfer(K['OP_REG_WR'], K[name], v & 0xFF)

def opread(op, n):
    r = xact('spi3 opread %02X %d dump' % (op, n), maxt=60)
    hdr = re.search(r's=([0-9A-F]{2}) ([0-9A-F]{2}) ([0-9A-F]{2})', r)
    data = [int(x, 16) for l in r.splitlines() if re.match(r'^[0-9A-F]{4}:', l) for x in l.split(':', 1)[1].split()]
    if not hdr or len(data) != n: raise SystemExit('opread %02X: %d of %d bytes\n%s' % (op, len(data), n, r[-400:]))
    return [int(x, 16) for x in hdr.groups()], data

def ident():
    r = xfer(K['OP_IDENT'], *[0xFF] * 8)
    chk = 0
    for x in r[2:8]: chk ^= x
    print('E2:', ' '.join('%02X' % x for x in r), '->', 'bus core' if r[2:4] == [K['ID_MAGIC0'], K['ID_MAGIC1']] else 'NOT the bus core',
          'tag %02X caps %02X depth 2^%d check %s' % (r[5], r[6], r[7], 'ok' if chk == r[8] else 'BAD'))
    st = xfer(K['OP_STATUS'], *[0xFF] * 9)
    print('E0:', ' '.join('%02X' % x for x in st))
    return r

def wave(sh):
    reg('REG_EN', 0); reg('REG_WAVE_TRIG', 0); reg('REG_WAVE_SH', sh); reg('REG_EN', 1 << K['EN_WAVE'])
    time.sleep(WAVE_SETTLE_S); xfer(K['OP_WAVE_FORCE']); time.sleep(WAVE_SETTLE_S)
    hdr, d = opread(K['OP_WAVE_RD'], 2 * (1 << K['WAVE_AW']))
    a, b = d[0::2], d[1::2]
    held = bool(hdr[1] & K['SEAM_VALID'])
    print('op 13 header', ' '.join('%02X' % x for x in hdr), 'held' if held else 'NOT held', 'forced' if hdr[1] & K['SEAM_FORCED'] else '')
    for nm, v in (('A', a), ('B', b)):
        h = {}
        for x in v: h[x] = h.get(x, 0) + 1
        top = sorted(h.items(), key=lambda kv: -kv[1])[:6]
        print('converter %s: min %d max %d, most common codes %s' % (nm, min(v), max(v), top))
    return a, b

def uart(ch, baud, lo, hi, at_edge=False):
    tick = CLK_HZ >> UART_SEN_SH
    bt = round(tick / baud) - K['TIMER_OFS']
    side = 'A' if ch == 'A' else 'B'
    reg('REG_EN', 0); xfer(K['OP_FIFO_DROP'])
    reg('REG_SEN_SH', UART_SEN_SH); reg('REG_GLITCH', 0x33)
    reg('REG_TH_HI_' + side, hi); reg('REG_TH_LO_' + side, lo)
    reg('REG_UA_BIT_LO', bt); reg('REG_UA_BIT_HI', bt >> 8)
    reg('REG_UA_CFG', ((1 << K['UART_CFG_CH_B']) if ch == 'B' else 0) | ((1 << K['UART_CFG_AT_EDGE']) if at_edge else 0))
    xfer(K['OP_FIFO_DROP'])
    reg('REG_EN', 1 << K['EN_UA'])
    time.sleep(UART_RUN_S)
    reg('REG_EN', 0)
    hdr, d = opread(K['OP_FIFO_RD'], 2 * FIFO_READ_WORDS)
    n = (hdr[1] << 8) | hdr[2]
    words = [(d[2 * i] << 8) | d[2 * i + 1] for i in range(min(n, FIFO_READ_WORDS))]
    recs, i = [], 0
    while i < len(words):
        w0 = words[i]; typ, ln = w0 >> 12, (w0 >> 8) & 0xF
        if ln < K['REC_HDR_W'] or i + ln > len(words): break
        recs.append((typ, w0 & 0xFF, words[i + 1] | (words[i + 2] << 16), words[i + 3:i + ln])); i += ln
    bytes_ = [(r[3][0] & 0xFF, r[1]) for r in recs if r[0] == K['REC_UART_A']]
    print('FIFO %d words, %d records, %d UART A bytes' % (n, len(recs), len(bytes_)))
    print('first 24:', ' '.join('%02X%s' % (b, '' if f == 0 else '/f%X' % f) for b, f in bytes_[:24]))
    ts = [r[2] for r in recs if r[0] == K['REC_UART_A']]
    if len(ts) > 2:
        dt = [(ts[k + 1] - ts[k]) / CLK_HZ * 1e6 for k in range(len(ts) - 1)]
        print('byte spacing us: min %.1f max %.1f mean %.2f (a frame of 10 bits at %g baud: %.1f)' % (min(dt), max(dt), sum(dt) / len(dt), baud, 10e6 / baud))
    good = sum(1 for b, f in bytes_ if b == 0x55 and f == 0)
    print('0x55 without flags: %d of %d' % (good, len(bytes_)))

cmd = sys.argv[1]
if cmd == 'ident': ident()
elif cmd == 'wave': wave(int(sys.argv[2]) if len(sys.argv) > 2 else 15)
elif cmd == 'uart': uart(sys.argv[2], float(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5]), sys.argv[6:7] == ['edge'])
