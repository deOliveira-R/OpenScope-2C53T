#!/usr/bin/env python3
"""tests/bus_line_fixture.h for the firmware's placement of UART, LIN, SPI and I2C fields on the waveform the bus core
holds (as src/dsp/can_bits.c places a CAN frame's bits): from a bench run of the RTL, each line case (gen.py
LINE_CASES: the bus on both converters, the capture held at one of its records) as the firmware reads it, and the
bench's truth from the lines:
  - the waveform's shift and PRE, op E0's time of the newest sample (ST_I_WTS), converter A's and B's 1024 codes
    oldest first (op 13 from its seam), the front end's thresholds, the decoder's settings;
  - the raw FIFO words of the records (as bus_rec_feed takes them) whose timestamps lie from REC_LEAD_SAMPLES
    samples before the capture to its end, from a record's first word;
  - every unit of the case (each lies whole in the capture): UART and LIN bytes and breaks (the start bit's falling
    edge, each bit's start, the byte, the parity bit, the flags), SPI words (each sampling SCK edge, the word, its bit
    count, first and partial) and frame ends, I2C bytes (the START or repeated START, the SCL rise of each of the 9
    bits, the byte, the ACK) and STOPs.
Times are the core's timestamp (125 MHz clocks, the records' time base). A line's change at time t (stimulus) gets the
clock T = Clock.edge_after(t) - 1: a waveform sample stamped S (sample k of the capture, oldest first, is stamped
WTS - WAVE_WTS_LAG_CLKS - (1023 - k) * 2^shift) shows the new level exactly when S >= T. This script checks that on
every sample of both converters, and that no line edge falls on a clock edge (too close to call). A bit start with no
edge (equal bits) gets its nominal time the same way.
  SIM=verilator python3 run.py OUTDIR $(python3 c_line_fixture.py --cases)      # the bench run (README.md)
  python3 c_line_fixture.py OUTDIR > ../../../firmware/tests/bus_line_fixture.h"""
import json, os, sys
import gen
import compare as cp
import compare_can as cc
from pkg import K

REC_LEAD_SAMPLES = 64            # records kept from this many samples before the capture's oldest sample
CODES_PER_LINE = 32              # converter codes on a line of the header
PROTO = {'uart': 'FXL_UART', 'lin': 'FXL_LIN', 'spi': 'FXL_SPI', 'i2c': 'FXL_I2C'}
LIN_PART = {None: 'FXL_LIN_NONE', 'break': 'FXL_LIN_BREAK', 'sync': 'FXL_LIN_SYNC', 'pid': 'FXL_LIN_PID',
            'data': 'FXL_LIN_DATA', 'checksum': 'FXL_LIN_CHECKSUM'}
BITS_MAX = gen.uart_frame_bits('even', K['UART_DATA_BITS'])   # the most times a unit has: a UART frame with parity (start,
                                                              # 8 data, parity, stop; I2C has 9, SPI 8)
REC_TYPES = {'uart': ('REC_UART_A', 'REC_UART_B'), 'spi': ('REC_SPI_WORD', 'REC_SPI_END'), 'i2c': ('REC_I2C_BYTE', 'REC_I2C_STOP')}

def words_of(path):
    return [int(ln.split()[1], 16) for ln in open(path) if ln.startswith('w ')]

def reg_of(meta, name, default):
    v = [x[2] for x in meta['regs'] if x[1] == K[name]]
    return v[-1] if v else default

