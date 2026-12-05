#!/usr/bin/env python3
"""The CAN core's checks (compare.py calls deep() for a case with 'deep' in its json): the level log entry by entry and
to the clock, the edge windows sample by sample, the plain waveform read by address, the reads (none changes what it
reads; op 18 re-arms), op E3. The truth of a level comes from the codes at each clock edge, through the front end's
model (front(): bus_front.sv's threshold, hysteresis and glitch filter), so analog edges and the differential level
are checked as exactly as clean ones."""
from pkg import K

LD = K['WIN_LD']; SLOTS = K['WIN_SLOTS']; SLOT_W = 1 << K['WIN_SW']; MEM = 1 << K['MEM_AW']
# lags, in clocks, from the clock edge that samples a code (its index n: the core's timestamp after that edge) to the
# time a part of the core gives the change it makes (derived from the RTL; every entry and edge must match exactly):
#   bus_front: compares (1), the comparator (2), the filter (3) and the level (4) a clock each, the first one a clock
#   after the code reaches it (adc_in's IDDRC: the code sampled at edge n is out after edge n + 1)  -> level at n + 5
#   lvl_log: its input register (+1), the compare (+1), the entry's clock, whose timestamp is that of the clock before it
#   (+1): LOG_B_LAG = 7; line A as the CAN decoder's level: can_in's register (+1); differential: DCODE's register (+1)
#   edge_win: can_in (+1), its edge register (+1), the take's clock (its timestamp the clock's before): 7 from lb
# The contract has them (can_pkg LOG_LAG_CLKS, LOG_CAN_LAG_CLKS, WIN_EDGE_LAG_CLKS, CAN_DIFF_LAT_CLKS); here they are
# also derived from the RTL, and the two must agree:
FE_LAG = 5
LOG_B_LAG = FE_LAG + 2                            # line B (converter B's front end): lvl_log's two stages
CAN_IN_LAG = 1                                    # top.sv can_in: the decoder's input, registered
WIN_LAG = FE_LAG + CAN_IN_LAG + 1                 # an edge's time in its window (single-ended): edge_win's edge register
DIFF_LAG = K['CAN_DIFF_LAT_CLKS']
assert (LOG_B_LAG, CAN_IN_LAG, WIN_LAG) == (K['LOG_LAG_CLKS'], K['LOG_CAN_LAG_CLKS'], K['WIN_EDGE_LAG_CLKS']), 'can_pkg lags'

# ---------------------------------------------------------------- the run's output
def parse(path):
    """the CAN core's lines of a run: tclk, op E3 replies, addressed reads (with their words), re-arms, register writes"""
    out = dict(s3=[], ra=[], arm=[], tclk=None, wr=[])
    cur = None
    for ln in open(path):
        p = ln.split()
        if not p: continue
        if p[0] == 'tclk': out['tclk'] = tuple(map(int, p[1:5]))
        elif p[0] == 's3': out['s3'].append(dict(ts=int(p[1]), b=[0] + list(map(int, p[2:]))))
        elif p[0] == 'ra':
            cur = dict(op=int(p[1]), a=int(p[2]), n=int(p[3]), ts=int(p[4]), hdr=list(map(int, p[5:8])), w=[])
            out['ra'].append(cur)
        elif p[0] == 'rw': cur['w'].append(int(p[1], 16))
        elif p[0] == 'arm': out['arm'].append(int(p[1]))
        elif p[0] == 'r': out['wr'].append((int(p[1]), int(p[2]), int(p[3])))
    return out

class Clock:
    """stimulus time (ps from the start) <-> the core's clock edges: edge n is the one after which the core's whole
    timestamp reads n (tb_bench tclk: the timestamp at the start, the start's time, the last edge before it, the period)"""
    def __init__(self, tclk):
        self.tsn, self.t0, self.pos, self.per = tclk
    def edge_after(self, t_ps):
        """the edge that samples an input changed at t_ps, and whether it changed on an edge (too close to call)"""
        d = self.t0 + t_ps - self.pos
        k, rem = divmod(d, self.per)
        return self.tsn + int(k) + 1, abs(rem) < 1 or abs(rem - self.per) < 1
    def time_of(self, n):
        return self.pos + (n - self.tsn) * self.per - self.t0

