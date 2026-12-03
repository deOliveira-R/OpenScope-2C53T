`timescale 1ns/1ps
`ifndef TCO
`define TCO 3
`endif
// Testbench of peak-detect records (op 0B, core D9). The firmware's frames against a model of the two converters,
// and a scoreboard on the record memory's write port.
//
// The converter model counts each converter's samples (one per rising edge of its clock) and gives sample n the
// value of the pattern at n: a sawtooth (one code up per sample, mod 256), the triangle of tb/tb.sv, or a flat line
// with spikes and bursts at chosen sample numbers. Converter B's outputs change TCO ns after its clock rises,
// converter A's after its clock falls (as in tb/tb.sv and on the bench).
//
// The scoreboard (always on) recomputes every point of a peak record from the samples the core takes (adc_front's
// va / vb with cha_q / chb_q: tb/tb.sv checks those against the converter model) and the point boundaries the
// specification gives (peak.sv: from the tick before, or the cycle after a restart, up to the cycle before the
// tick), and compares every min and max word written with it, its address (min words at even addresses, the max
// word after it) and its cycle. It also counts the restarts that fall on each phase of a pair.
// Run with -DTCO=n to change the converters' output delay; +blackbox leaves the scoreboard out (only what the frames
// show is checked), +stop ends at the first failure.
module tb_peak;
  reg clk = 0; always #20 clk = ~clk;                // 25 MHz reference
  reg sclk = 1, cs = 1, mosi = 1; wire miso, cka, ckb, pc0;
  reg [7:0] da = 8'h80, db = 8'h80;                  // converter A's outputs (pins 39..46), converter B's (18..27)
  localparam integer N = core_pkg::DEPTH;            // words per record
  localparam integer NP = core_pkg::DEPTH / 2;       // points per peak record
  localparam real CLK_NS = 1.0e9 / core_pkg::CLK_HZ;
  // ---- patterns
  localparam integer PAT_SAW = 0, PAT_TRI = 1, PAT_FLAT = 2;
  localparam [7:0] TRI_LO = 8'h30, TRI_HI = 8'hD0;   // the triangle of tb/tb.sv: converter B, one code per sample
  localparam [7:0] TRI_OFS = 8'd40;                  // ... converter A carries it plus this
  localparam [7:0] SAW_A0 = 8'h00, SAW_B0 = 8'h55;   // the sawtooth's codes at sample 0 (A, B): the two differ
  localparam [7:0] FLAT_CODE = 8'h80;
  localparam [7:0] SPIKE_HI = 8'hF0, SPIKE_LO = 8'h10;   // spikes and bursts on the flat line
  localparam integer MAXSPK = 96;                    // scheduled spike samples per converter
  integer pat = PAT_SAW;
  integer ns_a = 0, ns_b = 0;                        // samples taken so far by converter A, B
  integer spk_n [0:1][0:MAXSPK-1];                   // [converter: 0 = A, 1 = B]: sample numbers of spikes
  reg [7:0] spk_v [0:1][0:MAXSPK-1];
  integer nspk [0:1];
  integer made_hi [0:1], made_lo [0:1];              // spike samples the converters have produced
  initial begin nspk[0] = 0; nspk[1] = 0; made_hi[0] = 0; made_hi[1] = 0; made_lo[0] = 0; made_lo[1] = 0; end
  function automatic [7:0] tri_at(input integer n);
    integer m, l;
    begin l = TRI_HI - TRI_LO; m = n % (2 * l); tri_at = TRI_LO + ((m < l) ? m : 2 * l - m); end
  endfunction
  function automatic [7:0] pval(input integer conv, input integer n);
    integer i;
    begin
      if (pat == PAT_SAW) pval = (conv ? SAW_B0 : SAW_A0) + n;
      else if (pat == PAT_TRI) pval = conv ? tri_at(n) : tri_at(n) + TRI_OFS;
      else begin
        pval = FLAT_CODE;
        for (i = 0; i < nspk[conv]; i = i + 1) if (spk_n[conv][i] == n) pval = spk_v[conv][i];
      end
    end
  endfunction
  reg [7:0] va_now = 8'h80, vb_now = 8'h80;
  always @(posedge ckb) begin
    ns_b = ns_b + 1; vb_now = pval(1, ns_b);
    if (pat == PAT_FLAT && vb_now == SPIKE_HI) made_hi[1] = made_hi[1] + 1;
    if (pat == PAT_FLAT && vb_now == SPIKE_LO) made_lo[1] = made_lo[1] + 1;
    db <= #(`TCO) vb_now;
  end
  always @(posedge cka) begin
    ns_a = ns_a + 1; va_now = pval(0, ns_a);
    if (pat == PAT_FLAT && va_now == SPIKE_HI) made_hi[0] = made_hi[0] + 1;
    if (pat == PAT_FLAT && va_now == SPIKE_LO) made_lo[0] = made_lo[0] + 1;
  end
  always @(negedge cka) da <= #(`TCO) va_now;
  // a spike AHEAD samples from now on one converter; a burst: LEN samples alternating SPIKE_HI, SPIKE_LO
  task spike(input integer conv, input integer ahead, input [7:0] v);
    begin
      spk_n[conv][nspk[conv]] = (conv ? ns_b : ns_a) + ahead; spk_v[conv][nspk[conv]] = v; nspk[conv] = nspk[conv] + 1;
    end
  endtask
  task burst(input integer conv, input integer ahead, input integer len);
    integer i;
    for (i = 0; i < len; i = i + 1) spike(conv, ahead + i, (i % 2) ? SPIKE_LO : SPIKE_HI);
  endtask
  task spikes_clear;
    begin nspk[0] = 0; nspk[1] = 0; end
  endtask

  GSR GSR(.GSRI(1'b1));
  top dut(.clk25(clk), .cha_clk(cka), .cha_d(da), .chb_clk(ckb), .chb_d(db), .spi_miso(miso), .spi_sclk(sclk),
          .spi_cs_n(cs), .spi_mosi(mosi), .ready_n(pc0), .ctl30(1'b1));

  integer errs = 0;
  task fail(input [8*120-1:0] what);
    begin $display("  FAIL %0s", what); errs = errs + 1; end
  endtask

  // +stop: end at the first failure (the mutation checks)
  reg stop_first = 1'b0;
  initial stop_first = $test$plusargs("stop");

  // ---- scoreboard
  reg sb_on = 1'b0;
  reg [7:0] r_mn_a = core_pkg::LIVE_EMPTY_MIN, r_mx_a = core_pkg::LIVE_EMPTY_MAX;
  reg [7:0] r_mn_b = core_pkg::LIVE_EMPTY_MIN, r_mx_b = core_pkg::LIVE_EMPTY_MAX;
  reg p_minw = 1'b0, p_restart = 1'b0; reg [15:0] p_hi = 16'h0; reg [core_pkg::ADDR_W-1:0] p_addr = '0;
  integer sb_points = 0, sb_bad = 0, sb_empty = 0, sb_holds = 0;
  // restarts in peak mode by cause (a settings write, a re-arm) and by the word written in their cycle; entries
  // into peak mode by the parity of the pointer the normal record left
  integer rs_cfg_min = 0, rs_cfg_max = 0, rs_cfg_other = 0, rs_arm_min = 0, rs_arm_max = 0, rs_arm_other = 0;
  integer enter_odd = 0, enter_even = 0;
  integer sb_samples = 0;                            // converter A samples in the points checked
  integer sb_npt = 0;                                // ... in the point being gathered
  reg sa, sbv, minw, exp_sec, held_d = 1'b0;
  always @(posedge dut.clk) begin
    sa = dut.va && !dut.rst; sbv = dut.vb && !dut.rst;
    minw = dut.peak_on && dut.tick && !dut.held;
    exp_sec = p_minw && !p_restart;
    if (sb_on) begin
      if (dut.sec !== exp_sec) begin
        sb_bad = sb_bad + 1; if (sb_bad < 10) $display("  FAIL scoreboard t=%0t: max word due %0d, core %0d", $time, exp_sec, dut.sec);
      end
      if (exp_sec && (dut.we !== 1'b1 || dut.wp !== p_addr + 1'b1 || dut.wd !== p_hi)) begin
        sb_bad = sb_bad + 1;
        if (sb_bad < 10) $display("  FAIL scoreboard t=%0t: max word %h at %0d, expected %h at %0d", $time, dut.wd, dut.wp, p_hi, p_addr + 1);
      end
      if (minw) begin
        sb_points = sb_points + 1; sb_samples = sb_samples + sb_npt;
        if (r_mn_a > r_mx_a) sb_empty = sb_empty + 1;
        if (dut.we !== 1'b1 || dut.wp[0] !== 1'b0 || dut.wd !== {r_mn_b, r_mn_a}) begin
          sb_bad = sb_bad + 1;
          if (sb_bad < 10) $display("  FAIL scoreboard t=%0t: min word %h at %0d, expected %h at an even address", $time, dut.wd, dut.wp, {r_mn_b, r_mn_a});
        end
        p_hi = {r_mx_b, r_mx_a}; p_addr = dut.wp;
      end
      if (dut.peak_on && dut.we && !minw && !exp_sec) begin
        sb_bad = sb_bad + 1; if (sb_bad < 10) $display("  FAIL scoreboard t=%0t: a word written outside a point", $time);
      end
      if (dut.peak_on && dut.restart && dut.cfg_ev) begin
        if (minw) rs_cfg_min = rs_cfg_min + 1; else if (exp_sec) rs_cfg_max = rs_cfg_max + 1; else rs_cfg_other = rs_cfg_other + 1;
      end else if (dut.peak_on && dut.restart) begin
        if (minw) rs_arm_min = rs_arm_min + 1; else if (exp_sec) rs_arm_max = rs_arm_max + 1; else rs_arm_other = rs_arm_other + 1;
      end
      if (dut.restart && dut.peak_ld && !dut.peak_on) begin if (dut.wp[0]) enter_odd = enter_odd + 1; else enter_even = enter_even + 1; end
      // a peak record is held at the end of a point: the seam is even
      if (dut.held && !held_d && dut.peak_on) begin
        sb_holds = sb_holds + 1;
        if (dut.wp[0] !== 1'b0) begin sb_bad = sb_bad + 1; $display("  FAIL scoreboard t=%0t: peak record held at the odd address %0d", $time, dut.wp); end
      end
    end
    held_d = dut.held;
    // the reference point: restarted by the tick, and in the cycle after a restart
    if (dut.tick || p_restart) begin
      r_mn_a = sa ? dut.cha_q : core_pkg::LIVE_EMPTY_MIN; r_mx_a = sa ? dut.cha_q : core_pkg::LIVE_EMPTY_MAX;
      r_mn_b = sbv ? dut.chb_q : core_pkg::LIVE_EMPTY_MIN; r_mx_b = sbv ? dut.chb_q : core_pkg::LIVE_EMPTY_MAX;
      sb_npt = sa ? 1 : 0;
    end else begin
      if (sa && dut.cha_q < r_mn_a) r_mn_a = dut.cha_q;
      if (sa && dut.cha_q > r_mx_a) r_mx_a = dut.cha_q;
      if (sbv && dut.chb_q < r_mn_b) r_mn_b = dut.chb_q;
      if (sbv && dut.chb_q > r_mx_b) r_mx_b = dut.chb_q;
      if (sa) sb_npt = sb_npt + 1;
    end
    p_minw = minw; p_restart = dut.restart;
  end

  always @(errs or sb_bad) if (stop_first && errs + sb_bad > 0) begin
    #1 $display("STOPPED at the first failure, %0t ps", $time); $finish;
  end

  // ---- the firmware's frames (as tb/tb.sv)
  reg [7:0] rx [0:N+3]; integer j;
  task frame2(input [7:0] op, input [7:0] val, input [7:0] val2, input integer len);   // len = bytes after the opcode
    integer t; reg [7:0] o, r;
    begin
      cs = 0; #20;
      for (t = 0; t < len + 1; t = t + 1) begin
        o = (t == 0) ? op : (t == 1 ? val : (t == 2 ? val2 : 8'hFF));
        for (j = 7; j >= 0; j = j - 1) begin sclk = 0; mosi = o[j]; #8; sclk = 1; r[j] = miso; #8; end
        rx[t] = r; #30;
      end
      #20; cs = 1; #100;
    end
  endtask
  task frame(input [7:0] op, input [7:0] val, input integer len);
    frame2(op, val, 8'hFF, len);
  endtask
  task set_p(input integer p);
    frame2(core_pkg::OP_TPOS, 8'(p >> 8), 8'(p), 2);
  endtask

  // ---- records
  reg [7:0] A [0:N-1]; reg [7:0] B [0:N-1]; reg [7:0] ha1, ha2, hb1, hb2; integer seam, k;
  // the mask a firmware that knows only D8 applies to byte 1 (D8's SEAM_B1_MASK)
  localparam [7:0] D8_SEAM_B1_MASK = 8'hF4;
  task read_pair;
    begin
      frame(core_pkg::OP_REC_A, 8'hFF, N + 2); for (k = 0; k < N; k = k + 1) A[k] = rx[core_pkg::REC_FIRST_SAMPLE + k];
      ha1 = rx[core_pkg::SEAM_I_HI]; ha2 = rx[core_pkg::SEAM_I_LO];
      frame(core_pkg::OP_REC_B, 8'hFF, N + 2); for (k = 0; k < N; k = k + 1) B[k] = rx[core_pkg::REC_FIRST_SAMPLE + k];
      hb1 = rx[core_pkg::SEAM_I_HI]; hb2 = rx[core_pkg::SEAM_I_LO];
      seam = {hb1 & core_pkg::SEAM_HI_MASK, hb2};
    end
  endtask
  task read_hdr;                                     // the seam bytes only: short frames (they re-arm all the same)
    begin
      frame(core_pkg::OP_REC_A, 8'hFF, 2); ha1 = rx[core_pkg::SEAM_I_HI]; ha2 = rx[core_pkg::SEAM_I_LO];
      frame(core_pkg::OP_REC_B, 8'hFF, 2); hb1 = rx[core_pkg::SEAM_I_HI]; hb2 = rx[core_pkg::SEAM_I_LO];
      seam = {hb1 & core_pkg::SEAM_HI_MASK, hb2};
    end
  endtask
  // the header of op 05 (a held record): valid, peak and forced as expected, the seam even in a peak record, and a
  // firmware that knows only D8 sees no seam in a peak record and the same seam as before in a normal one
  task hdr(input integer want_peak, input integer want_forced, input [8*64-1:0] what);
    begin
      if ((hb1 & core_pkg::SEAM_B1_MASK) !== core_pkg::SEAM_VALID) begin $display("  FAIL %0s: no held record, byte 1 %h", what, hb1); errs = errs + 1; end
      else begin
        if (((hb1 & core_pkg::SEAM_PEAK) != 0) !== (want_peak != 0)) begin $display("  FAIL %0s: byte 1 %h, peak expected %0d", what, hb1, want_peak); errs = errs + 1; end
        if (((hb1 & core_pkg::SEAM_FORCED) != 0) !== (want_forced != 0)) begin $display("  FAIL %0s: byte 1 %h, forced expected %0d", what, hb1, want_forced); errs = errs + 1; end
        if (want_peak && seam[0]) begin $display("  FAIL %0s: odd seam %0d in a peak record", what, seam); errs = errs + 1; end
        if (((hb1 & D8_SEAM_B1_MASK) == core_pkg::SEAM_VALID) !== !want_peak) begin $display("  FAIL %0s: a D8 firmware would read byte 1 %h wrongly", what, hb1); errs = errs + 1; end
        if (ha1 & core_pkg::SEAM_VALID) if (ha1 !== hb1 || ha2 !== hb2) begin $display("  FAIL %0s: op 04 and op 05 headers differ", what); errs = errs + 1; end
      end
    end
  endtask
  // word w (0 = min, 1 = max) of point j, counted from the seam, of converter conv
  function automatic [7:0] pt(input integer conv, input integer jj, input integer w);
    integer i;
    begin i = (seam + 2 * jj + w) % N; pt = conv ? B[i] : A[i]; end
  endfunction
  // A peak record of the sawtooth, n samples per point: point j holds the codes x + n j .. x + n j + n - 1 (mod 256),
  // so (x + n j, x + n j + n - 1), or (00, FF) where they wrap. A sample lost or doubled at a boundary, a min word
  // read as a max (a pair cut), or points not reset all break this. Point 0 may be the first after a restart, cut
  // short by it or made longer by a settings write (the timebase starts over): only its end is checked.
  task check_saw(input integer n, input [8*64-1:0] what);
    integer conv, jj, x, xj, an, bad; reg [7:0] emn, emx, mn, mx;
    begin
      for (conv = 0; conv < 2; conv = conv + 1) begin
        an = -1;
        for (jj = 1; jj < NP && an < 0; jj = jj + 1) if (pt(conv, jj, 0) <= pt(conv, jj, 1) && pt(conv, jj, 1) - pt(conv, jj, 0) == n - 1) an = jj;
        bad = 0;
        if (an < 0) begin bad = 1; $display("    %0s %s: no point spans the %0d codes of %0d samples", what, conv ? "B" : "A", n, n); end
        else begin
          x = pt(conv, an, 0) - n * an;
          for (jj = 0; jj < NP; jj = jj + 1) begin
            xj = (x + n * jj) & 255; mn = pt(conv, jj, 0); mx = pt(conv, jj, 1);
            if (xj + n - 1 <= 255) begin emn = xj; emx = xj + n - 1; end else begin emn = 8'h00; emx = 8'hFF; end
            if (jj == 0) begin
              if (!((mx == ((xj + n - 1) & 255) && mn <= mx) || (mn == 8'h00 && mx == 8'hFF))) begin
                bad = bad + 1; $display("    %0s %s point 0: %h..%h, ending at %h expected", what, conv ? "B" : "A", mn, mx, 8'(xj + n - 1));
              end
            end
            else if (mn !== emn || mx !== emx) begin
              bad = bad + 1;
              if (bad < 4) $display("    %0s %s point %0d: %h..%h, expected %h..%h", what, conv ? "B" : "A", jj, mn, mx, emn, emx);
            end
          end
        end
        if (bad) begin $display("  FAIL %0s: converter %s, %0d points not the sawtooth's", what, conv ? "B" : "A", bad); errs = errs + 1; end
      end
    end
  endtask
  // A peak record of the triangle, n samples per point: there is a sample number s0 for which point j holds the
  // samples s0 + n j .. s0 + n j + n - 1 of the triangle for every j from 1 on. Point 0 is left out: it may be the
  // first after a restart, which a restart cuts short or a settings write makes longer (the timebase starts over).
  task check_tri(input integer n, input [8*64-1:0] what);
    integer conv, s0, jj, t, ok, found, per; reg [7:0] v, mn, mx;
    begin
      per = 2 * (TRI_HI - TRI_LO);
      for (conv = 0; conv < 2; conv = conv + 1) begin
        found = 0;
        for (s0 = 0; s0 < per && !found; s0 = s0 + 1) begin
          ok = 1;
          for (jj = 0; jj < NP && ok; jj = jj + 1) begin
            mn = 8'hFF; mx = 8'h00;
            for (t = 0; t < n; t = t + 1) begin
              v = conv ? tri_at(s0 + n * jj + t) : tri_at(s0 + n * jj + t) + TRI_OFS;
              if (v < mn) mn = v; if (v > mx) mx = v;
            end
            if (jj > 0 && (pt(conv, jj, 0) !== mn || pt(conv, jj, 1) !== mx)) ok = 0;
          end
          found = ok;
        end
        if (!found) begin $display("  FAIL %0s: converter %s, the points are not the triangle's", what, conv ? "B" : "A"); errs = errs + 1; end
      end
    end
  endtask
  // A peak record of the flat line with spikes: returns the points showing a spike up, down, both (a burst) and
  // the bad points (any other value, or min > max)
  integer f_hi, f_lo, f_both, f_bad;
  task count_flat(input integer conv);
    integer jj; reg [7:0] mn, mx;
    begin
      f_hi = 0; f_lo = 0; f_both = 0; f_bad = 0;
      for (jj = 0; jj < NP; jj = jj + 1) begin
        mn = pt(conv, jj, 0); mx = pt(conv, jj, 1);
        if (mn == FLAT_CODE && mx == FLAT_CODE) ;
        else if (mn == FLAT_CODE && mx == SPIKE_HI) f_hi = f_hi + 1;
        else if (mn == SPIKE_LO && mx == FLAT_CODE) f_lo = f_lo + 1;
        else if (mn == SPIKE_LO && mx == SPIKE_HI) f_both = f_both + 1;
        else f_bad = f_bad + 1;
      end
    end
  endtask
  // The trigger crossing in a peak record: in point NP - p from the seam (its min word at seam + DEPTH - 2p). The
  // trigger looks at every sample; on the triangle (monotonic for many points around a crossing) the crossing
  // point is the first whose max reaches the level (rising) or whose min falls below it (falling).
  task check_cross(input integer p, input integer conv, input integer rising, input [7:0] lvl, input [8*64-1:0] what);
    integer c; reg [7:0] mn0, mx0, mn1, mx1;
    begin
      c = NP - p; mn0 = pt(conv, c - 1, 0); mx0 = pt(conv, c - 1, 1); mn1 = pt(conv, c, 0); mx1 = pt(conv, c, 1);
      if (rising ? !(mx0 < lvl && mx1 >= lvl) : !(mn0 >= lvl && mn1 < lvl)) begin
        $display("  FAIL %0s: points %0d, %0d before / at the crossing: %h..%h, %h..%h, level %h", what, c - 1, c, mn0, mx0, mn1, mx1, lvl); errs = errs + 1;
      end
    end
  endtask
  task e0_check(input integer want_p, input integer want_acq, input [8*64-1:0] what);
    begin
      frame(core_pkg::OP_DBG_STAT, 8'hFF, core_pkg::DBG_I_ACQ + 1);
      if ({rx[core_pkg::DBG_I_TPOS_HI], rx[core_pkg::DBG_I_TPOS_LO]} !== 16'(want_p) || rx[core_pkg::DBG_I_ACQ] !== 8'(want_acq)
          || rx[core_pkg::DBG_I_ACQ + 1] !== 8'h00)
        begin $display("  FAIL %0s: E0 P %h%h, reg 0B %h, then %h", what, rx[core_pkg::DBG_I_TPOS_HI], rx[core_pkg::DBG_I_TPOS_LO], rx[core_pkg::DBG_I_ACQ], rx[core_pkg::DBG_I_ACQ + 1]); errs = errs + 1; end
    end
  endtask
  // time to fill a record: DEPTH words at d cycles per point, with margin for the PRE part and a crossing
  function real fill_ns(input integer d);
    fill_ns = 1.25 * NP * d * CLK_NS + 4000.0;
  endfunction

  // ---- the tests
  localparam [7:0] TB_DIV1 = 8'h04;                  // a timebase with divider 1: no room for peak
  localparam [7:0] TB_DIV5 = 8'h06;                  // divider 5, the fastest peak timebase
  localparam [7:0] TB_MID = 8'h0A;                   // divider 100
  localparam [7:0] TB_SLOW = 8'h14;                  // divider 250000, the slowest
  localparam integer DIV5 = 5, DIV_MID = 100, DIV_SLOW = 250000;   // their dividers (core_pkg tb_divider)
  localparam integer DIV_FORCED = core_pkg::PEAK_MIN_DIV;   // no timebase code has it: forced into the timebase
  localparam integer SLOW_POINTS = 4;                // points checked at the slowest timebase (2 ms each)
  localparam [7:0] LVL = 8'h90;                      // trigger level inside both converters' ranges
  localparam [7:0] LVL_NEVER = 8'hFC;                // a level no pattern reaches (rising only): records only by op 09
  localparam [7:0] ACQ_ON = core_pkg::ACQ_PEAK, ACQ_OFF = 8'h00;
  localparam integer SAW_P = 100;                    // P of the sawtooth records
  integer i, conv, rising, ti, n_rec, cur_p, pk0, pk1, pk2;
  integer tp_set [0:4];  integer tp_req [0:4]; integer tp_reg [0:4]; integer tp_eff [0:4];
  initial begin
    tp_set[0] = core_pkg::TPOS_MIN; tp_set[1] = 100; tp_set[2] = 256; tp_set[3] = 500; tp_set[4] = core_pkg::TPOS_MAX_PEAK;
    // requests, what the register keeps (E0 reads it), and the points a peak record then uses
    tp_req[0] = 0; tp_req[1] = 1; tp_req[2] = 512; tp_req[3] = 600; tp_req[4] = 16'hFFFF;
    tp_reg[0] = core_pkg::TPOS_MIN; tp_reg[1] = core_pkg::TPOS_MIN; tp_reg[2] = 512; tp_reg[3] = 600; tp_reg[4] = core_pkg::TPOS_MAX;
    tp_eff[0] = core_pkg::TPOS_MIN; tp_eff[1] = core_pkg::TPOS_MIN; tp_eff[2] = core_pkg::TPOS_MAX_PEAK;
    tp_eff[3] = core_pkg::TPOS_MAX_PEAK; tp_eff[4] = core_pkg::TPOS_MAX_PEAK;
  end
  // The sawtooth's crossing (rising only, source A): code LVL, one sample, lies in point NP - P
  task check_saw_cross(input integer p, input [8*64-1:0] what);
    reg [7:0] mn, mx;
    begin
      mn = pt(0, NP - p, 0); mx = pt(0, NP - p, 1);
      if (!(mn <= LVL && LVL <= mx)) begin $display("  FAIL %0s: the crossing point %0d holds %h..%h, not %h", what, NP - p, mn, mx, LVL); errs = errs + 1; end
    end
  endtask
  // one triggered peak record of the sawtooth, n samples per point, read and checked
  task saw_record(input integer n, input [8*64-1:0] what);
    begin
      #(fill_ns(n)); read_pair; hdr(1, 0, what); check_saw(n, what); check_saw_cross(SAW_P, what);
      if (n == DIV5) check_cross(SAW_P, 0, 1, LVL, what);
    end
  endtask
  // A forced peak record of the flat line with spikes (isolated, one sample each, at known sample numbers) and a
  // burst on A: every spike in exactly one point, the burst's points showing both. The spikes lie well inside the
  // record (op 09 right after the restart: it is held exactly DEPTH words after it).
  localparam integer NSPK = 12;                      // isolated spikes per converter and record, up and down in turn
  localparam integer BURST_LEN = 9;                  // samples in the burst, up and down in turn
  localparam integer SPK_FROM_DIV = 16;              // the first spike 1/16 of the record after the request ...
  localparam integer SPK_SPAN_NUM = 5, SPK_SPAN_DEN = 8;   // ... the last within 5/8 of it
  task spike_record(input integer n, input [8*64-1:0] what);
    integer gap, s0, nb;
    begin
      pat = PAT_FLAT; spikes_clear;
      frame(core_pkg::OP_LEVEL, LVL_NEVER, 1); frame(core_pkg::OP_FORCE, 8'hFF, 0);   // a restart, then op 09 at once
      gap = NP * n * SPK_SPAN_NUM / SPK_SPAN_DEN / (NSPK + 1);
      for (i = 0; i < NSPK; i = i + 1) begin
        spike(0, NP * n / SPK_FROM_DIV + gap * i, (i % 2) ? SPIKE_LO : SPIKE_HI);
        spike(1, NP * n / SPK_FROM_DIV + gap * i + gap / 2, (i % 2) ? SPIKE_HI : SPIKE_LO);
      end
      burst(0, NP * n / SPK_FROM_DIV + gap * NSPK, BURST_LEN);
      s0 = made_hi[0] + made_lo[0] + made_hi[1] + made_lo[1];
      #(NP * n * CLK_NS + 4000.0);
      read_pair; hdr(1, 1, what);
      if (made_hi[0] + made_lo[0] + made_hi[1] + made_lo[1] - s0 != 2 * NSPK + BURST_LEN) begin $display("  FAIL %0s: the spikes were not all made", what); errs = errs + 1; end
      nb = (BURST_LEN + n - 1) / n;                   // points the burst covers: this, or one more
      count_flat(1);
      $display("  %0s, B: %0d points with a spike up, %0d down, %0d with both, %0d other", what, f_hi, f_lo, f_both, f_bad);
      if (f_hi != NSPK / 2 || f_lo != NSPK / 2 || f_both != 0 || f_bad != 0) begin $display("  FAIL %0s: B's spikes not each in exactly one point", what); errs = errs + 1; end
      count_flat(0);
      $display("  %0s, A: %0d points with a spike up, %0d down, %0d with both, %0d other (the burst: %0d or %0d points)", what, f_hi, f_lo, f_both, f_bad, nb, nb + 1);
      if (f_bad != 0 || f_hi + f_lo + f_both - NSPK < nb || f_hi + f_lo + f_both - NSPK > nb + 1 || f_both == 0)
        begin $display("  FAIL %0s: A's spikes and burst not where they belong", what); errs = errs + 1; end
      spikes_clear; pat = PAT_SAW;
      frame(core_pkg::OP_LEVEL, LVL, 1);
    end
  endtask
  // one peak record with the trigger on converter conv, rising or falling only, P set: the crossing point
  task tri_record(input integer p_req, input integer p_eff, input integer conv, input integer rising, input [8*64-1:0] what);
    begin
      frame(core_pkg::OP_SOURCE, conv, 1); frame(core_pkg::OP_EDGE, rising ? core_pkg::EDGE_RISING : core_pkg::EDGE_FALLING, 1);
      set_p(p_req); #(fill_ns(DIV5));
      read_pair; hdr(1, 0, what); check_cross(p_eff, conv, rising, LVL, what); check_tri(DIV5, what);
    end
  endtask
  // a normal record (peak asked for where it cannot work, or switched off): crossing at seam + DEPTH - P, and the
  // triangle n codes from one sample to the next but at its turns (a peak record's words step by n - 1 and 1)
  task normal_record(input integer p, input integer n, input integer rising, input real wait_ns, input [8*64-1:0] what);
    integer big, d, kk, turns; reg [7:0] c0, c1;
    begin
      #(wait_ns); read_pair; hdr(0, 0, what);
      c0 = A[(seam + N - p - 1) % N]; c1 = A[(seam + N - p) % N];
      if (rising ? !(c0 < LVL && c1 >= LVL) : !(c0 >= LVL && c1 < LVL)) begin $display("  FAIL %0s: %h, %h at the crossing", what, c0, c1); errs = errs + 1; end
      big = 0;
      for (kk = 0; kk < N - 1; kk = kk + 1) begin
        d = A[(seam + kk + 1) % N] - A[(seam + kk) % N]; if (d < 0) d = -d;
        if (d != n) big = big + 1;
      end
      turns = N * n / (TRI_HI - TRI_LO) + 1;
      if (big > 2 * turns) begin $display("  FAIL %0s: %0d steps not of %0d codes: not a normal record", what, big, n); errs = errs + 1; end
    end
  endtask

  localparam [7:0] GLITCH_LVL_UP = 8'hC0, GLITCH_LVL_DOWN = 8'h40;   // levels only a spike crosses (flat line 80)
  localparam integer GLITCHES = 10, GLITCH_GAP = 37;   // normal-record glitch test: spikes, samples apart
  localparam integer SWEEP = 48;                     // restarts per alignment sweep
  localparam real SWEEP_STEP = 0.85;                 // ns between their offsets: 48 steps cover 40 ns, a point at divider 5
  localparam integer FULL_EVERY = 6;                 // a whole record read and checked for every this many
  localparam real SWEEP_WAIT = 3000.0;               // ns of the previous mode before op 0B, plus the offset
  initial begin
    #300000;
    sb_on = !$test$plusargs("blackbox");               // +blackbox: only what the frames show is checked
    // ---- identity and read-back before any op 0B
    frame(core_pkg::OP_IDENT, 8'hFF, core_pkg::ID_I_CHECK);
    $display("E2: tag %h caps %h", rx[core_pkg::ID_I_TAG], rx[core_pkg::ID_I_CAPS]);
    if (rx[core_pkg::ID_I_CAPS] !== core_pkg::CAPS || (core_pkg::CAPS & core_pkg::CAP_PEAK) == 0 || rx[core_pkg::ID_I_TAG] !== dut.TAG
        || rx[core_pkg::ID_I_PROTO] !== core_pkg::PROTO_VER) fail("identity");
    e0_check(core_pkg::RST_TPOS, ACQ_OFF, "before op 0B");
    frame(core_pkg::OP_TIMEBASE, TB_DIV5, 1); frame(core_pkg::OP_SOURCE, 8'h00, 1); frame(core_pkg::OP_LEVEL, LVL, 1);
    frame(core_pkg::OP_EDGE, core_pkg::EDGE_RISING, 1); set_p(SAW_P);
    // ---- (a) every point against the samples: divider 5, the mid divider, PEAK_MIN_DIV (forced), the slowest
    $display("(a) sawtooth records, every word on the scoreboard:");
    pat = PAT_SAW; frame(core_pkg::OP_ACQ, ACQ_ON, 1); e0_check(SAW_P, ACQ_ON, "after op 0B 01");
    for (n_rec = 0; n_rec < 3; n_rec = n_rec + 1) saw_record(DIV5, "divider 5");
    frame(core_pkg::OP_TIMEBASE, TB_MID, 1);
    for (n_rec = 0; n_rec < 2; n_rec = n_rec + 1) saw_record(DIV_MID, "divider 100");
    force dut.u_tb.div = 18'(DIV_FORCED); frame(core_pkg::OP_TIMEBASE, TB_DIV5, 1);
    for (n_rec = 0; n_rec < 2; n_rec = n_rec + 1) saw_record(DIV_FORCED, "divider 2 (forced)");
    spike_record(DIV_FORCED, "divider 2 (forced), spikes");
    // (div follows the timebase code again only once the code changes)
    release dut.u_tb.div; frame(core_pkg::OP_TIMEBASE, TB_MID, 1); frame(core_pkg::OP_TIMEBASE, TB_DIV5, 1);
    spike_record(DIV5, "divider 5, spikes");
    frame(core_pkg::OP_TIMEBASE, TB_MID, 1); spike_record(DIV_MID, "divider 100, spikes");
    //     the slowest: a record takes 1 s; the scoreboard checks SLOW_POINTS points, with spikes and a burst in them
    frame(core_pkg::OP_TIMEBASE, TB_SLOW, 1); pat = PAT_FLAT; spikes_clear;
    pk0 = sb_points; pk1 = sb_bad;
    for (i = 0; i < SLOW_POINTS; i = i + 1) begin
      spike(0, DIV_SLOW * i + DIV_SLOW / 3, SPIKE_HI); spike(1, DIV_SLOW * i + DIV_SLOW / 2, SPIKE_LO);
    end
    burst(0, DIV_SLOW * (SLOW_POINTS - 1) - BURST_LEN / 2, BURST_LEN);   // across a point boundary, about
    #((SLOW_POINTS + 1) * DIV_SLOW * CLK_NS);
    $display("  slowest timebase: %0d points on the scoreboard, %0d mismatches", sb_points - pk0, sb_bad - pk1);
    if (sb_on && sb_points - pk0 < SLOW_POINTS) fail("too few points at the slowest timebase");
    spikes_clear; pat = PAT_SAW; frame(core_pkg::OP_TIMEBASE, TB_DIV5, 1);
    $display("  scoreboard so far: %0d points, %0d mismatches, %0d without a sample", sb_points, sb_bad, sb_empty);

    // ---- (b) pairs stay aligned: restarts at every phase of a pair
    $display("(b) alignment:");
    //     op 0B 01 from normal records at swept offsets (the prototype failed at 8-40 ns): the normal capture
    //     leaves the pointer odd or even, the tick at any phase
    for (i = 0; i < SWEEP; i = i + 1) begin
      frame(core_pkg::OP_ACQ, ACQ_OFF, 1); #(SWEEP_WAIT + i * SWEEP_STEP);
      frame(core_pkg::OP_ACQ, ACQ_ON, 1); #(fill_ns(DIV5));
      if (i % FULL_EVERY == 0) begin read_pair; check_saw(DIV5, "op 0B swept"); end else read_hdr;
      hdr(1, 0, "op 0B swept");
    end
    //     settings writes in peak mode at swept offsets (the level, written again: a restart)
    for (i = 0; i < SWEEP; i = i + 1) begin
      #(SWEEP_WAIT + i * SWEEP_STEP); frame(core_pkg::OP_LEVEL, LVL, 1); #(fill_ns(DIV5));
      if (i % FULL_EVERY == 0) begin read_pair; check_saw(DIV5, "level write swept"); end else read_hdr;
      hdr(1, 0, "level write swept");
    end
    //     re-arms while the capture writes: op 04 on a held record starts a pair, a level write restarts the
    //     capture, and the op 05 that ends the pair (a re-arm) comes at swept offsets; then the next record
    for (i = 0; i < SWEEP; i = i + 1) begin
      #(fill_ns(DIV5));
      frame(core_pkg::OP_REC_A, 8'hFF, 2); frame(core_pkg::OP_LEVEL, LVL, 1); #(i * SWEEP_STEP); frame(core_pkg::OP_REC_B, 8'hFF, 2);
      #(fill_ns(DIV5));
      if (i % FULL_EVERY == 0) begin read_pair; check_saw(DIV5, "re-arm swept"); end else read_hdr;
      hdr(1, 0, "re-arm swept");
    end
    //     op 09 at swept offsets (not a restart: the hold waits for the end of a point); the triangle never
    //     reaches LVL_NEVER
    pat = PAT_TRI; frame(core_pkg::OP_LEVEL, LVL_NEVER, 1);
    for (i = 0; i < SWEEP; i = i + 1) begin
      #(fill_ns(DIV5) + i * SWEEP_STEP); frame(core_pkg::OP_FORCE, 8'hFF, 0); #400;
      if (i % FULL_EVERY == 0) begin read_pair; check_tri(DIV5, "op 09 swept"); end else read_hdr;
      hdr(1, 1, "op 09 swept");
    end
    pat = PAT_SAW; frame(core_pkg::OP_LEVEL, LVL, 1);
    $display("  restarts in peak mode by a settings write: %0d in the cycle of a min word, %0d of a max word, %0d between points", rs_cfg_min, rs_cfg_max, rs_cfg_other);
    $display("  restarts in peak mode by a re-arm: %0d in the cycle of a min word, %0d of a max word, %0d between points", rs_arm_min, rs_arm_max, rs_arm_other);
    $display("  entries into peak mode with the pointer odd: %0d, even: %0d; %0d peak records held, every one at an even address unless a FAIL says otherwise",
             enter_odd, enter_even, sb_holds);
    if (sb_on && (rs_cfg_min == 0 || rs_cfg_max == 0 || rs_arm_min == 0 || rs_arm_max == 0 || enter_odd == 0 || enter_even == 0))
      fail("the sweeps missed a phase of the pair or a parity of the pointer");

    // ---- (c) the trigger in points: P, both converters, both edges, on the triangle
    $display("(c) trigger position in points:");
    pat = PAT_TRI;
    for (ti = 0; ti < 5; ti = ti + 1)
      for (conv = 0; conv < 2; conv = conv + 1)
        for (rising = 0; rising < 2; rising = rising + 1) begin
          tri_record(tp_set[ti], tp_set[ti], conv, rising, "P set");
          $display("  P %0d, trigger on %s, %s only: crossing point checked", tp_set[ti], conv ? "B" : "A", rising ? "rising" : "falling");
        end
    frame(core_pkg::OP_SOURCE, 8'h00, 1);
    for (ti = 0; ti < 5; ti = ti + 1) begin
      tri_record(tp_req[ti], tp_eff[ti], 0, 1, "P clamped");
      e0_check(tp_reg[ti], ACQ_ON, "P clamped");
      $display("  op 0A %h: register %0d, peak records %0d points", tp_req[ti][15:0], tp_reg[ti], tp_eff[ti]);
    end
    //     a glitch narrower than a point triggers: the flat line below the level, one sample above it (below it
    //     for falling), at each of the DIV5 places it can take in a point
    pat = PAT_FLAT; set_p(SAW_P); pk0 = 0;
    for (conv = 0; conv < 2; conv = conv + 1)
      for (rising = 0; rising < 2; rising = rising + 1)
        for (ti = 0; ti < DIV5; ti = ti + 1) begin
          spikes_clear; frame(core_pkg::OP_SOURCE, conv, 1);
          frame(core_pkg::OP_LEVEL, rising ? GLITCH_LVL_UP : GLITCH_LVL_DOWN, 1);
          frame(core_pkg::OP_EDGE, rising ? core_pkg::EDGE_RISING : core_pkg::EDGE_FALLING, 1);
          spike(conv, NP * DIV5 + ti, rising ? SPIKE_HI : SPIKE_LO);   // after PRE, one more sample each time
          #(fill_ns(DIV5) + NP * DIV5 * CLK_NS);
          read_pair; hdr(1, 0, "glitch");
          count_flat(conv);
          if (f_hi + f_lo != 1 || f_bad != 0 || pt(conv, NP - SAW_P, rising ? 1 : 0) !== (rising ? SPIKE_HI : SPIKE_LO))
            begin $display("  FAIL glitch on %s, %s, place %0d: not in the crossing point (%0d up, %0d down)", conv ? "B" : "A", rising ? "up" : "down", ti, f_hi, f_lo); errs = errs + 1; end
          else pk0 = pk0 + 1;
        end
    $display("  one-sample glitches (both converters, up and down, %0d places in a point): %0d of %0d triggered, each in the crossing point", DIV5, pk0, 4 * DIV5);
    //     either direction (what the firmware's arm burst writes): a glitch, then the triangle
    spikes_clear; frame(core_pkg::OP_SOURCE, 8'h00, 1); frame(core_pkg::OP_LEVEL, GLITCH_LVL_UP, 1);
    frame(core_pkg::OP_EDGE, core_pkg::EDGE_EITHER, 1);
    spike(0, NP * DIV5, SPIKE_HI); #(fill_ns(DIV5) + NP * DIV5 * CLK_NS);
    read_pair; hdr(1, 0, "glitch, either direction"); count_flat(0);
    if (f_hi != 1 || f_lo != 0 || f_bad != 0 || pt(0, NP - SAW_P, 1) !== SPIKE_HI) fail("glitch, either direction: not in the crossing point");
    else $display("  either direction: a one-sample glitch triggers, in the crossing point");
    spikes_clear; pat = PAT_TRI; frame(core_pkg::OP_LEVEL, LVL, 1); #(fill_ns(DIV5));
    read_pair; hdr(1, 0, "triangle, either direction"); check_tri(DIV5, "triangle, either direction");
    begin : either
      reg [7:0] mn0, mx0, mn1, mx1;
      mn0 = pt(0, NP - SAW_P - 1, 0); mx0 = pt(0, NP - SAW_P - 1, 1); mn1 = pt(0, NP - SAW_P, 0); mx1 = pt(0, NP - SAW_P, 1);
      if (!((mx0 < LVL && mx1 >= LVL) || (mn0 >= LVL && mn1 < LVL))) fail("triangle, either direction: no crossing in the crossing point");
      else $display("  either direction: the triangle's crossing point, %0s", (mx1 >= LVL && mx0 < LVL) ? "rising" : "falling");
    end
    frame(core_pkg::OP_EDGE, core_pkg::EDGE_RISING, 1);

    // ---- (d) normal -> peak -> normal with P = 600: 600 samples, 511 points, 600 samples; E0 reads 600
    $display("(d) mode switch with P = 600:");
    cur_p = 600; set_p(cur_p); frame(core_pkg::OP_ACQ, ACQ_OFF, 1);
    normal_record(cur_p, DIV5, 1, 1.25 * N * DIV5 * CLK_NS, "normal, P 600"); e0_check(cur_p, ACQ_OFF, "normal, P 600");
    frame(core_pkg::OP_ACQ, ACQ_ON, 1); #(fill_ns(DIV5)); read_pair; hdr(1, 0, "peak, P 600"); check_cross(core_pkg::TPOS_MAX_PEAK, 0, 1, LVL, "peak, P 600"); check_tri(DIV5, "peak, P 600");
    e0_check(cur_p, ACQ_ON, "peak, P 600");
    frame(core_pkg::OP_ACQ, ACQ_OFF, 1);
    normal_record(cur_p, DIV5, 1, 1.25 * N * DIV5 * CLK_NS, "normal again, P 600"); e0_check(cur_p, ACQ_OFF, "normal again, P 600");
    //     a normal record at divider 5 holds one sample in five, and its trigger looks at those only: a spike
    //     between two stored samples is no crossing. Spikes GLITCH_GAP samples apart (not a multiple of 5) fall on
    //     every phase of the ticks; the record must trigger on the first stored one, and on nothing before it.
    //     The first spike is moved by one sample each time, so most runs start with spikes that are not stored.
    pat = PAT_FLAT; pk0 = 0;
    for (ti = 0; ti < DIV5; ti = ti + 1) begin
      spikes_clear; frame(core_pkg::OP_LEVEL, GLITCH_LVL_UP, 1);
      for (i = 0; i < GLITCHES; i = i + 1) spike(0, N * DIV5 + ti + GLITCH_GAP * i, SPIKE_HI);
      #((N * DIV5 + GLITCHES * GLITCH_GAP + cur_p * DIV5) * CLK_NS + 2000.0);   // the spikes, then P stored samples
      read_pair; hdr(0, 0, "normal, divider 5, glitches");
      if (A[(seam + N - cur_p) % N] !== SPIKE_HI || A[(seam + N - cur_p - 1) % N] !== FLAT_CODE)
        begin $display("  FAIL normal record at divider 5 triggered on %h after %h, not on a stored spike", A[(seam + N - cur_p) % N], A[(seam + N - cur_p - 1) % N]); errs = errs + 1; end
      else pk0 = pk0 + 1;
    end
    $display("  normal records at divider 5: %0d of %0d triggered on the first spike they stored, none on a spike between stored samples", pk0, DIV5);
    spikes_clear; pat = PAT_TRI; frame(core_pkg::OP_LEVEL, LVL, 1);
    // ---- (e) peak asked for where it cannot work: divider 1 and 50 MS/s give normal records
    $display("(e) peak where two writes per point do not fit:");
    frame(core_pkg::OP_ACQ, ACQ_ON, 1); frame(core_pkg::OP_TIMEBASE, TB_DIV1, 1);
    normal_record(cur_p, 1, 1, 20000.0, "divider 1 with op 0B 01"); e0_check(cur_p, ACQ_ON, "divider 1 with op 0B 01");
    frame(core_pkg::OP_TIMEBASE, core_pkg::TB_50MS, 1);
    normal_record(cur_p, 1, 1, 40000.0, "50 MS/s with op 0B 01");
    //     and from 50 MS/s back to a peak timebase: the first points may hold no sample (min > max)
    pk0 = sb_empty; frame(core_pkg::OP_TIMEBASE, TB_DIV5, 1); #(fill_ns(DIV5)); read_pair; hdr(1, 0, "50 MS/s -> divider 5");
    $display("  from 50 MS/s to divider 5: %0d points without a sample, at the start of the capture", sb_empty - pk0);

    $display("scoreboard: %0d points checked (%0d converter A samples), %0d mismatches, %0d without a sample", sb_points, sb_samples, sb_bad, sb_empty);
    errs = errs + sb_bad;
    if (errs == 0) $display("ALL PEAK CHECKS PASSED"); else $display("PEAK CHECKS FAILED: %0d", errs);
    $finish;
  end
endmodule
