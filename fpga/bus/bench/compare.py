#!/usr/bin/env python3
"""Bus core bench: each decoder's answer against the truth (gen.py), per case.
  compare.py OUTDIR CASE...    reads CASE.json, CASE.rtl (tb_bench.sv), CASE.cN (cbench, one per C decoder run)
Each answer is mapped to the protocol's events, then compared with the truth in order: what was decoded, the flags
each decoder has, and the time (RTL: the record's timestamp against the truth's event time; C: a frame's start
sample against the truth's start). A difference listed in EXPECTED is reported as such, and fails if it is gone."""
import json, math, os, sys
from pkg import K
import compare_can

TB_IDLE_CODE = 0xC0                # tb_bench's inputs before any stimulus line

def stim_of(out, name):
    """the case's stimulus lines after its start (gen.py writes them; the CAN core's checks need the codes)"""
    lines, on, idle = [], False, (3, 0, TB_IDLE_CODE, TB_IDLE_CODE)
    for ln in open(os.path.join(out, name + '.stim')):
        p = tuple(map(int, ln.split()))
        if p[0] == 2: on = True
        elif on: lines.append(p)
        elif p[0] == 3: idle = (3, 0, p[2], p[3])      # the inputs' levels before the start
    return [idle] + lines

NS_PER_CLK = 1e9 / K['CLK_HZ']
# time bounds, in bit times of the protocol: the RTL's record time is the stop bit's middle (uart_rx.sv) plus the
# front end and the record writer (UART_RTL_LAT_CLKS); drift of a 2 % rate error over 9.5 bits is 0.19 bit
UART_RTL_TS_TOL_BITS = 0.25
REC_WAIT_MIN_CLKS = 3             # a lag this much over the source's least is a wait (a byte's own lag varies ~1 clock)
UART_RTL_LAT_CLKS = 16            # the record time's fixed lag in clocks: 13 (12 measured with UART B at 2.5 Mbaud, a whole
                                  # number of clocks a bit: front end, input registers, enable copies, rec_wr; + 1 since
                                  # rec_wr writes a record the clock after its take),
                                  # with margin; at 3 Mbaud 12 clocks are 0.29 bit, so it cannot hide in the bit bound
UART_C_START_TOL_SAMPLES = 2      # C finds the start edge at the first low sample

# (case, leg) -> (the difference as found, why): the leg must fail with exactly that detail; another failure, or none,
# is a FAIL
EXPECTED = {
    ('uart_19200_break', 'c UA'): ("event 3: byte = 108, truth 51 (truth {'byte': 51, 'err': 0})",
                                  'C: after a break it starts the next frame at the break frame\'s end while the line is still low '
                                  '(decode_uart.c advances to end_sample and looks for any low sample, not for a falling edge), '
                                  'so it decodes a byte out of the break and loses the real next one'),
    ('uart_7n1_break', 'c UA'): ("event 3: byte = 88, truth 21 (truth {'byte': 21, 'err': 0})",
                                'C: the same break bug as uart_19200_break, at 7 data bits'),
    ('lin_19200', 'c UA'): ("event 1: byte = 84, truth 85 (truth {'byte': 85, 'err': 0})",
                           'C: the same break bug as uart_19200_break: it frames a byte from the break\'s last low bits, '
                           'the delimiter and the sync byte, so the sync byte reads 0x54'),
    ('lin_19200_sh4', 'c UA'): ("event 1: byte = 84, truth 85 (truth {'byte': 85, 'err': 0})",
                               'C: the same break bug as lin_19200'),
}

def rtl_records(path):
    """-> records, whether the run ended, and the reads: {'cut': words read at the end of each read, 'errors': the
    testbench's error lines, 'starts': the word index of every record}"""
    ts0, words, ended, cut, errors, ident = None, [], False, [], [], None
    for ln in open(path):
        p = ln.split()
        if p[0] == 'ts0': ts0 = int(p[1])
        elif p[0] == 'd': cut.append(len(words) + int(p[2]))
        elif p[0] == 'w': words.append(int(p[1], 16))
        elif p[0] == 'error': errors.append(' '.join(p[1:]))
        elif p[0] == 'id': ident = list(map(int, p[1:]))
        elif p[0] == 'end': ended = True
    recs, i, starts = [], 0, []
    while i < len(words):
        starts.append(i)
        h = words[i]; typ, n = h >> 12, (h >> 8) & 0xF
        if n < K['REC_HDR_W'] or i + n > len(words): recs.append(dict(bad=h)); break
        ts = words[i + 1] | (words[i + 2] << 16)
        recs.append(dict(typ=typ, flags=h & 0x7F, ovr=(h >> K['F_OVR']) & 1, ts=ts, t_ps=((ts - ts0) % (1 << K['TS_W'])) * NS_PER_CLK * 1000,
                         pay=words[i + 3:i + n]))
        i += n
    return recs, ended, dict(cut=cut, errors=errors, starts=starts + [len(words)], ident=ident, ts0=ts0)

# the CAN core's capability bits (op E2 byte 6: bus_pkg CAP_*) and its tag; the bus core's are bus_pkg CAPS and top.sv's TAG
CAPS_CAN = K['CAP_CAN'] | K['CAP_WAVE'] | K['CAP_CAN_MATCH'] | K['CAP_WAVE_PRE_NWHOLE']

