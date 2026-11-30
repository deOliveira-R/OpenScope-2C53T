#!/usr/bin/env python3
"""Proves the dense cases catch read-side faults: each mutation edits a copy of the RTL (one exact text replacement),
builds it, runs the case on one seed and must give a FAIL; a control case, where given, must still pass (the fault
shows only under the dense case's conditions).
  mutate_rtl.py OUTDIR [NAME...]"""
import os, shutil, subprocess, sys
from run import VVP_TIMEOUT_S, build, sim_cmd
import gen

HERE = os.path.dirname(os.path.abspath(__file__)); BUS = os.path.dirname(HERE)
SEED = gen.DENSE_SEEDS[0]

# (name, file, text, replacement, case, control): what breaks
MUTATIONS = [
    ('count_plus1', 'rtl/bus_sync.sv', 'snap_used <= wp - rp_c;', "snap_used <= wp - rp_c + 1'b1;", 'dense_uart_ab', None),
                 # the count one word ahead: a read takes a word not yet written (gross: any case that reads fails)
    ('rp_not_back', 'rtl/bus_sync.sv', 'rp_c <= rp;', 'rp_c <= rp_c;', 'dense_uart_partial', None),
                 # the read pointer never reaches the core clock: the count does not fall as words are read (gross)
    ('clear_all', 'rtl/rec_wr.sv', 'if (take) clr[pick_r] = 1\'b1;', 'if (take) clr = pend;', 'dense_uart_ab', 'uart_a_and_b'),
                 # a take clears every pending source: a record waiting behind another is lost (only when two meet)
    ('lost_kept', 'rtl/rec_wr.sv', "if (lost_sel) begin lost_n <= 16'd0;", 'if (lost_sel) begin lost_n <= lost_n;', 'uart_overrun_recover',
     'uart_fifo_overflow'),
                 # the lost count not cleared after its REC_LOST went out: the next episode counts the earlier one too
    ('wave_post_plus1', 'rtl/bus_pkg.sv', 'localparam int WAVE_POST_LAST = 510;', 'localparam int WAVE_POST_LAST = 511;', 'wave_rec_sh0', None),
                 # one more sample after the trigger: the trigger sample at 511, not 512
    ('wave_swapped', 'rtl/top.sv', '.DI({cha_q, chb_q})', '.DI({chb_q, cha_q})', 'wave_rec_sh3', None),
                 # the converters' bytes swapped (as before the fix): B sent first
    ('wave_no_err', 'rtl/top.sv', 'wire [3:0] hits = {rec_ev, any_err, cn_err, cn_sof};', "wire [3:0] hits = {rec_ev, 1'b0, cn_err, cn_sof};", 'wave_err_sh0', 'wave_rec_sh0'),
                 # WTRIG_ERR's bit dropped: nothing holds the error case's capture (the record trigger, the control, still does)
    ('no_hysteresis', 'rtl/rec_wr.sv', "room <= (used < (AW+1)'(LOST_RESUME));", "room <= (used <= (AW+1)'(FIT_MAX));", 'uart_overrun_recover', None),
                 # losing ends as soon as one record fits (as before the fix): a REC_LOST per freed slot, no kept runs
    ('wave_any_write', 'rtl/top.sv', '(reg_wr && (reg_addr == bus_pkg::REG_WAVE_TRIG || reg_addr == bus_pkg::REG_WAVE_SH))', 'reg_wr',
     'wave_write_keeps', 'wave_write_discards'),
                 # every register write restarts the capture (the behaviour before 2026-11-29): a held capture is dropped
    ('wave_no_cfg', 'rtl/top.sv', '(reg_wr && (reg_addr == bus_pkg::REG_WAVE_TRIG || reg_addr == bus_pkg::REG_WAVE_SH))', "1'b0",
     'wave_write_discards', 'wave_write_keeps'),
                 # the waveform's own registers do not restart it: the held capture survives a new trigger mask
    ('wave_no_on', 'rtl/top.sv', ' || (en[bus_pkg::EN_WAVE] && !wave_on_d)', '', 'wave_write_discards', 'wave_write_keeps'),
                 # EN_WAVE turning on does not restart it: a capture held before the gap survives it
    ('kl_low_kept', 'rtl/kline_wake.sv', "meas_h <= 1'b0; lc <= '1; hc <= '0;", "meas_h <= 1'b0; hc <= '0;", 'kline_switch', None),
                 # off does not saturate the low counter: a low already running when the detector came on is measured
    ('kl_high_kept', 'rtl/kline_wake.sv', "meas_h <= 1'b0; lc <= '1; hc <= '0;", "lc <= '1; hc <= '0;", 'kline_switch', None),
                 # off does not end the high time's measurement: the low before it goes out at the next low
    ('kl_no_five', 'rtl/kline_wake.sv', "if (l_wmin && l_fb_min && !l_fb_over) begin", "if (1'b0) begin", 'kline_5baud', 'kline_fast_init_kwp'),
                 # no 5-baud start bit is seen: the byte's lows are measured as wake-ups, no address (fast init unharmed)
    ('kl_high_uncut', 'rtl/kline_wake.sv', "if (meas_h && h_fi_over && h_fb_over) fin <= 1'b1;", '', 'kline_5baud_2', 'kline_fast_init_kwp'),
                 # the high time not ended past the windows: the stray low's record waits for the next low
    ('kl_addr_msb', 'rtl/kline_wake.sv', "ash <= {rx_d, ash[7:1]};", "ash <= {ash[6:0], rx_d};", 'kline_5baud', 'kline_fast_init_kwp'),
                 # the address read MSB first
    ('kl_no_fe', 'rtl/kline_wake.sv', "a_fe <= !rx_d;", "a_fe <= 1'b0;", 'kline_5baud_2', 'kline_5baud'),
                 # a low stop bit not flagged
    ('kl_late_sample', 'rtl/kline_wake.sv', "asc <= abt >> 1;", "asc <= abt;", 'kline_5baud_2', 'kline_fast_init_kwp'),
                 # each bit sampled at its end, not its middle: the 4 % slow tester's bits are read a bit late
    ('can_no_resync', 'rtl/can_rx.sv', "wire do_rs   = edge_seen && !resynced && !hard_ok;", "wire do_rs   = 1'b0;", 'can_drift_1000k_plus1p2pct',
     'can_500k_std'),
                 # no resynchronisation inside a frame: a drifting transmitter's bits are sampled ever further off
    ('block_stuck', 'rtl/top.sv', 'rsel <= rp[FAW-1];', "rsel <= 1'b0;", 'fifo2_dense_spi', None),
                 # FIFO_BLOCKS = 2: the read side always takes the first block's words
]