def codes(stim):
    """the two inputs' code changes [(t_ps, a, b)] from the case's stimulus (gen.py lines; kind 3 changes them)"""
    t, out = 0, []
    for s in stim:
        if s[0] in (3, 4): t += s[1]
        if s[0] == 3: out.append((t, s[2], s[3]))
    return out

def sampled(meta, stim, clk, n0, n1):
    """the codes each converter gives at clock edges n0 .. n1 - 1: (a, b, races): lists by n - n0, and the edges where
    an input changed on the edge itself. Converter A is the timestamp's low byte (n - 1) when the case puts it there"""
    ch = codes(stim)
    a, b, races = [], [], set()
    j, ca, cb = 0, ch[0][1], ch[0][2]
    for n in range(n0, n1):
        tn = clk.time_of(n)
        while j < len(ch) and ch[j][0] < tn - 0.5:
            ca, cb = ch[j][1], ch[j][2]; j += 1
        if j < len(ch) and abs(ch[j][0] - tn) < 1: races.add(n)
        a.append(((n - 1) & 0xFF) if meta.get('ts_on_a') == 0 else ca); b.append(cb)
    return a, b, races

def front(xs, hi, lo, glitch, inv, start=1):
    """bus_front.sv on a code sequence: the comparator with hysteresis, the glitch filter (a new level after it held
    glitch + 1 samples), the inversion. Returns the level after each sample and the samples where it changed. It
    starts settled on the first code (the inputs idle there long before the start)"""
    x0 = xs[0] if xs else 0
    cmp = 1 if x0 >= hi else 0 if x0 < lo else start ^ inv
    filt, run, lv, chg = cmp, 0, [], []
    for i, x in enumerate(xs):
        if x >= hi: cmp = 1
        elif x < lo: cmp = 0
        if cmp == filt: run = 0
        elif run == glitch: filt = cmp; run = 0; chg.append(i)
        else: run += 1
        lv.append(filt ^ inv)
    return lv, chg

def dcode(a, b):
    """the differential code (can_pkg DCODE): DIFF_MID + (A - B) / 2, rounded down"""
    return [(K['DIFF_MID'] + ((x - y) >> 1)) & 0xFF for x, y in zip(a, b)]

# ---------------------------------------------------------------- memory images from addressed reads
def image(reads, op):
    """a memory from the addressed reads of one op: {address: word}, and the addresses two reads disagree on"""
    img, bad = {}, []
    for r in reads:
        if r['op'] != op: continue
        for k, w in enumerate(r['w']):
            a = (r['a'] + k) % MEM
            if a in img and img[a] != w: bad.append(a)
            img[a] = w
    return img, bad

def split_captures(d, restarts=()):
    """the reads and E3 replies of each capture: [(reads, s3s, start)], a re-arm (op 18) or a write of a register that
    restarts the capture (restarts: their addresses) starting the next (start: its time, -1 for the first)"""
    caps, arms = [], sorted(d['arm'] + [ts for ts, a, _ in d['wr'] if a in restarts])
    edges = [-1] + arms + [1 << 62]
    for lo, hi in zip(edges, edges[1:]):
        caps.append(([r for r in d['ra'] if lo < r['ts'] < hi], [s for s in d['s3'] if lo < s['ts'] < hi], lo))
    return caps

def log_cfg_at(dp, d, t):
    """REG_LOG_CFG as it stood before time t: the case's setting, or the last write of it logged before t"""
    w = [v for ts, a, v in d['wr'] if a == K['REG_LOG_CFG'] and ts < t]
    return w[-1] if w else dp['log_cfg']