def ident(meta, rd):
    """op E2: the bus core, its check byte, and the FIFO depth the case was built for; the family's bytes (can_pkg
    ID_I_*): the CAN core sends its family, its capability bits and their check, the bus core zeros (no extension)"""
    b = rd['ident']
    if not b: return False, 'no identity read'
    chk = 0
    for x in b[K['ID_I_MAGIC0']:K['ID_I_CHECK']]: chk ^= x
    want = FIFO_AW_1 + meta.get('fifo_blocks', 1) - 1
    ok = b[K['ID_I_MAGIC0']] == K['ID_MAGIC0'] and b[K['ID_I_MAGIC1']] == K['ID_MAGIC1'] and chk == b[K['ID_I_CHECK']] \
         and b[K['ID_I_DEPTH']] == want and b[K['ID_I_PROTO']] == K['PROTO_VER']
    xchk = b[K['ID_I_FAMILY']] ^ b[K['ID_I_CAPS2']] ^ K['ID_XCHECK_SEED']
    ext = len(b) >= K['ID_LEN'] and xchk == b[K['ID_I_XCHECK']]
    if meta.get('family', 'bus') == 'can':
        ok = ok and ext and b[K['ID_I_FAMILY']] == K['ID_FAM_CAN'] and b[K['ID_I_CAPS2']] == K['CAPS2_CAN'] \
             and b[K['ID_I_TAG']] == K['CAN_TAG'] and b[K['ID_I_CAPS']] == CAPS_CAN
        fam = 'CAN core (tag %02X, caps %02X, caps2 %02X)' % (b[K['ID_I_TAG']], b[K['ID_I_CAPS']], b[K['ID_I_CAPS2']])
    else:
        ok = ok and not ext and b[K['ID_I_CAPS']] == K['CAPS']
        fam = 'bus core (tag %02X, no family bytes)' % b[K['ID_I_TAG']]
    return ok, '%s, depth 2^%d words (built for 2^%d), check byte %s' % (fam, b[K['ID_I_DEPTH']], want,
                                                                        'right' if chk == b[K['ID_I_CHECK']] else 'WRONG')

def c_frames(path):
    n, fr = 0, []
    for ln in open(path):
        p = ln.split()
        if p[0] == 'n': n = int(p[1])
        elif p[0] == 'f':
            v = list(map(int, p[1:])); fr.append(dict(start=v[0], end=v[1], flags=v[2], id=v[3], data=v[5:5 + v[4]]))
    return fr

def bit(v, k): return (v >> K[k]) & 1

FIFO_AW_1 = 10                    # log2 of the FIFO's words with FIFO_BLOCKS = 1 (top.sv FAW); one more with 2

def overflow(meta, recs):
    """no reads until the end: the records that fit, in order, then a REC_LOST record with the number dropped"""
    truth = meta['truth']
    got = [r for r in recs if r.get('typ') == K['REC_UART_A']]
    lost = [r for r in recs if r.get('typ') == K['REC_LOST']]
    k = len(got)
    if [r['pay'][0] & 0xFF for r in got] != [t['byte'] for t in truth[:k]]: return False, 'the kept records are not the first %d bytes' % k
    if len(lost) != 1: return False, '%d REC_LOST records' % len(lost)
    if lost[0]['pay'][0] != len(truth) - k: return False, 'REC_LOST counts %d, dropped %d' % (lost[0]['pay'][0], len(truth) - k)
    if recs[-1] is not lost[0]: return False, 'REC_LOST is not the last record'
    words = sum(K['LEN_UART'] for _ in got)
    return True, '%d records kept (%d of %d words), %d dropped and counted' % (k, words, 1 << (FIFO_AW_1 + meta.get('fifo_blocks', 1) - 1), len(truth) - k)

LOSSY_BURST_GAP_BITS = 100                # bytes further apart than this are not one burst

def lossy(meta, recs):
    """records lost while the reads fall behind, then recovery: the kept records are the truth's in order (found by
    time: bytes repeat), each exact; before the first record kept after a gap, REC_LOST records count exactly the
    records missing in it, in one REC_LOST record; no REC_LOST without a gap; at least min_episodes gaps"""
    truth = meta['truth']; bt = 1e12 / meta['cdec'][0]['baud']
    tol = UART_RTL_TS_TOL_BITS * bt + UART_RTL_LAT_CLKS * NS_PER_CLK * 1000
    ti, pend, nlost, episodes, kept, nrun = 0, 0, 0, 0, 0, 0
    runs, run = [], None                           # records kept between two gaps of one burst (None: no gap yet in it)
    def gap(upto):
        nonlocal episodes, run
        missing = upto - ti
        if missing != pend: return 'before truth record %d: %d missing, REC_LOST counted %d' % (upto, missing, pend)
        if missing and nrun != 1: return 'before truth record %d: %d REC_LOST records for one gap (one each)' % (upto, nrun)
        episodes += missing > 0
        if missing:
            if run is not None: runs.append(run)
            run = 0
    for r in recs:
        if r.get('typ') == K['REC_LOST']: pend += r['pay'][0]; nlost += 1; nrun += 1; continue
        if r.get('typ') != K['REC_UART_A']: return False, 'a record of type %s' % r.get('typ')
        j = next((k for k in range(ti, len(truth)) if abs(r['t_ps'] - truth[k]['t_ps']) <= tol), None)
        if j is None: return False, 'kept record %d (t %.1f us) matches no truth record from %d on' % (kept, r['t_ps'] / 1e6, ti)
        err = gap(j)
        if err: return False, err
        t = truth[j]
        got = dict(byte=r['pay'][0] & 0xFF, ferr=bit(r['flags'], 'F_UART_FERR'), perr=bit(r['flags'], 'F_UART_PERR'), brk=bit(r['flags'], 'F_UART_BRK'))
        if any(got[k] != t[k] for k in got): return False, 'truth record %d: %s, truth %s' % (j, got, {k: t[k] for k in got})
        ti, pend, kept, nrun = j + 1, 0, kept + 1, 0
        if run is not None: run += 1
        if j + 1 < len(truth) and truth[j + 1]['t_ps'] - t['t_ps'] > LOSSY_BURST_GAP_BITS * bt: run = None   # a burst's end
    err = gap(len(truth))
    if err: return False, err
    inner = [r for r in runs if r > 0]
    ok = episodes >= meta['lossy']['min_episodes'] and bool(inner) and min(inner) >= meta['lossy']['min_run']
    return ok, '%d kept, %d lost in %d episodes (%d REC_LOST records), each counted exactly; runs kept between gaps: %s' % (
        kept, len(truth) - kept, episodes, nlost, inner)