def one(out, name):
    meta = json.load(open(os.path.join(out, name + '.json')))
    path = os.path.join(out, name + '.rtl')
    w = meta['wave']; sh = w['sh']
    assert w.get('both'), (name, 'not a line case')
    clk = cc.Clock(cc.parse(path)['tclk'])
    reads, _ = cp.wave_reads(path)
    assert len(reads) == 1, name
    g = reads[0]
    assert g['s1'] & K['SEAM_VALID'] and not g['s1'] & K['SEAM_FORCED'], (name, 'not held by its trigger')
    seam = ((g['s1'] & 3) << 8) | g['s0']
    ring = g['pairs'][seam:] + g['pairs'][:seam]
    n = len(ring)
    stamps = [g['wts'] - cp.WAVE_WTS_LAG_CLKS - ((n - 1 - k) << sh) for k in range(n)]
    th = [(reg_of(meta, 'REG_TH_HI_A', K['RST_TH_HI']), reg_of(meta, 'REG_TH_LO_A', K['RST_TH_LO'])),
          (reg_of(meta, 'REG_TH_HI_B', K['RST_TH_HI']), reg_of(meta, 'REG_TH_LO_B', K['RST_TH_LO']))]
    def T(t, edge=False):
        e, race = clk.edge_after(t)
        assert not (edge and race), (name, 'a line edge on a clock edge', t)
        return e - 1
    # every sample of both converters against the lines' edges, exactly
    for ch, line in ((0, w['line_a']), (1, w['line_b'])):
        ed = [(T(te, True), v) for te, v in line[1:]]
        for k, s in enumerate(stamps):
            lv = line[0][1]
            for te, v in ed:
                if te <= s: lv = v
                else: break
            code = ring[k][ch]
            got = 1 if code >= th[ch][0] else 0 if code < th[ch][1] else None
            assert got == lv, (name, 'converter', 'AB'[ch], 'sample', k, code, lv)
    # the records: the case's, matched to its truth in order (compare.py checked them), and the words around the capture
    recs, ended, rd = cp.rtl_records(path)
    words = words_of(path)
    types = {K[t] for t in REC_TYPES[meta['proto']]}
    mine = [(i, r) for i, r in enumerate(recs) if r.get('typ') in types]
    assert ended and len(mine) == len(meta['truth']), (name, len(mine), len(meta['truth']))
    lo, hi = stamps[0] - (REC_LEAD_SAMPLES << sh), stamps[-1]
    keep = [i for i, r in enumerate(recs) if 'ts' in r and lo <= r['ts'] <= hi]
    assert keep == list(range(keep[0], keep[-1] + 1)), (name, 'records kept not in a row')
    w0, w1 = rd['starts'][keep[0]], rd['starts'][keep[-1] + 1]
    proto = 'lin' if any('lin' in t for t in meta['truth']) else meta['proto']
    units = []
    for (ri, r), t in zip(mine, meta['truth']):
        u = unit(meta, t, T)
        a, b = gen.unit_span(meta, t)
        assert stamps[0] <= T(a) and T(b) <= stamps[-1], (name, 'a unit not whole in the capture', t)
        assert ri in keep, (name, 'a unit\'s record not among the words')
        assert u['flags'] == r['flags'] and not r['ovr'], (name, 'flags', u, r['flags'])
        units.append(u)
    cfg = {'uart': reg_of(meta, 'REG_UA_CFG', 0), 'spi': reg_of(meta, 'REG_SPI_CFG', 0), 'i2c': reg_of(meta, 'REG_I2C_CFG', 0)}
    bitreg = (reg_of(meta, 'REG_UB_BIT_LO', 0) | (reg_of(meta, 'REG_UB_BIT_HI', 0) << 8)) if meta['proto'] == 'spi' else \
             (reg_of(meta, 'REG_UA_BIT_LO', 0) | (reg_of(meta, 'REG_UA_BIT_HI', 0) << 8)) if meta['proto'] == 'uart' else None
    return dict(name=name, proto=proto, sen_sh=meta['sh'], sh=sh, pre=w['pre'],
                wts=g['wts'], th=th, ticks=bitreg + K['TIMER_OFS'] if bitreg is not None else 0, cfg=cfg[meta['proto']],
                a=[x for x, _ in ring], b=[y for _, y in ring], words=words[w0:w1], units=units)

