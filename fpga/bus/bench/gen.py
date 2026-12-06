#!/usr/bin/env python3
"""Bench cases for the bus core: the signal on the two converter inputs (edges), the register writes that set the
core up, the C decoders' settings, and the truth: what the signal encodes. Shares no code with either decoder.
  gen.py OUTDIR [CASE...]      writes OUTDIR/CASE.stim (for tb_bench.sv and cbench.c) and OUTDIR/CASE.json
Stimulus lines, four integers each:  1 reg value 0 = register write;  2 0 0 0 = the signal starts here;
  3 dt_ps codeA codeB = wait dt_ps, then put these codes on the inputs;  4 dt_ps 0 0 = wait (after the signal:
  the end). Lines before the start (2) set the inputs' idle levels before the registers are written."""
import json, math, os, random, sys
from pkg import K

CLK_HZ = K['CLK_HZ']
HI, LO = 0xC0, 0x40              # converter codes of a logic 1 / 0 (the core's reset thresholds are A0 / 60)
C_THRESHOLD = 0x80               # the C decoders' threshold: between the two
SETTLE_PS = 30_000_000           # idle before the first bit (30 us: the registers have crossed, levels settled)
TAIL_PS = 50_000_000             # idle after the last bit before the last FIFO read
IDLE_BEFORE_SETUP_PS = 1_000_000 # the inputs at their idle levels this long before the registers are written

def ticks_hz(sh): return CLK_HZ / (1 << sh)

def uart_frame_bits(parity, data_bits=8): return 1 + data_bits + (parity is not None) + 1
def uart_sync_ps(baud, parity, data_bits=8):
    """a UART turned on waits for the line to be high for a whole frame (uart_rx U_SYNC, bus_pkg REG_EN)"""
    return uart_frame_bits(parity, data_bits) * 1e12 / baud

class Line:
    """one converter input: a level over time (ps), from idle"""
    def __init__(self, idle=1): self.ev = [(0, 0)] if idle == 0 else []; self.t = 0.0; self.lvl = idle
    def hold(self, lvl, dur_ps):
        if lvl != self.lvl: self.ev.append((round(self.t), lvl)); self.lvl = lvl
        self.t += dur_ps

def merge(a, b, end_ps):
    """the two lines as stimulus edges (codes of both inputs at every change of either)"""
    out, la, lb, tprev = [], 1, 1, 0
    evs = sorted([(t, 0, v) for t, v in a.ev] + [(t, 1, v) for t, v in b.ev])
    i = 0
    while i < len(evs):
        t = evs[i][0]
        while i < len(evs) and evs[i][0] == t:
            if evs[i][1] == 0: la = evs[i][2]
            else: lb = evs[i][2]
            i += 1
        out.append((3, t - tprev, HI if la else LO, HI if lb else LO)); tprev = t
    out.append((4, max(end_ps - tprev, 0), 0, 0))
    return out

def reg(name, v): return (1, K[name], v & 0xFF, 0)

# ---------------------------------------------------------------- UART
def uart_frame(line, byte, baud_hz, parity=None, bad_parity=False, stop=1, data_bits=8):
    """start, data LSB first, parity, stop: appends to line; returns the start edge's time and the stop bit's middle"""
    bt = 1e12 / baud_hz
    t_start = line.t
    line.hold(0, bt)
    for i in range(data_bits): line.hold((byte >> i) & 1, bt)
    if parity is not None:
        p = bin(byte & ((1 << data_bits) - 1)).count('1') & 1
        if parity == 'odd': p ^= 1
        if bad_parity: p ^= 1
        line.hold(p, bt)
    t_mid = line.t + bt / 2
    line.hold(stop, bt)
    return t_start, t_mid

def uart_case(name, baud, data, sh=0, parity=None, gap_bits=1.0, rate_err=0.0, faults=(), chan='A', other=None, drain_us=None,
              gap_after=None, at_edge=False, lead=None, data_bits=8):
    """data: bytes; faults: {index: 'parity'|'frame'|'break'}; chan: the converter; other: (baud, data) on the other;
    gap_after: {index: bits} the line high after that byte instead of gap_bits; at_edge: UART_CFG_AT_EDGE;
    lead: {channel: ps} more idle before that channel's first byte; data_bits: 8 or 7 (UART_CFG_DATA7)"""
    mask = (1 << data_bits) - 1
    tick = ticks_hz(sh)
    bit_ticks = round(tick / baud)
    lines = {'A': Line(), 'B': Line()}
    slowest = min([baud] + ([other[0]] if other else []))
    for ln in lines.values(): ln.hold(1, SETTLE_PS + uart_sync_ps(slowest, parity, data_bits))
    for ch, d in (lead or {}).items(): lines[ch].hold(1, d)
    truth = []
    def send(ch, bd, dd, flt, src):
        ln = lines[ch]; actual = bd * (1 + rate_err)
        for i, b in enumerate(dd):
            f = dict(flt).get(i)
            if f == 'break':
                t0 = ln.t
                ln.hold(0, 13 * 1e12 / actual)                # low for longer than a frame, stop bit included
                truth.append(dict(src=src, t_start_ps=t0, t_ps=t0 + (1.5 + data_bits + (parity is not None)) * 1e12 / actual,
                                  byte=0, ferr=1, perr=0, brk=1, bit_ps=1e12 / actual, low_ps=13 * 1e12 / actual))
                ln.hold(1, 2e12 / actual); continue
            stopv = 0 if f == 'frame' else 1
            t0, t = uart_frame(ln, b, actual, parity, f == 'parity', stopv, data_bits=data_bits)
            truth.append(dict(src=src, t_start_ps=t0, t_ps=t, byte=b & mask, ferr=int(stopv == 0), perr=int(f == 'parity'),
                              brk=int(stopv == 0 and b & mask == 0), bit_ps=1e12 / actual))
            ln.hold(1, (gap_after or {}).get(i, gap_bits) * 1e12 / actual)
    send(chan, baud, data, faults, 'UA' if chan == 'A' else 'UB')
    if other: send('B', other[0], other[1], (), 'UB')
    end = max(l.t for l in lines.values()) + TAIL_PS
    cfg = 0
    if parity: cfg |= 1 << K['UART_CFG_PAR']
    if parity == 'odd': cfg |= 1 << K['UART_CFG_ODD']
    if at_edge: cfg |= 1 << K['UART_CFG_AT_EDGE']
    if data_bits == 7: cfg |= 1 << K['UART_CFG_DATA7']
    bt_reg = bit_ticks - K['TIMER_OFS']
    regs = [reg('REG_SEN_SH', sh)]
    en = 0
    if chan == 'A' or other: 
        regs += [reg('REG_UA_BIT_LO', bt_reg), reg('REG_UA_BIT_HI', bt_reg >> 8), reg('REG_UA_CFG', cfg)]; en |= 1 << K['EN_UA']
    if chan == 'B' or other:
        ob = other[0] if other else baud
        b2 = round(tick / ob) - K['TIMER_OFS']
        regs += [reg('REG_UB_BIT_LO', b2), reg('REG_UB_BIT_HI', b2 >> 8), reg('REG_UB_CFG', cfg)]; en |= 1 << K['EN_UB']
    regs.append(reg('REG_EN', en))
    cdec = [dict(proto='uart', chan=chan, baud=baud, data_bits=data_bits, parity={None: 0, 'odd': 1, 'even': 2}[parity], stop_bits=1)]
    if other: cdec.append(dict(proto='uart', chan='B', baud=other[0], data_bits=data_bits, parity=cdec[0]['parity'], stop_bits=1))
    c = dict(name=name, proto='uart', sh=sh, sample_hz=tick, regs=regs, stim=merge(lines['A'], lines['B'], end),
             truth=truth, cdec=cdec, at_edge=at_edge)
    if drain_us is not None: c.update(drain_us=drain_us, cdec=[])    # FIFO overflow: the C decoders hold 64 frames
    return c

R = random.Random(1)
def rbytes(n): return bytes(R.randrange(256) for _ in range(n))

# ---------------------------------------------------------------- LIN (ISO 17987 / LIN 2.x): frames on UART A
# A LIN frame is UART bytes at 8N1 after a break: the commander's header (break, delimiter, sync, protected identifier),
# then a responder's data and checksum. The core has no LIN decoder: UART A takes the break as a record of byte 0 with
# framing error and break flags (as uart_case's break), then every byte; the truth is UART A's records, each byte also
# carrying its part of the frame (lin) for the firmware's fixture.
LIN_BAUD = 19200
LIN_SYNC = 0x55                  # ISO 17987-3: the sync byte
LIN_BREAK_BITS = 13              # the commander's break: the line low for at least 13 bit times
LIN_BREAK_LONG_BITS = 20         # a longer break (a commander may send more)
LIN_DELIM_BITS = 1               # the break delimiter: high for at least one bit time
LIN_RESP_SPACE_BITS = 2          # high between the header and the response (the responder's reply time)
LIN_IFS_BITS = 12                # high between frames
LIN_NO_RESP_BITS = 80            # a header no responder answers: the line high this long before the next frame
LIN_ID_DIAG = (0x3C, 0x3D)       # ISO 17987-3: diagnostic frames, always the classic checksum

def lin_pid(id_):
    """the protected identifier: the 6-bit ID, P0 = ID0 ^ ID1 ^ ID2 ^ ID4, P1 = !(ID1 ^ ID3 ^ ID4 ^ ID5)"""
    b = [(id_ >> i) & 1 for i in range(6)]
    return (id_ & 0x3F) | ((b[0] ^ b[1] ^ b[2] ^ b[4]) << 6) | ((1 ^ b[1] ^ b[3] ^ b[4] ^ b[5]) << 7)

def lin_checksum(data, pid=None):
    """the inverted 8-bit sum with carry wrap (a carry adds 1): classic over the data, enhanced (pid given) over PID + data"""
    s = 0
    for x in ([pid] if pid is not None else []) + list(data):
        s += x
        if s > 0xFF: s -= 0xFF
    return s ^ 0xFF

def lin_case(name, frames, baud=LIN_BAUD, sh=0):
    """frames: dicts id, data (none: a header no responder answers), classic (the classic checksum), bad (the checksum
    off by one), brk (break bits), gaps (bits high after each response byte but the last; default 0)"""
    tick = ticks_hz(sh)
    bit_ticks = round(tick / baud)
    bt = 1e12 / baud
    ln, other = Line(), Line()
    ln.hold(1, SETTLE_PS + uart_sync_ps(baud, None)); other.hold(1, SETTLE_PS)
    truth = []
    def byte(b, part):
        t0, t = uart_frame(ln, b, baud)
        truth.append(dict(src='UA', t_start_ps=t0, t_ps=t, byte=b, ferr=0, perr=0, brk=0, bit_ps=bt, lin=part))
    for k, f in enumerate(frames):
        if k: ln.hold(1, LIN_IFS_BITS * bt)
        t0 = ln.t
        ln.hold(0, f.get('brk', LIN_BREAK_BITS) * bt)
        truth.append(dict(src='UA', t_start_ps=t0, t_ps=t0 + (uart_frame_bits(None) - 0.5) * bt, byte=0, ferr=1, perr=0, brk=1,
                          bit_ps=bt, lin='break', low_ps=f.get('brk', LIN_BREAK_BITS) * bt))
                                                       # UART A: a frame of 0s, its stop bit (low) taken in its middle
        ln.hold(1, LIN_DELIM_BITS * bt)
        pid = lin_pid(f['id'])
        byte(LIN_SYNC, 'sync'); byte(pid, 'pid')
        if f.get('data') is None:
            ln.hold(1, LIN_NO_RESP_BITS * bt); continue
        ln.hold(1, LIN_RESP_SPACE_BITS * bt)
        classic = f.get('classic') or f['id'] in LIN_ID_DIAG
        cks = lin_checksum(f['data'], None if classic else pid) ^ (1 if f.get('bad') else 0)
        resp = list(f['data']) + [cks]
        for i, b in enumerate(resp):
            byte(b, 'checksum' if i == len(resp) - 1 else 'data')
            if i < len(resp) - 1: ln.hold(1, (f.get('gaps') or [0] * len(resp))[i] * bt)
    end = ln.t + TAIL_PS
    bt_reg = bit_ticks - K['TIMER_OFS']
    regs = [reg('REG_SEN_SH', sh), reg('REG_UA_BIT_LO', bt_reg), reg('REG_UA_BIT_HI', bt_reg >> 8), reg('REG_UA_CFG', 0),
            reg('REG_EN', 1 << K['EN_UA'])]
    return dict(name=name, proto='uart', sh=sh, sample_hz=tick, regs=regs, stim=merge(ln, other, end), truth=truth,
                cdec=[dict(proto='uart', chan='A', baud=baud, data_bits=8, parity=0, stop_bits=1)], at_edge=False)

def lin_frames():
    """lin_19200's frames: enhanced checksums with 2, 4 and 8 data bytes, a diagnostic frame (classic), a bad checksum,
    a header with no response; breaks of 13 and 20 bits; response bytes back to back and with 1-3 bit gaps"""
    return [dict(id=0x10, data=[0x12, 0x34]),
            dict(id=0x22, data=[0xA5, 0x00, 0xFF, 0x5A], brk=LIN_BREAK_LONG_BITS, gaps=[1, 2, 3, 1]),
            dict(id=0x05, data=list(rbytes(8)), gaps=[3, 0, 1, 0, 2, 0, 1, 3]),
            dict(id=0x3C, data=[0x7F, 0x06, 0xB2, 0x00, 0xFF, 0xFF, 0xFF, 0xFF], brk=LIN_BREAK_LONG_BITS),
            dict(id=0x31, data=[0x01, 0x02], bad=True),
            dict(id=0x15, data=None),
            dict(id=0x0A, data=list(rbytes(4)), brk=LIN_BREAK_LONG_BITS, gaps=[2, 2, 2, 2])]