def uart(meta, recs, cfr):
    """-> {leg: (ok, detail)}"""
    out = {}
    if 'drain_us' in meta: return {'rtl UA': overflow(meta, recs)}
    if meta.get('lossy'): return {'rtl UA': lossy(meta, recs)}
    srcs = {K['REC_UART_A']: 'UA', K['REC_UART_B']: 'UB'}
    truth = meta['truth']
    for src in sorted({t['src'] for t in truth}):
        tr = [t for t in truth if t['src'] == src]
        baud = next(c['baud'] for c in meta['cdec'] if ('UA' if c['chan'] == 'A' else 'UB') == src or len(meta['cdec']) == 1)
        bt_ps = 1e12 / baud
        got = [dict(byte=r['pay'][0] & 0xFF, ferr=bit(r['flags'], 'F_UART_FERR'), perr=bit(r['flags'], 'F_UART_PERR'),
                    brk=bit(r['flags'], 'F_UART_BRK'), t_ps=r['t_ps'], ovr=r['ovr'])
               for r in recs if r.get('typ') in srcs and srcs[r['typ']] == src]
        out['rtl ' + src] = match(tr, got, ['byte', 'ferr', 'perr', 'brk'], 't_ps', 't_ps',
                                  UART_RTL_TS_TOL_BITS * bt_ps + UART_RTL_LAT_CLKS * NS_PER_CLK * 1000, bt_ps)
        if meta.get('collide') and len(got) == len(tr):  # records that waited for the writer: a lag over this source's least
            lag = [(g['t_ps'] - t['t_ps']) / (NS_PER_CLK * 1000) for t, g in zip(tr, got)]
            waited = [x - min(lag) for x in lag if x - min(lag) > REC_WAIT_MIN_CLKS]
            out['rtl %s waits' % src] = (bool(waited), '%d records waited for the writer (up to %.1f clocks)' %
                                       (len(waited), max(waited, default=0)))
    if cfr is None: return out                        # RTL only (switch_decoders)
    for i, c in enumerate(meta['cdec']):
        src = 'UA' if c['chan'] == 'A' else 'UB'
        tr = [dict(t, err=t['ferr'] | t['perr']) for t in truth if t['src'] == src]
        ts_ps = 1e12 / meta['sample_hz']
        got = [dict(byte=f['data'][0], err=int(bool(f['flags'] & 1)), t_ps=f['start'] * ts_ps) for f in cfr[i]]
        out['c ' + src] = match(tr, got, ['byte', 'err'], 't_start_ps', 't_ps', UART_C_START_TOL_SAMPLES * ts_ps, 1e12 / c['baud'])
    return out

def match(truth, got, keys, tkey_truth, tkey_got, tol_ps, unit_ps):
    worst = 0.0
    for i, (t, g) in enumerate(zip(truth, got)):
        for k in keys:
            if t[k] != g[k]: return False, 'event %d: %s = %s, truth %s (truth %s)' % (i, k, g[k], t[k], {x: t[x] for x in keys})
        dt = g[tkey_got] - t[tkey_truth]
        worst = max(worst, abs(dt))
        if abs(dt) > tol_ps: return False, 'event %d: time off by %.3f bit (bound %.3f)' % (i, dt / unit_ps, tol_ps / unit_ps)
    if len(got) != len(truth):
        return False, '%d events, truth %d (first extra/missing at %d: %s)' % (len(got), len(truth), min(len(got), len(truth)),
                                                                        (got + truth)[min(len(got), len(truth))] if len(got) > len(truth) else truth[len(got)])
    if any(g.get('ovr') for g in got): return False, 'overrun flag set'
    return True, '%d events, time within %.3f bit' % (len(got), worst / unit_ps)

# CAN: the RTL's record time is the SOF edge taken a fixed number of clocks late (measured: 9 at tick shift 0; the
# front end, the decoder's input registers, the hard sync and the timestamp latch), then up to one sample tick
# (2^shift clocks) and the edge's phase against the clock (1). C's start sample is the first dominant sample.
CAN_RTL_SOF_LATE_CLKS = 9
# ... and at a tick shift above 0 one clock more: can_125k_sh2 (shift 2) gives 3 to 6 clocks over the 9 across two
# phases of the tick against the signal and glitch filters of 0 to 3 (2026-12-06; the bound was reached, 5, at the
# one phase the case had before GLITCH)
CAN_RTL_TICK_SLACK_CLKS = 2
CAN_C_START_TOL_SAMPLES = 2
CAN_PAY_HEAD_W = K['LEN_CAN_BASE'] - K['REC_HDR_W']   # a CAN record's payload words before its data: ID high, ID low, word 2