def st3(s):
    """op E3's reply: state, log WP, wrapped, log time, windows' slot and full"""
    b = s['b']; st = b[K['ST3_I_STATE']]
    return dict(wheld=(st >> K['ST3_STATE_WHELD']) & 1, log=(st >> K['ST3_STATE_LOG']) & 3,
                winheld=(st >> K['ST3_STATE_WINHELD']) & 1, wrap=(st >> K['ST3_STATE_LOGWRAP']) & 1,
                wp=(b[K['ST3_I_LOG_WP']] << 8) | b[K['ST3_I_LOG_WP'] + 1],
                t=int.from_bytes(bytes(b[K['ST3_I_LOG_T']:K['ST3_I_LOG_T'] + 4]), 'big'),
                slot=b[K['ST3_I_WIN']] & (SLOTS - 1), full=(b[K['ST3_I_WIN']] >> K['ST3_WIN_FULL']) & 1)

# ---------------------------------------------------------------- the level log
def log_truth(meta, a, b, n0, cfg=None):
    """the logged lines' changes [(entry time, (A, B))] and their levels at each n (from n0): the front ends' models
    on the codes, each line with its lag to the log; cfg: REG_LOG_CFG (None: the case's)"""
    dp = meta['deep']; th = dp.get('th', {}); inv = dp.get('inv', [0, 0])
    tha = th.get('a', (K['RST_TH_HI'], K['RST_TH_LO'])); thb = th.get('b', (K['RST_TH_HI'], K['RST_TH_LO']))
    cfg = dp['log_cfg'] if cfg is None else cfg; on_a, on_b = (cfg >> K['LOG_ON_A']) & 1, (cfg >> K['LOG_ON_B']) & 1
    la, ca = front(a, tha[0], tha[1], dp['glitch'][0], inv[0])
    lb, cb = front(b, thb[0], thb[1], dp['glitch'][1], inv[1])
    lag_a = LOG_B_LAG
    if (cfg >> K['LOG_A_IS_CAN']) & 1:                  # line A's place: the CAN decoder's level
        lag_a = LOG_B_LAG + CAN_IN_LAG
        if dp.get('diff'):
            df = dp['diff']; la, ca = front(dcode(a, b), df['hi'], df['lo'], df['glitch'], 0 if df['h_on_b'] else 1)
            lag_a += DIFF_LAG
        elif meta['cdec'][0]['chan'] == 'B': la, ca, lag_a = lb, cb, LOG_B_LAG + CAN_IN_LAG
    if not on_a: la, ca = [0] * len(la), []
    if not on_b: lb, cb = [0] * len(lb), []
    ev = {}
    for i in ca: ev.setdefault(n0 + i + lag_a, {})['a'] = la[i]
    for i in cb: ev.setdefault(n0 + i + LOG_B_LAG, {})['b'] = lb[i]
    # the levels as the log has them at a time t: line A's from lag_a before, B's from LOG_B_LAG before
    level = lambda t: (la[min(max(t - lag_a - n0, 0), len(la) - 1)], lb[min(max(t - LOG_B_LAG - n0, 0), len(lb) - 1)])
    return sorted(ev), level

def log_times(cap_reads, s):
    """the log's entries in order (oldest first) from the addressed reads and op E3's reply s (st3): (entries, times),
    or None when the reads miss some"""
    img, _ = image(cap_reads, K['OP_LOG_RD'])
    order = list(range(s['wp'], MEM)) + list(range(s['wp'])) if s['wrap'] else list(range(s['wp']))
    if any(x not in img for x in order): return None
    ent = [img[x] for x in order]
    times = [0] * len(ent); times[-1] = s['t']
    for k in range(len(ent) - 1, 0, -1): times[k - 1] = times[k] - (ent[k] & K['LOG_DT_MAX'])
    return ent, times