# ---------------------------------------------------------------- I2C (listen only)
def i2c_case(name, rate, transactions, sh=0, scl_on_b=False, stretch=0.0, spikes=0, glitch=0):
    """transactions: lists of ('S'|'Sr'|'P') and (byte, ack) items. stretch: SCL low lengthened by up to this many
    half periods at random (clock stretching); spikes: that many SCL spikes of glitch-filter length - 1 clocks while
    SCL is low (the front end filters them: REG_GLITCH = glitch)"""
    tick = ticks_hz(sh); half = 0.5e12 / rate; clk_ps = 1e12 / CLK_HZ
    scl, sda = Line(), Line()
    for ln in (scl, sda): ln.hold(1, SETTLE_PS)
    truth = []
    rstart_next = start_next = addr_next = False; t_rise = 0.0; t_cond = None
    spike_left = spikes
    for tr in transactions:
        for it in tr:
            if it in ('S', 'Sr'):
                if it == 'Sr':                           # SCL low -> release SDA, SCL high, then SDA falls
                    sda.hold(1, half / 2); scl.hold(scl.lvl, half / 2); scl.hold(1, half); sda.hold(1, half)
                t_cond = sda.t                           # the START's (or repeated START's) SDA fall
                sda.hold(0, half); scl.hold(1, half)     # SDA falls while SCL high
                scl.hold(0, half / 2); sda.hold(0, half / 2)
                start_next, rstart_next, addr_next = it == 'S', it == 'Sr', True
            elif it == 'P':
                sda.hold(0, half / 2); scl.hold(0, half / 2)
                scl.hold(1, half); sda.hold(0, half)     # SCL high, SDA low
                sda.hold(1, half); scl.hold(1, half)     # SDA rises: STOP
                truth.append(dict(kind='stop', t_ps=sda.ev[-1][0], t_start_ps=sda.ev[-1][0], byte=0, ack=0, start=0, rstart=0, addr=0))
            else:
                byte, ack = it
                bits = [(byte >> i) & 1 for i in range(7, -1, -1)] + [0 if ack else 1]
                t_first = None; rises = []
                for k, bv in enumerate(bits):
                    low = half * (1 + (R.random() * stretch if stretch else 0))
                    sda.hold(sda.lvl, low / 2); sda.hold(bv, low / 2)   # SDA changes in the middle of SCL low
                    if spike_left and k == 3:                            # a spike on SCL inside the low half
                        sp = max(glitch, 1) * clk_ps
                        scl.hold(0, low / 4); scl.hold(1, sp); scl.hold(0, low * 3 / 4 - sp); spike_left -= 1
                    else:
                        scl.hold(0, low)
                    t_rise = scl.t; rises.append(t_rise)
                    if t_first is None: t_first = t_rise
                    scl.hold(1, half); sda.hold(sda.lvl, half)
                    scl.hold(0, 0)
                truth.append(dict(kind='byte', t_ps=t_rise, t_start_ps=t_first, byte=byte, ack=int(ack),
                                  start=int(start_next), rstart=int(rstart_next), addr=int(addr_next), t_bits_ps=rises,
                                  t_cond_ps=t_cond if addr_next else None, half_ps=half))
                start_next = rstart_next = addr_next = False
    end = max(scl.t, sda.t) + TAIL_PS
    a, b = (sda, scl) if scl_on_b else (scl, sda)
    regs = [reg('REG_SEN_SH', sh), reg('REG_I2C_CFG', int(scl_on_b)), reg('REG_GLITCH', glitch | (glitch << 4)),
            reg('REG_EN', 1 << K['EN_I2C'])]
    return dict(name=name, proto='i2c', sh=sh, glitch=glitch, sample_hz=tick, regs=regs, stim=merge(a, b, end), truth=truth,
                cdec=[dict(proto='i2c', sda='A' if scl_on_b else 'B', scl='B' if scl_on_b else 'A')])

def i2c_write(addr, data, nack_last=False):
    return ['S', ((addr << 1), True)] + [(d, not (nack_last and i == len(data) - 1)) for i, d in enumerate(data)] + ['P']

def i2c_read_reg(addr, reg_, n):
    return ['S', ((addr << 1), True), (reg_, True), 'Sr', ((addr << 1) | 1, True)] + \
           [(R.randrange(256), i < n - 1) for i in range(n)] + ['P']

# ---------------------------------------------------------------- SPI (one data line, no chip select on the scope)
def spi_case(name, rate, frames, cpol=0, cpha=0, lsb=False, sh=0, sck_on_b=False, frame_gap_us=20, gap_us=5):
    """frames: lists of bytes, the last item may be ('bits', value, n) for a partial word (n bits).
    The core ends a frame when SCK has been still for gap_us (REG_UB_BIT); the C decoder gets a chip select made
    from the frames' extent (the scope has no third input: the C decoder needs one)."""
    tick = ticks_hz(sh); half = 0.5e12 / rate
    sck, sdi = Line(idle=cpol), Line()
    for ln in (sck, sdi): ln.hold(ln.lvl, SETTLE_PS)
    truth, cs = [], []
    for fr in frames:
        bits = []
        for it in fr:
            if isinstance(it, tuple): bits += [(it[1] >> (it[2] - 1 - i)) & 1 for i in range(it[2])] if not lsb else [(it[1] >> i) & 1 for i in range(it[2])]
            else: bits += [(it >> i) & 1 for i in range(8)] if lsb else [(it >> i) & 1 for i in range(7, -1, -1)]
        t_cs = sck.t
        edges = []
        def step(c, d, dur): sck.hold(c, dur); sdi.hold(d, dur)       # both lines, from the same moment
        for bv in bits:
            if cpha == 0:                                  # data in the idle half, sampled on the leading edge
                step(cpol, bv, half); edges.append(sck.t); step(1 - cpol, bv, half)
            else:                                          # leading edge, data changes after it, sampled on trailing
                step(1 - cpol, sdi.lvl, half / 2); step(1 - cpol, bv, half / 2); edges.append(sck.t); step(cpol, bv, half)
        step(cpol, sdi.lvl, half)
        t_last = sck.ev[-1][0]                             # SCK's last change (any edge restarts the core's gap)
        cs.append((t_cs, sck.t))
        nfull = len(bits) // 8
        for w in range(nfull):
            v = sum(b << (7 - i) for i, b in enumerate(bits[8 * w:8 * w + 8])) if not lsb else sum(b << i for i, b in enumerate(bits[8 * w:8 * w + 8]))
            truth.append(dict(kind='word', t_ps=edges[8 * w + 7], t_start_ps=edges[8 * w], data=v, nbits=8, first=int(w == 0), part=0,
                              t_bits_ps=edges[8 * w:8 * w + 8], t_last_edge_ps=t_last))
        rest = bits[8 * nfull:]
        t_end = t_last + gap_us * 1e6                       # the frame ends when SCK has been still for the gap
        if rest:                                              # the shift register as the core leaves it
            v = 0
            for b in rest: v = (((v << 1) | b) & 0xFF) if not lsb else ((v >> 1) | (b << 7))
            truth.append(dict(kind='word', t_ps=t_end, t_start_ps=None, data=v, nbits=len(rest), first=int(nfull == 0), part=1,
                              t_bits_ps=edges[8 * nfull:], t_last_edge_ps=t_last))
        else:
            truth.append(dict(kind='end', t_ps=t_end, t_start_ps=None, data=0, nbits=0, first=0, part=0, t_bits_ps=[],
                              t_last_edge_ps=t_last))
        for ln in (sck, sdi): ln.hold(ln.lvl, frame_gap_us * 1e6)
    end = max(sck.t, sdi.t) + TAIL_PS
    gap_reg = round(gap_us * 1e-6 * tick) - K['TIMER_OFS']
    cfg = (int(sck_on_b) << K['SPI_CFG_SCK_B']) | (cpol << K['SPI_CFG_CPOL']) | (cpha << K['SPI_CFG_CPHA']) | (int(lsb) << K['SPI_CFG_LSB'])
    regs = [reg('REG_SEN_SH', sh), reg('REG_UB_BIT_LO', gap_reg), reg('REG_UB_BIT_HI', gap_reg >> 8), reg('REG_SPI_CFG', cfg),
            reg('REG_EN', 1 << K['EN_SPI'])]
    a, b = (sdi, sck) if sck_on_b else (sck, sdi)
    return dict(name=name, proto='spi', sh=sh, sample_hz=tick, regs=regs, stim=merge(a, b, end), truth=truth, cs=cs,
                gap_ps=gap_us * 1e6, bit_ps=1e12 / rate,
                cdec=[dict(proto='spi', mosi='A' if sck_on_b else 'B', clk='B' if sck_on_b else 'A', cpol=cpol, cpha=cpha, lsb=int(lsb))])

# ---------------------------------------------------------------- K-line (ISO 14230 fast init, KWP2000 messages)
KL_BAUD = 10400
KL_TICK_PS = (1 << K['KL_TICK_SH']) * 1e12 / CLK_HZ   # the wake detector's tick (bus_pkg KL_TICK_SH)

def kwp(tgt, src, data):
    m = [0x80 | len(data), tgt, src] + list(data)
    return m + [sum(m) & 0xFF]

KL_FI_LOW_MS = 25.0     # ISO 14230-2 fast init: TiniL, the low
KL_FI_HIGH_MS = 25.0    # Twup - TiniL, the high after it

def kline_case(name, messages, sh=4, t_low_ms=KL_FI_LOW_MS, t_high_ms=KL_FI_HIGH_MS, p1_ms=1.0, p2_ms=10.0):
    """fast init (low t_low_ms, high t_high_ms), then messages (byte lists) at 10400 8N1 with P1 between bytes and
    P2 between messages"""
    tick = ticks_hz(sh)
    ln, other = Line(), Line()
    ln.hold(1, SETTLE_PS + uart_sync_ps(KL_BAUD, None)); other.hold(1, SETTLE_PS)   # UART A: high for a frame first
    t_wake = ln.t
    ln.hold(0, t_low_ms * 1e9); ln.hold(1, t_high_ms * 1e9)
    truth = [dict(kind='break', t_ps=t_wake + 9.5e12 / KL_BAUD, t_start_ps=t_wake, fast=0, five=0, byte=0),   # UART A: the
             dict(kind='wake', t_ps=ln.t, t_start_ps=t_wake, fast=1, five=0, low_ms=t_low_ms, high_ms=t_high_ms, byte=0)]  # init low is a break
    for mi, m in enumerate(messages):
        if mi: ln.hold(1, p2_ms * 1e9)
        for b in m:
            t0, t = uart_frame(ln, b, KL_BAUD)
            truth.append(dict(kind='byte', t_ps=t, t_start_ps=t0, byte=b, fast=0, five=0))
            ln.hold(1, p1_ms * 1e9)
    end = ln.t + TAIL_PS
    bt_reg = round(tick / KL_BAUD) - K['TIMER_OFS']
    regs = [reg('REG_SEN_SH', sh), reg('REG_UA_BIT_LO', bt_reg), reg('REG_UA_BIT_HI', bt_reg >> 8), reg('REG_UA_CFG', 0),
            reg('REG_EN', (1 << K['EN_UA']) | (1 << K['EN_KL']))]
    return dict(name=name, proto='kline', sh=sh, sample_hz=tick, regs=regs, stim=merge(ln, other, end), truth=truth,
                messages=messages, cdec=[dict(proto='kline', chan='A')])

# ISO 9141-2 5-baud init: the tester sends the address at 5 baud (2 s), the ECU answers at 10400 with the sync byte
# and two key bytes, the tester the second key byte inverted, the ECU the address inverted
KL_5BAUD = 5
KL_ADDR = 0x33                                # ISO 9141-2 init address
KL_SYNC = 0x55
KL_KB = (0x08, 0x08)                          # ISO 9141-2 key bytes
KL_W1_MS = 100.0                              # address end -> sync (60..300 ms)
KL_W2_MS = 10.0                               # sync -> KB1 (5..20)
KL_W3_MS = 5.0                                # KB1 -> KB2 (0..20)
KL_SH = 4                                     # the K-line cases' sample tick shift (10400 baud: 751 ticks a bit)
KL_ADDR_2 = 0xC5                              # kline_5baud_2: another (odd) address, bit 7 high, its stop bit low
KL_5BAUD_SLOW = 4.8                           # ... sent 4 % slow (ISO 9141-2: 5 baud +/- 5 %)
KL_STRAY_MS = 50.0                            # ... after a lone 50 ms low (a wake-up of no kind)
KL_STRAY_HIGH_MS = 300.0                      # and 300 ms high: past both windows, so its high is cut
KL_W4_MS = 30.0                               # KB2 -> ~KB2 (tester), ~KB2 -> ~address (ECU) (25..50)

def kline_5baud_case(name, addr=KL_ADDR, baud=KL_5BAUD, stop_low=False, stray_ms=None, rtl_only=False):
    """5-baud init and its handshake. Truth from the contract (bus_pkg REC_KL_WAKE, kline_wake.sv): a start bit in
    KL_FB makes the detector read the address byte at that bit's length; one wake record after the stop bit: five,
    the address, the start bit's time, ADDR_FE if the stop bit was low; the lows inside the byte are no wake-ups.
    UART A (10400) takes every low of the byte for a break, then the handshake bytes. The address must be odd: an
    even one's bit 0 runs on from the start bit (one low of two bits, no 5-baud start bit to see). stray_ms: a lone
    low that long first, then KL_STRAY_HIGH_MS high: a wake record, its high cut after both windows (KL_CAP)"""
    assert addr & 1, 'a 5-baud address with bit 0 low has no start bit of its own'
    # (the C leg: decode_kline.c's 5-baud frame, which says 0x33 without reading the byte; kline_5baud_2 is RTL only)
    sh = KL_SH; tick = ticks_hz(sh)
    ln, other = Line(), Line()
    ln.hold(1, SETTLE_PS + uart_sync_ps(KL_BAUD, None)); other.hold(1, SETTLE_PS)
    truth = []
    if stray_ms:
        t0 = ln.t; ln.hold(0, stray_ms * 1e9); ln.hold(1, KL_STRAY_HIGH_MS * 1e9)
        truth += [dict(kind='break', t_ps=0, t_start_ps=t0, fast=0, five=0, byte=0),
                  dict(kind='wake', t_ps=0, t_start_ps=t0, fast=0, five=0, low_ms=stray_ms, high_ms=KL_STRAY_HIGH_MS, byte=0)]
    bits = [0] + [(addr >> i) & 1 for i in range(8)] + [0 if stop_low else 1]
    t5 = 1e12 / baud
    runs = []                                          # [level, bits] of the address byte
    for b in bits:
        if runs and runs[-1][0] == b: runs[-1][1] += 1
        else: runs.append([b, 1])
    t_init = ln.t
    for b in bits: ln.hold(b, t5)
    if stop_low: ln.hold(1, 0)
    ln.hold(1, KL_W1_MS * 1e9)
    truth += [dict(kind='break', t_ps=0, t_start_ps=0, fast=0, five=0, byte=0) for lvl, n in runs if lvl == 0]
    truth.append(dict(kind='wake', t_ps=0, t_start_ps=t_init, fast=0, five=1, low_ms=t5 / 1e9, addr=addr, fe=int(stop_low), byte=0))
                                                       # after the stop bit's middle: behind the byte's breaks
    for b, gap in [(KL_SYNC, KL_W2_MS), (KL_KB[0], KL_W3_MS), (KL_KB[1], KL_W4_MS), (KL_KB[1] ^ 0xFF, KL_W4_MS), (addr ^ 0xFF, 0)]:
        t0, tm = uart_frame(ln, b, KL_BAUD)
        truth.append(dict(kind='byte', t_ps=tm, t_start_ps=t0, byte=b, fast=0, five=0))
        ln.hold(1, gap * 1e9)
    bt_reg = round(tick / KL_BAUD) - K['TIMER_OFS']
    regs = [reg('REG_SEN_SH', sh), reg('REG_UA_BIT_LO', bt_reg), reg('REG_UA_BIT_HI', bt_reg >> 8), reg('REG_UA_CFG', 0),
            reg('REG_EN', (1 << K['EN_UA']) | (1 << K['EN_KL']))]
    return dict(name=name, proto='kline', sh=sh, sample_hz=tick, regs=regs, stim=merge(ln, other, ln.t + TAIL_PS), truth=truth,
                messages=[], init='5baud', cdec=[] if rtl_only else [dict(proto='kline', chan='A')], rtl_only=rtl_only)