def can_bytes(words, n):
    """a CAN record's first n data bytes: two a word, the earlier high; an odd n's last byte is its word's low byte"""
    data = []
    for j, w in enumerate(words): data += [w & 0xFF] if (n % 2 and j == (n - 1) // 2) else [w >> 8, w & 0xFF]
    return data[:n]

def can(meta, recs, cfr):
    out = {}
    truth = meta['truth']
    rate = meta['cdec'][0]['rate']; bt_ps = 1e12 / rate
    got = []
    for r in recs:
        if r.get('typ') != K['REC_CAN']: continue
        p = r['pay']
        dlc = (p[2] >> K['CAN_W2_DLC']) & 0xF
        nd = 0 if (p[0] >> 14) & 1 else min(dlc, 8)
        nwhole = (p[2] >> K['CAN_W2_NWHOLE']) & ((1 << K['CAN_W2_NWHOLE_W']) - 1)
        got.append(dict(ext=p[0] >> 15, rtr=(p[0] >> 14) & 1, id=((p[0] & 0x1FFF) << 16) | p[1], dlc=dlc,
                        data=can_bytes(p[3:], nd), nwhole=nwhole, data_rx=can_bytes(p[3:], nwhole),
                        has_nwhole=(p[2] >> K['CAN_W2_HAS_NWHOLE']) & 1, dlc_rx=dlc, nwords=len(p) - CAN_PAY_HEAD_W,
                        unsure=(p[2] >> K['CAN_W2_LAST_UNSURE']) & 1,
                        field=(p[2] >> K['CAN_W2_FIELD']) & ((1 << K['CAN_FIELD_W']) - 1), t_ps=r['t_ps'], ovr=r['ovr'],
                        stuff=bit(r['flags'], 'F_CAN_STUFF'), crc=bit(r['flags'], 'F_CAN_CRC'),
                        form=bit(r['flags'], 'F_CAN_FORM'), nak=bit(r['flags'], 'F_CAN_ACK'), match=bit(r['flags'], 'F_CAN_MATCH')))
    clk_ps = NS_PER_CLK * 1000
    late = (CAN_RTL_SOF_LATE_CLKS + meta.get('glitch', 0)) * clk_ps   # the glitch filter adds its length (bus_front.sv)
    # the expected record time; every record carries its whole-byte count (bus_pkg CAN_W2_NWHOLE), and its first
    # bytes are the ones the line carried whole, broken frames included; the field it ended in, the DLC as received and
    # the record's length from it, and whether its last whole byte may hold error-flag bits (CAN_W2_LAST_UNSURE): all
    # from the line (gen.py can_case)
    late += meta.get('t_late_clks', 0) * clk_ps        # analog edges (gen_can.py): the threshold is crossed later
    tr = [dict(t, t_late_ps=t['t_ps'] + late, nwhole=len(t['data_rx']), has_nwhole=1) for t in truth]
    out['rtl CAN'] = match_sets(tr, got, ['stuff', 'crc', 'form', 'nak', 'match', 'nwhole', 'data_rx', 'has_nwhole', 'field', 'dlc_rx',
                                          'nwords', 'unsure'], 't_late_ps', 't_ps',
                                ((1 << meta['sh']) + (CAN_RTL_TICK_SLACK_CLKS if meta['sh'] else 1) + meta.get('t_tol_clks', 0)) * clk_ps,
                                clk_ps, 'clk')
    if cfr is None: return out
    ts_ps = 1e12 / meta['sample_hz']
    cg = [dict(ext=int(bool(f['flags'] & 0x20)), rtr=int(bool(f['flags'] & 0x40)), id=f['id'], data=f['data'],
               crc=int(bool(f['flags'] & 0x08)), nak=int(bool(f['flags'] & 0x04)), err=int(bool(f['flags'] & 0x01)),
               t_ps=f['start'] * ts_ps) for f in cfr[0]]
    ct = [dict(t, err=int(t['stuff'] or t['form']), cmp=[k for k in t['cmp'] if k != 'dlc']) for t in truth]
    out['c CAN'] = match_sets(ct, cg, ['crc', 'nak', 'err'], 't_start_ps', 't_ps', CAN_C_START_TOL_SAMPLES * ts_ps, bt_ps)
    return out

def match_sets(truth, got, flag_keys, tkey_truth, tkey_got, tol_ps, unit_ps, unit='bit'):
    """as match(), with each truth event's own list of comparable fields (cmp) besides the flags"""
    worst = 0.0
    for i, (t, g) in enumerate(zip(truth, got)):
        for k in flag_keys + t['cmp']:
            if t[k] != g[k]: return False, 'event %d: %s = %s, truth %s' % (i, k, g[k], t[k])
        dt = g[tkey_got] - t[tkey_truth]
        worst = max(worst, abs(dt))
        if abs(dt) > tol_ps: return False, 'event %d: time off by %.3f %s (bound %.3f)' % (i, dt / unit_ps, unit, tol_ps / unit_ps)
    if len(got) != len(truth): return False, '%d events, truth %d' % (len(got), len(truth))
    if any(g.get('ovr') for g in got): return False, 'overrun flag set'
    return True, '%d events, time within %.3f %s' % (len(got), worst / unit_ps, unit)

# I2C: the RTL's byte record comes at the ACK bit's SCL rise, its STOP record at SDA's rise, a fixed number of clocks
# late (measured) plus a sample tick; C debounces 4 samples (decode_i2c.c DEBOUNCE_COUNT) before it takes an edge
I2C_RTL_LATE_CLKS = 12            # measured at REG_GLITCH 0 (11, + 1 since rec_wr writes a record the clock after its take);
                                  # the glitch filter adds its length (bus_front.sv)
I2C_C_DEBOUNCE_SAMPLES = 4

def i2c(meta, recs, cfr):
    out = {}
    clk_ps = NS_PER_CLK * 1000
    got = []
    for r in recs:
        if r.get('typ') == K['REC_I2C_BYTE']:
            got.append(dict(kind='byte', byte=r['pay'][0] & 0xFF, ack=(r['pay'][0] >> 8) & 1, start=bit(r['flags'], 'F_I2C_START'),
                            rstart=bit(r['flags'], 'F_I2C_RSTART'), addr=bit(r['flags'], 'F_I2C_ADDR'), t_ps=r['t_ps'], ovr=r['ovr']))
        elif r.get('typ') == K['REC_I2C_STOP']:
            got.append(dict(kind='stop', byte=0, ack=0, start=0, rstart=0, addr=0, t_ps=r['t_ps'], ovr=r['ovr']))
    late = (I2C_RTL_LATE_CLKS + meta['glitch']) * clk_ps
    tr = [dict(t, t_late_ps=t['t_ps'] + late, cmp=[]) for t in meta['truth']]
    out['rtl I2C'] = match_sets(tr, got, ['kind', 'byte', 'ack', 'start', 'rstart', 'addr'], 't_late_ps', 't_ps',
                                ((1 << meta['sh']) + 1) * clk_ps, clk_ps, 'clk')
    if cfr is None: return out
    ts_ps = 1e12 / meta['sample_hz']
    cg, ct = [], []
    for f in cfr[0]:
        if f['data']: cg.append(dict(kind='byte', byte=f['data'][0], ack=int(bool(f['flags'] & 0x02)), t_ps=f['start'] * ts_ps))
        elif f['flags'] == 0: cg.append(dict(kind='Sr', byte=0, ack=0, t_ps=f['start'] * ts_ps))
    for t in meta['truth']:
        if t['kind'] != 'byte': continue
        if t['rstart']: ct.append(dict(kind='Sr', byte=0, ack=0, t_start_ps=None, cmp=[]))
        ct.append(dict(kind='byte', byte=t['byte'], ack=t['ack'], t_start_ps=t['t_start_ps'] + I2C_C_DEBOUNCE_SAMPLES * ts_ps, cmp=[]))
    # an Sr frame's time is not checked (its truth time is the SDA fall, not kept)
    for t, g in zip(ct, cg):
        if t['t_start_ps'] is None: t['t_start_ps'] = g['t_ps']
    out['c I2C'] = match_sets(ct, cg, ['kind', 'byte', 'ack'], 't_start_ps', 't_ps', 2 * ts_ps, ts_ps, 'sample')
    return out

# SPI: a word record comes at the word's last sampling edge, an end (or partial word) record when SCK has been still for
# the gap; both a fixed number of clocks late (measured) plus a sample tick. C gets a chip select (see gen.py) and
# reports full bytes only, at their first sampling edge.
SPI_RTL_LATE_CLKS = 12            # measured at tick shift 0 (as I2C: the same front end, input registers and rec_wr)

def spi(meta, recs, cfr):
    out = {}
    clk_ps = NS_PER_CLK * 1000
    got = []
    for r in recs:
        if r.get('typ') == K['REC_SPI_WORD']:
            nb, d = r['pay'][0] >> 12, r['pay'][0] & 0xFF
            if 0 < nb < 8:                            # a partial word: only its nbits are data (low ones when MSB
                d = d & ((1 << nb) - 1) if not meta['cdec'][0]['lsb'] else d & (0xFF << (8 - nb)) & 0xFF   # first)
            got.append(dict(kind='word', data=d, nbits=nb, first=bit(r['flags'], 'F_SPI_FIRST'),
                            part=bit(r['flags'], 'F_SPI_PART'), t_ps=r['t_ps'], ovr=r['ovr']))
        elif r.get('typ') == K['REC_SPI_END']:
            got.append(dict(kind='end', data=0, nbits=0, first=0, part=0, t_ps=r['t_ps'], ovr=r['ovr']))
    late = (SPI_RTL_LATE_CLKS + meta.get('glitch', 0)) * clk_ps
    tr = [dict(t, t_late_ps=t['t_ps'] + late, cmp=[]) for t in meta['truth']]
    out['rtl SPI'] = match_sets(tr, got, ['kind', 'data', 'nbits', 'first', 'part'], 't_late_ps', 't_ps',
                                ((1 << meta['sh']) + 1) * clk_ps, clk_ps, 'clk')
    if cfr is None: return out
    ts_ps = 1e12 / meta['sample_hz']
    cg = [dict(data=f['data'][0], t_ps=f['start'] * ts_ps) for f in cfr[0]]
    ct = [dict(data=t['data'], t_start_ps=t['t_start_ps'], cmp=[]) for t in meta['truth'] if t['kind'] == 'word' and not t['part']]
    out['c SPI'] = match_sets(ct, cg, ['data'], 't_start_ps', 't_ps', 2 * ts_ps, ts_ps, 'sample')
    return out

# K-line: the wake record (a time counts the wake ticks inside it: the time in ticks rounded down or up) goes out when
# the high time ends (the first byte's start edge here); the bytes are UART A's records, and UART A also reports the
# init low as a break. C: an init frame, then one frame per KWP2000 message (its bytes; checksum flags).

# the most a wake time can read (kline_wake.sv): the counters stop at 2^KL_T_W - 1; a high time ends once it has passed
# both windows' maxima
K_ADDR_5BAUD = 0x33                     # ISO 9141-2 init address (the C decoder's frame carries it)
KL_CAP = {'low': (1 << K['KL_T_W']) - 1, 'high': max(K['KL_FI_H_MAX'], K['KL_FB_MAX']) + 1}

def kline(meta, recs, cfr):
    out = {}
    tick_ps = (1 << K['KL_TICK_SH']) * NS_PER_CLK * 1000
    got = []
    for r in recs:
        if r.get('typ') == K['REC_KL_WAKE']:
            five = bit(r['flags'], 'F_KL_5BAUD')       # five: the payload's high byte is the address (bus_pkg REC_KL_WAKE)
            got.append(dict(kind='wake', fast=bit(r['flags'], 'F_KL_FAST'), five=five, byte=0, low=r['pay'][0] & 0xFF,
                            **({'addr': r['pay'][0] >> 8, 'fe': bit(r['flags'], 'F_KL_ADDR_FE')} if five else {'high': r['pay'][0] >> 8}),
                            t_ps=r['t_ps'], ovr=r['ovr']))
        elif r.get('typ') == K['REC_UART_A']:
            brk = bit(r['flags'], 'F_UART_BRK')
            got.append(dict(kind='break' if brk else 'byte', fast=0, five=0, byte=r['pay'][0] & 0xFF, t_ps=r['t_ps'], ovr=r['ovr']))
    ok, det = True, ''
    for t, g in zip(meta['truth'], got):
        if t['kind'] == 'wake' and g['kind'] == 'wake':
            if t['five'] and g['five'] and (g['addr'], g['fe']) != (t['addr'], t['fe']):
                ok, det = False, 'address 0x%02X, stop bit low %d; truth 0x%02X, %d' % (g['addr'], g['fe'], t['addr'], t['fe'])
            for k, ms in [('low', t['low_ms'])] + ([] if t['five'] else [('high', t['high_ms'])]):
                ticks = ms * 1e9 / tick_ps
                if g[k] not in (min(math.floor(ticks), KL_CAP[k]), min(math.ceil(ticks), KL_CAP[k])): ok, det = False, 'wake %s = %d ticks, truth %.2f' % (k, g[k], ticks)
    res = match_sets([dict(t, t_ps=0, cmp=[]) for t in meta['truth']], [dict(g, t_ps=0) for g in got], ['kind', 'fast', 'five', 'byte'],
                     't_ps', 't_ps', 0, 1e12)      # order and content; times: the UART cases cover the bytes' timing
    res = (res[0], res[1].split(',')[0])
    if ok and res[0]:
        w = next((g for g in got if g['kind'] == 'wake' and g['five']), None) or next(g for g in got if g['kind'] == 'wake')
        res = (True, res[1] + (', 5-baud start bit %d ticks, address 0x%02X%s' % (w['low'], w['addr'], ' (stop bit low)' if w['fe'] else '')
                               if w['five'] else ', wake low %d high %d ticks' % (w['low'], w['high'])))
    out['rtl KL'] = (ok and res[0], det or res[1])
    if meta.get('rtl_only'): return out
    cg = [dict(kind='init' if f['flags'] & 0x03 and not f['data'] or f['flags'] & 0x01 and f['data'] == [0x33] and len(cfr[0]) and f is cfr[0][0] else 'msg',
               fast=int(bool(f['flags'] & 0x02)), data=f['data'], cks_ok=int(bool(f['flags'] & 0x10)), t_ps=0) for f in cfr[0]]
    five = meta.get('init') == '5baud'
    ct = [dict(kind='init', fast=int(not five), data=[K_ADDR_5BAUD] if five else [], cks_ok=0, t_ps=0, cmp=['data'])] + \
         [dict(kind='msg', fast=1, data=m[:16], cks_ok=1, t_ps=0, cmp=['data']) for m in meta['messages']]
    r = match_sets(ct, cg, ['kind', 'fast', 'cks_ok'], 't_ps', 't_ps', 0, 1e12)
    out['c KL'] = (r[0], r[1].split(',')[0])
    return out

def rtl_writes(path):
    """the register writes made after the start: [(t_ps from the start, reg, value)] (tb_bench "r" lines)"""
    ts0, out = None, []
    for ln in open(path):
        p = ln.split()
        if p[0] == 'ts0': ts0 = int(p[1])
        elif p[0] == 'r': out.append((((int(p[1]) - ts0) % (1 << K['TS_W'])) * NS_PER_CLK * 1000, int(p[2]), int(p[3])))
    return out

def switch(meta, recs, writes):
    """switch_decoders (gen.py): the enables landed where planned; each decoder's records, in the window from its REG_EN
    write to the next decoder's, are its own type and match its truth; nothing before the first; no REC_LOST"""
    out = {}
    plan = sorted([(s['t_on_ps'], 1) for s in meta['segs']] + [(s['t_off_ps'], 0) for s in meta['segs'] if s['t_off_ps'] is not None])
    landed = [t for t, r, v in writes if r == K['REG_EN']]
    if len(landed) != len(plan): return {'rtl writes': (False, '%d REG_EN writes logged, %d planned' % (len(landed), len(plan)))}
    late = [t - p for (p, _), t in zip(plan, landed)]
    if not all(0 <= d <= meta['land_tol_ps'] for d in late):
        return {'rtl writes': (False, 'a REG_EN write landed %.1f us after its plan (window %.1f us)' %
                               (max(late, key=abs) / 1e6, meta['land_tol_ps'] / 1e6))}
    out['rtl writes'] = (True, '%d REG_EN writes landed 0..%.2f us late' % (len(landed), max(late) / 1e6))
    on = [t for (p, k), t in zip(plan, landed) if k == 1]
    if any(r.get('typ') == K['REC_LOST'] for r in recs): out['rtl lost'] = (False, 'a REC_LOST record')
    early = [r for r in recs if 'bad' not in r and r['t_ps'] < on[0]]
    out['rtl before'] = (not early, '%d records before the first decoder came on' % len(early))
    for i, s in enumerate(meta['segs']):
        hi = on[i + 1] if i + 1 < len(on) else float('inf')
        mine = [r for r in recs if 'bad' not in r and on[i] <= r['t_ps'] < hi]
        stray = [r for r in mine if r['typ'] not in s['types']]
        own = len(mine) - len(stray)
        out['%s count' % s['name']] = (not stray and own == len(s['truth']),
                                       '%d records, truth %d%s' % (own, len(s['truth']), ', %d of another decoder' % len(stray) if stray else ''))
        for leg, res in PROTO[s['proto']](s, mine, None).items(): out['%s %s' % (s['name'], leg)] = res
    return out

def reads(meta, rd):
    """a dense case's reads: enough of them, and (meta['reads']['split']) some ending inside a record, else the case does
    not test what it claims"""
    starts = set(rd['starts']); cut = [c for c in rd['cut']]
    split = sum(c not in starts for c in cut)
    ok = len(cut) >= meta['reads']['min_reads'] and (split > 0 or not meta['reads']['split'])
    detail = '%d reads, %d ended inside a record' % (len(cut), split)
    if meta.get('cross'):                 # reads that run across the FIFO's block boundary and its wrap
        n = 1 << (FIFO_AW_1 + meta.get('fifo_blocks', 1) - 1); half = n // 2
        lo = [0] + cut[:-1]
        blk = sum(any(p % n == half for p in range(a + 1, b)) for a, b in zip(lo, cut))
        wrap = sum(any(p % n == 0 for p in range(a + 1, b)) for a, b in zip(lo, cut))
        st = rd['starts']                          # ... and records written across the block boundary
        straddle = sum((a // half) != ((b - 1) // half) for a, b in zip(st, st[1:]))
        ok = ok and blk > 0 and wrap > 0 and straddle > 0
        detail += '; %d crossed word %d (the second block), %d the wrap; %d records straddle a block boundary' % (blk, half, wrap, straddle)
    return ok, detail

PS_PER_CLK = NS_PER_CLK * 1000

def wave_reads(path):
    """op 13 reads: [dict(ts, s1, s0, pairs=[(hi, lo)] * 1024)]; op 14: [ts]"""
    reads, forces, wts = [], [], None
    for ln in open(path):
        p = ln.split()
        if p[0] == 'wt': wts = int(p[1])
        elif p[0] == 'wv': reads.append(dict(ts=int(p[1]), s1=int(p[2]), s0=int(p[3]), pairs=[], wts=wts))
        elif p[0] == 'p': reads[-1]['pairs'].append((int(p[1]), int(p[2])))
        elif p[0] == 'f': forces.append(int(p[1]))
    return reads, forces

def wave(meta, recs, path, ts0):
    """every op 13 read against what the case says it must find: the seam's held and forced flags; for a held capture,
    converter A (the timestamp >> sh, tb_bench +ts_on_a) one tick apart all round the ring from the seam (ring order,
    no sample lost), A sent first (bus_pkg), converter B the bus line at each sample's time, and the trigger sample at
    pair number PRE (bus_pkg REG_WAVE_PRE: the case's, or the read's after a write): its time against the trigger event's
    (the record's timestamp). With the bus on both converters (gen.py line_case) each sample's time comes from E0's
    (bus_pkg ST_I_WTS), and both converters are checked against their lines"""
    w = meta['wave']; sh = w['sh']; out = {}
    reads, forces = wave_reads(path)
    writes = rtl_writes(path)
    if len(reads) != len(w['reads']): return {'wave reads': (False, '%d op 13 reads, the case has %d' % (len(reads), len(w['reads'])))}
    srcs = {K['REC_UART_A'], K['REC_UART_B'], K['REC_CAN'], K['REC_SPI_WORD'], K['REC_I2C_BYTE']}
    for i, (g, want) in enumerate(zip(reads, w['reads'])):
        leg = 'wave %d' % i
        held, forced = bool(g['s1'] & K['SEAM_VALID']), bool(g['s1'] & K['SEAM_FORCED'])
        if held != want['held']: out[leg] = (False, 'held %s, the case says %s' % (held, want['held'])); continue
        if not held:
            out[leg] = (g['s1'] == 0 and g['s0'] == 0, 'not held, seam bytes %d %d' % (g['s1'], g['s0'])); continue
        if forced != want['forced']: out[leg] = (False, 'forced %s, the case says %s' % (forced, want['forced'])); continue
        seam = ((g['s1'] & 3) << 8) | g['s0']
        ring = g['pairs'][seam:] + g['pairs'][:seam]
        trig = want.get('trig')
        trig_index = want['pre'] << K['WAVE_PRE_STEP_SH'] if 'pre' in want else w['pre']   # the trigger sample's place
        if w.get('both'):                          # the bus on both converters (gen.py line_case): each sample's time
            if g.get('wts') is None: out[leg] = (False, 'no E0 time before the read'); continue    # from E0's
            a = [x for x, _ in ring]; b = [y for _, y in ring]
            stamps = [g['wts'] - WAVE_WTS_LAG_CLKS - ((len(ring) - 1 - k) << sh) for k in range(len(ring))]
            ref = trig_ref(meta, recs, trig, ts0, srcs) if trig else None
        else:
            stamps, a, b, ref, err = ts_stamps(meta, recs, g, ring, trig, trig_index, sh, ts0, srcs, out, leg)
            if err: out[leg] = (False, err); continue
        lines = [('B', b, w['line_b'])] + ([('A', a, w['line_a'])] if w.get('both') else [])
        guard = ((1 << sh) + WAVE_EDGE_GUARD_CLKS) * PS_PER_CLK
        for name, codes, line in lines:            # each converter: the line at each sample's time (away from its edges)
            edges = [te for te, _ in line[1:]]; bad = 0
            for k, st in enumerate(stamps):
                t = (st - ts0) * PS_PER_CLK
                if any(abs(t - te) < guard for te in edges): continue
                lv = line[0][1]
                for te, v in line:
                    if te <= t: lv = v
                    else: break
                bad += codes[k] != (w['hi'] if lv else w['lo'])
            out[leg + ' ' + name] = (bad == 0, '%d of %d samples differ from the line' % (bad, len(codes)))
        if trig:
            kind = trig[0]
            d = stamps[trig_index] - ref
            lo_ = WAVE_TRIG_LAG_CLKS[kind]          # + the wait for the next tick: 0 .. 2^sh - 1 clocks
            if kind in WAVE_TRIG_FROM_LINE: lo_ += meta.get('glitch', 0)   # ... and the glitch filter's length
            out[leg + ' trigger'] = (lo_ <= d < lo_ + (1 << sh), 'sample %d is %d clocks after the %s reference (bound %d..%d)' %
                                     (trig_index, d, kind, lo_, lo_ + (1 << sh) - 1))
        if g.get('wts') is not None and not w.get('both'):   # E0's time of the newest sample (bus_pkg ST_I_WTS)
            d = g['wts'] - stamps[-1]
            out[leg + ' time'] = (d == WAVE_WTS_LAG_CLKS, 'E0 time %d clocks after the newest sample\'s (exactly %d)' %
                                  (d, WAVE_WTS_LAG_CLKS))
        if want.get('after_prev'):
            prev = reads[i - 1]['ts']
            out[leg + ' newer'] = (stamps[0] >= prev, 'oldest sample %d clocks after the read before' % (stamps[0] - prev))
        if want.get('after_restart'):              # the last restart by a write of the waveform's settings before this read
            t_w = max(ts0 + round(t / PS_PER_CLK) for t, r, _ in writes if r in WAVE_RESTART_REGS and ts0 + round(t / PS_PER_CLK) < g['ts'])
            out[leg + ' newer'] = (stamps[0] >= t_w, 'oldest sample %d clocks after the restart' % (stamps[0] - t_w))
        out[leg] = (True, 'held%s, seam %d, %s' % (' (forced)' if forced else '', seam,
                                                  'sample times from E0' if w.get('both') else 'A one tick apart all round'))
    return out

def trig_ref(meta, recs, trig, ts0, srcs):
    """the trigger event's time (the core's timestamp): a record's, a CAN error's bit, or where a matched frame ended"""
    kind, idx = trig
    t_ev = meta['truth'][idx]['t_ps']
    if kind == 'can_err':                      # the start of the error's bit (gen.py; the record's time is the SOF)
        return ts0 + round(meta['truth'][idx]['t_err_ps'] / PS_PER_CLK)
    if kind == 'can_match':                    # where the frame ended: its error's bit, or its last EOF bit
        t = meta['truth'][idx]
        t_end = t['t_err_ps'] if 't_err_ps' in t else t['t_ev_ps'] - 1e12 / meta['cdec'][0]['rate']
        return ts0 + round(t_end / PS_PER_CLK)
    rec = min((r for r in recs if r.get('typ') in srcs), key=lambda r: abs(r['t_ps'] - t_ev))
    return ts0 + round(rec['t_ps'] / PS_PER_CLK)

def ts_stamps(meta, recs, g, ring, trig, trig_index, sh, ts0, srcs, out, leg):
    """converter A the timestamp >> sh (tb_bench +ts_on_a): one tick apart all round the ring (ring order, nothing
    lost), A sent first; each sample's time (the clock its code was driven), anchored on the trigger event or the read"""
    step = lambda xs: all((xs[k + 1] - xs[k]) % 256 == 1 for k in range(len(xs) - 1))
    a_hi, a_lo = step([x for x, _ in ring]), step([y for _, y in ring])
    seam = ((g['s1'] & 3) << 8) | g['s0']
    if not (a_hi or a_lo): return None, None, None, None, 'neither byte steps by one tick round the ring from seam %d' % seam
    out[leg + ' order'] = (a_hi, 'converter A sent %s (bus_pkg: A first)' % ('first' if a_hi else 'second'))
    a = [x if a_hi else y for x, y in ring]; b = [y if a_hi else x for x, y in ring]
    if trig:                                   # absolute sample ticks: anchored on the trigger event's record
        ref = trig_ref(meta, recs, trig, ts0, srcs); anchor = trig_index
    else:                                      # ... or on the read: the newest sample, the last tick before it
        ref = g['ts']; anchor = len(a) - 1
    lag = WAVE_TRIG_LAG_CLKS[trig[0]] if trig else 0   # unwrapped about the expected sample: A's 8 bits span 256 ticks
    n_ref = (ref + lag) >> sh
    n_anchor = n_ref - ((n_ref - a[anchor]) % 256)
    if trig and n_ref - n_anchor > 128: n_anchor += 256     # the trigger: the nearest
    return [(n_anchor + k - anchor) << sh for k in range(len(a))], a, b, ref, None

WAVE_RESTART_REGS = {K['REG_WAVE_TRIG'], K['REG_WAVE_SH'], K['REG_WAVE_PRE']}   # a write restarts the capture (bus_pkg REG_WAVE_SH)
WAVE_EDGE_GUARD_CLKS = 4                 # converter B compared away from the line's edges (the front end's registers)
# the trigger sample's lag after its reference at shift 0, from the registers (../core/sim/cells_sim.sv IDDRC: a converter
# code reaches the memory two clocks after the clock it was driven in; tb_bench drives A with that clock's timestamp;
# wtrig sets one clock after the hit, and that clock's sample is the trigger):
#   rec:     rec_ev comes len - 1 clocks after word 1's clock (the record's timestamp): +1 - 2 => len - 2 = 2 (4 words)
#   err:     the decoder's error event comes 5 clocks before word 1 (pend, pick, take, the write-or-drop clock, busy):
#            -5 + 1 - 2 = -6
#   can_sof: for can_case's 500 kbit/s at shift 0 (tq 10 clocks): the sample point is (1 + SEG1) tq = 170 clocks after
#            the edge, the record's timestamp CAN_RTL_SOF_LATE_CLKS (9) after it: 170 - 9 + 1 - 2 = 160
#   can_err: the same sample point after the bad bit's start (gen.py t_err_ps), plus the front end's lag (measured: 10
#            clocks, CAN_RTL_SOF_LATE_CLKS and the hard sync's one): 170 + 10 + 1 - 2 = 179. Other bit timings move both
#   can_match: can_err's, + CAN_M_LAT (2: can_match registers the frame's end twice), from the bit where the frame
#            ended (its error's, or its last EOF bit, whose sample point ends a good frame): 179 + 2 = 181
# and every one a clock later since 2026-11-30: the trigger mask's OR is registered (top.sv hit), WAVE_HIT_REG_CLKS
WAVE_HIT_REG_CLKS = 1
WAVE_TRIG_LAG_CLKS = {k: v + WAVE_HIT_REG_CLKS for k, v in
                      {'rec': 2, 'err': -6, 'can_sof': 160, 'can_err': 179, 'can_match': 179 + K['CAN_M_LAT']}.items()}
WAVE_TRIG_FROM_LINE = ('can_err', 'can_match')   # references on the line, not a record's time: the front end's lag is in them
WAVE_WTS_LAG_CLKS = 2                    # E0's time (bus_pkg ST_I_WTS) is the clock the newest sample was stored: its code
                                         # was driven two clocks before (IDDRC, as above), with that clock's timestamp on A
# shift > 0: the waveform tick comes two clocks after timestamp bit sh-1 falls (ts_tick: the bit is registered, then
# its edge), so at ts = 2 mod 2^sh; the sample it stores was driven two clocks before, at ts = 0 mod 2^sh: converter A's
# ts >> sh loses nothing, E0's time is exactly WAVE_WTS_LAG_CLKS after it, and the trigger sample comes 0 .. 2^sh - 1
# clocks after the shift-0 lag (the wait for the next tick). Corrected 2026-11-30: the bound said -1 .. 2^sh - 2 (a
# derivation that had a sample one clock earlier); no case had reached either end until wave_can_match_data_sh2 (+3 at sh 2)

PROTO = {'uart': uart, 'can': can, 'i2c': i2c, 'spi': spi, 'kline': kline}

def main():
    out, cases = sys.argv[1], sys.argv[2:]
    bad = 0
    for name in cases:
        meta = json.load(open(os.path.join(out, name + '.json')))
        cfr = None if meta.get('rtl_only') else [c_frames(os.path.join(out, '%s.c%d' % (name, i))) for i in range(len(meta['cdec']))]
        seeds = meta.get('seeds')
        res = {}
        for s in (seeds or [None]):
            path = os.path.join(out, name + ('.rtl' if s is None else '.s%d.rtl' % s))
            recs, ended, rd = rtl_records(path)
            r = switch(meta, recs, rtl_writes(path)) if meta['proto'] == 'switch' else PROTO[meta['proto']](meta, recs, cfr)
            if s is not None and s != seeds[0]: r = {k: v for k, v in r.items() if not k.startswith('c ')}   # C: seed-free
            if not ended: r['rtl'] = (False, 'the simulation did not end')
            if any('bad' in x for x in recs): r['rtl records'] = (False, 'a record header does not parse')
            if rd['errors']: r['rtl bench'] = (False, 'testbench: ' + '; '.join(rd['errors']))
            if 'drain_us' not in meta and not meta.get('lossy') and meta['proto'] != 'switch' and any(x.get('typ') == K['REC_LOST'] for x in recs):
                r['rtl lost'] = (False, 'a REC_LOST record (%d dropped)' % sum(x['pay'][0] for x in recs if x.get('typ') == K['REC_LOST']))
            if 'reads' in meta: r['rtl reads'] = reads(meta, rd)
            if 'wave' in meta: r.update(wave(meta, recs, path, rd['ts0']))
            if 'deep' in meta: r.update(compare_can.deep(meta, recs, path, stim_of(out, name)))
            r['rtl ident'] = ident(meta, rd)
            res.update({(k if s is None else 's%d %s' % (s, k)): v for k, v in r.items()})
        for leg, (ok, detail) in sorted(res.items()):
            exp = EXPECTED.get((name, leg))
            why = exp[1] if exp else None
            if exp: verdict = 'EXPECTED' if (not ok and detail == exp[0]) else \
                              'FAIL (expected "%s")' % exp[0]
            else: verdict = 'PASS' if ok else 'FAIL'
            bad += verdict.startswith('FAIL')
            print('%-30s %-7s %-9s %s%s' % (name, leg, verdict, detail, ('  [' + why + ']') if why and not ok else ''))
    print('BENCH %s (%d failing)' % ('PASS' if bad == 0 else 'FAIL', bad))
    return 1 if bad else 0

if __name__ == '__main__':
    sys.exit(main())