def log_check(meta, cap_reads, s3s, clk, a, b, n0, races, t_trig, tag='', cfg=None, cfg_before=None, restart_chg=False):
    """one capture's log against the truth: every entry (the start entry, changes, saturation entries) to the clock,
    the newest at E3's time, the entries after the trigger, the state; and every read of it the same. cfg: REG_LOG_CFG
    in this capture; cfg_before: before the write that restarted it (entry 0 has the lines as logged then, the next
    clock as the write set them); restart_chg: a line must change on the clock after entry 0 (the restart's)"""
    out = {}
    img, bad = image(cap_reads, K['OP_LOG_RD'])
    out['log reads' + tag] = (not bad, '%d words read, %d addresses read differently by two reads' % (len(img), len(bad)))
    if not s3s: return {'log' + tag: (False, 'no op E3 read')}
    s = st3(s3s[-1])
    if s['log'] != K['LS_HELD']: return {'log' + tag: (False, 'log state %d, not held (%d)' % (s['log'], K['LS_HELD']))}
    lt = log_times(cap_reads, s)
    if lt is None: return {'log' + tag: (False, 'the reads miss entries')}
    ent, times = lt
    dts = [e & K['LOG_DT_MAX'] for e in ent]
    lvs = [((e >> K['LOG_LINE_A']) & 1, (e >> K['LOG_LINE_B']) & 1) for e in ent]
    chg, level = log_truth(meta, a, b, n0, cfg)
    if cfg_before is not None and cfg_before != cfg and not s['wrap']:
        _, level_old = log_truth(meta, a, b, n0, cfg_before)
        t0, level_new = times[0], level
        level = lambda t: level_old(t) if t <= t0 else level_new(t)
        if level_old(t0) != level_new(t0 + 1): chg = sorted(set(chg) | {t0 + 1})
    if restart_chg and not s['wrap']:
        out['log restart on a change' + tag] = (times[0] + 1 in chg, 'a logged line changes on the clock after entry 0 '
                                                '(%d): %s' % (times[0], times[0] + 1 in chg))
    first = 0 if s['wrap'] else 1                       # entry 0 is the restart's (DT 0), unless the ring went round
    if not s['wrap']:
        ok0 = dts[0] == 0 and lvs[0] == level(times[0]) and all(d for d in dts[1:])
        out['log start' + tag] = (ok0, 'entry 0: DT %d, levels %s at %d (the lines: %s); no other DT 0' % (dts[0], lvs[0], times[0], level(times[0])))
    # the expected entries after the first one kept: the changes, and a saturation entry every LOG_DT_MAX clocks of quiet
    want, prev = [], times[first - 1] if first else times[0]
    for tc in [t for t in chg if t > prev and t <= times[-1]]:
        while tc - prev > K['LOG_DT_MAX']: prev += K['LOG_DT_MAX']; want.append((prev, level(prev), 'sat'))
        want.append((tc, level(tc), 'chg')); prev = tc
    while times[-1] - prev >= K['LOG_DT_MAX']: prev += K['LOG_DT_MAX']; want.append((prev, level(prev), 'sat'))
    got = list(zip(times[first:], lvs[first:]))
    raced = sum(1 for t, _, _ in want if any(abs(t - LOG_B_LAG - r) <= 2 for r in races))
    bad_i = next((i for i, (w, g) in enumerate(zip(want, got)) if (w[0], w[1]) != g), None)
    ok = bad_i is None and len(want) == len(got) and raced == 0
    det = '%d entries, %d changes and %d saturation entries as the lines (to the clock)' % (
        len(got), sum(1 for w in want if w[2] == 'chg'), sum(1 for w in want if w[2] == 'sat'))
    if bad_i is not None: det = 'entry %d: %s, truth %s' % (bad_i + first, got[bad_i], want[bad_i][:2])
    elif len(want) != len(got): det = '%d entries, the truth has %d' % (len(got), len(want))
    elif raced: det += '; %d at a stimulus edge on a clock edge' % raced
    out['log entries' + tag] = (ok, det)
    # after the trigger: the entries REG_LOG_POST asks for, or fewer ending in a saturation entry (the bus went quiet)
    if t_trig is None: return out                     # held by op 14: no entries after a trigger
    after = [k for k in range(len(times)) if times[k] > t_trig]
    n_post = meta['deep']['log_post']
    sat_end = after and dts[after[-1]] == K['LOG_DT_MAX'] and lvs[after[-1]] == (lvs[after[-1] - 1] if after[-1] else None)
    ok_p = (len(after) == n_post or (sat_end and len(after) <= n_post)) and (sat_end or not meta['deep'].get('idle'))
    out['log post' + tag] = (ok_p, '%d entries after the trigger (REG_LOG_POST: %d%s)' % (len(after), n_post,
                                    ', ended by a saturation entry' if sat_end else ''))
    return out

