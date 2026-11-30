#!/usr/bin/env python3
"""Proves the switching checks can fail: each mutation breaks a case's register writes one way, runs the RTL and
compare.py, and must give FAIL on the check named.
  mutate_switch.py OUTDIR [CASE...]   (after run.py OUTDIR ..., for its testbench, same SIM; CASE: only its mutations)"""
import os, subprocess, sys
from run import VVP_TIMEOUT_S, sim_cmd
import gen
from pkg import K

HERE = os.path.dirname(os.path.abspath(__file__))

def en_writes(c, value):
    return [i for i, s in enumerate(c['stim']) if s[0] == 1 and s[1] == K['REG_EN'] and s[2] == value]

def keep_on(c):                  # the first I2C segment's off write turns it on instead: more records than its truth
    c['stim'][en_writes(c, 0)[1]] = (1, K['REG_EN'], 1 << K['EN_I2C'], 0)
def can_spi(c):                  # the first CAN segment's on write turns SPI on too: SPI words from CAN's edges
    c['stim'][en_writes(c, 1 << K['EN_CAN'])[0]] = (1, K['REG_EN'], (1 << K['EN_CAN']) | (1 << K['EN_SPI']), 0)
def on_early(c):                 # UART A on (57600) before the start: a record before the first planned on
    c['regs'] = [r for r in gen.uart_case('on_early', 57600, b'')['regs']]

def flip_cfg(seg, reg='REG_UA_CFG', bit='UART_CFG_AT_EDGE'):   # the seg-th write of reg with that bit inverted
    def f(c):
        i = [i for i, s in enumerate(c['stim']) if s[0] == 1 and s[1] == K[reg]][seg]
        k, r, v, x = c['stim'][i]
        c['stim'][i] = (k, r, v ^ (1 << K[bit]), x)
    f.__name__ = 'flip_%s_%s_%d' % (bit[9:].lower(), reg[4:6].lower(), seg)
    return f

MUTATIONS = [('switch_decoders', keep_on, 'sw_i2c_40k count'), ('switch_decoders', can_spi, 'sw_can_250k count'),
             ('switch_decoders', on_early, 'rtl before'),
             ('uart_start_modes', flip_cfg(0), 'modes_gapless_wait count'),       # wait -> at_edge: misframed bytes
             ('uart_start_modes', flip_cfg(1), 'modes_gapless_edge count'),       # at_edge -> wait: only after the gap
             ('uart_start_modes', flip_cfg(3), 'modes_short_gaps_wait count'),    # wait -> at_edge: bytes, truth none
             ('uart_start_modes', flip_cfg(0, 'REG_UB_CFG'), 'modes_gapless_edge_b_8e1 count'),   # UART B: at_edge -> wait
             ('uart_widths', flip_cfg(0, 'REG_UA_CFG', 'UART_CFG_DATA7'), 'width_0_A_8n1 rtl UA'),    # 8 -> 7 bits
             ('uart_widths', flip_cfg(1, 'REG_UA_CFG', 'UART_CFG_DATA7'), 'width_1_A_7e1 rtl UA'),    # 7 -> 8
             ('uart_widths', flip_cfg(0, 'REG_UB_CFG', 'UART_CFG_DATA7'), 'width_3_B_7n1 rtl UB'),    # UART B: 7 -> 8
             ('uart_widths', flip_cfg(1, 'REG_UB_CFG', 'UART_CFG_DATA7'), 'width_4_B_8e1 rtl UB')]    # UART B: 8 -> 7

def main():
    out = os.path.abspath(sys.argv[1]); bad = 0; only = sys.argv[2:]
    for case, fn, leg in MUTATIONS:
        if only and case not in only: continue
        d = os.path.join(out, 'mut_' + fn.__name__); os.makedirs(d, exist_ok=True)
        c = gen.make(case); fn(c); gen.write_case(d, c)
        subprocess.run(f'{sim_cmd(out, 1)} +stim={case}.stim +out={case}.rtl > vvp.log', shell=True, cwd=d, check=True, timeout=VVP_TIMEOUT_S)
        r = subprocess.run([sys.executable, os.path.join(HERE, 'compare.py'), d, case], capture_output=True, text=True).stdout
        hit = [l for l in r.splitlines() if (' ' + leg + ' ') in l and 'FAIL' in l]
        print('%-22s %-28s %s' % (fn.__name__, leg, ('FAILS as it must: ' + hit[0].split('FAIL', 1)[1].strip()) if hit else 'DID NOT FAIL'), flush=True)
        bad += not hit
    return 1 if bad else 0

if __name__ == '__main__':
    sys.exit(main())
