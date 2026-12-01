#!/usr/bin/env python3
"""Bench cases of the CAN core (rtl/files_can.f; gen.py imports them): its deep capture (level log, edge
windows), its differential front end, its addressed reads and re-arm, and its identity (every case reads it).

The signal can be analog here: a converter's code over time, with edges that ramp, overshoot and settle, a common-mode
step on both CAN wires, and the two converters seeing the bus WIN_SKEW_PS apart (adc_in drives them in antiphase).
Stimulus kinds beyond gen.py's (tb_bench.sv queues them like op 13): 7 op E3, 8 an addressed read (op, address, words),
9 op 18. compare_can.py checks the results; the truth of a level is worked out there from the codes at each clock edge
(the front end's model, as the core's bus_front), so a log entry and a window's edge are checked to the clock."""
import random
from pkg import K

CLK_PS = 1e12 / K['CLK_HZ']
DEEP_SH = 6                      # REG_WAVE_SH of the deep cases: 512 ns a sample, the whole frame in the plain trace
DEEP_PRE = 252                   # REG_WAVE_PRE: 1008 samples before the trigger (bus_pkg)
LOG_ON_BOTH = (1 << K['LOG_ON_A']) | (1 << K['LOG_ON_B'])
WIN_SKEW_PS = 4000               # converter B samples half a clock after converter A (adc_in: antiphase clocks)
# CAN levels measured on a unit (fpga/bus/README.md): recessive ~185 on both wires, dominant CAN-H ~198..201, CAN-L
# ~150; both wires step up ~11 codes after the ACK slot (the acknowledging node's transceiver)
CAN_REC, CAN_H_DOM, CAN_L_DOM, CAN_CM_STEP = 185, 198, 150, 11
# ... and with a node unpowered: both wires' recessive level down to ~161 together, the dominant levels as before
# (CAN-H ~195, CAN-L ~151): single-wire thresholds set on the healthy bus read CAN-L as dominant for good
CAN_REC_LOW, CAN_H_DOM_LOW, CAN_L_DOM_LOW = 161, 195, 151
TH_H_HI, TH_H_LO = 193, 190      # CAN-H alone: the thresholds the unit used (dominant >= 193, recessive < 190)
TH_L_HI, TH_L_LO = 170, 166      # CAN-L alone: between 150 and 185 (bus_pkg: a level goes 1 at >= HI, 0 at < LO)
DIFF_GLITCH = 2                  # the differential level's glitch filter: a one-clock spike of the difference is ignored
BIG_CM_STEP = 40                 # a common-mode step larger than the threshold's distance from DIFF_MID (2 x 15 codes):
                                 # the one clock where only converter A has it is a dominant-looking spike
# an edge on a wire: RAMP_STEPS steps of RAMP_STEP_PS from the old code to the new, then an overshoot of OVS_CODES
# (and half of it the other way) for a step each, then the new code: some 40 ns, as a bus with a little ringing
RAMP_STEPS, RAMP_STEP_PS, OVS_CODES = 4, 6_000, 4
ANALOG_T_TOL_CLKS = 4            # a record's SOF time on a ramped edge: the threshold is crossed up to a ramp later
DIFF_T_LATE_CLKS = K['CAN_DIFF_LAT_CLKS'] + 1   # ... and the difference's register, its threshold a step into the ramp
START_PHASE_PS = 1000           # the signal starts this long after a clock edge: with edges a whole number of clocks
                                 # apart, or RAMP_STEP_PS and WIN_SKEW_PS off that, none falls on a clock edge
READ_CHUNK_MIN, READ_CHUNK_MAX = 40, 300  # addressed reads of random sizes (words): ~1 KB a read at most, as the firmware
READ_GAP_PS = 30_000_000         # ops after the capture holds start this long apart
READ_WORD_PS = 600_000           # an addressed read takes 32 SPI clocks of 16 ns a word (512 ns), with room
READ_SLACK_PS = 10_000_000       # ... and the next starts this long after (FIFO reads go between)
MEM_WORDS = 1 << K['MEM_AW']
OP_STATUS3, OP_ADDR, OP_ARM = 7, 8, 9    # stimulus kinds (tb_bench)
R = random.Random()              # gen.py's own (cases() takes it), seeded by each case's name: the same reads whichever cases run

