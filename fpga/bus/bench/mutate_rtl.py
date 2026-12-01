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
    ('wave_post_plus1', 'rtl/wave_cap.sv', 'post_last <= POST_OFS - pre_n;', "post_last <= POST_OFS - pre_n + 1'b1;", 'wave_rec_sh0', None),
                 # one more sample after the trigger: the trigger sample at 511, not 512
    ('wave_swapped', 'rtl/top.sv', '.DI({cha_q, chb_q})', '.DI({chb_q, cha_q})', 'wave_rec_sh3', None),
                 # the converters' bytes swapped (as before the fix): B sent first
    ('wave_no_err', 'rtl/top.sv', '{cn_mev && cn_match, rec_ev, any_err, cn_err, cn_sof}', "{cn_mev && cn_match, rec_ev, 1'b0, cn_err, cn_sof}", 'wave_err_sh0', 'wave_rec_sh0'),
                 # WTRIG_ERR's bit dropped: nothing holds the error case's capture (the record trigger, the control, still does)
    ('no_hysteresis', 'rtl/rec_wr.sv', "room <= (used < (AW+1)'(LOST_RESUME));", "room <= (used <= (AW+1)'(FIT_MAX));", 'uart_overrun_recover', None),
                 # losing ends as soon as one record fits (as before the fix): a REC_LOST per freed slot, no kept runs
    ('wave_any_write', 'rtl/top.sv', '(reg_wr && (reg_addr == bus_pkg::REG_WAVE_TRIG || reg_addr == bus_pkg::REG_WAVE_SH || reg_addr == bus_pkg::REG_WAVE_PRE))', 'reg_wr',
     'wave_write_keeps', 'wave_write_discards'),
                 # every register write restarts the capture (the behaviour before 2026-11-29): a held capture is dropped
    ('wave_no_cfg', 'rtl/top.sv', '(reg_wr && (reg_addr == bus_pkg::REG_WAVE_TRIG || reg_addr == bus_pkg::REG_WAVE_SH || reg_addr == bus_pkg::REG_WAVE_PRE))', "1'b0",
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
    # the CAN match (can_match.sv)
    ('cm_bit_order', 'rtl/can_match.sv', 'wb[i] <= a_d[DB - 1 - 8*i - d_idx[2:0]];', 'wb[i] <= a_d[DB - 8 - 8*i + d_idx[2:0]];',
     'can_match_data', 'can_match_id_std'),
                 # each pattern byte's bits taken LSB first (the data comes MSB first)
    ('cm_mask_ignored', 'rtl/can_match.sv', "if (mbit && (d_bit != wbit)) mis <= 1'b1;", "if (d_bit != wbit) mis <= 1'b1;", 'can_match_data',
     None),
                 # every data bit compared, masked or not (gross: every case with data compares it against zeros)
    ('cm_no_ide', 'rtl/can_match.sv', 'wire [MW-1:0] word = {rtr, ide, id};', "wire [MW-1:0] word = {rtr, 1'b0, id};", 'can_match_id_std',
     'can_match_data'),
                 # IDE not compared: an extended frame with a standard frame's ID bits matches
    ('cm_commit_now', 'rtl/can_match.sv', 'else if (pend && (sof || !en_can)) begin', 'else if (pend) begin', 'can_match_commit',
     'can_match_id_std'),
                 # a commit takes effect at once, inside the frame on the bus (it must wait for the next SOF)
    ('cm_no_count', 'rtl/can_match.sv', 'cnt_ok <= (nbyte >= req);', "cnt_ok <= 1'b1;", 'can_match_data', 'can_match_id_std'),
                 # a masked byte the frame did not carry (short DLC, broken frame) counts as matching
    ('cm_kinds_ignored', 'rtl/can_match.sv', "(a_err[bus_pkg::CAN_M_ERR_KINDS-1:0] == '0 || err_kind)", "1'b1", 'can_match_errors',
     'can_match_clean'),
    ('cm_clean_ignored', 'rtl/can_match.sv', "(a_err[bus_pkg::CAN_M_ERR_CLEAN] ? !err_any : 1'b1)", "1'b1", 'can_match_clean',
     'can_match_errors'),
    ('cm_wave_no_match', 'rtl/top.sv', '{cn_mev && cn_match, rec_ev,', "{1'b0, rec_ev,", 'wave_can_match_id_sh0', 'wave_can_err_sh0'),
                 # WTRIG_CAN_MATCH's bit dropped: nothing holds the capture (the CAN error trigger, the control, still does)
    ('cm_mis_kept', 'rtl/can_match.sv', "if (sof) begin mis <= 1'b0; nbyte <= 4'd0; end", "if (sof) begin nbyte <= 4'd0; end",
     'can_match_data', 'can_match_id_std'),
                 # a data mismatch not cleared at the next SOF: every frame after a miss misses too
    ('wts_running', 'rtl/top.sv', 'always_ff @(posedge clk) if (wwe) wts <= {ts_hi_now, ts_lo};',
     'always_ff @(posedge clk) wts <= {ts_hi_now, ts_lo};', 'wave_rec_sh0', None),
                 # E0's time runs on after the capture is held: it no longer names the newest sample
    ('wts_halves', 'rtl/top.sv', 'if (wwe) wts <= {ts_hi_now, ts_lo};', 'if (wwe) wts <= ts;', 'wave_rec_sh0', 'wave_rec_sh3'),
                 # the two registered halves as they stand: 65536 clocks low as the low half wraps (shift 0 stores then)
    ('cm_commit_kept', 'rtl/can_match.sv', "else if (wr && addr >= bus_pkg::REG_CAN_M_ID) pend <= 1'b0;", '',
     'can_match_supersede', 'can_match_commit'),
                 # a pending commit survives a new filter's writes: a SOF among them takes a mix of the two
    # the trigger position (bus_pkg REG_WAVE_PRE)
    ('wave_post_fixed', 'rtl/wave_cap.sv', 'post_last <= POST_OFS - pre_n;', "post_last <= AW'(510);", 'wave_pre_low_sh3', 'wave_rec_sh0'),
                 # the samples after the trigger fixed at 512 (as before B2): a low PRE's trigger lands at 512, not 4
    ('wave_post_fixed_hi', 'rtl/wave_cap.sv', 'post_last <= POST_OFS - pre_n;', "post_last <= AW'(510);", 'wave_pre_high_sh0', 'wave_rec_sh0'),
                 # ... and a high PRE's
    ('wave_pre_no_restart', 'rtl/top.sv', ' || reg_addr == bus_pkg::REG_WAVE_PRE))', '))', 'wave_pre_write', 'wave_write_discards'),
                 # a REG_WAVE_PRE write does not restart the capture: the held one survives it
    ('wave_arm_by_pre', 'rtl/wave_cap.sv', 'arm_last  <= ~pre_n;', "arm_last  <= pre_n - 1'b1;", 'wave_force_pre_low', 'wave_force'),
                 # op 14 waits PRE samples after arming instead of a whole ring since the restart: with a low PRE it holds
                 # samples older than the restart (the default PRE of 512 gives the same count: the control passes)
    # a CAN record's whole data bytes (bus_pkg CAN_W2_NWHOLE)
    ('can_word_writes', 'rtl/can_rx.sv', "dw_now     <= (fs == bus_pkg::CF_DATA) && (fc[2:0] == 3'd7);",
     "dw_now     <= (fs == bus_pkg::CF_DATA) && ((fc[3:0] == 4'hF) || (fc == f_last_r));", 'can_500k_stuff_bytes', 'can_500k_std'),
                 # data written a word at a time (as B1): a frame that breaks after an odd count leaves its last byte out
    ('can_nwhole_dlc', 'rtl/top.sv', 'can_w2[bus_pkg::CAN_W2_NWHOLE +: bus_pkg::CAN_W2_NWHOLE_W] = cn_nw;',
     'can_w2[bus_pkg::CAN_W2_NWHOLE +: bus_pkg::CAN_W2_NWHOLE_W] = cn_nb;', 'can_500k_stuff_bytes', 'can_500k_std'),
                 # the count taken from the DLC: a broken frame claims the bytes it never had
    # the CAN record's end field, DLC and length as received (bus_pkg CAN_W2_*: the field, the DLC; the record's length)
    ('can_field_data', 'rtl/can_rx.sv', "f_stuff <= 1'b1; field <= fs;", "f_stuff <= 1'b1; field <= bus_pkg::CF_DATA;",
     'can_500k_stuff_bytes', 'can_500k_std'),
                 # a stuff error's record says it ended in the data field, wherever it broke
    ('can_len_nwhole', 'rtl/top.sv', "wire [3:0] can_dw = (cn_nb + 4'd1) >> 1;", "wire [3:0] can_dw = (cn_nw + 4'd1) >> 1;",
     'can_500k_stuff_bytes', 'can_500k_std'),
                 # the record sized by the whole bytes, not by the DLC as received
    ('can_dlc_zeroed', 'rtl/top.sv', 'can_w2[bus_pkg::CAN_W2_DLC +: 4] = cn_dlc;', "can_w2[bus_pkg::CAN_W2_DLC +: 4] = (cn_fs || cn_ff) ? 4'd0 : cn_dlc;",
     'can_500k_stuff_bytes', 'can_500k_std'),
                 # a broken frame's record carries a DLC of 0
    # a trigger only after PRE samples newer than the restart (bus_pkg REG_WAVE_PRE)
    ('wave_pre_511', 'rtl/wave_cap.sv', "pre_last  <= pre_n - 1'b1;", "pre_last  <= AW'(511);", 'wave_pre_restart_sh3', 'wave_rec_sh0'),
                 # the capture arms after 512 samples whatever PRE (the reset PRE's count)
    ('wave_pre_0', 'rtl/wave_cap.sv', "pre_last  <= pre_n - 1'b1;", "pre_last  <= '0;", 'wave_pre_restart_sh3', 'wave_rec_sh0'),
                 # the capture arms at once: a trigger with samples older than the restart before it
    # a CAN record's last whole byte that may hold error-flag bits (bus_pkg CAN_W2_LAST_UNSURE)
    ('can_unsure_never', 'rtl/can_rx.sv', "last_unsure <= any_whole && !aft_full;", "last_unsure <= 1'b0;", 'can_500k_stuff_bytes',
     'can_500k_std'),
                 # never set (as B2): the frames whose last byte the flag completed are not told
    ('can_unsure_short', 'rtl/can_rx.sv', "aft_full   <= (aft == AFT_W'(bus_pkg::CAN_FLAG_REACH));",
     "aft_full   <= (aft == AFT_W'(bus_pkg::CAN_FLAG_REACH - 1));", 'can_500k_stuff_bytes', 'can_500k_std'),
                 # one bit short: an error 4 bits after the byte's end, whose run can take the byte's last bit, not told
    ('can_unsure_long', 'rtl/can_rx.sv', "aft_full   <= (aft == AFT_W'(bus_pkg::CAN_FLAG_REACH));",
     "aft_full   <= (aft == AFT_W'(bus_pkg::CAN_FLAG_REACH + 1));", 'can_500k_stuff_bytes', 'can_500k_std'),
                 # one bit long (a run of 6 counted before the error): an error 5 bits after the byte's end, which cannot reach it, told
    ('can_unsure_data_only', 'rtl/can_rx.sv', "last_unsure <= any_whole && !aft_full;",
     "last_unsure <= any_whole && !aft_full && (fs == bus_pkg::CF_DATA);", 'can_500k_stuff_bytes', 'can_500k_std'),
                 # only a break in the data field: the last byte of 8 completed by a flag whose sixth bit is the CRC's first, not told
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