def main():
    out = os.path.abspath(sys.argv[1]); bad = 0; only = sys.argv[2:]   # names: run only those
    for name, path, old, new, case, control in MUTATIONS:
        if only and name not in only: continue
        d = os.path.join(out, 'mrtl_' + name)
        shutil.rmtree(d, ignore_errors=True)
        shutil.copytree(os.path.join(BUS, 'rtl'), os.path.join(d, 'rtl'))   # the cell models: run.CELLS
        src = open(os.path.join(d, path)).read()
        assert src.count(old) == 1, (name, 'the text to replace is not there once')
        open(os.path.join(d, path), 'w').write(src.replace(old, new))
        c = gen.make(case); c['seeds'] = [SEED]; c['rtl_only'] = True; gen.write_case(d, c)   # the RTL only: the C has no fault
        fb = c.get('fifo_blocks', 1); build(d, fb, bus=d); tb = sim_cmd(d, fb)   # SIM: as run.py
        try:
            subprocess.run(f"{tb} +stim={case}.stim +out={case}.s{SEED}.rtl +seed={SEED}{gen.tb_args(c)} > vvp.log",
                           shell=True, cwd=d, check=True, timeout=VVP_TIMEOUT_S)
        except subprocess.TimeoutExpired:
            print('%-12s %-20s TIMED OUT: the simulation hangs (not a check)' % (name, case), flush=True); bad += 1; continue
        r = subprocess.run([sys.executable, os.path.join(HERE, 'compare.py'), d, case], capture_output=True, text=True).stdout
        if 'BENCH ' not in r: print('%-12s %-20s compare.py did not finish' % (name, case), flush=True); bad += 1; continue
        hit = [l.split(None, 1)[1] for l in r.splitlines() if ' FAIL ' in l]
        print('%-12s %-20s %s' % (name, case, ('FAILS as it must: ' + hit[0].split('FAIL', 1)[1].strip()[:110]) if hit else 'DID NOT FAIL'), flush=True)
        bad += not hit
        if control:
            k = gen.make(control); k['rtl_only'] = True; gen.write_case(d, k)
            subprocess.run(f'{tb} +stim={control}.stim +out={control}.rtl{gen.tb_args(k)} > vvp_control.log', shell=True, cwd=d,
                           check=True, timeout=VVP_TIMEOUT_S)
            r = subprocess.run([sys.executable, os.path.join(HERE, 'compare.py'), d, control], capture_output=True, text=True).stdout
            ok = 'BENCH PASS' in r
            print('%-12s %-20s %s' % ('', control, 'passes, as a control must' if ok else 'FAILS: the fault is not specific to the dense case'), flush=True)
            bad += not ok
    return 1 if bad else 0

if __name__ == '__main__':
    sys.exit(main())