def unit(meta, t, T):
    """a truth unit as the header gives it: kind, value, the times, the flags its record must carry"""
    f = lambda k: 1 << K[k]
    if meta['proto'] == 'uart':
        c = meta['cdec'][0]; db = c['data_bits']; par = c['parity'] != 0
        fb = gen.uart_frame_bits(c['parity'] or None, db)
        bits = [T(t['t_start_ps'] + i * t['bit_ps']) for i in range(fb)]
        end = t['t_start_ps'] + (t['low_ps'] if 'low_ps' in t else fb * t['bit_ps'])     # a break: its whole low
        pv = 0
        if par:                                    # the parity bit's level on the line, at its middle
            tm = t['t_start_ps'] + (1 + db + 0.5) * t['bit_ps']
            pv = gen.level_at([(0, 1)] + [(te, v) for te, v in meta['wave']['line_a' if c['chan'] == 'A' else 'line_b'][1:]], tm)
        flags = (f('F_UART_FERR') if t['ferr'] else 0) | (f('F_UART_PERR') if t['perr'] else 0) | (f('F_UART_BRK') if t['brk'] else 0)
        return dict(kind='FXL_U_BREAK' if t['brk'] else 'FXL_U_BYTE', value=t['byte'], nbits=fb, flags=flags, aux=pv,
                    lin=LIN_PART[t.get('lin')], t0=T(t['t_start_ps'], True), bits=bits, t_end=T(end))
    if meta['proto'] == 'spi':
        flags = (f('F_SPI_FIRST') if t['first'] else 0) | (f('F_SPI_PART') if t['part'] else 0)
        bits = [T(x, True) for x in t['t_bits_ps']]
        return dict(kind='FXL_U_SPI_END' if t['kind'] == 'end' else 'FXL_U_SPI_WORD', value=t['data'], nbits=len(bits), flags=flags,
                    aux=0, lin='FXL_LIN_NONE', t0=0, bits=bits, t_end=T(t['t_ps']))
    if t['kind'] == 'stop':
        s = T(t['t_ps'], True)
        return dict(kind='FXL_U_I2C_STOP', value=0, nbits=0, flags=0, aux=0, lin='FXL_LIN_NONE', t0=s, bits=[], t_end=s)
    flags = (f('F_I2C_START') if t['start'] else 0) | (f('F_I2C_RSTART') if t['rstart'] else 0) | (f('F_I2C_ADDR') if t['addr'] else 0)
    bits = [T(x, True) for x in t['t_bits_ps']]
    return dict(kind='FXL_U_I2C_BYTE', value=t['byte'], nbits=len(bits), flags=flags, aux=t['ack'], lin='FXL_LIN_NONE',
                t0=T(t['t_cond_ps'], True) if t['t_cond_ps'] is not None else 0, bits=bits, t_end=bits[-1])

def c_codes(name, xs):
    rows = [','.join('%d' % x for x in xs[i:i + CODES_PER_LINE]) for i in range(0, len(xs), CODES_PER_LINE)]
    return 'static const uint8_t %s[FXL_SAMPLES] = {\n    %s\n};' % (name, ',\n    '.join(rows))