KL_SW_ON_MS = 3.0       # kline_switch: the detector comes on this far into a fast init low (22 ms left: over KL_WMIN, so
                        # it would be measured were the low's start not before the detector came on)
KL_SW_H1_MS = 2.0       # the high after that low (nothing to measure)
KL_SW_OFF_MS = 3.0      # the detector off this far into a measured low's high, on again KL_SW_GAP_MS later
KL_SW_GAP_MS = 3.0
KL_SW_H3_MS = 8.0       # that high, ended by the next fast init's low
KL_SW_END_MS = 2.0      # a short low (under KL_WMIN: not measured) ends the last init's high, then high again

def kline_switch():
    """the wake detector switched under K-line traffic (bus_pkg REG_EN, "K-line wake"), detector alone: on inside a 25
    ms low (not measured: it began before); a fast init's low measured, then off and on inside its high (dropped: no
    record at the next low); the next fast init (25 + 25 ms) gives the only record"""
    sh = 4; tick = ticks_hz(sh)
    ln, other = Line(), Line()
    ln.hold(1, SETTLE_PS); other.hold(1, SETTLE_PS)
    t1 = ln.t; ln.hold(0, KL_FI_LOW_MS * 1e9); ln.hold(1, KL_SW_H1_MS * 1e9)
    ln.hold(0, KL_FI_LOW_MS * 1e9); t3h = ln.t; ln.hold(1, KL_SW_H3_MS * 1e9)
    t4 = ln.t; ln.hold(0, KL_FI_LOW_MS * 1e9); ln.hold(1, KL_FI_HIGH_MS * 1e9)
    t5 = ln.t; ln.hold(0, KL_SW_END_MS * 1e9); ln.hold(1, KL_SW_END_MS * 1e9)
    truth = [dict(kind='wake', t_ps=t5, t_start_ps=t4, fast=1, five=0, low_ms=KL_FI_LOW_MS, high_ms=KL_FI_HIGH_MS, byte=0)]
    en = 1 << K['EN_KL']
    c = dict(name='kline_switch', proto='kline', sh=sh, sample_hz=tick, regs=[reg('REG_SEN_SH', sh), reg('REG_EN', 0)],
             stim=merge(ln, other, ln.t + TAIL_PS), truth=truth, messages=[], cdec=[], rtl_only=True)
    return with_ops(c, [(t1 + KL_SW_ON_MS * 1e9, 1, K['REG_EN'], en), (t3h + KL_SW_OFF_MS * 1e9, 1, K['REG_EN'], 0),
                        (t3h + (KL_SW_OFF_MS + KL_SW_GAP_MS) * 1e9, 1, K['REG_EN'], en)])

# ---------------------------------------------------------------- CAN (ISO 11898-1, classic frames)
# drift sweep: the transmitter off by these rates, so its edges land at every clock of a tq in turn (1 Mbit: a bit is
# 125 clocks, 0.4-1.2 % moves an edge 0.5-1.5 clocks a bit); 1.25 Mbit: a tq of 4 clocks, near CAN_TQ_MIN_CLKS
CAN_DRIFT_RATES = (1000000, 1250000)
CAN_DRIFT_PCT = (-1.2, -0.8, -0.4, 0.4, 0.8, 1.2)
CAN_TQ_PER_BIT = 25              # bench timing: 1 + SEG1 16 + SEG2 8 tq (sample point 68 %), SJW 4 tq
CAN_TSEG1, CAN_TSEG2, CAN_SJW = 15, 7, 3

def crc15(bits):
    crc = 0
    for b in bits:
        nb = b ^ ((crc >> 14) & 1)
        crc = ((crc << 1) & 0x7FFF) ^ (K['CAN_CRC_POLY'] if nb else 0)
    return crc

def can_bits(id_, ext, rtr, dlc, data):
    """SOF .. data, unstuffed; returns (bits, index where DLC starts)"""
    b = [0]
    if ext:
        base, x = id_ >> 18, id_ & 0x3FFFF
        b += [(base >> i) & 1 for i in range(10, -1, -1)] + [1, 1] + [(x >> i) & 1 for i in range(17, -1, -1)] + [int(rtr), 0, 0]
    else:
        b += [(id_ >> i) & 1 for i in range(10, -1, -1)] + [int(rtr), 0, 0]
    b += [(dlc >> i) & 1 for i in range(3, -1, -1)]
    if not rtr:
        for d in data[:min(dlc, 8)]: b += [(d >> i) & 1 for i in range(7, -1, -1)]
    return b

def stuff(bits):
    out, run, last = [], 0, None
    for x in bits:
        out.append(x)
        run = run + 1 if x == last else 1; last = x
        if run == 5: out.append(1 - x); last = 1 - x; run = 1
    return out

# ---------------------------------------------------------------- CAN match (can_match.sv; bus_pkg REG_CAN_M_*)
MATCH_ALL = dict(id=0, idm=0, d=[0] * 8, dm=[0] * 8, kinds=0, clean=False)   # the registers' reset: every frame matches
CAN_M_ERR_ORDER = ['stuff', 'crc', 'form', 'nak']    # REG_CAN_M_ERR bits 0..3 (F_CAN_STUFF .. F_CAN_ACK)

def can_mword(id_, ext, rtr): return id_ | (int(ext) << K['CAN_MW_IDE']) | (int(rtr) << K['CAN_MW_RTR'])

def match_filter(**kw):
    m = dict(MATCH_ALL); m.update(kw)
    m['d'] = list(m['d']) + [0] * (8 - len(m['d'])); m['dm'] = list(m['dm']) + [0] * (8 - len(m['dm']))
    return m

def can_match_regs(m):
    """the match registers as the firmware writes them: the ID word and its mask (low byte first), the data and their
    masks, REG_CAN_M_ERR last (it commits)"""
    out = []
    for base, v in (('REG_CAN_M_ID', m['id']), ('REG_CAN_M_IDM', m['idm'])):
        out += [reg_at(K[base] + i, v >> (8 * i)) for i in range(4)]
    out += [reg_at(K['REG_CAN_M_D'] + i, m['d'][i]) for i in range(8)] + [reg_at(K['REG_CAN_M_DM'] + i, m['dm'][i]) for i in range(8)]
    return out + [reg('REG_CAN_M_ERR', m['kinds'] | (int(m['clean']) << K['CAN_M_ERR_CLEAN']))]

def reg_at(addr, v): return (1, addr, v & 0xFF, 0)

def can_truth_match(m, tr):
    """the contract (bus_pkg, CAN match) applied to a frame's truth: 1 if it matches"""
    if (can_mword(tr['id'], tr['ext'], tr['rtr']) ^ m['id']) & m['idm']: return 0
    rx = tr['data_rx']                                   # the data bytes the receiver had whole when the frame ended
    for i in range(8):
        if m['dm'][i] and (i >= len(rx) or (rx[i] ^ m['d'][i]) & m['dm'][i]): return 0
    fl = [tr[k] for k in CAN_M_ERR_ORDER]
    if m['clean'] and any(fl): return 0
    if m['kinds'] and not any(f for j, f in enumerate(fl) if (m['kinds'] >> j) & 1): return 0
    return 1

def rx_kept_at(sent):
    """the bits a receiver keeps from a stuffed sequence (stuff bits dropped): where each is in it, in order"""
    kept, run, last, skip = [], 0, None, False
    for i, x in enumerate(sent):
        if skip: skip = False; last = x; run = 1; continue
        kept.append(i)
        run = run + 1 if x == last else 1; last = x
        if run == 5: skip = True
    return kept

# the frame's layout as can_rx.sv takes it (bus_pkg can_field_e), in bits from the SOF (unstuffed)
CAN_IDE_AT = 13                  # SOF, 11 ID bits, SRR (a standard frame's RTR), IDE
CAN_STD_DLC_AT = 15              # ... r0, then the DLC (standard)
CAN_EXT_RTR_AT = 32              # ... 18 more ID bits, RTR (extended)
CAN_EXT_DLC_AT = 35              # ... r1, r0, then the DLC (extended)

def can_rx_end(kept):
    """what a receiver has of a frame whose bits taken so far are kept (SOF first; the frame broke at the next one), as
    can_rx.sv records it (bus_pkg CAN_W2_*): the field of the next bit, IDE, RTR and the DLC as received (the DLC bits
    taken, right-aligned; 0 before them), the data bytes that DLC names (none for a remote frame) and where they start"""
    n = len(kept)
    ide = kept[CAN_IDE_AT] if n > CAN_IDE_AT else 0
    rtr = (kept[CAN_EXT_RTR_AT] if n > CAN_EXT_RTR_AT else 0) if ide else (kept[CAN_IDE_AT - 1] if n > CAN_IDE_AT else 0)
    ds = CAN_EXT_DLC_AT if ide else CAN_STD_DLC_AT
    dlc = 0
    for b in kept[ds:ds + K['CAN_DLC_BITS']]: dlc = (dlc << 1) | b
    nd = 0 if rtr else min(dlc, K['CAN_DATA_MAX'])
    d0 = ds + K['CAN_DLC_BITS']; crc0 = d0 + 8 * nd
    if n <= K['CAN_ID_A_BITS']: f = 'CF_ID_A'
    elif n == CAN_IDE_AT - 1: f = 'CF_SRR'
    elif n == CAN_IDE_AT: f = 'CF_IDE'
    elif ide and n < CAN_EXT_RTR_AT: f = 'CF_ID_B'
    elif ide and n == CAN_EXT_RTR_AT: f = 'CF_RTR'
    elif ide and n == CAN_EXT_RTR_AT + 1: f = 'CF_R1'
    elif n == ds - 1: f = 'CF_R0'
    elif n < d0: f = 'CF_DLC'
    elif n < crc0: f = 'CF_DATA'
    elif n < crc0 + K['CAN_CRC_BITS']: f = 'CF_CRC'
    else: f = 'CF_CRC_DEL'                               # a stuff bit due after the CRC's last bit
    return dict(field=K[f], ide=ide, rtr=rtr, dlc=dlc, nd=nd, data_at=d0)

