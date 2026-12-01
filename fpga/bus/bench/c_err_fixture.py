#!/usr/bin/env python3
"""tests/can_err_fixture.h for the firmware's CAN bit rebuild (src/dsp/can_bits.c) on frames that broke: per frame, the
line as a waveform of the bus core holds it at 500 kbit/s and a waveform shift of 6 (a sample every 64 core clocks),
and the record the RTL gave for that frame in a bench run. One frame of each kind: a stuff error in the data, a stuff
error in the CRC, a CRC error, a form error (dominant CRC delimiter), no acknowledgement, an overload frame (dominant
last EOF bit), and a clean frame; and a frame broken after an odd count of whole data bytes (the last of them
completed by the error flag's dominant bits). Per frame also the count of whole data bytes the line carried (the
truth's), which the record's own count (bus_pkg CAN_W2_NWHOLE) must equal, and whether the last of them may hold
error-flag bits (the truth's, from the line; the record's CAN_W2_LAST_UNSURE must agree).
  SIM=verilator python3 run.py OUTDIR $(python3 c_err_fixture.py --cases)     # the bench run (README.md)
  python3 c_err_fixture.py OUTDIR > ../../../firmware/tests/can_err_fixture.h"""
import json, math, os, sys
import gen
from compare import rtl_records, CAN_RTL_SOF_LATE_CLKS
from pkg import K

CLK_PS = 1e12 / K['CLK_HZ']
WAVE_SH = 6                      # the waveform's shift: a sample every 2^6 core clocks (512 ns; ~3.9 samples a bit at 500k)
SAMPLE_CLKS = 1 << WAVE_SH
RATE = 500000                    # every case below runs at 500 kbit/s (gen.py)
LEAD_SAMPLES = 32                # recessive line kept before the SOF
TAIL_BITS = 3                    # line kept after the frame's end (or its error or overload frame's): gen.can_case's
                                 # interframe space, so a window never reaches into the next frame
FLAG_BITS, DELIM_BITS = 6, 8     # an error or overload flag, and its delimiter (ISO 11898-1; gen.can_case sends both)
EOF_BITS = 7
ACK_TAIL = [1, 0, 1]             # CRC delimiter, the ACK slot of an acknowledged frame, the ACK delimiter
TS_WRAP = 1 << K['TS_W']

# (kind, case, the frame's ID in it, the field its record must end in, the error flags it must carry)
CF = {n: K[n] for n in ('CF_DATA', 'CF_CRC', 'CF_CRC_DEL', 'CF_EOF')}
ERR = lambda *ks: sum(1 << K['F_CAN_' + k] for k in ks)
FRAMES = [
    ('clean',      'can_500k_stuff_error',  0x05A,      CF['CF_EOF'],     0),
    ('stuff_data', 'can_match_data',        0x207,      CF['CF_DATA'],    ERR('STUFF')),
    ('stuff_odd',  'can_500k_stuff_bytes',  0x2AF,      CF['CF_DATA'],    ERR('STUFF')),
    ('stuff_crc',  'can_500k_stuff_error',  0x2CD,      CF['CF_CRC'],     ERR('STUFF')),
    ('crc',        'can_500k_crc_error',    0x34C,      CF['CF_EOF'],     ERR('CRC', 'FORM', 'ACK')),
    ('form',       'can_500k_form_error',   0x479,      CF['CF_CRC_DEL'], ERR('FORM')),
    ('nak',        'can_500k_nak',          0x19935F34, CF['CF_EOF'],     ERR('ACK')),
    ('overload',   'can_500k_eof_overload', 0x522,      CF['CF_EOF'],     0),
]
ERR_MASK = ERR('STUFF', 'CRC', 'FORM', 'ACK')

def level(edges, t):
    """the input's level at t (an edge at t counts): edges [(t, level)] from stim_lines"""
    v = 1
    for te, lv in edges:
        if te > t: break
        v = lv
    return v

def whole_frame(tr):
    """the bits the frame would have had with no fault: SOF..CRC stuffed, the delimiters, an ACK, the EOF"""
    raw = gen.can_bits(tr['id'], tr['ext'], tr['rtr'], tr['dlc'], tr['data'])
    crc = gen.crc15(raw)
    return gen.stuff(raw + [(crc >> i) & 1 for i in range(14, -1, -1)]) + ACK_TAIL + [1] * EOF_BITS