def main():
    if sys.argv[1] == '--cases':
        print(' '.join(gen.LINE_CASES)); return
    out = sys.argv[1]
    cases = [one(out, n) for n in gen.LINE_CASES]
    p = print
    p('/* GENERATED by fpga/bus/bench/c_line_fixture.py from a bench run of the RTL (fpga/bus/bench/run.py). Do not edit.')
    p(' * Per case (gen.py LINE_CASES): a waveform capture of the bus core with the bus on both converters, held at one of')
    p(' * its records, as the firmware reads it (op E0\'s time of the newest sample, op 13\'s codes from the seam: oldest')
    p(' * first), the FIFO words of the records around it, and the bench\'s truth for every unit in it. Times are the core\'s')
    p(' * timestamp (125 MHz clocks), the records\' time base. A line change at time T shows in a sample stamped S exactly')
    p(' * when S >= T; sample k is stamped wts - FXL_WTS_LAG - (FXL_SAMPLES - 1 - k) * 2^wave_sh (bus_pkg ST_I_WTS). A bit')
    p(' * start with no edge (equal bits) has its nominal time the same way. The record lags are the core\'s: the bench')
    p(' * (compare.py) checks them, this fixture does not assume them. */')
    p('#ifndef BUS_LINE_FIXTURE_H\n#define BUS_LINE_FIXTURE_H\n\n#include <stdint.h>\n')
    p('#define FXL_SAMPLES   %du     /* samples a converter in a capture (bus_pkg WAVE_AW) */' % (1 << K['WAVE_AW']))
    p('#define FXL_WTS_LAG   %du        /* a sample\'s stamp is its clock of storage (E0) minus this */' % cp.WAVE_WTS_LAG_CLKS)
    p('#define FXL_BITS_MAX  %du       /* times a unit carries at most: a UART frame with parity */\n' % BITS_MAX)
    p('enum { FXL_UART = 1, FXL_LIN, FXL_SPI, FXL_I2C };')
    p('enum { FXL_U_BYTE = 1, FXL_U_BREAK, FXL_U_SPI_WORD, FXL_U_SPI_END, FXL_U_I2C_BYTE, FXL_U_I2C_STOP };')
    p('enum { FXL_LIN_NONE = 0, FXL_LIN_BREAK, FXL_LIN_SYNC, FXL_LIN_PID, FXL_LIN_DATA, FXL_LIN_CHECKSUM };\n')
    p('/* One unit on the line. value: the byte, or the SPI word\'s bits (a partial word: its nbits, the low ones MSB first,')
    p(' * the top ones LSB first; the record leaves the others from the word before). flags: the record\'s (bus_pkg F_UART_*,')
    p(' * F_SPI_*, F_I2C_*). aux: UART the parity bit\'s level on the line (0 without parity); I2C 1 = acknowledged.')
    p(' * t0: UART the start bit\'s falling edge; I2C byte its START or repeated START (0: none); I2C STOP its SDA rise.')
    p(' * t_bit: UART each bit\'s start (start, data, parity, stop; a break as the UART frames it); SPI each sampling SCK')
    p(' * edge; I2C the SCL rise of each of the 9 bits. t_end: UART the stop bit\'s end (a break: the low\'s end); SPI the')
    p(' * last sampling edge, for a partial word or a frame end the gap\'s end (last SCK edge + the gap); I2C the ACK bit\'s')
    p(' * SCL rise, a STOP its SDA rise. */')
    p('typedef struct {')
    p('    uint8_t  kind, value, nbits, flags, aux, lin;')
    p('    uint32_t t0;')
    p('    uint32_t t_bit[FXL_BITS_MAX];')
    p('    uint32_t t_end;')
    p('} fxl_unit_t;\n')
    p('/* One capture. sen_sh: REG_SEN_SH; wave_sh: REG_WAVE_SH; pre: samples before the trigger sample (REG_WAVE_PRE x 4);')
    p(' * wts: op E0\'s ST_I_WTS; th_hi, th_lo: REG_TH_HI_A/B, REG_TH_LO_A/B; ticks: UART the bit time, SPI the gap, in')
    p(' * sample ticks (the register + TIMER_OFS); cfg: REG_UA_CFG, REG_SPI_CFG or REG_I2C_CFG; a, b: the codes, oldest')
    p(' * first; w: the records\' FIFO words. */')
    p('typedef struct {')
    p('    const char *name;')
    p('    uint8_t proto, sen_sh, wave_sh;')
    p('    uint16_t pre;')
    p('    uint32_t wts;')
    p('    uint8_t th_hi[2], th_lo[2];')
    p('    uint32_t ticks;')
    p('    uint8_t cfg;')
    p('    const uint8_t *a, *b;')
    p('    const uint16_t *w;')
    p('    uint32_t nw;')
    p('    const fxl_unit_t *u;')
    p('    uint32_t nu;')
    p('} fxl_case_t;\n')
    for c in cases:
        n = 'fxl_' + c['name'][len('line_'):]
        p(c_codes(n + '_a', c['a'])); p(c_codes(n + '_b', c['b']))
        p('static const uint16_t %s_w[%d] = {' % (n, len(c['words'])))
        p('    ' + ',\n    '.join(', '.join('0x%04X' % x for x in c['words'][i:i + 12]) for i in range(0, len(c['words']), 12)) + '\n};')
        p('static const fxl_unit_t %s_u[%d] = {' % (n, len(c['units'])))
        for u in c['units']:
            bits = u['bits'] + [0] * (BITS_MAX - len(u['bits']))
            p('    {%s, 0x%02X, %d, 0x%02X, %d, %s, %du,' % (u['kind'], u['value'], u['nbits'], u['flags'], u['aux'], u['lin'], u['t0']))
            p('     {%s}, %du},' % (', '.join('%du' % x for x in bits), u['t_end']))
        p('};\n')
    p('static const fxl_case_t fxl_cases[] = {')
    for c in cases:
        n = 'fxl_' + c['name'][len('line_'):]
        p('    {"%s", %s, %d, %d, %d, %du, {%d, %d}, {%d, %d}, %du, 0x%02X, %s_a, %s_b, %s_w, %d, %s_u, %d},' % (
            c['name'], PROTO[c['proto']], c['sen_sh'], c['sh'], c['pre'], c['wts'], c['th'][0][0], c['th'][1][0],
            c['th'][0][1], c['th'][1][1], c['ticks'], c['cfg'], n, n, n, len(c['words']), n, len(c['units'])))
    p('};\n\n#endif')

if __name__ == '__main__':
    main()