# ---------------------------------------------------------------- analog lines
def shaped(levels, rec, dom, shape=True):
    """a wire's codes over time from its logical levels [(t, lvl)] (lvl 1 = recessive): [(t, code)], an edge ramped"""
    out = [(0, rec if levels[0][1] else dom)]
    for t, v in levels[1:]:
        old, new = (dom, rec) if v else (rec, dom)
        if not shape: out.append((t, new)); continue
        s = 1 if new > old else -1
        for i in range(1, RAMP_STEPS + 1): out.append((t + (i - 1) * RAMP_STEP_PS, round(old + (new - old) * i / RAMP_STEPS)))
        out += [(t + RAMP_STEPS * RAMP_STEP_PS, new + s * OVS_CODES), (t + (RAMP_STEPS + 1) * RAMP_STEP_PS, new - s * (OVS_CODES // 2)),
                (t + (RAMP_STEPS + 2) * RAMP_STEP_PS, new)]
    return out

def add_cm(codes, cm, skew=0):
    """codes [(t, code)] plus common-mode offsets cm [(t0, t1, delta)], everything delayed by skew ps"""
    pts = sorted({t for t, _ in codes} | {t for a, b, _ in cm for t in (a, b)})
    out, i, cur = [], 0, codes[0][1]
    for t in pts:
        while i < len(codes) and codes[i][0] <= t: cur = codes[i][1]; i += 1
        d = sum(dl for a, b, dl in cm if a <= t < b)
        v = max(0, min(255, cur + d))
        if not out or out[-1][1] != v: out.append((t + skew, v))
    return out

def merge_codes(a, b, end_ps):
    """two inputs' codes [(t, code)] as stimulus lines (gen.py kind 3: the codes of both at every change of either)"""
    evs = sorted([(t, 0, v) for t, v in a] + [(t, 1, v) for t, v in b])
    out, ca, cb, tprev, i = [], a[0][1], b[0][1], 0, 0
    while i < len(evs):
        t = round(evs[i][0])
        while i < len(evs) and round(evs[i][0]) == t:
            if evs[i][1] == 0: ca = evs[i][2]
            else: cb = evs[i][2]
            i += 1
        out.append((3, t - tprev, ca, cb)); tprev = t
    out.append((4, max(round(end_ps) - tprev, 0), 0, 0))
    return out

def with_ops(c, ops):
    """ops: (t_ps from the start, kind, x, y, z) merged into c's stimulus (gen.with_ops, with a fifth field)"""
    t, ev = 0, []
    for s in c['stim']:
        if s[0] in (3, 4): t += s[1]
        ev.append((t, 0, s))
    end = t
    for top_, k, x, y, z in ops:
        assert top_ < end, (c['name'], 'an op after the signal ends')
        ev.append((top_, 1, (k, x, y, z)))
    ev.sort(key=lambda e: (e[0], e[1]))
    out, tprev, last_ab = [], 0, None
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

def frame_bits(g, fr):
    """a frame's stuffed bits SOF .. CRC (as can_case sends it)"""
    raw = g.can_bits(fr['id'], fr.get('ext', False), fr.get('rtr', False), fr['dlc'], fr.get('data', []))
    return g.stuff(raw + [(g.crc15(raw) >> i) & 1 for i in range(14, -1, -1)])

def ack_end_ps(g, tr, fr, bt):
    """the end of a good frame's ACK delimiter (its EOF's start): SOF + stuffed bits + CRC delimiter, ACK, delimiter"""
    return tr['t_ps'] + (len(frame_bits(g, fr)) + 3) * bt

# ---------------------------------------------------------------- registers
def reg(name, v): return (1, K[name], v & 0xFF, 0)

def deep_regs(c, trig='WTRIG_CAN_MATCH', log_cfg=LOG_ON_BOTH, log_post=None, win=None, sh=DEEP_SH, pre=DEEP_PRE):
    """the deep capture's registers before REG_EN (which gains EN_WAVE): the trigger, the waveform's rate and position,
    the log (REG_LOG_CFG, REG_LOG_POST), the windows (None: off; else dict(wrap, post, first))"""
    en = next(v for k, r, v, _ in c['regs'] if r == K['REG_EN']) | (1 << K['EN_WAVE'])
    regs = [x for x in c['regs'] if x[1] != K['REG_EN']]
    regs += [reg('REG_WAVE_TRIG', 1 << K[trig]), reg('REG_WAVE_SH', sh), reg('REG_WAVE_PRE', pre), reg('REG_LOG_CFG', log_cfg)]
    if log_post is not None: regs.append(reg('REG_LOG_POST', log_post))
    if win is not None:
        regs += [reg('REG_WIN_CFG', (1 << K['WIN_ON']) | (int(win.get('wrap', False)) << K['WIN_WRAP'])),
                 reg('REG_WIN_POST', win.get('post', K['RST_WIN_POST'])), reg('REG_WIN_FIRST', win.get('first', 0))]
    c['regs'] = regs + [reg('REG_EN', en)]
    c['start_phase_ps'] = START_PHASE_PS
    c['deep'] = dict(sh=sh, pre=pre << K['WAVE_PRE_STEP_SH'], log_cfg=log_cfg,
                     log_post=(K['RST_LOG_POST'] if log_post is None else log_post) << K['LOG_POST_STEP_SH'],
                     win=win, glitch=[0, 0], diff=None)
    return c

def read_all(t0, op, words=MEM_WORDS, sizes=None, whole=False):
    """addressed reads covering a whole memory from a random address, in chunks of random sizes (whole: one read from
    address 0): [(t, kind, ...)]"""
    if whole: return [(t0, OP_ADDR, K[op], 0, words)], t0 + words * READ_WORD_PS + READ_SLACK_PS
    a = R.randrange(words); left = words; ops = []; t = t0
    while left > 0:
        n = min(left, sizes.pop(0) if sizes else R.randint(READ_CHUNK_MIN, READ_CHUNK_MAX))
        ops.append((t, OP_ADDR, K[op], a, n)); a = (a + n) % words; left -= n; t += n * READ_WORD_PS + READ_SLACK_PS
    return ops, t

def readout(t0, log=True, win=False, wave=False, again=False, whole=False):
    """after the capture holds: op E3, then every memory the case checks, in chunks (and the log a second time, to
    see that reads change nothing), then op E3 again"""
    ops = [(t0, OP_STATUS3, 0, 0, 0)]; t = t0 + READ_GAP_PS
    for on, op in ((log, 'OP_LOG_RD'), (win, 'OP_WIN_RD'), (wave, 'OP_WAVE_RDA')):
        if on: o, t = read_all(t, op, whole=whole); ops += o
    if again and log: o, t = read_all(t, 'OP_LOG_RD'); ops += o
    ops.append((t, OP_STATUS3, 0, 0, 0))
    return ops, t + READ_GAP_PS

def stretch(c, t_end):
    """the signal made to last until t_end (ps from the start): the idle tail lengthened"""
    total = sum(s[1] for s in c['stim'] if s[0] in (3, 4))
    if t_end > total - 1e6: c['stim'][-1] = (4, c['stim'][-1][1] + round(t_end - total + 2e6), 0, 0)
    return c

# ---------------------------------------------------------------- the cases
def log_match(g):
    """the level log of both lines, to the clock: CAN on converter B (clean edges), converter A a square of its own whose
    edges fall between B's and once on the same clock as one of B's; six frames, the fourth matched (WTRIG_CAN_MATCH);
    the log keeps 32 entries after it (the next frames' edges), then holds. Read in chunks of random sizes from a random
    address, twice; E3 before and after"""
    frames = [g.fr(0x100 + i, 8) for i in range(6)]
    c = g.can_case('deep_log_match', 500000, frames, chan='B', match=g.match_filter(id=0x103, idm=g.MW_ID_STD))
    (la, lb), end = g.stim_lines(c['stim'])
    # converter A: a square whose half period is 3.3 bits, from the second frame's SOF, one edge put on a B edge
    bt = 1e12 / 500000; t0 = c['truth'][1]['t_ps']; a = [(0, 1)]; v = 1; t = t0 + 0.37 * bt
    while t < c['truth'][-1]['t_ev_ps']: v ^= 1; a.append((round(t), v)); t += 3.3 * bt
    shared = next(te for te, _ in lb if te > t0 + 20 * bt)
    t_m = c['truth'][3]['t_ev_ps']                     # the match: no A edge near it (where it is taken, against the
                                                        # entries after it, depends on the decoder's sample point)
    a = [e for e in a if abs(e[0] - t_m) > 3 * bt]
    a = sorted([e for e in a if abs(e[0] - shared) > 2 * bt] + [(shared, 1 - next(x for tt, x in reversed(a) if tt < shared))])
    a = [a[0]] + [e for i, e in enumerate(a[1:], 1) if e[1] != a[i - 1][1]]
    codes = lambda ln: [(t, g.HI if x else g.LO) for t, x in ln]
    c['stim'] = merge_codes(codes(a), codes(lb), end)
    deep_regs(c)
    ops, t = readout(c['truth'][-1]['t_ev_ps'] + READ_GAP_PS, again=True)
    c['deep'].update(match=3, shared_ps=shared)
    return with_ops(stretch(c, t), ops)

def log_idle(g):
    """the matched frame is the last: the bus stays quiet, so the log has no 32 entries to keep after it; it holds at
    its first saturation entry (LOG_DT_MAX clocks of quiet), with fewer"""
    c = g.can_case('deep_log_idle', 500000, [g.fr(0x200 + i, 8) for i in range(4)], chan='B',
                   match=g.match_filter(id=0x203, idm=g.MW_ID_STD))
    deep_regs(c, log_cfg=1 << K['LOG_ON_B'])
    t_hold = c['truth'][-1]['t_ev_ps'] + 2 * K['LOG_DT_MAX'] * CLK_PS
    ops, t = readout(t_hold + READ_GAP_PS)
    c['deep'].update(match=3, idle=True)
    return with_ops(stretch(c, t), ops)

def log_line_off(g):
    """converter A toggles (a line nobody uses, hovering at its threshold) but REG_LOG_CFG has it off: it reads 0 and
    makes no entries; B's changes are all there"""
    c = g.can_case('deep_log_line_off', 500000, [g.fr(0x300 + i, 4) for i in range(4)], chan='B',
                   match=g.match_filter(id=0x302, idm=g.MW_ID_STD))
    (la, lb), end = g.stim_lines(c['stim'])
    a, t, v = [(0, 1)], c['truth'][0]['t_ps'] - 5e6, 1
    while t < end - 5e6: v ^= 1; a.append((round(t), v)); t += R.uniform(0.2e6, 3e6)
    codes = lambda ln: [(t, g.HI if x else g.LO) for t, x in ln]
    c['stim'] = merge_codes(codes(a), codes(lb), end)
    deep_regs(c, log_cfg=1 << K['LOG_ON_B'])
    ops, t = readout(c['truth'][-1]['t_ev_ps'] + READ_GAP_PS)
    c['deep'].update(match=2)
    return with_ops(stretch(c, t), ops)

def win_case(g, name, frames, match, win, i_match, log_b=True):
    """edge windows on converter B's CAN line with shaped edges; converter A carries the core's timestamp (tb_bench
    +ts_on_a=0), so every sample in a window names its own clock; the plain waveform and the log (B) are read too"""
    c = g.can_case(name, 500000, frames, chan='B', match=match)
    (la, lb), end = g.stim_lines(c['stim'])
    c['stim'] = merge_codes([(0, g.HI)], shaped(lb, g.HI, g.LO), end)
    deep_regs(c, log_cfg=(1 << K['LOG_ON_B']) if log_b else 0, win=win)
    c['t_tol_clks'] = ANALOG_T_TOL_CLKS
    c['ts_on_a'] = 0                                    # tb_bench: converter A carries the timestamp >> 0
    ops, t = readout(c['truth'][-1]['t_ev_ps'] + READ_GAP_PS, log=log_b, win=True, wave=True)
    c['deep'].update(match=i_match, ts_on_a=True)
    return with_ops(stretch(c, t), ops)

def cm_frames(g, name, frames, ifs_bits, big_cm=False, rec=CAN_REC, h_dom=CAN_H_DOM, l_dom=CAN_L_DOM, match=None):
    """CAN-H on converter A, CAN-L on B, from one frame list: shaped edges, the measured common-mode step on both wires
    from each frame's EOF to the end of its intermission, converter B a half clock behind A; with big_cm, common-mode
    pulses of BIG_CM_STEP between frames at several phases against the clock"""
    c = g.can_case(name, 500000, frames, chan='B', ifs_bits=ifs_bits, match=match)
    (la, lb), end = g.stim_lines(c['stim'])
    bt = 1e12 / 500000
    cm = [(ack_end_ps(g, tr, fr, bt), tr['t_ev_ps'] + K['CAN_IFS_BITS'] * bt, CAN_CM_STEP) for tr, fr in zip(c['truth'], frames)]
    if big_cm:
        for i, tr in enumerate(c['truth'][1:]):
            t = tr['t_ps'] - 6 * bt + i * 1001
            cm.append((t, t + 1.5 * bt, BIG_CM_STEP))
    h = add_cm(shaped(lb, rec, h_dom), cm)
    l = add_cm(shaped(lb, rec, l_dom), cm, skew=WIN_SKEW_PS)
    c['stim'] = merge_codes(h, l, end)
    return c

def diff_cm(g, name='deep_diff_cm', **lv):
    """the differential front end: CAN-H on A, CAN-L on B, the common-mode step after the ACK slot as measured, and
    larger common-mode pulses between frames: every frame decodes clean (where CAN-H alone fails: deep_h_only_cm), and
    the log of the decoder's level (LOG_A_IS_CAN) has exactly the frames' edges"""
    frames = [g.fr(0x400 + i, 8) for i in range(5)]
    c = cm_frames(g, name, frames, ifs_bits=3, big_cm=True, **lv)
    regs = [x for x in c['regs'] if x[1] not in (K['REG_CAN_CFG'], K['REG_FE_INV'], K['REG_EN'])]
    regs += [reg('REG_TH_HI_A', TH_H_HI), reg('REG_TH_LO_A', TH_H_LO), reg('REG_TH_HI_B', TH_L_HI), reg('REG_TH_LO_B', TH_L_LO),
             reg('REG_DTH_HI', K['RST_DTH_HI']), reg('REG_DTH_LO', K['RST_DTH_LO']),
             reg('REG_DIFF_CFG', (1 << K['DIFF_ON']) | (DIFF_GLITCH << K['DIFF_GLITCH'])), reg('REG_EN', 1 << K['EN_CAN'])]
    c['regs'] = regs
    c['rtl_only'] = True                                # the C decoder reads one line at a fixed threshold
    c.update(t_late_clks=DIFF_T_LATE_CLKS, t_tol_clks=ANALOG_T_TOL_CLKS)
    deep_regs(c, log_cfg=LOG_ON_BOTH | (1 << K['LOG_A_IS_CAN']))
    c['deep'].update(match=None, big_cm=True, diff=dict(h_on_b=False, hi=K['RST_DTH_HI'], lo=K['RST_DTH_LO'], glitch=DIFF_GLITCH),
                     th=dict(a=(TH_H_HI, TH_H_LO), b=(TH_L_HI, TH_L_LO)), inv=[0, 0])
    c['regs'] = [x for x in c['regs'] if x[1] != K['REG_WAVE_TRIG']] + []
    ops = [(c['truth'][-1]['t_ev_ps'] + READ_GAP_PS, 6, 0, 0, 0)]   # op 14: hold the capture, then read the log
    o, t = readout(ops[0][0] + 2 * READ_GAP_PS)
    return with_ops(stretch(c, t), ops + o)

def h_only_cm(g):
    """the same bus read on CAN-H alone at the unit's thresholds (190/193): the step after the ACK slot reads as a
    dominant EOF, a form error in every frame, as the unit showed (deep_diff_cm decodes the same line clean)"""
    frames = [g.fr(0x400 + i, 8) for i in range(5)]
    c = cm_frames(g, 'deep_h_only_cm', frames, ifs_bits=g.K['CAN_IDLE_BITS'] + 5)
    regs = [x for x in c['regs'] if x[1] not in (K['REG_CAN_CFG'], K['REG_FE_INV'], K['REG_EN'])]
    c['regs'] = regs + [reg('REG_TH_HI_A', TH_H_HI), reg('REG_TH_LO_A', TH_H_LO), reg('REG_CAN_CFG', 0), reg('REG_FE_INV', 1),
                        reg('REG_EN', 1 << K['EN_CAN'])]
    c['rtl_only'] = True
    c.update(t_late_clks=0, t_tol_clks=ANALOG_T_TOL_CLKS)
    for tr in c['truth']:                               # a dominant first EOF bit: a form error there, the frame whole
        tr.update(form=1, field=K['CF_EOF'])
    return c

def chunks(g):
    """addressed reads of random sizes while a full bus runs (frames back to back, the FIFO read every 2 us + up to
    4 us, as the dense cases): every word of every read is the memory's (the log twice, the windows), no FIFO word is
    lost; op 18 then re-arms: E3 shows it running, and the next match holds a new capture"""
    frames = [g.rframe(dlc=8) for _ in range(30)]
    frames[5] = g.fr(0x5A5, 8); frames[27] = g.fr(0x5A5, 8)
    c = g.can_case('deep_chunks', 500000, frames, chan='B', match=g.match_filter(id=0x5A5, idm=g.MW_ID_STD))
    deep_regs(c, win=dict(post=K['RST_WIN_POST']))
    c.update(rtl_only=True, seeds=[1, 2], reads=dict(us=g.DENSE_READ_US, jit_ns=g.DENSE_JIT_NS, max=0, split=False, min_reads=1))
    t5 = c['truth'][5]['t_ev_ps']
    t_held = c['truth'][7]['t_ev_ps']                  # the log's 32 entries after the match: frame 6's edges
    ops = [(t_held, OP_STATUS3, 0, 0, 0)]
    o, t = read_all(t_held + READ_SLACK_PS, 'OP_LOG_RD', sizes=[R.randint(5, 40) for _ in range(60)]); ops += o
    o, t = read_all(t, 'OP_LOG_RD'); ops += o
    o, t = read_all(t, 'OP_WIN_RD'); ops += o
    ops += [(t, OP_STATUS3, 0, 0, 0), (t + 1e6, OP_ARM, 0, 0, 0), (t + 3e6, OP_STATUS3, 0, 0, 0)]
    t11 = c['truth'][27]['t_ev_ps']
    assert t + 3e6 < c['truth'][27]['t_ps'], ('deep_chunks', 'the reads of the first capture run into the second match')
    o, t2 = readout(max(t + 10e6, c['truth'][-1]['t_ev_ps']), log=True, win=False)   # the log's 32 more: 2 frames
    c['deep'].update(match=5, holds=[5, 27], chunks=True)
    return with_ops(stretch(c, t2), ops + o)

def rearm_writes(g):
    """a held capture restarts on a write of its registers (can_pkg, the capture): REG_LOG_POST written (with its own
    value) after the first capture is read, then REG_WAVE_TRIG after the second; E3 right after each shows everything
    running, and the next match holds a new capture, checked whole"""
    frames = [g.fr(0x600 + (i % 3), 8) if i not in (3, 15, 27) else g.fr(0x6A6, 8) for i in range(30)]
    c = g.can_case('deep_rearm_writes', 500000, frames, chan='B', match=g.match_filter(id=0x6A6, idm=g.MW_ID_STD))
    deep_regs(c, win=dict(post=K['RST_WIN_POST']))
    ops, holds = [], [3]
    t = c['truth'][5]['t_ev_ps']                       # the log's 32 entries after frame 3's match are in
    arm_ps = (DEEP_PRE << K['WAVE_PRE_STEP_SH']) * (1 << DEEP_SH) * CLK_PS   # the waveform arms PRE samples after a restart
    for i_next, (name, val) in zip((15, 27), (('REG_LOG_POST', K['RST_LOG_POST']), ('REG_WAVE_TRIG', 1 << K['WTRIG_CAN_MATCH']))):
        o, t = readout(t, log=True, win=True); ops += o
        assert t + 3e6 + arm_ps < c['truth'][i_next]['t_ps'], ('deep_rearm_writes', 'the reads run into the next capture')
        ops += [(t, 1, K[name], val, 0), (t + 3e6, OP_STATUS3, 0, 0, 0)]
        holds.append(i_next); t = c['truth'][i_next + 2]['t_ev_ps']
    o, t = readout(t, log=True, win=True); ops += o
    c['deep'].update(match=3, holds=holds, restarts=[K['REG_LOG_POST'], K['REG_WAVE_TRIG']])
    return with_ops(stretch(c, t), ops)

FIXTURE_MATCH = 3               # deep_fixture_diff: the frame that triggers (the C fixture's, c_deep_fixture.py)

def fixture_diff(g):
    """the firmware's C fixture (c_deep_fixture.py): differential decode (CAN-H on A, CAN-L on B, the common-mode
    step after the ACK slot), a frame matched by its ID, its windows from edge 0 and its log (line A the decoder's
    level, line B CAN-L); each memory read whole from address 0 in one read, E3 before and after"""
    frames = [g.fr(0x700 + i, 8) for i in range(6)]
    c = cm_frames(g, 'deep_fixture_diff', frames, ifs_bits=3, match=g.match_filter(id=0x700 + FIXTURE_MATCH, idm=g.MW_ID_STD))
    regs = [x for x in c['regs'] if x[1] not in (K['REG_CAN_CFG'], K['REG_FE_INV'], K['REG_EN'])]
    regs += [reg('REG_TH_HI_A', TH_H_HI), reg('REG_TH_LO_A', TH_H_LO), reg('REG_TH_HI_B', TH_L_HI), reg('REG_TH_LO_B', TH_L_LO),
             reg('REG_DTH_HI', K['RST_DTH_HI']), reg('REG_DTH_LO', K['RST_DTH_LO']),
             reg('REG_DIFF_CFG', (1 << K['DIFF_ON']) | (DIFF_GLITCH << K['DIFF_GLITCH'])), reg('REG_EN', 1 << K['EN_CAN'])]
    c['regs'] = regs
    c.update(rtl_only=True, t_late_clks=DIFF_T_LATE_CLKS, t_tol_clks=ANALOG_T_TOL_CLKS)
    deep_regs(c, log_cfg=LOG_ON_BOTH | (1 << K['LOG_A_IS_CAN']), win=dict(post=K['RST_WIN_POST']))
    c['deep'].update(match=FIXTURE_MATCH, diff=dict(h_on_b=False, hi=K['RST_DTH_HI'], lo=K['RST_DTH_LO'], glitch=DIFF_GLITCH),
                     th=dict(a=(TH_H_HI, TH_H_LO), b=(TH_L_HI, TH_L_LO)), inv=[0, 0])
    ops, t = readout(c['truth'][FIXTURE_MATCH + 2]['t_ev_ps'], log=True, win=True, wave=True, whole=True)
    return with_ops(stretch(c, t), ops)

def cases(g):
    """the cases, built with gen.py's helpers (g)"""
    global R
    R = g.R
    std = [g.fr(0x10 + i, 8) for i in range(4)] + [g.fr(0x7E8, 8), g.fr(0x20, 3)]
    mstd = g.match_filter(id=0x7E8, idm=g.MW_ID_STD)
    err = [g.fr(0x30 + i, 8) for i in range(4)] + [g.fr(0x7E9, 8, fault='stuff', stuff_at=70), g.fr(0x40, 2)]
    merr = g.match_filter(kinds=1 << K['F_CAN_STUFF'])
    return {
        'deep_log_match': lambda: log_match(g),
        'deep_log_idle': lambda: log_idle(g),
        'deep_log_line_off': lambda: log_line_off(g),
        'deep_win_first': lambda: win_case(g, 'deep_win_first', std, mstd, dict(post=K['RST_WIN_POST']), 4),
        'deep_win_first_n': lambda: win_case(g, 'deep_win_first_n', std, mstd, dict(post=20, first=30), 4),
        'deep_win_wrap_err': lambda: win_case(g, 'deep_win_wrap_err', err, merr, dict(post=50, wrap=True), 4),
        'deep_diff_cm': lambda: diff_cm(g),
        'deep_h_only_cm': lambda: h_only_cm(g),
        'deep_diff_low_rec': lambda: diff_cm(g, 'deep_diff_low_rec', rec=CAN_REC_LOW, h_dom=CAN_H_DOM_LOW, l_dom=CAN_L_DOM_LOW),
        'deep_chunks': lambda: chunks(g),
        'deep_rearm_writes': lambda: rearm_writes(g),
        'deep_fixture_diff': lambda: fixture_diff(g),
    }