def sat_read_check(meta, cap_reads, s3s, a, b, n0):
    """deep_log_sat_borrow: every op E3 read while the log runs has the newest entry's time (ST3 LOG_T) to the clock: the
    entries are the restart's (the log's entry 0, checked by 'log start'), the line's changes (log_truth) and a
    saturation entry every LOG_DT_MAX clocks of quiet. Says which saturation entries after the last change were read
    and at which one all low LOG_DT_W bits changed (the borrow); fails if none did (the alignment missed)"""
    low = K['LOG_DT_MAX']                               # the low LOG_DT_W bits (LOG_DT_MAX = 2^LOG_DT_W - 1)
    clear = K['LOG_DT_MAX'] // 4                        # a read must be this far from an entry (gen_can: mid-way, SAT_READ_AT)
    held = [s for s in s3s if st3(s)['log'] == K['LS_HELD']]
    lt = log_times(cap_reads, st3(held[-1])) if held else None
    if lt is None: return {'log sat reads': (False, 'no held log to take entry 0 from')}
    chg, _ = log_truth(meta, a, b, n0)
    runs = [(s['ts'], st3(s)) for s in s3s if st3(s)['log'] == K['LS_RUN']]
    if not runs: return {'log sat reads': (False, 'no op E3 read while the log runs')}
    ent, sat, prev = [lt[1][0]], set(), lt[1][0]       # the entries in time order, from entry 0 (as log_check's want)
    for tc in [t for t in chg if t > prev]:
        while tc - prev > K['LOG_DT_MAX']: prev += K['LOG_DT_MAX']; ent.append(prev); sat.add(prev)
        ent.append(tc); prev = tc
    while max(ts for ts, _ in runs) - prev >= K['LOG_DT_MAX']: prev += K['LOG_DT_MAX']; ent.append(prev); sat.add(prev)
    last_chg = max([t for t in ent if t not in sat])
    bad, reads, borrow = [], [], None
    for ts, s in runs:
        e = max(t for t in ent if t <= ts)
        near = min(abs(t - ts) for t in ent)
        k = (e - last_chg) // K['LOG_DT_MAX'] if e in sat and e > last_chg else 0
        reads.append(k)
        if near < clear: bad.append('read at %d is %d clocks from an entry' % (ts, near))
        elif s['t'] != e: bad.append('read at %d: %#x, the newest entry %#x (bits %#x differ)' % (ts, s['t'], e, s['t'] ^ e))
        p = ent[ent.index(e) - 1]
        if k and borrow is None and (e ^ p) & low == low: borrow = (k, p, e)
    ok = not bad and borrow is not None
    det = '%d reads while the log runs, each the newest entry (to the clock); saturation entries %s after the last change ' \
          '(at %d, low %d bits %d)' % (len(runs), [k for k in reads if k], last_chg, K['LOG_DT_W'], last_chg & low)
    det += ('; all low %d bits change at saturation entry %d (%#x -> %#x)' % (K['LOG_DT_W'], borrow[0], borrow[1], borrow[2])
            if borrow else '; NO read follows a saturation entry that changes all low %d bits (the alignment missed)' % K['LOG_DT_W'])
    if bad: det = '; '.join(bad[:4]) + ' -- ' + det
    return {'log sat reads': (ok, det)}