def one(out, kind, case, fid, field, errs):
    meta = json.load(open(os.path.join(out, case + '.json')))
    assert meta['sh'] == 0 and meta['cdec'][0]['rate'] == RATE and meta['cdec'][0]['chan'] == 'A', case
    recs, ended, rd = rtl_records(os.path.join(out, case + '.rtl'))
    can = [r for r in recs if r.get('typ') == K['REC_CAN']]
    truth = meta['truth']
    assert ended and len(can) == len(truth), (case, len(can), len(truth))
    k = next(i for i, t in enumerate(truth) if t['id'] == fid)
    tr, r = truth[k], can[k]
    rf = (r['pay'][2] >> 4) & ((1 << K['CAN_FIELD_W']) - 1)
    assert rf == field and r['flags'] & ERR_MASK == errs, (kind, rf, hex(r['flags']))
    with open(os.path.join(out, case + '.stim')) as f:
        stim = [tuple(map(int, l.split())) for l in f]
    stim = stim[next(i for i, s in enumerate(stim) if s[0] == 2) + 1:]          # from the signal's start
    (a, _), _ = gen.stim_lines(stim)
    bt = 1e12 / RATE
    sample_ps = SAMPLE_CLKS * CLK_PS
    t_sof, t_end = tr['t_ps'], tr['t_ev_ps'] + TAIL_BITS * bt
    k0 = math.floor(t_sof / sample_ps) - LEAD_SAMPLES                          # samples on a grid from the signal's start
    n = math.ceil((t_end - k0 * sample_ps) / sample_ps)
    lv = [level(a, (k0 + i) * sample_ps) for i in range(n)]
    sof_k = next(i for i in range(n) if lv[i] == 0)
    sof_clk = round(t_sof / CLK_PS) - k0 * SAMPLE_CLKS                         # the SOF's edge, core clocks from sample 0
    ts_clk = ((r['ts'] - rd['ts0']) % TS_WRAP) - k0 * SAMPLE_CLKS              # the record's timestamp, the same way
    assert ts_clk - sof_clk == CAN_RTL_SOF_LATE_CLKS, (kind, ts_clk, sof_clk)  # the bench's own check, here exact
    # the line's bits (at each bit's middle) against the whole frame: where the line first departs from it
    want = whole_frame(tr)
    seen = [level(a, t_sof + (i + 0.5) * bt) for i in range(len(want))]
    diff = next((i for i in range(len(want)) if seen[i] != want[i]), -1)
    stuff_bit = round((tr['t_err_ps'] - t_sof) / bt) if tr['stuff'] else -1    # the 6th equal bit in a row
    flagged = kind not in ('clean', 'nak')                                      # gen.can_case ends these with a flag
    flag_bit = round((tr['t_ev_ps'] - t_sof) / bt) - FLAG_BITS - DELIM_BITS if flagged else -1
    if flagged:                                                                 # the flag is on the line where we say
        assert all(level(a, t_sof + (flag_bit + i + 0.5) * bt) == 0 for i in range(FLAG_BITS)), kind
    return dict(kind=kind, case=case, lv=lv, sof_k=sof_k, sof_clk=sof_clk, ts=ts_clk, typ=r['typ'], flags=r['flags'],
                ovr=r['ovr'], pay=r['pay'], diff=diff, stuff=stuff_bit, flag=flag_bit, nwhole=len(tr['data_rx']), unsure=tr['unsure'])

def main():
    if sys.argv[1] == '--cases':
        print(' '.join(sorted({c for _, c, _, _, _ in FRAMES}))); return
    out = sys.argv[1]
    fr = [one(out, *f) for f in FRAMES]
    print('/* GENERATED by fpga/bus/bench/c_err_fixture.py from a bench run of the RTL (fpga/bus/bench/run.py). Do not edit.')
    print(' * Per frame: the line (1 recessive) sampled every %d core clocks from %d samples before its SOF to %d bits after'
          % (SAMPLE_CLKS, LEAD_SAMPLES, TAIL_BITS))
    print(' * its end, its first dominant sample, the SOF\'s edge and the RTL\'s record (its timestamp in core clocks from')
    print(' * the first sample), and from the bench\'s truth, in bits from the SOF: the first bit where the line departs from')
    print(' * the frame as it would have been whole and acknowledged, the stuff error\'s bit, the error or overload flag\'s')
    print(' * first bit (-1: none), the data bytes it carried whole, and whether the last of them may hold error-flag bits. */')
    print('#ifndef CAN_ERR_FIXTURE_H\n#define CAN_ERR_FIXTURE_H\n')
    print('#define FXE_RATE    %du' % RATE)
    print('#define FXE_SH      %du\n' % WAVE_SH)
    print('static const fx_err_t fx_err[] = {')
    for f in fr:
        print('    {"%s", /* %s */' % (f['kind'], f['case']))
        print('     "%s",' % ''.join(str(x) for x in f['lv']))
        print('     %d, %d, %du, 0x%02Xu, %d, %d, %du, {%s}, %d, %d, %d, %du, %s},' % (
            f['sof_k'], f['sof_clk'], f['typ'], f['flags'], f['ovr'], f['ts'], len(f['pay']),
            ', '.join('0x%04X' % x for x in f['pay']), f['diff'], f['stuff'], f['flag'], f['nwhole'],
            'true' if f['unsure'] else 'false'))
    print('};\n#endif')

if __name__ == '__main__':
    main()