def can_words(rtr, dlc):
    """a CAN record's data words: the bytes its DLC names (as received), two a word (bus_pkg CAN_W2_*)"""
    return (0 if rtr else (min(dlc, K['CAN_DATA_MAX']) + 1) // 2)

def can_case(name, rate, frames, sh=0, rate_err=0.0, chan='A', inv=False, ifs_bits=3, idle_bits=20, match=None):
    """match: the CAN match registers (match_filter), written before REG_EN; every frame's truth says whether it matches
    (with none, the reset: all do).
    frames: dicts id, ext, rtr, dlc, data, and fault: None | 'nak' | 'stuff' (an error flag inside the data) |
    'crc' (a CRC bit flipped: nobody acknowledges, error flag after the ACK delimiter) | 'form' (dominant CRC
    delimiter, error flag after it) | 'overload' (dominant last EOF bit, overload flag after it)"""
    tick = ticks_hz(sh)
    per_bit = tick / rate
    tq = per_bit / CAN_TQ_PER_BIT
    assert tq == int(tq) and tq >= K['CAN_TQ_MIN_CLKS'] * (1 << sh) / (1 << sh), (name, tq)
    ln = Line(); other = Line()
    bt = 1e12 / (rate * (1 + rate_err))
    put = lambda v, n=1: ln.hold(v if not inv else 1 - v, n * bt)
    if inv: ln.ev.append((0, 0)); ln.lvl = 0             # recessive = low from the start
    ln.hold(1 if not inv else 0, SETTLE_PS)
    truth = []
    for fr in frames:
        put(1, idle_bits if not truth else 0)
        raw = can_bits(fr['id'], fr.get('ext', False), fr.get('rtr', False), fr['dlc'], fr.get('data', []))
        crc = crc15(raw)
        if fr.get('fault') == 'crc': crc ^= 1 << 3
        seq = stuff(raw + [(crc >> i) & 1 for i in range(14, -1, -1)])
        t_sof = ln.t
        f = fr.get('fault')
        nd = 0 if fr.get('rtr') else min(fr['dlc'], 8)
        tr = dict(src='CAN', t_ps=t_sof, t_start_ps=t_sof, ext=int(fr.get('ext', False)), rtr=int(fr.get('rtr', False)),
                  id=fr['id'], dlc=fr['dlc'], data=list(fr.get('data', [])[:nd]), data_rx=list(fr.get('data', [])[:nd]),
                  stuff=0, crc=0, form=0, nak=0, cmp=['ext', 'rtr', 'id', 'dlc', 'data'],
                  field=K['CF_EOF'], dlc_rx=fr['dlc'], nwords=can_words(fr.get('rtr', False), fr['dlc']), unsure=0)
        if f == 'stuff':
            cut = fr.get('stuff_at', len(raw) + 4)              # inside the data or the CRC (stuffed index)
            for x in seq[:cut]: put(x)
            put(0, 6); put(1, 8)                                # error flag, error delimiter
            sent = seq[:cut] + [0] * 6                          # the stuff error: the 6th equal bit in a row (SOF on)
            j = next(k for k in range(cut, len(sent)) if len(set(sent[k - 5:k + 1])) == 1)
            tr.update(stuff=1, cmp=['ext', 'rtr', 'id'], t_err_ps=t_sof + j * bt)   # the start of that bit
            # what the receiver has when it breaks, from the line: the bits taken before that bit (the error flag's
            # first dominant bits among them), the field it broke in, the DLC as received and the record's length
            at = rx_kept_at(sent[:j]); kept = [sent[i] for i in at]
            rx = can_rx_end(kept)
            bits = kept[rx['data_at']:rx['data_at'] + 8 * rx['nd']]
            tr['data_rx'] = [int(''.join(map(str, bits[8 * k:8 * k + 8])), 2) for k in range(len(bits) // 8)]
            tr.update(field=rx['field'], dlc_rx=rx['dlc'], nwords=can_words(rx['rtr'], rx['dlc']))
            # the last whole byte may hold error-flag bits (bus_pkg CAN_W2_LAST_UNSURE): fewer than CAN_FLAG_REACH bits
            # on the line (stuff bits too) between its last bit and the error's
            nw = len(tr['data_rx'])
            after = j - 1 - at[rx['data_at'] + 8 * nw - 1] if nw else None
            tr['unsure'] = int(nw > 0 and after < K['CAN_FLAG_REACH'])
            assert not (nw and at[rx['data_at'] + 8 * nw - 1] >= cut) or tr['unsure'], (name, 'a flag bit in a byte not marked')
        else:
            for x in seq: put(x)
            if f == 'form':
                put(0); put(0, 6); put(1, 8)                    # dominant CRC delimiter, error flag, delimiter
                tr.update(form=1, cmp=['ext', 'rtr', 'id', 'dlc', 'data'], field=K['CF_CRC_DEL'])
            else:
                put(1); put(1 if f in ('nak', 'crc') else 0); put(1)  # CRC delimiter, ACK slot, ACK delimiter
                if f == 'crc':
                    put(0, 6); put(1, 8)                        # error flag from the first EOF bit
                    tr.update(crc=1, nak=1, form=1)
                elif f == 'overload':
                    put(1, 6); put(0); put(0, 6); put(1, 8)     # EOF with a dominant last bit, overload flag
                else:
                    put(1, 7)
                    if f == 'nak': tr.update(nak=1)
        tr['t_ev_ps'] = ln.t                            # the frame (or its error or overload frame) has ended
        truth.append(tr)
        put(1, ifs_bits)
    for tr in truth: tr['match'] = can_truth_match(match or MATCH_ALL, tr)
    end = ln.t + TAIL_PS
    t_reg = (int(tq) - K['TIMER_OFS']) | (CAN_TSEG1 << K['CAN_T_TSEG1']) | (CAN_TSEG2 << K['CAN_T_TSEG2']) | (CAN_SJW << K['CAN_T_SJW'])
    regs = [reg('REG_SEN_SH', sh), reg('REG_UA_BIT_LO', t_reg), reg('REG_UA_BIT_HI', t_reg >> 8),
            reg('REG_CAN_CFG', int(chan == 'B')), reg('REG_FE_INV', (int(inv) << (1 if chan == 'B' else 0)))]
    regs += (can_match_regs(match) if match else []) + [reg('REG_EN', 1 << K['EN_CAN'])]
    a, b = (ln, other) if chan == 'A' else (other, ln)
    return dict(name=name, proto='can', sh=sh, sample_hz=tick, regs=regs, stim=merge(a, b, end), truth=truth,
                cdec=[dict(proto='can', chan=chan, rate=rate, polarity=0)])

def rframe(ext=False, dlc=None, **kw):
    d = R.randrange(9) if dlc is None else dlc
    return dict(id=R.randrange(1 << 29) if ext else R.randrange(1 << 11), ext=ext, dlc=d,
                data=list(rbytes(8)), **kw)

# ---------------------------------------------------------------- switching decoders (RTL only)
# One run, the decoders switched the way the firmware will (bus_pkg REG_EN: REG_EN = 0, the new decoder's registers,
# REG_EN), each turned on and off at awkward moments: inside a byte, a word, a frame or a transaction, while its bus
# is busy. What each must give follows from the contract in bus_pkg (REG_EN), worked out here from the signal:
# after it comes on, a decoder takes the first unit (a byte, a frame, a transaction) that follows its bus's boundary
# (the boundary seen only after the decoder came on), and every unit after; once off, nothing. A record whose event
# came before the decoder went off goes out.
# A write after the start may wait for a FIFO read to finish (tb_bench queues them): it lands up to LAND_TOL_PS late;
# the plan is checked to give the same truth wherever in that window the writes land, and compare.py checks that
# they landed in it.
LAND_TOL_PS = 10_000_000         # a FIFO read of a few records takes ~1-5 us (16 ns SCLK half period, 32 bits a word)
CFG_LEAD_PS = 50_000_000         # the new decoder's registers go this long before its REG_EN write
SW_AFTER_PS = 20_000_000         # a decoder that ends its segment idle goes off this long after its last event
REC_MARGIN_PS = 1_000_000        # an event this close to a write is too close to call (a record leaves a decoder some
                                 # 10-20 clocks after its event: the front end, the input registers, the enables)
SW_TYPES = {'uart': ['REC_UART_A', 'REC_UART_B'], 'can': ['REC_CAN'], 'i2c': ['REC_I2C_BYTE', 'REC_I2C_STOP'],
            'spi': ['REC_SPI_WORD', 'REC_SPI_END']}

def stim_lines(stim):
    """a segment's stimulus as the two inputs' edges: ([(t, level)] for A, for B), and its length"""
    t, out, last = 0, ([(0, 1)], [(0, 1)]), [1, 1]
    for k, dt, ca, cb in stim:
        if k not in (3, 4): continue
        t += dt
        if k == 3:
            for i, c in enumerate((ca, cb)):
                v = int(c == HI)
                if v != last[i]: out[i].append((t, v)); last[i] = v
    return out, t

def level_at(ln, t):
    v = ln[0][1]
    for te, x in ln:
        if te <= t: v = x
        else: break
    return v

EDGE_EPS_PS = 1                  # the lines' edges are rounded to the ps; the truth's times are not

def last_change_before(ln, t):
    return max([te for te, _ in ln if te < t - EDGE_EPS_PS] + [0])

def units(c, lines):
    """the units of a segment: [(start, quiet before it, ...)] and the unit each truth event belongs to"""
    p = c['proto']
    if p in ('uart', 'can'):                             # a byte / a frame: its start edge (the line was high before)
        ln = lines[c['cdec'][0]['chan'] == 'B']
        us = sorted({t['t_start_ps'] for t in c['truth']})
        return [(u, last_change_before(ln, u)) for u in us], lambda e: e['t_start_ps'], \
               (uart_sync_ps(c['cdec'][0]['baud'], {0: None, 1: 'odd', 2: 'even'}[c['cdec'][0]['parity']], c['cdec'][0]['data_bits']) if p == 'uart'
                else K['CAN_IDLE_BITS'] * 1e12 / c['cdec'][0]['rate'])
    if p == 'spi':                                       # a frame: SCK's first edge after it was still for the gap
        sck = lines[0]; gap = c['gap_ps']
        us, prev = [], None
        for te, _ in sck[1:]:
            if prev is None or te - prev >= gap: us.append((te, prev if prev is not None else 0))
            prev = te
        starts = [u for u, _ in us]
        return us, lambda e: max(u for u in starts if u <= e['t_ps']), gap
    if p == 'i2c':                                       # a transaction: its START (SDA falls while SCL is high)
        scl, sda = lines
        us = [(te, te) for te, v in sda[1:] if v == 0 and level_at(scl, te) == 1]
        starts = [u for u, _ in us]
        return us, lambda e: max(u for u in starts if u <= e['t_ps']), 0
    raise ValueError(p)

def expected(c, lines, t_on, t_off):
    if c.get('at_edge'): return uart_at_edge(c, lines[c['cdec'][0]['chan'] == 'B'], t_on, t_off)
    us, unit_of, quiet = units(c, lines)
    sync = next((u for u, q0 in us if u > t_on and u - max(q0, t_on) >= quiet), None)
    return [e for e in c['truth'] if sync is not None and unit_of(e) >= sync and (t_off is None or t_event(e) < t_off)]

SAMPLE_MARGIN_BITS = 0.25        # a sample this close to an edge is too close to call (the bit time is whole ticks)

def uart_at_edge(c, ln, t_on, t_off):
    """what a UART turned on with UART_CFG_AT_EDGE takes (bus_pkg REG_EN), from the line alone: the first falling edge
    after the on starts a byte (a data bit's edge as well); half a bit on the line must still be low (else it waits for
    the next falling edge); then each bit one bit time later, the stop bit last; after the stop bit's sample, the next
    falling edge. Bytes of a misframed start come out as decoded, not as sent."""
    d = c['cdec'][0]; bt = 1e12 / d['baud']; parity = {0: None, 1: 'odd', 2: 'even'}[d['parity']]
    falls = [te for te, v in ln[1:] if v == 0]
    edges = [te for te, _ in ln[1:]]
    def at(t):
        assert all(abs(t - te) > SAMPLE_MARGIN_BITS * bt for te in edges), (c['name'], 'a sample at an edge', t)
        return level_at(ln, t)
    out, t = [], t_on
    while True:
        f = next((x for x in falls if x > t), None)
        if f is None: break
        if at(f + bt / 2): t = f + bt / 2; continue
        bits = [at(f + (1.5 + i) * bt) for i in range(d['data_bits'])]
        byte = sum(b << i for i, b in enumerate(bits))
        n = d['data_bits'] + (parity is not None)
        perr = 0
        if parity is not None: perr = (sum(bits) + at(f + (0.5 + n) * bt) + (parity == 'odd')) & 1
        t_stop = f + (1.5 + n) * bt; stop = at(t_stop)
        if t_off is not None and t_stop >= t_off: break
        out.append(dict(src='U' + d['chan'], t_start_ps=f, t_ps=t_stop, byte=byte, ferr=1 - stop, perr=perr, brk=int(not stop and byte == 0)))
        t = t_stop
    return out

def t_event(e):
    """when the decoder has the event (CAN: its record's time is the SOF, the record goes at the frame's end)"""
    return e.get('t_ev_ps', e['t_ps'])

def switch_case(name, segs):
    """segs: (case, t_on, t_off): a case from the builders above (its signal and its registers), and when its decoder
    goes on and off, from its signal's start (t_off None: on to the end)"""
    items, meta_segs, T, prev_off = [], [], 0, -1
    for c, t_on, t_off in segs:
        lines, dur = stim_lines(c['stim'])
        lo = expected(c, lines, t_on, t_off)             # the same truth wherever in the landing window the writes land
        hi = expected(c, lines, t_on + LAND_TOL_PS, None if t_off is None else t_off + LAND_TOL_PS)
        assert lo == hi, (name, c['name'], 'truth depends on where the writes land')
        if t_off is not None:
            close = [e for e in expected(c, lines, t_on, None) if t_off - REC_MARGIN_PS <= t_event(e) <= t_off + LAND_TOL_PS + REC_MARGIN_PS]
            assert not close, (name, c['name'], 'an event at the off write')
        en = next(v for k, r, v, _ in c['regs'] if r == K['REG_EN'])
        cfg = [(r, v) for k, r, v, _ in c['regs'] if r != K['REG_EN']]
        t_cfg = T + t_on - CFG_LEAD_PS
        assert t_cfg > prev_off, (name, c['name'], 'registers written before the last decoder went off')
        for i, ln in enumerate(lines):
            for te, v in ln: items.append((T + te, 0, i, v))
        for r, v in cfg: items.append((t_cfg, 1, r, v))
        items.append((T + t_on, 1, K['REG_EN'], en))
        if t_off is not None: items.append((T + t_off, 1, K['REG_EN'], 0)); prev_off = T + t_off
        shift = lambda e: dict(e, **{k: e[k] + T for k in ('t_ps', 't_start_ps', 't_ev_ps') if e.get(k) is not None})
        meta_segs.append(dict(name=c['name'], proto=c['proto'], sh=c['sh'], glitch=c.get('glitch', 0), cdec=c['cdec'],
                              types=[K[x] for x in SW_TYPES[c['proto']]], t_on_ps=T + t_on,
                              t_off_ps=None if t_off is None else T + t_off, truth=[shift(e) for e in lo]))
        T += dur
    items.sort(key=lambda x: (x[0], x[1]))
    stim, tprev, lv = [], 0, [1, 1]
    for t, kind, a, b in items:
        if kind == 0:
            lv[a] = b
            stim.append((3, round(t - tprev), HI if lv[0] else LO, HI if lv[1] else LO)); tprev = t
        else:
            if t > tprev: stim.append((3, round(t - tprev), HI if lv[0] else LO, HI if lv[1] else LO)); tprev = t
            stim.append((1, a, b & 0xFF, 0))
    stim.append((4, max(round(T - tprev), 0), 0, 0))
    assert all(s[0] != 3 or s[1] >= 0 for s in stim)
    return dict(name=name, proto='switch', sh=0, sample_hz=ticks_hz(0), regs=[reg('REG_SEN_SH', 0), reg('REG_EN', 0)],
                stim=stim, truth=[], segs=meta_segs, cdec=[], land_tol_ps=LAND_TOL_PS)

def sw_plan():
    """UART 57600 on inside a 0x55 (a data bit's edge follows), off inside a later byte; I2C 40 kHz on with SCL high and
    SDA low inside a byte (no START may be seen there), off inside a later byte; SPI 250 kHz on inside a word, off
    inside a later frame; CAN 250 kbit/s on inside a frame with the next straight after the intermission (11 recessive
    bits: ACK delimiter, EOF, intermission), off inside a later frame; I2C, SPI and CAN on again (inside a byte, a word, a frame) after their off inside a unit, off when idle; UART
    115200 8E1 on again inside a byte, to the end"""
    segs = []
    u1 = uart_case('sw_uart_57600', 57600, b'\x0f\x55\x33\xa5\x5a\x81', gap_bits=12)
    bt = 1e12 / 57600
    segs.append((u1, u1['truth'][1]['t_start_ps'] + 1.1 * bt, u1['truth'][4]['t_start_ps'] + 4.5 * bt))
    i1 = i2c_case('sw_i2c_40k', 40000, [i2c_write(0x50, [0x00, 0x12]), i2c_write(0x51, [0x34, 0x56]), i2c_write(0x52, [0x78, 0x9A, 0xBC])])
    half = 0.5e12 / 40000
    b1, b9a = i1['truth'][1], i1['truth'][10]
    assert b1['byte'] == 0x00 and b9a['byte'] == 0x9A
    segs.append((i1, b1['t_start_ps'] + 3 * 2 * half + 0.08 * half, b9a['t_start_ps'] + 3 * 2 * half + half / 2))
    s1 = spi_case('sw_spi_250k', 250e3, [[0xC3, 0x3C, 0x99, 0x66], [0x01, 0x02], [0x10, 0x20, 0x30], [0xAA, 0x55, 0xAA, 0x55]])
    sw = [e for e in s1['truth'] if e['kind'] == 'word']
    segs.append((s1, sw[1]['t_start_ps'] + 3.3 * s1['bit_ps'], sw[11]['t_start_ps'] + 3.3 * s1['bit_ps']))
    c1 = can_case('sw_can_250k', 250000, [rframe(dlc=8) for _ in range(4)])
    cb = 1e12 / 250000
    segs.append((c1, c1['truth'][0]['t_start_ps'] + 40 * cb, c1['truth'][3]['t_start_ps'] + 30 * cb))
    # on again after an off inside a unit: the state an off leaves behind
    i2 = i2c_case('sw_i2c_40k_again', 40000, [i2c_write(0x60, [0x00, 0x11]), i2c_write(0x61, [0x22])])
    b1 = i2['truth'][1]
    assert b1['byte'] == 0x00
    segs.append((i2, b1['t_start_ps'] + 3 * 2 * half + 0.08 * half, i2['truth'][-1]['t_ps'] + SW_AFTER_PS))
    s2 = spi_case('sw_spi_250k_again', 250e3, [[0x81, 0x42, 0x24], [0x18, 0x99]])
    sw = [e for e in s2['truth'] if e['kind'] == 'word']
    segs.append((s2, sw[1]['t_start_ps'] + 3.3 * s2['bit_ps'], s2['truth'][-1]['t_ps'] + SW_AFTER_PS))
    c2 = can_case('sw_can_250k_again', 250000, [rframe(dlc=4) for _ in range(3)])
    segs.append((c2, c2['truth'][0]['t_start_ps'] + 30 * cb, c2['truth'][-1]['t_ev_ps'] + SW_AFTER_PS))
    u2 = uart_case('sw_uart_115200_8e1', 115200, b'\x55\x55\x55\x00\x01', parity='even', gap_bits=12)
    segs.append((u2, u2['truth'][0]['t_start_ps'] + 1.2e12 / 115200, None))
    return switch_case('switch_decoders', segs)

WIDTH_LEAD_FRAMES = 2                         # more idle before a width segment's first byte than its UART waits for

def widths_plan():
    """8 and 7 data bits in one run (UART_CFG_DATA7 rewritten between decoders, bus_pkg REG_EN): UART A 8N1, 7E1, 8N1;
    UART B 7N1, 8E1; each on while its line is idle, off after its last byte"""
    segs = []
    for k, (chan, bits, par, data) in enumerate([('A', 8, None, b'\xff\x80\x7f\x00\x55'), ('A', 7, 'even', b'\x7f\x00\x40\x2a\x55'),
                                                ('A', 8, None, b'\xc3\x81\x7e'), ('B', 7, None, b'\x7f\x00\x41\x3c'),
                                                ('B', 8, 'even', b'\xff\x00\xa5')]):
        lead = WIDTH_LEAD_FRAMES * uart_sync_ps(57600, par, bits)
        c = uart_case('width_%d_%s_%d%s' % (k, chan, bits, {None: 'n1', 'even': 'e1'}[par]), 57600, data, parity=par, chan=chan,
                      gap_bits=2, data_bits=bits, lead={chan: lead})
        segs.append((c, CFG_LEAD_PS + SETTLE_PS, c['truth'][-1]['t_ps'] + SW_AFTER_PS))   # its registers inside its own idle
    return switch_case('uart_widths', segs)

def modes_plan():
    """UART_CFG_AT_EDGE against the default wait, 57600 8N1 (bus_pkg REG_EN). A gapless stream, a gap, more bytes: on
    inside a byte just after a data bit's falling edge, the default takes nothing until the gap, then every byte;
    at_edge takes the next falling edge (a data bit's) and gives misframed bytes, then the real ones after the gap. A
    stream with gaps shorter than a frame: on inside a gap, at_edge takes every byte from the next one; the default
    takes nothing (no frame of idle until the stream ends). The gapless stream again on UART B, 8E1, at_edge (the bit's
    second copy, and the parity of misframed bytes)."""
    bt = 1e12 / 57600
    gapless = b'\x33\x6c\xc9\x0f\x93\x36'                 # LSB first: falling edges inside each byte
    after = b'\xa5\x5a\x81'
    short_gaps = b'\x12\x34\x56\x78\x9a'
    GAP_BITS, SHORT_GAP_BITS = 12, 4                      # a frame is 10 bits: the gap realigns, the short ones do not
    segs = []
    for edge in (False, True):
        c = uart_case('modes_gapless_' + ('edge' if edge else 'wait'), 57600, gapless + after, gap_bits=0,
                      gap_after={len(gapless) - 1: GAP_BITS, len(gapless): 1, len(gapless) + 1: 1}, at_edge=edge)
        b0 = c['truth'][0]['t_start_ps']
        t_on = b0 + 1.5 * bt                                # 0x33: the next falling edge is data bit 2's, at 3 bit times
        segs.append((c, t_on, c['truth'][-1]['t_ps'] + SW_AFTER_PS))
    for edge in (True, False):
        c = uart_case('modes_short_gaps_' + ('edge' if edge else 'wait'), 57600, short_gaps, gap_bits=SHORT_GAP_BITS, at_edge=edge)
        t_on = c['truth'][0]['t_ps'] + (0.5 + SHORT_GAP_BITS / 2) * bt   # inside the gap after byte 0
        segs.append((c, t_on, c['truth'][-1]['t_ps'] + SW_AFTER_PS))
    c = uart_case('modes_gapless_edge_b_8e1', 57600, gapless + after, parity='even', chan='B', gap_bits=0,
                  gap_after={len(gapless) - 1: GAP_BITS, len(gapless): 1, len(gapless) + 1: 1}, at_edge=True)
    segs.append((c, c['truth'][0]['t_start_ps'] + 1.5 * bt, c['truth'][-1]['t_ps'] + SW_AFTER_PS))
    c = uart_case('modes_gapless_edge_7n1', 57600, gapless + after, gap_bits=0, data_bits=7,
                  gap_after={len(gapless) - 1: GAP_BITS, len(gapless): 1, len(gapless) + 1: 1}, at_edge=True)
    segs.append((c, c['truth'][0]['t_start_ps'] + 1.5 * bt, c['truth'][-1]['t_ps'] + SW_AFTER_PS))
    sc = switch_case('uart_start_modes', segs)
    g_wait, g_edge, s_edge, s_wait, g_b, g_7 = [s['truth'] for s in sc['segs']]
    sent = lambda i: {(e['byte'], round(e['t_ps'] / bt)) for e in segs[i][0]['truth']}
    rel = lambda i, tr: [(e['byte'], round((e['t_ps'] - sc['segs'][i]['t_on_ps'] + segs[i][1]) / bt)) for e in tr]
    assert [b for b, _ in rel(0, g_wait)] == list(after), 'the default: the bytes after the gap only'
    ge = rel(1, g_edge)
    assert any(x not in sent(1) for x in ge), 'at_edge in the gapless stream: no misframed byte'
    assert ge[-len(after):] == rel(0, g_wait), 'at_edge: not realigned by the gap'
    assert [b for b, _ in rel(2, s_edge)] == list(short_gaps[1:]), 'at_edge in a short gap: every byte from the next'
    assert s_wait == [], 'the default with short gaps: nothing'
    gb = rel(4, g_b)
    assert any(x not in sent(4) for x in gb) and any(e['perr'] for e in g_b), 'B at_edge 8E1: no misframed byte with a parity error'
    g7 = rel(5, g_7)
    assert any(x not in sent(5) for x in g7) and [b for b, _ in g7[-len(after):]] == [b & 0x7f for b in after], '7N1 at_edge: misframed, then realigned'
    assert all(x in sent(4) for x in gb[-len(after):]) and [b for b, _ in gb[-len(after):]] == list(after), 'B at_edge: not realigned by the gap'
    return sc

# ---------------------------------------------------------------- dense records, frequent reads
# Records arriving close to the SPI read rate, the FIFO read every few us at a random time and phase (tb_bench), over
# several seeds: the count snapshot and the read pointer crossing between the clocks, reads that end inside a record.
# A read clocks ~4 words a us (16 bits at 62.5 MHz); the cases keep the records below that, so nothing may be lost.
DENSE_READ_US, DENSE_JIT_NS = 2, 4000         # a read every 2 us + up to 4 us
DENSE_SEEDS = list(range(1, 9))
# Two UARTs whose bytes end ever closer, then cross: B 0.3 % slower gains ~10 ns (1.25 clocks) a byte on A, which
# starts 1 us later: their stop bits meet near byte 100 of 200, so records wait for the writer, in both orders
COLLIDE_RATE_OFS = 0.003
COLLIDE_LEAD_PS = 1_000_000
# the 2048-word FIFO (FIFO_BLOCKS = 2): SPI frames of 1-16 words (records of 4 and 3 words, so records straddle the
# blocks) for ~7500 words: the writes pass word 1024 and wrap at 2048 three times or more, and reads run across both
FIFO2_FRAMES = 200
FIFO2_SEEDS = DENSE_SEEDS[:4]
# overrun, then recovery: reads of at most OVR_READ_WORDS (~0.4 words a us) against UART A at 3 Mbaud (1.2 words a
# us while gapless): each burst fills the FIFO and loses records; the sparse bytes after it come while it drains
OVR_BAUD = 3000000
OVR_BURST = 1500                              # bytes a burst: 5 ms: full after ~1.3 ms, half again ~1.3 ms later
                                              # (losing: nothing goes in, the reads drain it), full ~0.6 ms after that
OVR_SPARSE = 20                               # bytes after a burst, OVR_SPARSE_GAP_BITS apart
OVR_SPARSE_GAP_BITS = 450                     # 150 us: the FIFO (1024 words at ~0.4 a us) empties within the sparse part
OVR_READ_WORDS = 2
OVR_EPISODES = 4                              # two gaps a burst at least
OVR_MIN_RUN = 64                              # records kept between two gaps of one burst, at least (the hysteresis
                                              # gives ~128: half the FIFO; without it a record or none)
OVR_SEEDS = DENSE_SEEDS[:4]

def overrun_case(name):
    n = OVR_BURST + OVR_SPARSE
    data = rbytes(2 * n)
    gaps = {i: OVR_SPARSE_GAP_BITS for k in range(2) for i in range(k * n + OVR_BURST - 1, (k + 1) * n)}
    c = dense(uart_case(name, OVR_BAUD, data, gap_bits=0, gap_after=gaps), OVR_READ_WORDS)
    c['reads']['split'] = False
    c.update(seeds=OVR_SEEDS, lossy=dict(min_episodes=OVR_EPISODES, min_run=OVR_MIN_RUN))
    return c

# a reader that polls: a read every POLL_US taking every word it finds (as the firmware will, at each tick), against
# UART A at OVR_BAUD gapless: the FIFO fills in ~0.85 ms of each period, the read empties it. Every point to resume at
# after a loss keeps the same records here (measured: room for one record, for it and its REC_LOST, 7/8 and half
# full): a read that empties the FIFO passes any of them. (A reader that drains slowly is uart_overrun_recover.)
POLL_US = 1000
POLL_BYTES = 3000                             # 10 ms of signal
POLL_EPISODES = 6                             # a gap in most periods
POLL_MIN_RUN = 200                            # records kept between two gaps: most of a period's (~250)

def poll_case(name):
    c = uart_case(name, OVR_BAUD, rbytes(POLL_BYTES), gap_bits=0)
    c.update(rtl_only=True, seeds=OVR_SEEDS, reads=dict(us=POLL_US, jit_ns=DENSE_JIT_NS, max=0, split=False,
                                                       min_reads=int(stim_ps(c) / (POLL_US * 1e6)) // 2),
             lossy=dict(min_episodes=POLL_EPISODES, min_run=POLL_MIN_RUN))
    return c

PARTIAL_READ_WORDS = 3                        # a read that takes at most this many words: less than a UART record (4)

def tb_args(c):
    """tb_bench's options for case c (its reads; a waveform case: the timestamp on converter A)"""
    a = f" +drain_us={c['drain_us']}" if 'drain_us' in c else ''
    if 'wave' in c and not c['wave'].get('both'): a += f" +ts_on_a={c['wave']['sh']}"
    if 'ts_on_a' in c: a += f" +ts_on_a={c['ts_on_a']}"   # (the CAN core's window cases, gen_can.py)
    if 'start_phase_ps' in c: a += f" +start_phase_ps={c['start_phase_ps']}"
    if 'start_ts' in c: a += f" +start_ts_bits={c['start_ts']['bits']} +start_ts_low={c['start_ts']['low']}"   # (gen_can)
    rd = c.get('reads')
    if rd: a += f" +drain_us={rd['us']} +drain_jit_ns={rd['jit_ns']} +drain_max={rd['max']}"
    return a

def stim_ps(c): return sum(s[1] for s in c['stim'] if s[0] in (3, 4))

def dense(c, max_words=0):
    """c read densely over DENSE_SEEDS (RTL only: the C decoders hold 64 frames); at least half the reads the signal's
    length allows must happen; with max_words some must end inside a record"""
    per_ps = (DENSE_READ_US * 1e6 + DENSE_JIT_NS * 1e3)
    c.update(rtl_only=True, seeds=DENSE_SEEDS, reads=dict(us=DENSE_READ_US, jit_ns=DENSE_JIT_NS, max=max_words,
                                                   split=max_words > 0, min_reads=int(stim_ps(c) / per_ps) // 2))
    return c

# ---------------------------------------------------------------- waveform capture (ops 13, 14)
# The bus on converter B; converter A carries the core's timestamp >> the waveform shift (tb_bench +ts_on_a), so every
# sample names its own time: compare.py finds the ring order, the seam and the trigger sample from the samples alone.
# Ops 13 (read) and 14 (hold) and register writes go in at set times (tb_bench queues them: a read holds SPI ~262 us).
WAVE_SAMPLES = 1 << K['WAVE_AW']
OP_READ, OP_FORCE = 5, 6                      # stimulus kinds (tb_bench)

def with_ops(c, ops):
    """ops: (t_ps from the signal's start, kind, reg, value) merged into c's stimulus"""
    t, ev = 0, []
    for s in c['stim']:
        if s[0] in (3, 4): t += s[1]
        ev.append((t, 0, s))
    end = t
    for top_, k, r, v in ops:
        assert top_ < end, (c['name'], 'an op after the signal ends')
        ev.append((top_, 1, (k, r, v, 0)))
    ev.sort(key=lambda x: (x[0], x[1]))
    out, tprev = [], 0
    last_ab = (HI, HI)                                 # tb_bench's inputs before the first edge (its reset codes)
    for tt, isop, s in ev:
        if isop:
            if tt > tprev: out.append((3, round(tt - tprev), last_ab[0], last_ab[1])); tprev = tt
            out.append(s)
        else:
            if s[0] in (3, 4): out.append((s[0], round(tt - tprev), s[2], s[3])); tprev = tt
            else: out.append(s)
            if s[0] == 3: last_ab = (s[2], s[3])
    c['stim'] = out
    return c

def wave_pre_samples(n):
    """REG_WAVE_PRE n -> the samples kept before the trigger (bus_pkg): the trigger sample's place in a held capture"""
    return n << K['WAVE_PRE_STEP_SH']

def wave_case(c, sh, trig, reads, ops, pre=None, both=False):
    """c: a case on converter B; sh: REG_WAVE_SH; trig: WTRIG_* names; reads: what each op 13 must find, in order:
    dict(held, forced, trig=(kind, truth index) or None, after_prev=True: every sample newer than the previous read,
    after_restart=True: ... than the last write of the waveform's settings (a restart),
    pre=n: REG_WAVE_PRE was written n before it); ops: (t_ps, OP_READ | OP_FORCE | 1, reg, value); pre: REG_WAVE_PRE
    (None: not written, its reset); both: the bus on both converters (line_case), no timestamp on A"""
    mask = sum(1 << K[t] for t in trig)
    en = next(v for k, r, v, _ in c['regs'] if r == K['REG_EN']) | (1 << K['EN_WAVE'])
    c['regs'] = ([x for x in c['regs'] if x[1] != K['REG_EN']] + [reg('REG_WAVE_TRIG', mask), reg('REG_WAVE_SH', sh)]
                 + ([reg('REG_WAVE_PRE', pre)] if pre is not None else []) + [reg('REG_EN', en)])
    lines, _ = stim_lines(c['stim'])
    c.update(wave=dict(sh=sh, trig=trig, reads=reads, line_b=lines[1], hi=HI, lo=LO,
                       pre=wave_pre_samples(K['RST_WAVE_PRE'] if pre is None else pre)), rtl_only=True)
    if both: c['wave'].update(both=True, line_a=lines[0])
    return with_ops(c, ops)

def wave_rec():
    """WTRIG_REC at sample shift 3 (64 ns): a read after the first byte's capture (it re-arms); a byte inside the new
    capture's first 512 samples (ignored) and the next one (the trigger); a read while not held (seam invalid, capture
    undisturbed); the next byte's capture read"""
    bt = 1e12 / 115200
    c = uart_case('wave_rec_sh3', 115200, b'\x55\xa3\x0f\x3c\x81', chan='B', gap_bits=0,
                  gap_after={0: 27, 1: 1, 2: 60, 3: 60})   # byte 1 inside the re-armed capture's first 512 samples
    tr = c['truth']
    rd = 262e6                                         # an op 13 read lasts ~262 us (2051 bytes at 62.5 MHz)
    t1 = tr[0]['t_ps'] + 40e6
    ops = [(t1, OP_READ, 0, 0), (tr[2]['t_ps'] + 40e6, OP_READ, 0, 0), (tr[3]['t_ps'] - 40e6, OP_READ, 0, 0),
           (tr[4]['t_ps'] + 40e6, OP_READ, 0, 0)]
    return wave_case(c, 3, ['WTRIG_REC'], [dict(held=True, forced=False, trig=('rec', 0)), dict(held=True, forced=False, trig=('rec', 2)),
                                          dict(held=False), dict(held=True, forced=False, trig=('rec', 3))], ops)   # byte 3 came
    # during the unheld read and held the capture: byte 4 is ignored

WAVE_READ_AFTER_PS = 40_000_000              # a read this long after the trigger event: its 512 later samples are in
                                              # (shift 3: 33 us; shift 4: 66 us, read later)

WAVE_AFTER_MARGIN = 1.25                     # a read after the samples from the trigger on, with this much to spare

def wave_read_after(sh, pre=None):
    """how long after the trigger event a read finds its capture held: WAVE_READ_AFTER_PS as before (512 samples from
    the trigger on), or longer when REG_WAVE_PRE leaves more than that after it"""
    post = WAVE_SAMPLES - wave_pre_samples(K['RST_WAVE_PRE'] if pre is None else pre)
    return max(WAVE_READ_AFTER_PS * max(1, (1 << sh) // 8), WAVE_AFTER_MARGIN * (post << sh) * 1e12 / K['CLK_HZ'])

def wave_uart_trig(name, sh, trig, kind, data, bad=None, parity=None, pre=None):
    """one byte's capture: WTRIG_REC (every byte records) or WTRIG_ERR (the faulty byte only)"""
    c = uart_case(name, 57600, data, chan='B', gap_bits=30, parity=parity, faults=bad or {})
    i = min(bad) if bad else 0
    return wave_case(c, sh, [trig], [dict(held=True, forced=False, trig=(kind, i))],
                     [(c['truth'][i]['t_ps'] + wave_read_after(sh, pre), OP_READ, 0, 0)], pre=pre)

def wave_can_trig(name, sh, trig, kind, frames, i, match=None, pre=None):
    c = can_case(name, 500000, frames, chan='B', match=match)
    t = c['truth'][i]; t_ref = t['t_ps'] if kind == 'can_sof' else t['t_ev_ps']
    return wave_case(c, sh, [trig], [dict(held=True, forced=False, trig=(kind, i))], [(t_ref + wave_read_after(sh, pre), OP_READ, 0, 0)],
                     pre=pre)

def wave_force(name='wave_force', pre=None):
    """mask 0: op 14 after the ring is full holds it at once; op 14 inside a new capture's first 1024 samples holds it
    only when all of them are newer than the restart (the read before it re-armed): its oldest is after that read
    (whatever REG_WAVE_PRE: pre)"""
    c = uart_case(name, 57600, b'\x5a', chan='B')
    t0 = 200e6; rd = WAVE_READ_PS
    ops = [(t0, OP_FORCE, 0, 0), (t0 + 5e6, OP_READ, 0, 0), (t0 + 5e6 + rd + 8e6, OP_FORCE, 0, 0), (t0 + 5e6 + rd + 70e6, OP_READ, 0, 0)]
    c['stim'][-1] = (4, c['stim'][-1][1] + round(2 * rd), 0, 0)
    return wave_case(c, 3, [], [dict(held=True, forced=True), dict(held=True, forced=True, after_prev=True)], ops, pre=pre)

def wave_force_then_event():
    """op 14 in a capture's first 512 samples, then a byte before the force could hold: the trigger wins (not forced)"""
    c = uart_case('wave_force_then_event', 115200, b'\x5a', chan='B')
    t_b = c['truth'][0]['t_ps']
    ops = [(t_b - 54e6, 1, K['REG_WAVE_TRIG'], 1 << K['WTRIG_REC']),   # a waveform setting restarts the capture
           (t_b - 44e6, OP_FORCE, 0, 0), (t_b + WAVE_READ_AFTER_PS, OP_READ, 0, 0)]
    return wave_case(c, 3, ['WTRIG_REC'], [dict(held=True, forced=False, trig=('rec', 0))], ops)

WAVE_GAP_BITS = 120                          # the line high between the bytes of the write cases: a read (~262 us) fits

def wave_write_discards():
    """the waveform's own settings while a capture is held and unread restart it (bus_pkg, REG_WAVE_SH): a REG_WAVE_TRIG
    write, then EN_WAVE off and on again; each read finds nothing held, and the byte after each restart holds a capture"""
    c = uart_case('wave_write_discards', 115200, b'\x5a\x3c\x81', chan='B', gap_bits=WAVE_GAP_BITS)
    tr = c['truth']; a = WAVE_READ_AFTER_PS
    en_dec = next(v for k, r, v, _ in c['regs'] if r == K['REG_EN']); en = en_dec | (1 << K['EN_WAVE'])
    ops = [(tr[0]['t_ps'] + a, 1, K['REG_WAVE_TRIG'], 1 << K['WTRIG_REC']), (tr[0]['t_ps'] + a + 5e6, OP_READ, 0, 0),
           (tr[1]['t_ps'] + a, 1, K['REG_EN'], en_dec), (tr[1]['t_ps'] + a + 2e6, 1, K['REG_EN'], en),
           (tr[1]['t_ps'] + a + 5e6, OP_READ, 0, 0), (tr[2]['t_ps'] + a, OP_READ, 0, 0)]
    return wave_case(c, 3, ['WTRIG_REC'], [dict(held=False), dict(held=False), dict(held=True, forced=False, trig=('rec', 2))], ops)

def wave_write_keeps():
    """other register writes while a capture is held leave it (bus_pkg, REG_WAVE_SH): REG_EN rewritten, two other
    decoders' registers, and a decoder switch as the contract has it with EN_WAVE kept (REG_EN = EN_WAVE alone, then
    all); the next byte would hold a new capture had a write restarted it: the read finds the first byte's"""
    c = uart_case('wave_write_keeps', 115200, b'\x5a\x3c', chan='B', gap_bits=WAVE_GAP_BITS)
    tr = c['truth']; a = WAVE_READ_AFTER_PS
    en = next(v for k, r, v, _ in c['regs'] if r == K['REG_EN']) | (1 << K['EN_WAVE'])
    ops = [(tr[0]['t_ps'] + a, 1, K['REG_EN'], en), (tr[0]['t_ps'] + a + 1e6, 1, K['REG_SPI_CFG'], 1),
           (tr[0]['t_ps'] + a + 2e6, 1, K['REG_UA_CFG'], 1 << K['UART_CFG_DATA7']),
           (tr[0]['t_ps'] + a + 3e6, 1, K['REG_EN'], 1 << K['EN_WAVE']), (tr[0]['t_ps'] + a + 4e6, 1, K['REG_EN'], en),
           (tr[1]['t_ps'] + a, OP_READ, 0, 0)]
    return wave_case(c, 3, ['WTRIG_REC'], [dict(held=True, forced=False, trig=('rec', 0))], ops)

WAVE_PRE_NEW = 16                             # wave_pre_write: REG_WAVE_PRE written while a capture is held (64 samples)

def wave_pre_write():
    """REG_WAVE_PRE written while a capture is held and unread restarts it (bus_pkg REG_WAVE_PRE): the read finds
    nothing held; the next byte holds a capture with the new trigger position"""
    c = uart_case('wave_pre_write', 115200, b'\x5a\x3c', chan='B', gap_bits=WAVE_GAP_BITS)
    tr = c['truth']; a = WAVE_READ_AFTER_PS
    ops = [(tr[0]['t_ps'] + a, 1, K['REG_WAVE_PRE'], WAVE_PRE_NEW), (tr[0]['t_ps'] + a + 5e6, OP_READ, 0, 0),
           (tr[1]['t_ps'] + wave_read_after(3, WAVE_PRE_NEW), OP_READ, 0, 0)]
    return wave_case(c, 3, ['WTRIG_REC'], [dict(held=False), dict(held=True, forced=False, trig=('rec', 1), pre=WAVE_PRE_NEW)], ops)

WAVE_PRE_RESTART = 200                        # wave_pre_restart_sh3: REG_WAVE_PRE n (800 samples before the trigger)
WAVE_RESTART_EVENT_SAMPLES = 650              # ... its first byte's record this many samples after a restart: past 512
                                              # (where a capture arms at the reset PRE) and short of the case's 800

def wave_pre_restart():
    """a trigger is taken only once PRE samples newer than the restart are in (bus_pkg REG_WAVE_PRE): PRE 800 at shift
    3, a REG_WAVE_TRIG write (a restart) WAVE_RESTART_EVENT_SAMPLES before the first byte's record, which must be
    ignored; the next byte holds the capture, and its oldest sample is newer than the write"""
    c = uart_case('wave_pre_restart_sh3', 115200, b'\x5a\x3c', chan='B', gap_bits=WAVE_GAP_BITS)
    tr = c['truth']; sh = 3
    t_w = tr[0]['t_ps'] - WAVE_RESTART_EVENT_SAMPLES * (1 << sh) * 1e12 / K['CLK_HZ']
    assert wave_pre_samples(K['RST_WAVE_PRE']) < WAVE_RESTART_EVENT_SAMPLES < wave_pre_samples(WAVE_PRE_RESTART)
    ops = [(t_w, 1, K['REG_WAVE_TRIG'], 1 << K['WTRIG_REC']), (tr[1]['t_ps'] + wave_read_after(sh, WAVE_PRE_RESTART), OP_READ, 0, 0)]
    return wave_case(c, sh, ['WTRIG_REC'], [dict(held=True, forced=False, trig=('rec', 1), after_restart=True)], ops,
                     pre=WAVE_PRE_RESTART)

WAVE_READ_PS = 262_500_000                    # an op 13 read: 2051 bytes at 62.5 MHz SPI

# ---------------------------------------------------------------- the firmware's line fixture (c_line_fixture.py)
# Waveform captures with the bus on both converters (no timestamp on A): a UART, LIN, SPI or I2C case held at one of
# its records, the trigger position (REG_WAVE_PRE) chosen so every unit of the case (a byte, a break, a word, a STOP)
# lies whole in the 1024 samples. compare.py takes each sample's time from E0's (bus_pkg ST_I_WTS) and checks both
# converters against the lines; c_line_fixture.py writes the capture, the records and the truth for the firmware.
LINE_LEAD_SAMPLES = 16           # samples kept before the first unit's start
LINE_TAIL_SAMPLES = 16           # ... and after the last unit's end or its record (a record comes ~12 clocks after it)
LINE_START_PHASE_PS = 1001       # the signal starts this long after a core clock edge (tb_bench +start_phase_ps): with the
                                 # edges' times whole ps and the bench's round rates, no edge lands on a clock edge, where
                                 # the sample that first shows it could not be named (c_line_fixture.py checks)

def unit_span(c, t):
    """the stretch of line a truth unit takes (ps): UART a frame (a break its whole low), SPI a word's edges half a
    period either side (a partial word or an end: to the gap's end, where its record comes), I2C from its START (or
    its first SCL rise) to its ACK bit's end, a STOP its SDA rise"""
    if c['proto'] == 'uart':
        nb = uart_frame_bits(c['cdec'][0]['parity'] or None, c['cdec'][0]['data_bits'])
        return t['t_start_ps'], t['t_start_ps'] + (t['low_ps'] if 'low_ps' in t else nb * t['bit_ps'])
    if c['proto'] == 'spi':
        half = c['bit_ps'] / 2
        if t['kind'] == 'end' or t['part']: return (t['t_bits_ps'][0] - half if t['t_bits_ps'] else t['t_last_edge_ps']), t['t_ps']
        return t['t_bits_ps'][0] - half, t['t_bits_ps'][-1] + half
    if t['kind'] == 'stop': return t['t_ps'], t['t_ps']
    return (t['t_cond_ps'] if t['t_cond_ps'] is not None else t['t_bits_ps'][0] - t['half_ps']), t['t_bits_ps'][-1] + t['half_ps']

def line_case(c, sh, trig='WTRIG_REC', i=0):
    """c held at truth unit i's record (WTRIG_REC) or error (WTRIG_ERR), at waveform shift sh, every unit whole in the
    capture: PRE from the first unit's start, the samples after the trigger to the last unit's end or record"""
    smp_ps = (1 << sh) * 1e12 / CLK_HZ
    spans = [unit_span(c, t) for t in c['truth']]
    t_trig = c['truth'][i]['t_ps']
    n = math.ceil(((t_trig - min(s for s, _ in spans)) / smp_ps + LINE_LEAD_SAMPLES) / (1 << K['WAVE_PRE_STEP_SH']))
    post = (max(max(e for _, e in spans), max(t['t_ps'] for t in c['truth'])) - t_trig) / smp_ps + LINE_TAIL_SAMPLES
    assert wave_pre_samples(n) + post <= WAVE_SAMPLES, (c['name'], 'the units do not fit the capture', wave_pre_samples(n), post)
    assert t_trig > wave_pre_samples(n) * smp_ps, (c['name'], 'the trigger before PRE samples are in')
    t_read = t_trig + wave_read_after(sh, n)
    end = stim_ps(c)
    if end < t_read + WAVE_READ_PS + TAIL_PS:          # the signal runs on (idle) past the read
        c['stim'][-1] = (4, c['stim'][-1][1] + round(t_read + WAVE_READ_PS + TAIL_PS - end), 0, 0)
    kind = {'WTRIG_REC': 'rec', 'WTRIG_ERR': 'err'}[trig]
    c['start_phase_ps'] = LINE_START_PHASE_PS
    return wave_case(c, sh, [trig], [dict(held=True, forced=False, trig=(kind, i))], [(t_read, OP_READ, 0, 0)], pre=n, both=True)

# the fixture's cases: waveform shifts for at least 8 samples a UART bit and 4 a SCK or SCL half period (LIN at 19200
# cannot have both: a frame with 4 data bytes is ~86 bits, more than 1024 samples of 512 clocks hold, so 1024 clocks:
# 6.4 samples a bit)
LINE_UART_SH = 7                 # 115200: 1085 clocks a bit, 8.5 samples
LINE_LIN_SH = 10                 # 19200: 6510 clocks a bit, 6.4 samples (1024 samples: 161 bits)
LINE_SPI_SH = 3                  # 1 MHz: 62.5 clocks a half period, 7.8 samples
LINE_I2C_100K_SH = 7             # 100 kHz: 625 clocks a half period, 4.9 samples
LINE_I2C_400K_SH = 5             # 400 kHz: 156 clocks a half period, 4.9 samples
LINE_CASES = {
    'line_uart_8n1': lambda: line_case(uart_case('line_uart_8n1', 115200, b'\x55\x00\xff\xa5\x3c\x81', gap_after={1: 3, 3: 2}),
                                       LINE_UART_SH),
    'line_uart_8e1_perr': lambda: line_case(uart_case('line_uart_8e1_perr', 115200, b'\x11\x22\x33\x44\x55', parity='even',
                                                      faults={2: 'parity'}), LINE_UART_SH, 'WTRIG_ERR', 2),
    'line_uart_ferr': lambda: line_case(uart_case('line_uart_ferr', 115200, b'\x6b\x2d\x96\x0f\xf0', faults={2: 'frame'}, gap_bits=2),
                                        LINE_UART_SH, 'WTRIG_ERR', 2),
    'line_uart_break': lambda: line_case(uart_case('line_uart_break', 115200, b'\x11\x22\x00\x33', faults={2: 'break'}, gap_bits=3),
                                         LINE_UART_SH),
    'line_lin_19200': lambda: line_case(lin_case('line_lin_19200', [dict(id=0x22, data=[0x0F, 0x80, 0xC3, 0x01])]), LINE_LIN_SH),
    'line_spi_mode0': lambda: line_case(spi_case('line_spi_mode0', 1e6, [[0xA5, 0x3C, 0x0F, ('bits', 0x15, 5)]]), LINE_SPI_SH),
    'line_spi_mode3': lambda: line_case(spi_case('line_spi_mode3', 1e6, [[0x81, 0x7E, 0xC3, ('bits', 0x5, 3)]], cpol=1, cpha=1),
                                        LINE_SPI_SH),
    'line_i2c_100k_write': lambda: line_case(i2c_case('line_i2c_100k_write', 100000, [i2c_write(0x50, [0x00, 0x10, 0xA5])]),
                                             LINE_I2C_100K_SH),
    'line_i2c_400k_read': lambda: line_case(i2c_case('line_i2c_400k_read', 400000, [i2c_read_reg(0x68, 0x3B, 2)]), LINE_I2C_400K_SH),
    'line_i2c_400k_stretch': lambda: line_case(i2c_case('line_i2c_400k_stretch', 400000, [i2c_write(0x40, [0x01, 0x80])], stretch=3.0),
                                               LINE_I2C_400K_SH),
}

# CAN match cases: each a set of frames chosen around one filter, so some match and some miss for each reason
MW_ID_STD = 0x7FF | (1 << K['CAN_MW_IDE'])            # a standard ID, exactly: its 11 bits and IDE (= 0)
CAN_STD_DATA_AT = 19                                   # a standard frame's first data bit (SOF, 11 ID, RTR, IDE, r0, 4 DLC)
MW_ID_EXT = 0x1FFFFFFF | (1 << K['CAN_MW_IDE'])
ISOTP_EXT = 0x18DAF100                                 # an ISO 15765 physical address, the low byte any

def fr(id_, dlc=8, data=None, **kw):
    return dict(id=id_, dlc=dlc, data=list(data) if data is not None else list(rbytes(8)), **kw)

def can_match_id_std():
    f = match_filter(id=0x123, idm=MW_ID_STD)
    return can_case('can_match_id_std', 500000, [fr(0x123, 2), fr(0x123, 2, ext=True), fr(0x124, 1), fr(0x123, 0, rtr=True),
                                                  fr(0x523, 3), fr(0x123, 8)], match=f)

def can_match_ext_mask():
    f = match_filter(id=ISOTP_EXT | (1 << K['CAN_MW_IDE']), idm=(MW_ID_EXT & ~0xFF) | (1 << K['CAN_MW_RTR']))
    return can_case('can_match_ext_mask', 500000, [fr(ISOTP_EXT | 0x10, 8, ext=True), fr(0x18DAF2F1, 8, ext=True), fr(0x100, 2),
                                                    fr(ISOTP_EXT | 0xFF, 3, ext=True), fr(ISOTP_EXT, 0, ext=True, rtr=True),
                                                    fr(ISOTP_EXT | 0x01, 8, ext=True, fault='nak')], match=f)

def can_match_data():
    """byte 2 = 0x5A and byte 5's bit 3 set, any ID: a short frame without byte 5, an RTR, a frame broken inside its data"""
    f = match_filter(d=[0, 0, 0x5A, 0, 0, 0x08], dm=[0, 0, 0xFF, 0, 0, 0x08])
    good = [0x11, 0x22, 0x5A, 0x33, 0x44, 0x0F, 0x66, 0x77]
    return can_case('can_match_data', 500000, [fr(0x200, 8, good), fr(0x200, 8, good[:2] + [0x5B] + good[3:]),
                                                fr(0x201, 8, good[:5] + [0xF7] + good[6:]), fr(0x202, 3, good), fr(0x203, 6, good),
                                                fr(0x204, 8, good, rtr=True), fr(0x205, 8, good, fault='stuff'),
                                                fr(0x207, 8, good, fault='stuff', stuff_at=CAN_STD_DATA_AT + 4 * 8),
                                                fr(0x206, 8, [0x00, 0x00, 0x5A, 0x00, 0x00, 0x08, 0x00, 0x00])], match=f)

def can_match_errors():
    f = match_filter(kinds=(1 << K['F_CAN_STUFF']) | (1 << K['F_CAN_FORM']))
    return can_case('can_match_errors', 500000, [fr(0x300, 4), fr(0x301, 8, fault='stuff'), fr(0x302, 4, fault='crc'),
                                                  fr(0x303, 2, fault='nak'), fr(0x304, 5, fault='form'), fr(0x305, 1)], match=f)

def can_match_clean():
    f = match_filter(id=0x400, idm=0x700, clean=True)
    return can_case('can_match_clean', 500000, [fr(0x410, 2), fr(0x411, 2, fault='nak'), fr(0x412, 8, fault='stuff'),
                                                 fr(0x413, 3), fr(0x513, 3)], match=f)

# can_500k_stuff_bytes: where each frame breaks (gen.can_case stuff_at: stuffed bit index from the SOF; the error flag's
# zeros then run until the sixth equal bit), with the data bytes the receiver has whole there (the truth works them
# out from the line; listed here to say what each frame is for). D_BREAK has no runs of 5 equal bits in its data.
D_BREAK = [0x5A, 0xA5, 0x3C, 0xC3, 0x69, 0x96, 0x1E, 0xE1]
D_BEFORE = [0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88]   # the whole frame before each break: other bytes to go stale
STD_BREAKS = [16,      # in the DLC: none
              25,      # 1 byte, its low bits the error flag's (0x58, not 0x5A)
              40,      # 3, the third the flag's (0x38)
              46,      # 3, as sent
              55,      # 5, the fifth the flag's (0x60)
              76,      # 7, as sent
              82]      # 8, the last the flag's: the frame breaks in its last data bit's run
EXT_BREAKS = [34,      # in the DLC: none
              43,      # 1, the flag's (0x50)
              61,      # 3, as sent
              94]      # 7, as sent

def can_500k_stuff_bytes():
    """frames that break inside their data after 0..8 whole bytes, standard and extended, each after a whole frame
    whose bytes differ, and one that breaks in its CRC: the record's whole-byte count and those bytes (bus_pkg
    CAN_W2_NWHOLE) against the bytes the line carried"""
    frames = []
    for ext, base, cuts in ((False, 0x2AA, STD_BREAKS), (True, 0x0AAAAAAA, EXT_BREAKS)):
        for k, cut in enumerate(cuts):
            frames += [fr(base + 2 * k, 8, D_BEFORE, ext=ext), fr(base + 2 * k + 1, 8, D_BREAK, ext=ext, fault='stuff', stuff_at=cut)]
    frames += [fr(0x123, 8, D_BEFORE), fr(0x124, 5, D_BREAK, fault='stuff'), fr(0x125, 1, D_BEFORE)]   # in the CRC: all 5
    return can_case('can_500k_stuff_bytes', 500000, frames)

CAN_COMMIT_AFTER_BITS = 40       # the staging writes and the commit go this far into a frame (well inside it: the
                                 # writes land within LAND_TOL_PS, 5 bits at 500 kbit/s)

def can_match_commit():
    """the filter changes while the bus runs: the new registers written inside frame 1 (no commit: frames 1-3 keep the
    old filter), REG_CAN_M_ERR inside frame 3 (it still keeps the old: a commit takes effect at the next SOF), the new
    filter from frame 4 on"""
    x, y = 0x0A5, 0x15A
    fa, fb = match_filter(id=x, idm=MW_ID_STD), match_filter(id=y, idm=MW_ID_STD)
    c = can_case('can_match_commit', 500000, [fr(i, 8) for i in (x, y, x, y, x, y, x)], match=fa)
    tr = c['truth']; bt = 1e12 / 500000
    for k, t in enumerate(tr): t['match'] = can_truth_match(fa if k <= 3 else fb, t)
    staged = can_match_regs(fb)
    ops = [(tr[1]['t_ps'] + CAN_COMMIT_AFTER_BITS * bt, 1, r, v) for _, r, v, _ in staged[:-1]]
    ops.append((tr[3]['t_ps'] + CAN_COMMIT_AFTER_BITS * bt, 1, staged[-1][1], staged[-1][2]))
    c.update(rtl_only=True)                          # the C decoder has no match
    return with_ops(c, ops)

CAN_SUPERSEDE_LEAD_PS = 15_000_000   # the second filter's writes start this long before the next SOF: they run across
                                     # it (25 writes, ~0.7 us each), after the first filter's commit is pending

def can_match_supersede():
    """a commit not yet taken, then a new filter written across the next SOF: the new filter's first byte drops the
    pending commit (bus_pkg REG_CAN_M_ERR), so that frame keeps the old filter; the new one takes effect after its own
    commit. Filters: F0 = X (set up), F1 = Y (written and committed inside frame 1), F2 = Z (written from 15 us before
    frame 2's SOF, committed inside frame 3). Frames 0-3 by F0, 4-5 by F2; F1 never."""
    x, y, z = 0x0A5, 0x15A, 0x2C3
    f0, f1, f2 = (match_filter(id=i, idm=MW_ID_STD) for i in (x, y, z))
    c = can_case('can_match_supersede', 500000, [fr(i, 8) for i in (x, y, x, z, z, x)], match=f0)
    tr = c['truth']; bt = 1e12 / 500000
    for k, t in enumerate(tr): t['match'] = can_truth_match(f0 if k <= 3 else f2, t)
    r1, r2 = can_match_regs(f1), can_match_regs(f2)
    ops = [(tr[1]['t_ps'] + CAN_COMMIT_AFTER_BITS * bt, 1, r, v) for _, r, v, _ in r1]
    ops += [(tr[2]['t_ps'] - CAN_SUPERSEDE_LEAD_PS, 1, r, v) for _, r, v, _ in r2[:-1]]
    ops.append((tr[3]['t_ps'] + CAN_COMMIT_AFTER_BITS * bt, 1, r2[-1][1], r2[-1][2]))
    c.update(rtl_only=True)
    return with_ops(c, ops)

CASES = {
    'wave_rec_sh3': wave_rec,
    'wave_rec_sh0': lambda: wave_uart_trig('wave_rec_sh0', 0, 'WTRIG_REC', 'rec', b'\x5a\x96'),
    'wave_err_sh0': lambda: wave_uart_trig('wave_err_sh0', 0, 'WTRIG_ERR', 'err', b'\x11\x22\x33\x44', bad={2: 'parity'}, parity='even'),
    'wave_err_sh2': lambda: wave_uart_trig('wave_err_sh2', 2, 'WTRIG_ERR', 'err', b'\x11\x22\x33\x44', bad={2: 'parity'}, parity='even'),
    'wave_can_sof_sh0': lambda: wave_can_trig('wave_can_sof_sh0', 0, 'WTRIG_CAN_SOF', 'can_sof', [rframe(dlc=2), rframe(dlc=1)], 0),
    'wave_can_sof_sh4': lambda: wave_can_trig('wave_can_sof_sh4', 4, 'WTRIG_CAN_SOF', 'can_sof', [rframe(dlc=2), rframe(dlc=1)], 0),
    'wave_can_err_sh0': lambda: wave_can_trig('wave_can_err_sh0', 0, 'WTRIG_CAN_ERR', 'can_err', [rframe(dlc=2), rframe(dlc=8, fault='stuff'), rframe(dlc=1)], 1),
    'wave_can_err_sh4': lambda: wave_can_trig('wave_can_err_sh4', 4, 'WTRIG_CAN_ERR', 'can_err', [rframe(dlc=2), rframe(dlc=8, fault='stuff'), rframe(dlc=1)], 1),
    'wave_can_match_id_sh0': lambda: wave_can_trig('wave_can_match_id_sh0', 0, 'WTRIG_CAN_MATCH', 'can_match',
                                                   [fr(0x123, 2), fr(0x321, 8), fr(0x123, 1)], 1, match=match_filter(id=0x321, idm=MW_ID_STD)),
    'wave_can_match_err_sh4': lambda: wave_can_trig('wave_can_match_err_sh4', 4, 'WTRIG_CAN_MATCH', 'can_match',
                                                    [fr(0x10, 2), fr(0x11, 8, fault='stuff'), fr(0x12, 1)], 1,
                                                    match=match_filter(kinds=1 << K['F_CAN_STUFF'])),
    'wave_can_match_data_sh2': lambda: wave_can_trig('wave_can_match_data_sh2', 2, 'WTRIG_CAN_MATCH', 'can_match',
                                                     [fr(0x7E8, 8, [0x03, 0x41, 0x0C, 0x1A, 0xF8, 0, 0, 0]),
                                                      fr(0x7E8, 8, [0x03, 0x41, 0x0D, 0x32, 0, 0, 0, 0]),
                                                      fr(0x7E8, 8, [0x03, 0x41, 0x0C, 0x1B, 0x00, 0, 0, 0])], 1,
                                                     match=match_filter(id=0x7E8, idm=MW_ID_STD, d=[0, 0x41, 0x0D], dm=[0, 0xFF, 0xFF])),
    'wave_can_match_data_sh0': lambda: wave_can_trig('wave_can_match_data_sh0', 0, 'WTRIG_CAN_MATCH', 'can_match',
                                                     [fr(0x7E8, 8, [0x03, 0x41, 0x0C, 0x1A, 0xF8, 0, 0, 0]),
                                                      fr(0x7E8, 8, [0x03, 0x41, 0x0D, 0x32, 0, 0, 0, 0]),
                                                      fr(0x7E8, 8, [0x03, 0x41, 0x0C, 0x1B, 0x00, 0, 0, 0])], 1,
                                                     match=match_filter(id=0x7E8, idm=MW_ID_STD, d=[0, 0x41, 0x0D], dm=[0, 0xFF, 0xFF])),
    'can_match_id_std': can_match_id_std,
    'can_match_ext_mask': can_match_ext_mask,
    'can_match_data': can_match_data,
    'can_match_errors': can_match_errors,
    'can_match_clean': can_match_clean,
    'can_match_commit': can_match_commit,
    'can_match_supersede': can_match_supersede,
    'wave_force': wave_force,
    # the trigger position (REG_WAVE_PRE): none before it, a few, nearly all; a CAN match with the whole frame before it
    # (1008 samples of 512 ns, 252 bits: an extended 8-byte frame with its stuff bits; the three frames before it fill
    # the ring first, as a trigger is taken only once PRE samples are in)
    'wave_pre_0_sh3': lambda: wave_uart_trig('wave_pre_0_sh3', 3, 'WTRIG_REC', 'rec', b'\x5a\x96', pre=0),
    'wave_pre_low_sh3': lambda: wave_uart_trig('wave_pre_low_sh3', 3, 'WTRIG_REC', 'rec', b'\x5a\x96', pre=1),
    'wave_pre_high_sh0': lambda: wave_uart_trig('wave_pre_high_sh0', 0, 'WTRIG_REC', 'rec', b'\x5a\x96', pre=255),
    'wave_can_match_pre_sh6': lambda: wave_can_trig('wave_can_match_pre_sh6', 6, 'WTRIG_CAN_MATCH', 'can_match',
                                                    [fr(0x10, 8), fr(0x11, 8), fr(0x12, 8), fr(0x18DAF110, 8, ext=True), fr(0x13, 8), fr(0x14, 8)], 3,
                                                    match=match_filter(id=0x18DAF110 | (1 << K['CAN_MW_IDE']), idm=MW_ID_EXT), pre=252),
    'wave_pre_write': wave_pre_write,
    'wave_pre_restart_sh3': wave_pre_restart,
    'wave_force_pre_low': lambda: wave_force('wave_force_pre_low', pre=1),
    'wave_force_then_event': wave_force_then_event,
    'wave_write_discards': wave_write_discards,
    'wave_write_keeps': wave_write_keeps,
    'switch_decoders': sw_plan,
    'uart_start_modes': modes_plan,
    'uart_widths': widths_plan,
    'uart_7n1': lambda: uart_case('uart_7n1', 115200, b'\x7f\x00' * 4 + rbytes(6), data_bits=7),
    'uart_7e1': lambda: uart_case('uart_7e1', 57600, rbytes(12), parity='even', data_bits=7),
    'uart_7o1_errors': lambda: uart_case('uart_7o1_errors', 38400, rbytes(10), parity='odd', faults={2: 'parity', 5: 'frame', 7: 'parity'},
                                         gap_bits=2, data_bits=7),
    'uart_7n1_break': lambda: uart_case('uart_7n1_break', 19200, b'\x7f\x40\x00\x15', faults={2: 'break'}, gap_bits=3, data_bits=7),
    'uart_7e1_on_b': lambda: uart_case('uart_7e1_on_b', 115200, rbytes(8), parity='even', chan='B', data_bits=7),
    'uart_115200_8n1': lambda: uart_case('uart_115200_8n1', 115200, b'Hello\x00\xff\x55\xaa\x80\x01'),
    'uart_9600_8e1_sh3': lambda: uart_case('uart_9600_8e1_sh3', 9600, rbytes(12), sh=3, parity='even'),
    'uart_57600_8o1_perr': lambda: uart_case('uart_57600_8o1_perr', 57600, rbytes(10), parity='odd', faults={3: 'parity', 7: 'parity'}),
    'uart_115200_ferr': lambda: uart_case('uart_115200_ferr', 115200, rbytes(8), faults={2: 'frame', 5: 'frame'}, gap_bits=2),
    'uart_19200_break': lambda: uart_case('uart_19200_break', 19200, b'\x11\x22\x00\x33', faults={2: 'break'}, gap_bits=3),
    'lin_19200': lambda: lin_case('lin_19200', lin_frames()),
    'lin_19200_sh4': lambda: lin_case('lin_19200_sh4', lin_frames(), sh=4),   # the break's record time at a tick shift
    'uart_115200_fast_plus2pct': lambda: uart_case('uart_115200_fast_plus2pct', 115200, rbytes(16), rate_err=+0.02),
    'uart_115200_slow_minus2pct': lambda: uart_case('uart_115200_slow_minus2pct', 115200, rbytes(16), rate_err=-0.02),
    'uart_b2b_no_gap': lambda: uart_case('uart_b2b_no_gap', 230400, rbytes(20), gap_bits=0),
    'uart_10400_sh4': lambda: uart_case('uart_10400_sh4', 10400, rbytes(8), sh=4),
    'uart_a_and_b': lambda: uart_case('uart_a_and_b', 115200, rbytes(10), other=(38400, rbytes(6))),
    'uart_fifo_overflow': lambda: uart_case('uart_fifo_overflow', 3000000, rbytes(300), gap_bits=0, drain_us=0),
    'uart_on_b': lambda: uart_case('uart_on_b', 115200, rbytes(8), chan='B'),
    'dense_uart_ab': lambda: dict(dense(uart_case('dense_uart_ab', 3000000, rbytes(200), gap_bits=0, lead={'A': COLLIDE_LEAD_PS},
                                                  other=(round(3000000 * (1 - COLLIDE_RATE_OFS)), rbytes(200)))), collide=True),
    'dense_uart_partial': lambda: dense(uart_case('dense_uart_partial', 1000000, rbytes(150), gap_bits=0), PARTIAL_READ_WORDS),
    'fifo2_overflow': lambda: dict(uart_case('fifo2_overflow', 3000000, rbytes(600), gap_bits=0, drain_us=0), fifo_blocks=2),
    'fifo2_dense_spi': lambda: dict(dense(spi_case('fifo2_dense_spi', 4e6, [list(rbytes(R.randrange(1, 17))) for _ in range(FIFO2_FRAMES)],
                                                   frame_gap_us=8, gap_us=3)), fifo_blocks=2, seeds=FIFO2_SEEDS, cross=True),
    'uart_overrun_recover': lambda: overrun_case('uart_overrun_recover'),
    'uart_poll_overflow': lambda: poll_case('uart_poll_overflow'),
    'dense_spi_4m': lambda: dense(spi_case('dense_spi_4m', 4e6, [list(rbytes(16)) for _ in range(12)], frame_gap_us=8, gap_us=3)),
    'can_500k_std': lambda: can_case('can_500k_std', 500000, [rframe(dlc=d) for d in range(9)]),
    'can_500k_ext': lambda: can_case('can_500k_ext', 500000, [rframe(ext=True) for _ in range(8)]),
    'can_500k_rtr': lambda: can_case('can_500k_rtr', 500000, [rframe(rtr=True, dlc=0), rframe(rtr=True, dlc=4),
                                     rframe(ext=True, rtr=True, dlc=8), rframe(dlc=2)]),
    'can_500k_dlc_over_8': lambda: can_case('can_500k_dlc_over_8', 500000, [rframe(dlc=d) for d in (9, 12, 15)]),
    'can_500k_nak': lambda: can_case('can_500k_nak', 500000, [rframe(fault='nak'), rframe(), rframe(ext=True, fault='nak')]),
    'can_1m_plus1pct': lambda: can_case('can_1m_plus1pct', 1000000, [rframe(dlc=8), rframe(ext=True, dlc=8)] * 2, rate_err=0.01),
    'can_1m_minus1pct': lambda: can_case('can_1m_minus1pct', 1000000, [rframe(dlc=8), rframe(ext=True, dlc=8)] * 2, rate_err=-0.01),
    **{f'can_drift_{r // 1000}k_{p:+.1f}pct'.replace('.', 'p').replace('+', 'plus').replace('-', 'minus'):
       (lambda r=r, p=p: can_case(f'can_drift_{r // 1000}k_{p:+.1f}pct'.replace('.', 'p').replace('+', 'plus').replace('-', 'minus'), r,
                                  [rframe(dlc=8), rframe(ext=True, dlc=8)] * 2, rate_err=p / 100))
       for r in CAN_DRIFT_RATES for p in CAN_DRIFT_PCT},
    'can_125k_sh2': lambda: can_case('can_125k_sh2', 125000, [rframe(), rframe(ext=True), rframe()], sh=2),
    'can_500k_back_to_back': lambda: can_case('can_500k_back_to_back', 500000, [rframe() for _ in range(6)]),
    'can_500k_stuff_error': lambda: can_case('can_500k_stuff_error', 500000, [rframe(dlc=8), rframe(dlc=8, fault='stuff'), rframe(dlc=3)]),
    'can_500k_crc_error': lambda: can_case('can_500k_crc_error', 500000, [rframe(dlc=4, fault='crc'), rframe(dlc=1)]),
    'can_500k_form_error': lambda: can_case('can_500k_form_error', 500000, [rframe(dlc=5, fault='form'), rframe(dlc=2)]),
    'can_500k_stuff_bytes': can_500k_stuff_bytes,
    'can_500k_eof_overload': lambda: can_case('can_500k_eof_overload', 500000, [rframe(dlc=6, fault='overload'), rframe(dlc=2)]),
    'i2c_100k_write': lambda: i2c_case('i2c_100k_write', 100000, [i2c_write(0x50, list(rbytes(6)))]),
    'i2c_400k_read_rstart': lambda: i2c_case('i2c_400k_read_rstart', 400000, [i2c_read_reg(0x68, 0x3B, 6), i2c_write(0x68, [0x6B, 0x00])]),
    'i2c_1m_nack_addr': lambda: i2c_case('i2c_1m_nack_addr', 1000000, [['S', (0x77 << 1, False), 'P'], i2c_write(0x20, list(rbytes(3)), nack_last=True)]),
    'i2c_400k_stretch': lambda: i2c_case('i2c_400k_stretch', 400000, [i2c_read_reg(0x40, 0x01, 4)], stretch=3.0),
    'i2c_100k_sh3': lambda: i2c_case('i2c_100k_sh3', 100000, [i2c_write(0x3C, list(rbytes(4)))], sh=3),
    'i2c_400k_scl_on_b': lambda: i2c_case('i2c_400k_scl_on_b', 400000, [i2c_read_reg(0x1D, 0x0F, 2)], scl_on_b=True),
    'i2c_400k_spikes': lambda: i2c_case('i2c_400k_spikes', 400000, [i2c_write(0x50, list(rbytes(5)))], spikes=5, glitch=3),
    'spi_1m_mode0': lambda: spi_case('spi_1m_mode0', 1e6, [list(rbytes(4)), list(rbytes(2)), list(rbytes(6))]),
    'spi_4m_mode1': lambda: spi_case('spi_4m_mode1', 4e6, [list(rbytes(5)), list(rbytes(3))], cpha=1),
    'spi_2m_mode2_lsb': lambda: spi_case('spi_2m_mode2_lsb', 2e6, [list(rbytes(4)), list(rbytes(4))], cpol=1, lsb=True),
    'spi_10m_mode3': lambda: spi_case('spi_10m_mode3', 10e6, [list(rbytes(8)), list(rbytes(8))], cpol=1, cpha=1, gap_us=2),
    'spi_1m_partial': lambda: spi_case('spi_1m_partial', 1e6, [list(rbytes(2)) + [('bits', 0x5, 3)], [('bits', 0x2D, 6)], list(rbytes(1))]),
    'spi_1m_sck_on_b_sh2': lambda: spi_case('spi_1m_sck_on_b_sh2', 1e6, [list(rbytes(3)), list(rbytes(3))], sck_on_b=True, sh=2),
    'kline_fast_init_kwp': lambda: kline_case('kline_fast_init_kwp', [kwp(0x10, 0xF1, [0x81]), kwp(0xF1, 0x10, [0xC1, 0xEF, 0x8F]),
                                                                    kwp(0x10, 0xF1, [0x21, 0x01]), kwp(0xF1, 0x10, [0x61, 0x01, 0x12, 0x34])]),
    'can_250k_on_b_inverted': lambda: can_case('can_250k_on_b_inverted', 250000, [rframe(), rframe(ext=True)], chan='B', inv=True),
    'kline_switch': kline_switch,
    'kline_5baud': lambda: kline_5baud_case('kline_5baud'),
    'kline_5baud_2': lambda: kline_5baud_case('kline_5baud_2', addr=KL_ADDR_2, baud=KL_5BAUD_SLOW, stop_low=True, stray_ms=KL_STRAY_MS,
                                              rtl_only=True),
}

CASES.update(LINE_CASES)

# cases that take Icarus more than a few minutes (simulated time: K-line wake-ups are tens of ms; ~10 ms a minute)
SLOW = {'kline_fast_init_kwp', 'kline_switch', 'kline_5baud', 'kline_5baud_2'}
VERILATOR_ONLY = {'kline_5baud', 'kline_5baud_2'}              # 2.5 s of bus time: hours in Icarus, ~a minute in Verilator (run.py SIM)

# ---------------------------------------------------------------- the CAN core (can_pkg): its own cases (gen_can.py)
import gen_can
CAN_OWN = gen_can.cases(sys.modules[__name__])
CASES.update(CAN_OWN)
# the cases the CAN core runs (run.py FAMILY=can): the bus core's CAN, CAN match and CAN waveform cases, and its own
CAN_CASES = [n for n in CASES if n.startswith('can_') or n.startswith('wave_can_')] + list(CAN_OWN)

# GLITCH=n: every case that does not set the front end's glitch filter itself runs with it at n on both inputs
# (the firmware's setting is BUS_GLITCH_CLKS, firmware/src/dsp/bus_cfg.h); without it the cores' reset, none
GLITCH_ALL = int(os.environ.get('GLITCH', '0'))

def make_family(name):
    """the family a case needs: 'can' for the CAN core's own cases, else None (either)"""
    return 'can' if name in CAN_OWN else None

def make(name):
    """the case, with the random data seeded by its name (the same bytes whichever cases run)"""
    R.seed(name)
    c = CASES[name]()
    if make_family(name): c['family'] = make_family(name)
    return c

def write_case(outdir, c):
    with open(os.path.join(outdir, c['name'] + '.stim'), 'w') as f:
        first = c['stim'][0]                             # the inputs' idle levels, before the core is set up
        if first[0] == 3 and first[1] == 0: f.write('3 0 %d %d\n' % (first[2], first[3]))
        f.write('4 %d 0 0\n' % IDLE_BEFORE_SETUP_PS)
        regs = list(c['regs'])
        if GLITCH_ALL and not any(r[1] == K['REG_GLITCH'] for r in regs if r[0] == 1):
            regs.insert(0, reg('REG_GLITCH', GLITCH_ALL | (GLITCH_ALL << 4)))
            if 'deep' in c: c['deep']['glitch'] = [GLITCH_ALL, GLITCH_ALL]   # compare_can.py's model of the front end
        for r in regs: f.write('%d %d %d %d\n' % r)
        f.write('2 0 0 0\n')
        for s in c['stim']: f.write('%d %d %d %d\n' % s)
    meta = {k: v for k, v in c.items() if k != 'stim'}
    if regs != list(c['regs']): meta['glitch'] = GLITCH_ALL   # as i2c_case's: the filter's length, for compare.py's times
    elif c['proto'] == 'can' and 'glitch' not in c:            # a CAN case that sets the filter itself: what it set
        meta['glitch'] = next((r[2] & 0xF for r in c['regs'] if r[0] == 1 and r[1] == K['REG_GLITCH']), 0)
    if 'cs' in c:                                        # the C SPI decoder's chip select (start_ps end_ps per frame)
        with open(os.path.join(outdir, c['name'] + '.cs'), 'w') as f:
            for s, e in c['cs']: f.write('%d %d\n' % (s, e))
    meta['c_threshold'] = C_THRESHOLD
    json.dump(meta, open(os.path.join(outdir, c['name'] + '.json'), 'w'), indent=1)

if __name__ == '__main__':
    out = sys.argv[1]; os.makedirs(out, exist_ok=True)
    for n in (sys.argv[2:] or CASES): write_case(out, make(n))