# ---------------------------------------------------------------- the edge windows
def frame_end_ps(meta, i):
    """where the decoder ends a frame: the start of its error's bit, or of its last EOF bit"""
    tr = meta['truth'][i]
    return tr['t_err_ps'] if 't_err_ps' in tr else tr['t_ev_ps'] - 1e12 / meta['cdec'][0]['rate']

def decoder_line(meta, a, b):
    """the CAN decoder's level as its front end makes it: the changes' code samples, and the lag (to WIN_LAG) the
    differential level adds (its DCODE register)"""
    dp = meta['deep']
    if dp.get('diff'):
        df = dp['diff']
        return front(dcode(a, b), df['hi'], df['lo'], df['glitch'], 0 if df['h_on_b'] else 1)[1], DIFF_LAG
    th = dp.get('th', {}).get('b', (K['RST_TH_HI'], K['RST_TH_LO']))
    return front(b, th[0], th[1], dp['glitch'][1], 0)[1], 0

def frame_edges(meta, a, b, n0, i_frame, clk):
    """the CAN decoder line's edges in a frame: [the clock of each edge as the windows give it] from the frame's SOF
    edge (edge 0) to its end"""
    cb, extra = decoder_line(meta, a, b)
    s0, _ = clk.edge_after(meta['truth'][i_frame]['t_ps']); s1, _ = clk.edge_after(frame_end_ps(meta, i_frame))
    return [n0 + i + WIN_LAG + extra for i in cb if s0 - 1 <= n0 + i <= s1 + FE_LAG]

def win_check(meta, cap_reads, s3s, clk, a, b, n0, i_frame):
    """the windows of the held frame: which slots hold them (E3), each window's samples (converter A: the timestamp,
    so the window is WIN_LD consecutive clocks, placed as the contract says; converter B: the line's codes then), its
    edge's number and time against the line's edges"""
    out = {}
    img, bad = image(cap_reads, K['OP_WIN_RD'])
    out['win reads'] = (not bad and len(img) == MEM, '%d words read, %d differently by two reads' % (len(img), len(bad)))
    s = st3(s3s[-1]); w = meta['deep']['win']
    if not s['winheld']: return {'win': (False, 'the windows did not hold')}
    wrap = w.get('wrap', False); post = w.get('post', K['RST_WIN_POST']); first = w.get('first', 0)
    if s['full']: slots = [(s['slot'] + 1 + k) % SLOTS for k in range(SLOTS - 1)] if wrap else list(range(SLOTS))
    else: slots = list(range(s['slot']))
    edges = frame_edges(meta, a, b, n0, i_frame, clk)
    nums, bad_s, bad_t, bad_detail = [], 0, [], []
    for sl in slots:
        base = sl * SLOT_W
        te = (img[base + LD + K['WIN_I_THI']] << 16) | img[base + LD + K['WIN_I_TLO']]
        ew = img[base + LD + K['WIN_I_EDGE']]
        num, seam = ew >> K['WIN_EDGE_NUM'], ew & ((1 << K['WIN_SW']) - 1)
        nums.append(num)
        for k in range(LD):
            v = img[base + (seam + k) % LD]
            nk = te - 1 - (LD - 1 - post) + k             # the code sample's clock edge (sample k: see can_pkg)
            if (v >> 8) != a[nk - n0] or (v & 0xFF) != b[nk - n0]:
                bad_s += 1
                if len(bad_detail) < 4: bad_detail.append((sl, k, v >> 8, a[nk - n0], v & 0xFF, b[nk - n0]))
        if num >= len(edges) or edges[num] != te: bad_t.append((sl, num, te, edges[num] if num < len(edges) else None))
    out['win samples'] = (bad_s == 0 and bool(slots), '%d windows of %d samples: %d samples off (A: the clock, B: the line)%s' % (
        len(slots), LD, bad_s, '; (slot, k, A, want, B, want) %s' % bad_detail if bad_detail else ''))
    out['win edges'] = (not bad_t, '%d edges at their time%s' % (len(slots) - len(bad_t),
                                                                         '; off: %s' % bad_t[:3] if bad_t else ''))
    # which edges: the first ones from REG_WIN_FIRST, every one (the bus's edges are a bit apart, a window takes
    # WIN_LD + a few clocks), or with WIN_WRAP the newest before the frame's end
    if wrap: want = list(range(max(0, len(edges) - len(slots)), len(edges)))
    else: want = list(range(first, min(first + SLOTS, len(edges))))
    out['win which'] = (nums == want, 'edges %s, the frame has %d (want %s)' % (nums, len(edges), want))
    return out

