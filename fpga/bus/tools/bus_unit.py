#!/usr/bin/env python3
"""The bus core on the unit, by hand, through the shell's raw SPI commands (no driver): identity, a forced waveform
of both converters, the UART decoder on a known square. The design must already be loaded (scripts/fpga_put.py
build/top.fs --family bus --load, or `fpga reload bus` with one in the core store); `fpga reload builtin` returns to
the scope core.
  bus_unit.py ident
  bus_unit.py wave [SHIFT]          forced capture, REG_WAVE_SH = SHIFT (default 15: 3.8 kS/s, 1024 samples = 268 ms)
  bus_unit.py can CH RATE LO HI [inv] [RUN_S]   CAN on converter CH at RATE bit/s (the bench's timing: 25 tq a bit,
                                    sample point 68 %), thresholds LO..HI; inv for CANH (dominant high); trig: also a
                                    waveform of both converters held at a frame's start (the bus's levels); prints the
                                    frames and checks the G431's can_out pattern (bench/g431_signal in the owner's bench)
  bus_unit.py can CH RATE LO HI ... [sh=N]  REG_WAVE_SH for trig / match; with trig, sh=0 measures the SOF timestamp's
                                    offset from the line's edge to a clock (8 ns)
  bus_unit.py can CH RATE LO HI ... match ID [ext] [dN=VV/MM ...]   the CAN match (bus_pkg REG_CAN_M_*): ID exactly (hex,
                                    standard unless ext), data byte N against VV under mask MM (hex); the waveform is
                                    held by a match (REG_WAVE_SH = CAN_MATCH_WAVE_SH: the frame before the trigger); checks
                                    every record's F_CAN_MATCH against the filter, and that the triggering frame's SOF,
                                    placed on the trace by E0's time (ST_I_WTS), is the line's recessive-to-dominant edge
  bus_unit.py uart CH BAUD LO HI [edge] [count] [RUN_S]   UART on converter CH (A|B), thresholds LO..HI (codes), reads
                                    the FIFO; edge: UART_CFG_AT_EDGE (a stream with no idle frame, as a square, needs it);
                                    count: every byte must be one more than the one before (the G431's uart_out);
                                    RUN_S: seconds of traffic before the read (default UART_RUN_S);
                                    inv: invert the level (REG_FE_INV; on this unit a higher voltage reads a lower code)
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
        mid, rl, cur, n = (min(v) + max(v)) / 2, [], None, 0       # runs above / below the middle, in samples
        for x in v:
            lv = 'H' if x > mid else 'L'
            if lv == cur: n += 1
            else:
                if cur: rl.append('%s%d' % (cur, n))
                cur, n = lv, 1
        rl.append('%s%d' % (cur, n))
        print('  runs (code above / below %.0f, samples of %.2f us): %s' % (mid, (1 << sh) / CLK_HZ * 1e6, ' '.join(rl[:40])))
    return a, b

def uart(ch, baud, lo, hi, at_edge=False, count=False, run_s=UART_RUN_S, inv=False):
    tick = CLK_HZ >> UART_SEN_SH
    bt = round(tick / baud) - K['TIMER_OFS']
    side = 'A' if ch == 'A' else 'B'
    reg('REG_EN', 0); xfer(K['OP_FIFO_DROP'])
    reg('REG_SEN_SH', UART_SEN_SH); reg('REG_GLITCH', 0x33)
    reg('REG_FE_INV', (1 << (0 if ch == 'A' else 1)) if inv else 0)   # the level inverted after the threshold
    reg('REG_TH_HI_' + side, hi); reg('REG_TH_LO_' + side, lo)
    reg('REG_UA_BIT_LO', bt); reg('REG_UA_BIT_HI', bt >> 8)
    reg('REG_UA_CFG', ((1 << K['UART_CFG_CH_B']) if ch == 'B' else 0) | ((1 << K['UART_CFG_AT_EDGE']) if at_edge else 0))
    xfer(K['OP_FIFO_DROP'])
    reg('REG_EN', 1 << K['EN_UA'])
    time.sleep(run_s)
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
    if count:
        lost = [r for r in recs if r[0] == K['REC_LOST']]
        steps = sum(1 for k in range(1, len(bytes_)) if bytes_[k][0] == (bytes_[k - 1][0] + 1) & 0xFF)
        flagged = sum(1 for b, f in bytes_ if f)
        print('counting: %d of %d steps +1, %d with flags, %d REC_LOST' % (steps, max(0, len(bytes_) - 1), flagged, len(lost)))
    else:
        good = sum(1 for b, f in bytes_ if b == 0x55 and f == 0)
        print('0x55 without flags: %d of %d' % (good, len(bytes_)))

CAN_TQ_PER_BIT = 25                                  # 1 + SEG1 16 + SEG2 8 tq, SJW 4 (as bench/gen.py)
CAN_TSEG1, CAN_TSEG2, CAN_SJW = 15, 7, 3
CAN_RUN_S = 0.1                                      # ~20 frames of can_out (a pair every 10 ms)
CAN_FLAGS = ('F_CAN_STUFF', 'F_CAN_CRC', 'F_CAN_FORM', 'F_CAN_ACK')

def read_records():
    hdr, d = opread(K['OP_FIFO_RD'], 2 * FIFO_READ_WORDS)
    n = (hdr[1] << 8) | hdr[2]
    words = [(d[2 * i] << 8) | d[2 * i + 1] for i in range(min(n, FIFO_READ_WORDS))]
    recs, i = [], 0
    while i < len(words):
        w0 = words[i]; ln = (w0 >> 8) & 0xF
        if ln < K['REC_HDR_W'] or i + ln > len(words): break
        recs.append(dict(typ=w0 >> 12, flags=w0 & 0x7F, ovr=w0 >> 7 & 1, ts=words[i + 1] | (words[i + 2] << 16), pay=words[i + 3:i + ln]))
        i += ln
    return n, recs

CAN_WAVE_SH = 3                                      # a sample every 64 ns: 1024 samples = 65 us from 33 us before a SOF
CAN_MATCH_WAVE_SH = 6                                # 512 ns: the 512 samples before the trigger (262 us) hold a whole
                                                     # 8-byte frame at 500 kbit/s (~130 bits = 260 us) before its end
CAN_MATCH_RUN_S = 0.5
SOF_EDGE_GUARD = 2                                   # samples either side of the placed SOF that must be recessive / dominant

def m_word(cid, ext): return cid | (int(ext) << K['CAN_MW_IDE'])

def set_match(m):
    """the match registers as the firmware will write them: REG_CAN_M_ERR last (it commits)"""
    for base, v in (('REG_CAN_M_ID', m['id']), ('REG_CAN_M_IDM', m['idm'])):
        for i in range(4): xfer(K['OP_REG_WR'], K[base] + i, (v >> 8 * i) & 0xFF)
    for i in range(K['CAN_DATA_MAX']):
        xfer(K['OP_REG_WR'], K['REG_CAN_M_D'] + i, m['d'][i]); xfer(K['OP_REG_WR'], K['REG_CAN_M_DM'] + i, m['dm'][i])
    reg('REG_CAN_M_ERR', 0)

def matches(m, f):
    if (m_word(f['id'], f['ide']) ^ m['id']) & m['idm']: return False
    return all(not m['dm'][i] or (i < len(f['data']) and not (f['data'][i] ^ m['d'][i]) & m['dm'][i]) for i in range(len(m['dm'])))

def can(ch, rate, lo, hi, inv=False, run_s=CAN_RUN_S, trig=False, match=None, wave_sh=None):
    tq = CLK_HZ / rate / CAN_TQ_PER_BIT
    assert tq == int(tq), 'RATE must give a whole tq at 125 MHz'
    t = (int(tq) - K['TIMER_OFS']) | (CAN_TSEG1 << K['CAN_T_TSEG1']) | (CAN_TSEG2 << K['CAN_T_TSEG2']) | (CAN_SJW << K['CAN_T_SJW'])
    side = 'A' if ch == 'A' else 'B'
    reg('REG_EN', 0); xfer(K['OP_FIFO_DROP'])
    reg('REG_SEN_SH', 0); reg('REG_GLITCH', 0x33)
    reg('REG_FE_INV', (1 << (0 if ch == 'A' else 1)) if inv else 0)
    reg('REG_TH_HI_' + side, hi); reg('REG_TH_LO_' + side, lo)
    reg('REG_UA_BIT_LO', t); reg('REG_UA_BIT_HI', t >> 8); reg('REG_CAN_CFG', int(ch == 'B'))
    xfer(K['OP_FIFO_DROP'])
    wsh = wave_sh if wave_sh is not None else (CAN_MATCH_WAVE_SH if match else CAN_WAVE_SH)
    if match: set_match(match)
    if trig or match:
        reg('REG_WAVE_TRIG', 1 << K['WTRIG_CAN_MATCH' if match else 'WTRIG_CAN_SOF']); reg('REG_WAVE_SH', wsh)
    reg('REG_EN', (1 << K['EN_CAN']) | ((1 << K['EN_WAVE']) if (trig or match) else 0))
    time.sleep(max(run_s, CAN_MATCH_RUN_S) if match else run_s)
    wts = wave = None
    if trig or match:                                # E0 before op 13 (op 13 re-arms a held capture at its end)
        st = xfer(K['OP_STATUS'], *[0xFF] * (K['ST_I_WTS'] + K['ST_WTS_BYTES'] - 1))
        wts = int.from_bytes(bytes(st[K['ST_I_WTS']:K['ST_I_WTS'] + K['ST_WTS_BYTES']]), 'big')
    if trig or match:                                # both converters around a frame's start: the bus's levels
        hdr, d = opread(K['OP_WAVE_RD'], 2 * (1 << K['WAVE_AW']))
        seam = ((hdr[1] & 3) << 8) | hdr[2]
        wave = dict(held=bool(hdr[1] & K['SEAM_VALID']), forced=bool(hdr[1] & K['SEAM_FORCED']),
                    v=(d[0::2], d[1::2]), seam=seam)
        print('op 13 header', ' '.join('%02X' % x for x in hdr), 'held' if hdr[1] & K['SEAM_VALID'] else 'NOT held')
        for nm, v in (('A', d[0::2]), ('B', d[1::2])):
            h = {}
            for x in v: h[x] = h.get(x, 0) + 1
            print('  converter %s: min %d max %d, codes by count %s' % (nm, min(v), max(v), sorted(h.items(), key=lambda kv: -kv[1])[:8]))
    reg('REG_EN', 0)
    n, recs = read_records()
    frames = []
    for r in recs:
        if r['typ'] != K['REC_CAN']: continue
        p = r['pay']; ide = p[0] >> 15 & 1; rtr = p[0] >> 14 & 1
        cid = ((p[0] & 0x1FFF) << 16 | p[1]) if ide else (p[1] & 0x7FF)
        dlc = p[2] >> 12; nb = min(dlc, K['CAN_DATA_MAX'])
        nd = 0 if rtr else nb
        data = []                                    # two bytes a word, earlier high; an odd last byte is low
        for j, w in enumerate(p[3:]): data += [w & 0xFF] if (nd % 2 and j == (nd - 1) // 2) else [w >> 8, w & 0xFF]
        data = data[:nd]
        errs = [f[6:] for f in CAN_FLAGS if r['flags'] >> K[f] & 1]
        frames.append(dict(ide=ide, id=cid, dlc=dlc, data=data, errs=errs, ts=r['ts'], match=r['flags'] >> K['F_CAN_MATCH'] & 1))
    print('FIFO %d words, %d records, %d CAN frames' % (n, len(recs), len(frames)))
    for f in frames[:8]:
        print('  %s %X dlc %d data %s%s' % ('ext' if f['ide'] else 'std', f['id'], f['dlc'], ' '.join('%02X' % x for x in f['data']),
                                        ('  errors ' + ','.join(f['errs'])) if f['errs'] else ''))
    std = [f for f in frames if not f['ide'] and f['id'] == 0x123]
    ext = [f for f in frames if f['ide'] and f['id'] == 0x18DAF110]
    ok_std = sum(1 for f in std if f['dlc'] == 8 and f['data'] == [(f['data'][0] + k) & 0xFF for k in range(8)])
    ok_ext = sum(1 for f in ext if f['dlc'] == 3 and f['data'][1:] == [0xA5, 0x5A])
    steps = sum(1 for k in range(1, len(std)) if std[k]['data'][:1] and std[k - 1]['data'][:1]
                and std[k]['data'][0] == (std[k - 1]['data'][0] + 1) & 0xFF)
    errs = {}
    for f in frames:
        for e in f['errs']: errs[e] = errs.get(e, 0) + 1
    print('can_out pattern: std 0x123 %d (%d right, %d of %d steps +1), ext 0x18DAF110 %d (%d right); error flags %s; other %d'
          % (len(std), ok_std, steps, max(0, len(std) - 1), len(ext), ok_ext, errs or 'none', len(frames) - len(std) - len(ext)))
    if match or trig: can_match_check(match, frames, wave, wts, wsh, ch)

SOF_SEARCH = 64                                      # samples around the placed SOF searched for the line's real edge

def can_match_check(m, frames, wave, wts, sh, ch):
    """with a match: F_CAN_MATCH on exactly the frames the filter takes, the capture held by one. Either way: the
    triggering frame's SOF placed on the trace by E0's time, and the line's real recessive-to-dominant edge near it
    (the offset, SOF timestamp minus the edge, in clocks: what the firmware must subtract to draw fields; measured
    exactly at REG_WAVE_SH 0)"""
    if m:
        want = [matches(m, f) for f in frames]
        wrong = [k for k, f in enumerate(frames) if bool(f['match']) != want[k]]
        print('match: %d of %d frames flagged, the filter takes %d; %d disagree%s' % (sum(f['match'] for f in frames), len(frames),
              sum(want), len(wrong), (' (first: #%d)' % wrong[0]) if wrong else ''))
    if not wave['held'] or wave['forced']:
        print('waveform: NOT held by a trigger'); return
    per = 1 << sh
    t_trig = wts - (K['WAVE_POST_LAST'] + 1) * per   # the trigger sample's time (sample 512 of the ring, 511 before the newest)
    hit = [f for f in frames if (f['match'] or not m) and (f['ts'] - t_trig) % (1 << 32) > (1 << 31)]   # SOF before the trigger
    if not hit: print('waveform: held, but no matching frame starts before its trigger'); return
    f = hit[-1]
    back = (wts - f['ts']) % (1 << 32)               # clocks from the SOF to the newest sample
    k = (1 << K['WAVE_AW']) - 1 - back // per        # the SOF's sample in ring order (0 = oldest)
    ring = list(wave['v'][0 if ch == 'A' else 1])
    ring = ring[wave['seam']:] + ring[:wave['seam']]
    mid = (min(ring) + max(ring)) / 2
    head = ring[:max(1, k - 2 * SOF_EDGE_GUARD)]     # recessive: the level the line rests at before the frame
    rec_hi = sum(1 for x in head if x > mid) * 2 > len(head)
    before = ring[max(0, k - SOF_EDGE_GUARD - 1):max(0, k - 1)]
    after = ring[k + 1:k + 1 + SOF_EDGE_GUARD]
    ok = 0 < k < len(ring) - 1 and all((x > mid) == rec_hi for x in before) and all((x > mid) != rec_hi for x in after)
    print('waveform: held; frame %s %X at its SOF is sample %d of 1024 (trigger 512, %.1f us later); '
          'the line there: %s | %s -> %s' % ('ext' if f['ide'] else 'std', f['id'], k, (t_trig - f['ts']) % (1 << 32) / CLK_HZ * 1e6,
          ' '.join(str(x) for x in before), ' '.join(str(x) for x in after),
          'the recessive-to-dominant edge, as placed' if ok else 'NOT the edge'))
    lo_k, hi_k = max(1, k - SOF_SEARCH), min(len(ring) - 1, k + SOF_SEARCH)
    edges = [j for j in range(lo_k, hi_k) if (ring[j - 1] > mid) == rec_hi and (ring[j] > mid) != rec_hi]
    if edges:
        j = min(edges, key=lambda e: abs(e - k))     # the first dominant sample of the edge nearest the placed SOF
        print('measured: the edge is sample %d, the SOF timestamp places it at %d: the timestamp is %d clocks after the '
              'edge (+- %d)' % (j, k, (k - j) * per + (back % per and 0), per - 1 if per > 1 else 0))

cmd = sys.argv[1]
if cmd == 'ident': ident()
elif cmd == 'wave': wave(int(sys.argv[2]) if len(sys.argv) > 2 else 15)
elif cmd == 'can':
    extra = sys.argv[6:]
    m = None
    if 'match' in extra:                             # match ID [ext] [dN=VV/MM ...]
        j = extra.index('match'); cid = int(extra[j + 1], 16); ext = 'ext' in extra[j + 2:]
        m = dict(id=m_word(cid, ext), idm=((1 << 29) - 1 if ext else 0x7FF) | (1 << K['CAN_MW_IDE']),
                 d=[0] * K['CAN_DATA_MAX'], dm=[0] * K['CAN_DATA_MAX'])
        for x in extra[j + 2:]:
            g = re.match(r'd(\d)=([0-9a-fA-F]{1,2})/([0-9a-fA-F]{1,2})$', x)
            if g: m['d'][int(g.group(1))] = int(g.group(2), 16); m['dm'][int(g.group(1))] = int(g.group(3), 16)
        extra = extra[:j]
    sh = next((int(x[3:]) for x in extra if x.startswith('sh=')), None)   # sh=N: REG_WAVE_SH for trig / match
    extra = [x for x in extra if not x.startswith('sh=')]
    run_s = next((float(x) for x in extra if x.replace('.', '', 1).isdigit()), CAN_RUN_S)
    can(sys.argv[2], float(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5]), 'inv' in extra, run_s, 'trig' in extra, m, sh)
elif cmd == 'uart':
    extra = sys.argv[6:]
    run_s = next((float(x) for x in extra if x.replace('.', '', 1).isdigit()), UART_RUN_S)
    uart(sys.argv[2], float(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5]), 'edge' in extra, 'count' in extra, run_s, 'inv' in extra)