# ---------------------------------------------------------------- the plain waveform by address
def wave_check(meta, cap_reads, clk, t_ref_n):
    """op 17's pairs: the seam (bytes 1-2, as op 13's), converter A the timestamp all round the ring at the waveform's
    rate, the trigger at REG_WAVE_PRE samples (the CAN match's lag, as compare.py's wave cases)"""
    img, bad = image(cap_reads, K['OP_WAVE_RDA'])
    rr = [r for r in cap_reads if r['op'] == K['OP_WAVE_RDA']]
    if not rr: return {}
    h = rr[0]['hdr']; held = bool(h[0] & K['SEAM_VALID']); seam = ((h[0] & 3) << 8) | h[1]
    sh = meta['deep']['sh']; pre = meta['deep']['pre']
    if meta.get('ts_on_a') != 0:                       # converter A is a line here: the read whole, held
        return {'wave by address': (held and len(img) == MEM and not bad, 'held %s, seam %d, %d pairs' % (held, seam, len(img)))}
    ring = [img[(seam + k) % MEM] >> 8 for k in range(MEM)]
    step = all((ring[k + 1] - ring[k]) % 256 == ((1 << sh) & 0xFF) for k in range(MEM - 1))
    return {'wave by address': (held and step and not bad, 'held %s, seam %d, A %s round the ring' % (
        held, seam, 'one tick apart' if step else 'NOT one tick apart'))}

# ---------------------------------------------------------------- the case
def deep(meta, recs, path, stim):
    """every check of a CAN core case"""
    dp = meta['deep']; d = parse(path); out = {}
    if not d['tclk']: return {'deep': (False, 'no tclk line (tb_bench)')}
    clk = Clock(d['tclk'])
    n0, _ = clk.edge_after(0)
    n1, _ = clk.edge_after(sum(s[1] for s in stim if s[0] in (3, 4)))
    a, b, races = sampled(meta, stim, clk, n0, n1)
    if dp.get('big_cm') and dp.get('diff'):             # the case makes the one-clock spikes its glitch filter must hide
        df = dp['diff']; dc = dcode(a, b); inv = 0 if df['h_on_b'] else 1
        n_g = len(front(dc, df['hi'], df['lo'], df['glitch'], inv)[1]); n_0 = len(front(dc, df['hi'], df['lo'], 0, inv)[1])
        out['diff spikes'] = (n_0 > n_g, '%d crossings of the difference without the glitch filter, %d with it (%d)' % (n_0, n_g, df['glitch']))
    caps = split_captures(d, dp.get('restarts', ()))
    holds = dp.get('holds') or [dp['match']]
    park = []                                           # restarts inside the held frame: (capture, clocks to its trigger)
    for ci, (reads, s3s, t_start) in enumerate(caps):
        if not reads and not s3s: continue
        tag = '' if ci == 0 else ' %d' % ci
        if dp.get('wave_off'): out.update(wave_off_check(d, s3s))
        if ci > 0 and dp.get('rearm_e3', True):         # right after op 18 or a restarting write: everything runs again
            st = st3(s3s[0])
            out['rearm' + tag] = (st['log'] == K['LS_RUN'] and not st['winheld'] and not st['wheld'],
                                  'after op 18: log state %d, windows held %d, wave held %d' % (st['log'], st['winheld'], st['wheld']))
        if ci in dp.get('no_win', ()):                  # the restart came inside the held frame: it gets no windows
            st = st3(s3s[-1])
            out['win none' + tag] = (st['winheld'] and st['slot'] == 0 and not st['full'],
                                     'windows held %d, slot %d, FULL %d (want held, slot 0, not FULL)' % (st['winheld'], st['slot'], st['full']))
        if not reads: continue
        i_m = holds[min(ci, len(holds) - 1)]
        t_trig = clk.edge_after(frame_end_ps(meta, i_m))[0] if i_m is not None else None
        cfg = log_cfg_at(dp, d, t_start + 1)
        if cfg & ((1 << K['LOG_ON_A']) | (1 << K['LOG_ON_B'])):
            out.update(log_check(meta, reads, s3s, clk, a, b, n0, races, t_trig, tag, cfg=cfg,
                                 cfg_before=log_cfg_at(dp, d, t_start) if ci > 0 else None,
                                 restart_chg=ci > 0 and dp.get('restart_on_change', False)))
        if dp.get('sat_reads') and ci == 0:
            out.update(sat_read_check(meta, reads, s3s, a, b, n0))
        if dp.get('win') and any(r['op'] == K['OP_WIN_RD'] for r in reads):
            out.update({k + tag: v for k, v in win_check(meta, reads, s3s, clk, a, b, n0, i_m).items()})
        out.update({k + tag: v for k, v in wave_check(meta, reads, clk, t_trig).items()})
        if ci in dp.get('no_win', ()) and t_trig is not None:
            park.append((ci, restart_to_trigger(meta, reads, s3s, t_trig)))
        if len(s3s) >= 2:                               # the reads changed nothing: E3 the same before and after
            out['e3 still' + tag] = (s3s[-2]['b'] == s3s[-1]['b'], 'op E3 before the reads %s, after %s' % (s3s[-2]['b'][1:], s3s[-1]['b'][1:]))
    if park:                                            # the case tests what it says: a hold came while the windows were
        ok = any(dt is not None and 0 < dt < K['DEEP_PARK_CLKS'] for _, dt in park)   # still parked after a restart
        out['win restart in park'] = (ok, 'restart to trigger sample (clocks), by capture: %s; one within DEEP_PARK_CLKS (%d)' % (
            park, K['DEEP_PARK_CLKS']))
    return out

def restart_to_trigger(meta, reads, s3s, t_trig):
    """clocks from a capture's restart (its log's entry 0) to its trigger sample (the waveform read by address, converter A
    the timestamp: the sample PRE from the seam, its clock the one near the decoder's lag), or None"""
    from compare import WAVE_TRIG_LAG_CLKS             # (compare imports this module)
    lt = log_times(reads, st3(s3s[-1]))
    rr = [r for r in reads if r['op'] == K['OP_WAVE_RDA']]
    img, _ = image(reads, K['OP_WAVE_RDA'])
    if lt is None or not rr or len(img) != MEM or meta['deep']['sh'] != 0: return None
    h = rr[0]['hdr']; seam = ((h[0] & 3) << 8) | h[1]
    a_trig = img[(seam + meta['deep']['pre']) % MEM] >> 8
    est = t_trig + WAVE_TRIG_LAG_CLKS['can_match']
    n = est - ((est - a_trig) % 256)                    # converter A: the clock's low 8 bits; the one nearest the estimate
    if est - n > 128: n += 256
    return n - lt[1][0]

def wave_off_check(d, s3s):
    """EN_WAVE turned off (REG_EN without it) while the capture runs: every E3 after that write has the log off, at the
    same newest entry and time (nothing written after it)"""
    t_off = min((ts for ts, a, v in d['wr'] if a == K['REG_EN'] and not (v >> K['EN_WAVE']) & 1), default=None)
    after = [st3(s) for s in s3s if t_off is not None and s['ts'] > t_off]
    ok = len(after) >= 2 and all(s['log'] == K['LS_OFF'] and (s['wp'], s['t']) == (after[0]['wp'], after[0]['t']) for s in after)
    return {'log wave off': (ok, 'E3 after EN_WAVE off: %s' % [(s['log'], s['wp'], s['t']) for s in after])}
