`timescale 1ns/1ps
`ifndef TCO
`define TCO 3
`endif
`ifndef TA
`define TA 3'd0
`endif
`ifndef TB
`define TB 3'd0
`endif
// Testbench of the capture core: the firmware's frames at 60 MHz, a triangle on pins 18..27, the same +40 on
// pins 39..46 (the firmware's converter A). The converter model: its outputs change TCO ns after its clock rises.
// Run with -DTCO=n and -DTA=n -DTB=n (0..4) to sweep the output delay and the 50 MS/s sample cycles.
module tb;
  reg clk=0; always #20 clk=~clk;
  reg sclk=1, cs=1, mosi=1; wire miso, ca, cb, pc0;
  reg [7:0] a=8'h40, b=8'h68, ai=8'h40; reg up=1;
  localparam [7:0] TRI_LO = 8'h30, TRI_HI = 8'hD0;   // the triangle on pins 18..27 (converter B)
  localparam [7:0] TRI_OFS = 8'd40;                  // ... and pins 39..46 (converter A) carry it plus this
  // The pattern: the triangle for the record tests; for the roll extremes of op 03 (end of this file) a ramp (from
  // 00 at ramp_t one code up per sample to FF, then FF) or a flat line with single-sample spikes on request (spike_at).
  localparam integer PAT_TRIANGLE = 0, PAT_RAMP = 1, PAT_FLAT = 2;
  localparam [7:0] FLAT_CODE = 8'h80;          // the flat line
  localparam [7:0] JUNK_CODE = 8'h3C;          // what a converter output shows while it changes (junk = 1), never a sample
  localparam real JUNK_NS = 4.0;               // ... for this long after TCO: 20 % of a 50 MS/s period
  localparam real JUNK_PERIOD_NS = 12.0;       // ... after a clock period longer than this (50 MHz, not 125 MHz)
  integer pat = PAT_TRIANGLE; reg junk = 1'b0; real ramp_t = 0.0;
  // a spike: the first sample each converter takes at or after spk_t is spk_v; spk_ta/spk_tb = when it was taken
  real spk_t = 0.0, spk_ta = 0.0, spk_tb = 0.0; reg [7:0] spk_v = FLAT_CODE; reg spk_pa = 1'b0, spk_pb = 1'b0;
  integer n_spk_a = 0, n_spk_b = 0;            // spikes produced so far, per converter
  real last_ca = 0.0, last_cb = 0.0; reg junk_a = 1'b0, junk_b = 1'b0;   // the last clock edges; junk after this one
  always @(posedge ca) begin                    // triangle 0x30..0xD0, one code per sample
    if (pat == PAT_TRIANGLE) begin
      if (up) begin if (ai == TRI_HI) up = 0; else ai = ai + 1; end
      else    begin if (ai == TRI_LO) up = 1; else ai = ai - 1; end
    end else if (pat == PAT_RAMP) begin if ($realtime >= ramp_t && ai != 8'hFF) ai = ai + 1; end
    else begin
      ai = FLAT_CODE;
      if (spk_pb && $realtime >= spk_t) begin ai = spk_v; spk_pb = 1'b0; spk_tb = $realtime; n_spk_b = n_spk_b + 1; end
    end
    junk_b = junk && ($realtime - last_ca > JUNK_PERIOD_NS); last_ca = $realtime;
    if (junk_b) begin a <= #(`TCO) JUNK_CODE; a <= #(`TCO + JUNK_NS) ai; end else a <= #(`TCO) ai;
  end
  // Converter A (pins 39..46): samples as its clock rises, its outputs change after the clock FALLS (bench).
  reg [7:0] bi = 8'h68;
  always @(posedge cb) begin                   // (the value before this edge's step when both clocks rise together)
    junk_a = junk && ($realtime - last_cb > JUNK_PERIOD_NS); last_cb = $realtime;
    if (pat == PAT_TRIANGLE) bi = ai + TRI_OFS;
    else if (pat == PAT_RAMP) begin if ($realtime >= ramp_t && bi != 8'hFF) bi = bi + 1; end
    else begin
      bi = FLAT_CODE;
      if (spk_pa && $realtime >= spk_t) begin bi = spk_v; spk_pa = 1'b0; spk_ta = $realtime; n_spk_a = n_spk_a + 1; end
    end
  end
  always @(negedge cb) if (junk_a) begin b <= #(`TCO) JUNK_CODE; b <= #(`TCO + JUNK_NS) bi; end else b <= #(`TCO) bi;
  GSR GSR(.GSRI(1'b1));
  // in this testbench "a"/"ca" are the converter on pins 18..27 (the core's converter B), "b"/"cb" the one on 39..46
  top #(.T50A(`TA), .T50B(`TB)) dut(.clk25(clk), .chb_clk(ca), .cha_clk(cb), .chb_d(a), .cha_d(b), .spi_miso(miso),
      .spi_sclk(sclk), .spi_cs_n(cs), .spi_mosi(mosi), .ready_n(pc0), .ctl30(1'b1));
  reg [7:0] rx [0:1100]; integer j, n, errs = 0;
  integer pc0_falls = 0; time t_fall = 0;
  always @(negedge pc0) begin pc0_falls = pc0_falls + 1; t_fall = $time; end
  task frame(input [7:0] op, input [7:0] val, input integer len);   // len = bytes after the opcode
    frame2(op, val, 8'hFF, len);
  endtask
  task frame2(input [7:0] op, input [7:0] val, input [7:0] val2, input integer len);   // op, val, val2, then FF
    integer t; reg [7:0] o, r;
    begin
      cs=0; #20;
      for (t=0; t<len+1; t=t+1) begin
        o = (t==0) ? op : (t==1 ? val : (t==2 ? val2 : 8'hFF));
        for (j=7; j>=0; j=j-1) begin sclk=0; mosi=o[j]; #8; sclk=1; r[j]=miso; #8; end
        rx[t]=r; #30;                             // the MCU polls byte by byte
      end
      #20; cs=1; #100;
    end
  endtask
  reg [7:0] A [0:1023]; reg [7:0] B [0:1023]; integer wp, seam, k, steps, f0; time t0;
  reg [7:0] ha1, ha2, hb1, hb2; integer hseam, v04 = 0, nv04 = 0, hdr_checked = 0;   // the seam bytes of the pair's two frames
  task pair(output integer handed);
    begin
      f0 = pc0_falls; t0 = $time;
      frame(8'h04, 8'hFF, 1026); for (k=0;k<1024;k=k+1) A[k]=rx[3+k]; ha1 = rx[1]; ha2 = rx[2];
      if (rx[0] !== 8'h80) begin $display("  FAIL s0=%h", rx[0]); errs=errs+1; end
      handed = (pc0_falls != f0);
      if (handed && !(t_fall > t0)) begin $display("  FAIL PC0 edge outside the op04 window"); errs=errs+1; end
      frame(8'h05, 8'hFF, 1026); for (k=0;k<1024;k=k+1) B[k]=rx[3+k]; hb1 = rx[1]; hb2 = rx[2];
      if (pc0_falls != f0 + (handed ? 1 : 0)) begin $display("  FAIL extra PC0 edge"); errs=errs+1; end
      hdr_rules(handed);
    end
  endtask
  // The seam bytes: never valid without a handed record; op 05 of a handed pair always valid; op 04's, when
  // valid, the same pointer; nothing but the valid bit, the pointer and (only after an op 09, with the valid bit)
  // the forced bit in them.
  integer want_forced = 0;
  task hdr_rules(input integer handed);
    begin
      if (ha1[7:4] !== 4'b0 || hb1[7:4] !== 4'b0) begin $display("  FAIL seam byte 1 has other bits: %h %h", ha1, hb1); errs=errs+1; end
      if ((ha1[3] && !ha1[2]) || (hb1[3] && !hb1[2])) begin $display("  FAIL forced bit without the valid bit: %h %h", ha1, hb1); errs=errs+1; end
      if (handed && hb1[3] !== (want_forced ? 1'b1 : 1'b0)) begin $display("  FAIL forced bit %b, expected %0d", hb1[3], want_forced); errs=errs+1; end
      if (handed && ha1[2] && ha1[3] !== hb1[3]) begin $display("  FAIL op 04 and op 05 disagree on forced"); errs=errs+1; end
      if (!handed && (ha1 !== 8'h00 || ha2 !== 8'h00 || hb1 !== 8'h00 || hb2 !== 8'h00)) begin $display("  FAIL seam bytes without a held record: %h %h / %h %h", ha1, ha2, hb1, hb2); errs=errs+1; end
      if (handed && !hb1[2]) begin $display("  FAIL op 05 of a held pair without a valid seam"); errs=errs+1; end
      if (handed && ha1[2] && {ha1[1:0], ha2} !== {hb1[1:0], hb2}) begin $display("  FAIL op 04 and op 05 give different seams: %h%h / %h%h", ha1, ha2, hb1, hb2); errs=errs+1; end
      hseam = {hb1[1:0], hb2};
      if (handed) begin if (ha1[2]) v04 = v04 + 1; else nv04 = nv04 + 1; end
    end
  endtask
  // A forced record: one place where the ring is not continuous, and it is where the header says; B and A from
  // the same addresses; the triangle moves one code per sample everywhere else.
  task check_forced;
    integer big, bad, kk;
    begin
      if ((hb1 & core_pkg::SEAM_B1_MASK) !== core_pkg::SEAM_VALID || (hb1 & core_pkg::SEAM_FORCED) !== core_pkg::SEAM_FORCED
          || (hb1 & ~(core_pkg::SEAM_VALID | core_pkg::SEAM_FORCED | core_pkg::SEAM_HI_MASK)) !== 8'h00)
        begin $display("  FAIL seam byte %h is not what the package's masks say", hb1); errs=errs+1; end
      seam = -1; big = 0;
      for (k=0;k<1024;k=k+1) begin
        kk = (k+1) % 1024;
        steps = (A[kk] > A[k]) ? A[kk]-A[k] : A[k]-A[kk];
        if (steps > 1) begin big = big + 1; seam = kk; end
      end
      bad = 0; for (k=0;k<1024;k=k+1) begin kk = B[k] - A[k]; if (kk < 0) kk = -kk; if (kk < 37 || kk > 43) bad = bad + 1; end
      $display("  forced record: discontinuities %0d at %0d, header seam %0d, |B - A| outside 40 +-3 in %0d places", big, seam, hseam, bad);
      if (big > 1 || (big == 1 && seam != hseam)) begin $display("  FAIL not one seam where the header says"); errs=errs+1; end
      if (bad != 0) begin $display("  FAIL A/B not from the same addresses"); errs=errs+1; end
    end
  endtask
  // The trigger position the record checks expect (op 0A; the reset value until the tests below change it), and
  // the converter the trigger looks at (0 = A, 1 = B).
  integer cur_p = core_pkg::RST_TPOS, cur_srcb = 0;
  function automatic [7:0] src_at(input integer i);
    src_at = cur_srcb ? B[i % 1024] : A[i % 1024];
  endfunction
  task check_record(input [7:0] lvl);
    integer bad, big, kk; reg [7:0] p, c;
    begin
      // seam = the one place where the ring is not continuous
      seam = -1; big = 0;
      for (k=0;k<1024;k=k+1) begin
        kk = (k+1) % 1024;
        steps = (A[kk] > A[k]) ? A[kk]-A[k] : A[k]-A[kk];
        if (steps > 1) begin big = big + 1; seam = kk; end
      end
      p = src_at(seam + 1024 - cur_p - 1); c = src_at(seam + 1024 - cur_p);
      // B[k] is the converter sample taken just after A[k]'s: the triangle is one step further, so A - B is 39
      // (rising) or 41 (falling), 40 at a turning point. One clock of misalignment gives 38 / 42.
      bad = 0; for (k=0;k<1024;k=k+1) begin kk = A[k] - B[k]; if (kk < 39 || kk > 41) bad = bad + 1; end
      $display("  record: seam at %0d (discontinuities %0d), samples at seam+%0d/+%0d: %h/%h, level %h, A - B outside 39..41 in %0d places",
               seam, big, 1024 - cur_p - 1, 1024 - cur_p, p, c, lvl, bad);
      if (big != 1) begin $display("  FAIL not one seam"); errs=errs+1; end
      hdr_checked = hdr_checked + 1;
      if (hseam != seam) begin $display("  FAIL the seam bytes say %0d, the data %0d", hseam, seam); errs=errs+1; end
      if (!((p < lvl && c >= lvl) || (p >= lvl && c < lvl))) begin $display("  FAIL no crossing %0d after the seam", 1024 - cur_p); errs=errs+1; end
      if (bad != 0) begin $display("  FAIL A/B not from the same addresses"); errs=errs+1; end
    end
  endtask
  task check_steps;                              // the triangle moves one code per converter sample
    integer zero, kk, big;
    begin
      zero = 0; for (k=0;k<1024;k=k+1) begin kk = (k+1) % 1024; if (A[kk] == A[k]) zero = zero + 1; end
      $display("  A: equal neighbours: %0d (the triangle's turning points only: at most 8)", zero);
      if (zero > 8) begin $display("  FAIL a converter A sample was stored twice"); errs=errs+1; end
      zero = 0; big = 0;
      for (k=0;k<1024;k=k+1) begin
        kk = (k+1) % 1024; if (B[kk] == B[k]) zero = zero + 1;
        steps = (B[kk] > B[k]) ? B[kk]-B[k] : B[k]-B[kk]; if (steps > 1) big = big + 1;
      end
      $display("  B: equal neighbours: %0d, steps of more than one code: %0d (the seam only)", zero, big);
      if (zero > 8) begin $display("  FAIL a converter B sample was stored twice"); errs=errs+1; end
      if (big != 1) begin $display("  FAIL a converter B sample was skipped"); errs=errs+1; end
    end
  endtask
  task check_dir(input [7:0] lvl, input integer rising);
    reg [7:0] p, c;
    begin
      p = src_at(seam + 1024 - cur_p - 1); c = src_at(seam + 1024 - cur_p);
      if (rising ? !(p < lvl && c >= lvl) : !(p >= lvl && c < lvl)) begin $display("  FAIL wrong direction at the trigger: %h -> %h", p, c); errs=errs+1; end
    end
  endtask
  // op 0A tests: the positions tried, and requests outside the range with what they must clamp to
  integer ti, sb;
  integer tp_set [0:4];
  integer tp_req [0:4];
  integer tp_clamped [0:4];
  initial begin
    tp_set[0] = core_pkg::TPOS_MIN; tp_set[1] = 100; tp_set[2] = core_pkg::RST_TPOS; tp_set[3] = 1000; tp_set[4] = core_pkg::TPOS_MAX;
    tp_req[0] = 0; tp_req[1] = 1; tp_req[2] = 1024; tp_req[3] = 1030; tp_req[4] = 16'hFFFF;
    tp_clamped[0] = core_pkg::TPOS_MIN; tp_clamped[1] = core_pkg::TPOS_MIN; tp_clamped[2] = core_pkg::TPOS_MAX;
    tp_clamped[3] = core_pkg::TPOS_MAX; tp_clamped[4] = core_pkg::TPOS_MAX;
  end
  task tpos_readback(input integer want);      // E0 bytes 16-17
    begin
      frame(8'hE0, 8'hFF, core_pkg::DBG_I_TPOS_LO);
      if ({rx[core_pkg::DBG_I_TPOS_HI], rx[core_pkg::DBG_I_TPOS_LO]} !== 16'(want))
        begin $display("  FAIL E0 reads P back as %0d, expected %0d", {rx[core_pkg::DBG_I_TPOS_HI], rx[core_pkg::DBG_I_TPOS_LO]}, want); errs=errs+1; end
    end
  endtask
  // A hold by op 09 comes when the ring is all newer than the restart: never before DEPTH stored samples, and exactly
  // at DEPTH when the request was there well before (EARLY_REQ_MARGIN samples: the request's own crossing delay).
  localparam integer EARLY_REQ_MARGIN = 16;
  integer nsince = 0, forced_holds = 0, exact_holds = 0; reg held_d = 1'b0, req_early = 1'b0;
  always @(posedge dut.clk) begin
    if (dut.u_cap.restart) begin nsince <= 0; req_early <= 1'b0; end
    else begin
      if (dut.u_cap.we) nsince <= nsince + 1;
      if (dut.u_cap.force_ev && nsince < 1024 - EARLY_REQ_MARGIN) req_early <= 1'b1;
    end
    held_d <= dut.u_cap.held;
    if (dut.u_cap.held && !held_d && dut.u_cap.forced) begin
      forced_holds = forced_holds + 1;
      if (req_early) exact_holds = exact_holds + 1;
      if (nsince < 1024 || (req_early && nsince != 1024))
        begin $display("  FAIL a record forced %0d samples after the restart (request early: %0d)", nsince, req_early); errs = errs + 1; end
    end
  end

  // ---- op 03: the roll extremes (live_peak.sv). Every converter sample must land in exactly one op 03's interval.
  // Frames as fast as the firmware can make them: SCLK at 62.5 MHz (the clock constraint; the firmware runs 60),
  // no gap between bytes, chip select high for only LIVE_CS_MIN between two frames.
  localparam real LIVE_HALF = 8.0;              // SCLK half period, ns
  localparam real LIVE_CS_SETUP = 20.0;         // chip select low -> first SCLK edge, ns
  localparam real LIVE_CS_HOLD = 20.0;          // last SCLK edge -> chip select high, ns
  localparam real LIVE_CS_MIN = 200.0;          // chip select high between two frames ("a few hundred ns")
  localparam real LIVE_OPC = LIVE_CS_SETUP + 15 * LIVE_HALF;   // chip select low -> the SCLK edge completing the opcode
  localparam integer LIVE_LEN = core_pkg::LIVE_I_MAX_B + 1;    // bytes of a whole op 03
  localparam integer LIVE_ALL = 8 * LIVE_LEN;  // ... its SCLK edges
  localparam real CLK_NS = 1.0e9 / core_pkg::CLK_HZ;           // core clock period: one sample at 125 MHz
  localparam real S50_NS = 1.0e9 / core_pkg::RATE50_HZ;        // one sample at 50 MS/s
  localparam [7:0] SPIKE_HI = 8'hF0, SPIKE_LO = 8'h10;         // spikes on the flat line, up and down
  localparam real SWEEP_SPAN = 64.0;            // spike positions swept: +-this around the opcode's edge, ns (the cut is 20..40 ns before it)
  localparam integer RAMP_READS = 12;           // reads after a ramp starts: enough for 256 samples at 50 MS/s
  localparam real SETTLE_NS = 64.0;
  localparam real RST_END_NS = 2600.0;          // lock back -> reset over: LOCK_OK_CYCLES (2.04 us) and the synchroniser, with margin             // a spike this long before an opcode's edge is surely in its interval
  integer rseed = 7;                            // the roll tests' own random sequence
  real t_op = 0.0;                              // when the last op 03's opcode was complete (its 8th rising SCLK edge)
  reg [7:0] lv [0:LIVE_LEN-1];                  // the last op 03's reply
  integer lj, lt, lnb; reg [7:0] lo8, lr8;
  task live(input real cs_high, input integer nbits);   // chip select high for cs_high, then an op 03 of nbits edges
    begin
      #(cs_high); cs = 0; #(LIVE_CS_SETUP); lnb = 0;
      for (lt = 0; lt < LIVE_LEN; lt = lt + 1) begin
        lo8 = (lt == 0) ? core_pkg::OP_LIVE : 8'hFF; lr8 = 8'h00;
        for (lj = 7; lj >= 0; lj = lj - 1) if (lnb < nbits) begin
          sclk = 0; mosi = lo8[lj]; #(LIVE_HALF); sclk = 1; lr8[lj] = miso; lnb = lnb + 1;
          if (lnb == 8) t_op = $realtime;
          #(LIVE_HALF);
        end
        lv[lt] = lr8;
      end
      #(LIVE_CS_HOLD); cs = 1;
    end
  endtask
  // one converter's extremes on the flat line: 0 = flat only, 1 = flat and one spike, -1 = anything else
  function integer flat_hit(input [7:0] mn, input [7:0] mx);
    if (mn == FLAT_CODE && mx == FLAT_CODE) flat_hit = 0;
    else if ((mn == FLAT_CODE && mx == SPIKE_HI) || (mn == SPIKE_LO && mx == FLAT_CODE)) flat_hit = 1;
    else flat_hit = -1;
  endfunction
  // "A now" and "B now" (bytes 2, 4: the latest samples before the frame) lie in the interval this op 03 ends
  task now_in_range(input [255:0] what);
    begin
      if (lv[core_pkg::LIVE_BYTE_A] < lv[core_pkg::LIVE_I_MIN_A] || lv[core_pkg::LIVE_BYTE_A] > lv[core_pkg::LIVE_I_MAX_A]
          || lv[core_pkg::LIVE_BYTE_B] < lv[core_pkg::LIVE_I_MIN_B] || lv[core_pkg::LIVE_BYTE_B] > lv[core_pkg::LIVE_I_MAX_B]) begin
        $display("  FAIL %0s: A now %h outside %h..%h or B now %h outside %h..%h", what, lv[core_pkg::LIVE_BYTE_A],
                 lv[core_pkg::LIVE_I_MIN_A], lv[core_pkg::LIVE_I_MAX_A], lv[core_pkg::LIVE_BYTE_B], lv[core_pkg::LIVE_I_MIN_B], lv[core_pkg::LIVE_I_MAX_B]);
        errs = errs + 1;
      end
    end
  endtask
  task show_live(input [255:0] what);
    $display("  %0s: A now %h, min %h max %h; B now %h, min %h max %h", what, lv[core_pkg::LIVE_BYTE_A], lv[core_pkg::LIVE_I_MIN_A],
             lv[core_pkg::LIVE_I_MAX_A], lv[core_pkg::LIVE_BYTE_B], lv[core_pkg::LIVE_I_MIN_B], lv[core_pkg::LIVE_I_MAX_B]);
  endtask
  task expect_live(input [255:0] what, input [7:0] mna, input [7:0] mxa, input [7:0] mnb, input [7:0] mxb);
    if (lv[core_pkg::LIVE_I_MIN_A] !== mna || lv[core_pkg::LIVE_I_MAX_A] !== mxa || lv[core_pkg::LIVE_I_MIN_B] !== mnb || lv[core_pkg::LIVE_I_MAX_B] !== mxb) begin
      $display("  FAIL %0s: A %h..%h B %h..%h, expected A %h..%h B %h..%h", what, lv[core_pkg::LIVE_I_MIN_A], lv[core_pkg::LIVE_I_MAX_A],
               lv[core_pkg::LIVE_I_MIN_B], lv[core_pkg::LIVE_I_MAX_B], mna, mxa, mnb, mxb);
      errs = errs + 1;
    end
  endtask
  task spike_at(input real t, input [7:0] v);
    begin spk_t = t; spk_v = v; spk_pa = 1'b1; spk_pb = 1'b1; end
  endtask

  // (a) The boundary. Read, then put one spike at an offset swept across the next read's opcode edge, read twice
  //     more, back to back: exactly one of the two must report it, for both converters. Where the cut falls (the
  //     spike's sample instant relative to the opcode's edge) is measured; with the core clock at any phase it may
  //     move by one core clock, no more.
  task roll_sweep(input [255:0] what, input integer ntr);
    integer i, ha1, hb1, ha2, hb2, njnow; real d, ra, rb, t1, a_l1, a_f2, b_l1, b_f2; integer na1, na2, nb1, nb2;
    begin
      pat = PAT_FLAT; njnow = 0; a_l1 = -1.0e9; b_l1 = -1.0e9; a_f2 = 1.0e9; b_f2 = 1.0e9; na1 = 0; na2 = 0; nb1 = 0; nb2 = 0;
      live(LIVE_CS_MIN, LIVE_ALL); live(LIVE_CS_MIN, LIVE_ALL);
      for (i = 0; i < ntr; i = i + 1) begin
        d = -SWEEP_SPAN + 2.0 * SWEEP_SPAN * i / ntr;
        live(LIVE_CS_MIN, LIVE_ALL);
        if (flat_hit(lv[core_pkg::LIVE_I_MIN_A], lv[core_pkg::LIVE_I_MAX_A]) != 0 || flat_hit(lv[core_pkg::LIVE_I_MIN_B], lv[core_pkg::LIVE_I_MAX_B]) != 0)
          begin show_live("FAIL sweep: not flat before the spike"); errs = errs + 1; end
        #(($urandom(rseed) % 800) * 0.01);                      // the frames at any phase of the core clock
        spike_at($realtime + LIVE_CS_MIN + LIVE_OPC + d, (i % 2) ? SPIKE_LO : SPIKE_HI);
        live(LIVE_CS_MIN, LIVE_ALL); t1 = t_op;
        ha1 = flat_hit(lv[core_pkg::LIVE_I_MIN_A], lv[core_pkg::LIVE_I_MAX_A]); hb1 = flat_hit(lv[core_pkg::LIVE_I_MIN_B], lv[core_pkg::LIVE_I_MAX_B]);
        // "A now" / "B now" are D7's: the latest value in the input register, at 50 MS/s possibly one in mid-change
        if (!junk) now_in_range("sweep");
        else if (lv[core_pkg::LIVE_BYTE_A] == JUNK_CODE || lv[core_pkg::LIVE_BYTE_B] == JUNK_CODE) njnow = njnow + 1;
        live(LIVE_CS_MIN, LIVE_ALL);
        ha2 = flat_hit(lv[core_pkg::LIVE_I_MIN_A], lv[core_pkg::LIVE_I_MAX_A]); hb2 = flat_hit(lv[core_pkg::LIVE_I_MIN_B], lv[core_pkg::LIVE_I_MAX_B]);
        ra = spk_ta - t1; rb = spk_tb - t1;
        if (spk_pa || spk_pb || ha1 < 0 || ha2 < 0 || hb1 < 0 || hb2 < 0 || ha1 + ha2 != 1 || hb1 + hb2 != 1) begin
          $display("  FAIL %0s, spike %0.2f ns from the opcode: A's (at %0.2f) reported %0d + %0d times, B's (at %0.2f) %0d + %0d", what, d, ra, ha1, ha2, rb, hb1, hb2);
          errs = errs + 1;
        end
        if (ha1 == 1) begin na1 = na1 + 1; if (ra > a_l1) a_l1 = ra; end else if (ha2 == 1) begin na2 = na2 + 1; if (ra < a_f2) a_f2 = ra; end
        if (hb1 == 1) begin nb1 = nb1 + 1; if (rb > b_l1) b_l1 = rb; end else if (hb2 == 1) begin nb2 = nb2 + 1; if (rb < b_f2) b_f2 = rb; end
      end
      $display("%0s, %0d spikes swept over +-%0.0f ns: A's sampled up to %0.2f ns after the opcode edge counted in that op 03 (%0d), from %0.2f ns on in the next (%0d); B's up to %0.2f (%0d), from %0.2f (%0d)",
               what, ntr, SWEEP_SPAN, a_l1, na1, a_f2, na2, b_l1, nb1, b_f2, nb2);
      if (junk) $display("  (bytes 2/4, A now / B now, showed an output in mid-change in %0d of the %0d reads: unchanged from D7)", njnow, ntr);
      if (na1 == 0 || na2 == 0 || nb1 == 0 || nb2 == 0) begin $display("  FAIL the sweep did not cross the boundary"); errs = errs + 1; end
      if (a_l1 - a_f2 >= CLK_NS || b_l1 - b_f2 >= CLK_NS) begin $display("  FAIL the cut moves by a core clock or more"); errs = errs + 1; end
    end
  endtask

  // (b) A ramp: from 00 up one code per sample to FF, then FF (each converter its own; RAMP_PAT). The pattern
  //     never goes down, so an interval reads min = its first sample and max = its last: where the ramp runs
  //     through a boundary, the interval after it must start exactly one code above where the one before ended
  //     (a sample lost or counted twice there would show). An interval inside the ramp also holds the codes
  //     min..max, as many as the samples between the two opcode edges (one core clock of synchroniser either end).
  task roll_ramp(input [255:0] what, input integer ntr, input real ts, input integer extra);
    integer i, k, ok, ntile, nwidth, wda, wdb; reg [7:0] pxa, pxb; real pt, expn, tol;
    begin
      pat = PAT_RAMP; tol = 1.0 + CLK_NS / ts; ntile = 0; nwidth = 0;
      for (i = 0; i < ntr; i = i + 1) begin
        ramp_t = 1.0e18; ai = 8'h00; bi = 8'h00;
        live(LIVE_CS_MIN, LIVE_ALL); live(LIVE_CS_MIN, LIVE_ALL);
        expect_live("ramp: before it starts", 8'h00, 8'h00, 8'h00, 8'h00);
        ramp_t = $realtime + ($urandom(rseed) % 1500); pxa = 8'h00; pxb = 8'h00; pt = t_op;
        for (k = 0; k < RAMP_READS && !(pxa == 8'hFF && pxb == 8'hFF); k = k + 1) begin
          live(LIVE_CS_MIN + ($urandom(rseed) % extra), LIVE_ALL); expn = (t_op - pt) / ts; ok = 1;
          wda = lv[core_pkg::LIVE_I_MAX_A] - lv[core_pkg::LIVE_I_MIN_A] + 1; wdb = lv[core_pkg::LIVE_I_MAX_B] - lv[core_pkg::LIVE_I_MIN_B] + 1;
          if (pxa != 8'h00 && pxa != 8'hFF) begin ntile = ntile + 1; if (lv[core_pkg::LIVE_I_MIN_A] !== 8'(pxa + 1)) ok = 0; end
          if (pxb != 8'h00 && pxb != 8'hFF) begin ntile = ntile + 1; if (lv[core_pkg::LIVE_I_MIN_B] !== 8'(pxb + 1)) ok = 0; end
          if (lv[core_pkg::LIVE_I_MIN_A] != 8'h00 && lv[core_pkg::LIVE_I_MAX_A] != 8'hFF) begin nwidth = nwidth + 1; if (wda - expn > tol || expn - wda > tol) ok = 0; end
          if (lv[core_pkg::LIVE_I_MIN_B] != 8'h00 && lv[core_pkg::LIVE_I_MAX_B] != 8'hFF) begin nwidth = nwidth + 1; if (wdb - expn > tol || expn - wdb > tol) ok = 0; end
          if (!ok) begin
            $display("  FAIL %0s, ramp %0d read %0d (%0.1f samples since the last): A %h..%h B %h..%h after A ..%h B ..%h", what, i, k, expn,
                     lv[core_pkg::LIVE_I_MIN_A], lv[core_pkg::LIVE_I_MAX_A], lv[core_pkg::LIVE_I_MIN_B], lv[core_pkg::LIVE_I_MAX_B], pxa, pxb);
            errs = errs + 1;
          end
          if (ts == CLK_NS) now_in_range(what);
          pxa = lv[core_pkg::LIVE_I_MAX_A]; pxb = lv[core_pkg::LIVE_I_MAX_B]; pt = t_op;
        end
        if (pxa != 8'hFF || pxb != 8'hFF) begin $display("  FAIL %0s: ramp %0d did not reach FF", what, i); errs = errs + 1; end
      end
      $display("%0s, %0d ramps: %0d boundaries inside a ramp, each interval starting one code above where the one before ended; %0d intervals inside a ramp as wide as their time",
               what, ntr, ntile, nwidth);
      if (ntile < ntr) begin $display("  FAIL too few boundaries checked"); errs = errs + 1; end
    end
  endtask

  // (c) Random spacing, other ops in between. At most one spike in flight: the next is put somewhere ahead only
  //     once the last has been read. In the end every spike must have been reported exactly once.
  integer rr_hits_a, rr_hits_b, rr_held, rr_long;
  task roll_random(input integer nrd);
    integer i, r, ha, hb, out, sa0, sb0, cls; real csh;
    begin
      pat = PAT_FLAT; rr_hits_a = 0; rr_hits_b = 0; rr_held = 0; rr_long = 0; out = 0;
      live(LIVE_CS_MIN, LIVE_ALL); sa0 = n_spk_a; sb0 = n_spk_b;
      for (i = 0; i <= nrd; i = i + 1) begin
        cls = $urandom(rseed) % 100;
        csh = (cls < 40) ? LIVE_CS_MIN : (cls < 70) ? LIVE_CS_MIN + ($urandom(rseed) % 2000) :
              (cls < 92) ? LIVE_CS_MIN + ($urandom(rseed) % 20000) : LIVE_CS_MIN + ($urandom(rseed) % 200000);
        if (i % 100 == 50) begin csh = 3.0e6; rr_long = rr_long + 1; end           // a roll step of 3 ms
        if (i == nrd) csh = LIVE_CS_MIN + 1000.0;                                 // the last read collects the last spike
        if (!out && i < nrd - 1 && ($urandom(rseed) % 2) == 0) begin
          spike_at($realtime + ($urandom(rseed) % 1000) * csh / 1000.0, (($urandom(rseed) % 2) == 0) ? SPIKE_HI : SPIKE_LO); out = 1;
        end
        if (i < nrd && ($urandom(rseed) % 3) == 0) begin                          // another op first
          #(LIVE_CS_MIN); r = $urandom(rseed) % 9;
          case (r)
            0: begin frame(8'h04, 8'hFF, 2); frame(8'h05, 8'hFF, 2); end
            1: begin frame(8'h04, 8'hFF, 1026); frame(8'h05, 8'hFF, 1026); end
            2: frame(8'hE0, 8'hFF, core_pkg::DBG_I_TPOS_LO);
            3: frame2(core_pkg::OP_TPOS, 8'h00, 8'd2 + ($urandom(rseed) % 200), 2);
            4: frame(core_pkg::OP_FORCE, 8'hFF, 0);
            5: frame(core_pkg::OP_TIMEBASE, $urandom(rseed) % core_pkg::TB_CODES, 1);   // 05 (50 MS/s) among them
            6: frame(core_pkg::OP_SOURCE, $urandom(rseed) % 2, 1);
            7: frame(core_pkg::OP_EDGE, core_pkg::EDGE_RISING, 1);
            default: frame(core_pkg::OP_LEVEL, 8'h90, 1);
          endcase
        end
        live(csh, LIVE_ALL);
        if (dut.u_cap.st == core_pkg::ST_HELD) rr_held = rr_held + 1;            // (coverage only)
        ha = flat_hit(lv[core_pkg::LIVE_I_MIN_A], lv[core_pkg::LIVE_I_MAX_A]); hb = flat_hit(lv[core_pkg::LIVE_I_MIN_B], lv[core_pkg::LIVE_I_MAX_B]);
        if (ha < 0 || hb < 0) begin show_live("FAIL random spacing: not the flat line and one spike"); errs = errs + 1; end
        else begin rr_hits_a = rr_hits_a + ha; rr_hits_b = rr_hits_b + hb; end
        now_in_range("random spacing");
        if (out && !spk_pa && !spk_pb && spk_ta < t_op - SETTLE_NS && spk_tb < t_op - SETTLE_NS) out = 0;
      end
      $display("random spacing, %0d reads (%0d of them 3 ms apart, %0d with the record held), other ops between them: A %0d spikes, %0d reported; B %0d, %0d",
               nrd + 1, rr_long, rr_held, n_spk_a - sa0, rr_hits_a, n_spk_b - sb0, rr_hits_b);
      if (rr_hits_a != n_spk_a - sa0 || rr_hits_b != n_spk_b - sb0) begin $display("  FAIL a spike lost or counted twice"); errs = errs + 1; end
      if (rr_held == 0) begin $display("  FAIL no read while a record was held"); errs = errs + 1; end
    end
  endtask

  localparam integer SWITCHES = 40;             // changes of the converter clock in (h)
  integer sw, nsw_junk = 0;
  task roll_tests;
    begin
      $display("op 03, roll extremes:");
      #(LIVE_CS_MIN); frame(core_pkg::OP_TIMEBASE, 8'h04, 1); frame(core_pkg::OP_LEVEL, 8'h90, 1); frame(core_pkg::OP_EDGE, core_pkg::EDGE_RISING, 1);
      roll_sweep("125 MHz", 384);
      roll_ramp("ramp, 125 MHz", 300, CLK_NS, 400);
      // (d) an op 03 cut before its opcode is complete is no op 03; one of only its opcode (or of the 5 bytes a
      //     firmware for D7 reads) ends the interval like any other
      pat = PAT_FLAT; live(LIVE_CS_MIN, LIVE_ALL);
      spike_at($realtime + 100.0, SPIKE_HI); #300; live(LIVE_CS_MIN, 7); live(LIVE_CS_MIN, LIVE_ALL);
      expect_live("after an op 03 cut at 7 bits", FLAT_CODE, SPIKE_HI, FLAT_CODE, SPIKE_HI);
      spike_at($realtime + 100.0, SPIKE_LO); #300; live(LIVE_CS_MIN, 8); live(LIVE_CS_MIN, LIVE_ALL);
      expect_live("after an op 03 of only its opcode", FLAT_CODE, FLAT_CODE, FLAT_CODE, FLAT_CODE);
      spike_at($realtime + 100.0, SPIKE_LO); #300; live(LIVE_CS_MIN, 8 * (core_pkg::LIVE_BYTE_B + 1)); live(LIVE_CS_MIN, LIVE_ALL);
      expect_live("after a 5-byte op 03", FLAT_CODE, FLAT_CODE, FLAT_CODE, FLAT_CODE);
      // (e) a long interval: 3 ms of the triangle, then 3 ms of the flat line with a spike each way somewhere in it
      pat = PAT_TRIANGLE; live(LIVE_CS_MIN, LIVE_ALL); live(3.0e6, LIVE_ALL);
      expect_live("3 ms of the triangle", TRI_LO + TRI_OFS, TRI_HI + TRI_OFS, TRI_LO, TRI_HI);
      pat = PAT_FLAT; live(LIVE_CS_MIN, LIVE_ALL);
      spike_at($realtime + 1.0e3 * ($urandom(rseed) % 1400), SPIKE_HI); #1.5e6;
      spike_at($realtime + 1.0e3 * ($urandom(rseed) % 1400), SPIKE_LO); #1.5e6;
      live(LIVE_CS_MIN, LIVE_ALL); expect_live("3 ms of flat line with a spike each way", SPIKE_LO, SPIKE_HI, SPIKE_LO, SPIKE_HI);
      live(LIVE_CS_MIN, LIVE_ALL); expect_live("right after it", FLAT_CODE, FLAT_CODE, FLAT_CODE, FLAT_CODE);
      // (f) random spacing, the capture held or not, other ops between the reads
      roll_random(300);
      // (g) 50 MS/s: the converters' outputs show JUNK_CODE while they change; only the converters' own samples count
      junk = 1'b1; #(LIVE_CS_MIN); frame(core_pkg::OP_TIMEBASE, core_pkg::TB_50MS, 1); #2000;
      roll_sweep("50 MS/s, junk between", 384);
      junk = 1'b0; roll_ramp("ramp, 50 MS/s", 150, S50_NS, 400);
      // (h) the converter clocks change over, with outputs in mid-change after every 50 MHz period (junk): for
      //     M50_SWITCH_CYCLES after each change no sample counts, so no junk may reach an interval
      junk = 1'b1; pat = PAT_FLAT; live(LIVE_CS_MIN, LIVE_ALL);
      for (sw = 0; sw < SWITCHES; sw = sw + 1) begin
        #(LIVE_CS_MIN); frame(core_pkg::OP_TIMEBASE, (sw % 2) ? core_pkg::TB_50MS : 8'h04, 1);
        live(LIVE_CS_MIN + ($urandom(rseed) % 3000), LIVE_ALL);
        if (lv[core_pkg::LIVE_I_MIN_A] != FLAT_CODE || lv[core_pkg::LIVE_I_MAX_A] != FLAT_CODE
            || lv[core_pkg::LIVE_I_MIN_B] != FLAT_CODE || lv[core_pkg::LIVE_I_MAX_B] != FLAT_CODE) nsw_junk = nsw_junk + 1;
      end
      $display("converter clocks changed over %0d times on a flat line, junk between the 50 MS/s samples: %0d intervals saw a junk code",
               SWITCHES, nsw_junk);
      if (nsw_junk != 0) begin $display("  FAIL an output in mid-change counted at a change of the converter clocks"); errs = errs + 1; end
      junk = 1'b0;
      // (i) back from 50 MS/s, and a reset (PLL lock lost): no sample counts in it; an op 03 in it reads empty;
      //     the first interval after it starts when it ends
      #(LIVE_CS_MIN); frame(core_pkg::OP_TIMEBASE, 8'h04, 1); pat = PAT_FLAT; live(LIVE_CS_MIN, LIVE_ALL); live(LIVE_CS_MIN, LIVE_ALL);
      expect_live("back at 125 MHz", FLAT_CODE, FLAT_CODE, FLAT_CODE, FLAT_CODE);
      force dut.u_clk.lock = 1'b0; #300;
      spike_at($realtime, SPIKE_HI); #100;
      live(LIVE_CS_MIN, LIVE_ALL); expect_live("op 03 in reset", core_pkg::LIVE_EMPTY_MIN, core_pkg::LIVE_EMPTY_MAX, core_pkg::LIVE_EMPTY_MIN, core_pkg::LIVE_EMPTY_MAX);
      spike_at($realtime, SPIKE_LO); #100;
      release dut.u_clk.lock; #(RST_END_NS);
      if (dut.rst !== 1'b0) begin $display("  FAIL reset not over"); errs = errs + 1; end
      spike_at($realtime + 100.0, SPIKE_HI); #400;
      live(LIVE_CS_MIN, LIVE_ALL); expect_live("first op 03 after the reset", FLAT_CODE, SPIKE_HI, FLAT_CODE, SPIKE_HI);
      //     a reset with no op 03 in it: the first op 03 after it sees only the samples since it ended
      force dut.u_clk.lock = 1'b0; #300; spike_at($realtime, SPIKE_LO); #100; release dut.u_clk.lock; #(RST_END_NS);
      spike_at($realtime + 100.0, SPIKE_HI); #400;
      live(LIVE_CS_MIN, LIVE_ALL); expect_live("first op 03 after a reset without one", FLAT_CODE, SPIKE_HI, FLAT_CODE, SPIKE_HI);
      live(LIVE_CS_MIN, LIVE_ALL); expect_live("the next", FLAT_CODE, FLAT_CODE, FLAT_CODE, FLAT_CODE);
      pat = PAT_TRIANGLE; #(LIVE_CS_MIN);
    end
  endtask
  integer h, m, racev, racen, racenh; reg [9:0] wpx;
  initial begin
    #300000;
    // the first op 03 after power-up: every sample since the reset ended, the triangle's whole range (A = B + 40)
    live(LIVE_CS_MIN, LIVE_ALL); show_live("first op 03");
    expect_live("first op 03", TRI_LO + TRI_OFS, TRI_HI + TRI_OFS, TRI_LO, TRI_HI); now_in_range("first op 03"); #(LIVE_CS_MIN);
    frame(8'hE0, 8'hFF, 19); $display("E0: %h %h state=%h tb=%h src=%h lvl=%h wp=%h%h held=%h end=%h, P %h%h, then %h %h", rx[3],rx[4],rx[5],rx[6],rx[7],rx[8],rx[9],rx[10],rx[11],rx[12],rx[16],rx[17],rx[18],rx[19]);
    if (rx[3] !== 8'hB5 || rx[12] !== 8'h5B || rx[5][7] !== 1'b1) begin $display("FAIL E0/lock"); errs=errs+1; end
    //     no op 0A yet: P reads back as its reset value, bytes 1-2 stay 00 (the firmware checks them), the rest is 00
    if ({rx[core_pkg::DBG_I_TPOS_HI], rx[core_pkg::DBG_I_TPOS_LO]} !== 16'(core_pkg::RST_TPOS) || rx[1] !== 8'h00 || rx[2] !== 8'h00
        || rx[18] !== 8'h00 || rx[19] !== 8'h00) begin $display("FAIL E0 P read-back before op 0A"); errs=errs+1; end
    frame(8'h01, 8'h04, 1); frame(8'h02, 8'h03, 1); frame(8'h06, 8'h00, 1); frame(8'h07, 8'h00, 1); frame(8'h08, 8'h90, 1);
    frame(8'h41, 8'h00, 7);                       // a config-port read: must not be taken as "01 00"
    frame(8'hE0, 8'hFF, 13); $display("after the writes: tb=%h src=%h lvl=%h", rx[6],rx[7],rx[8]);
    if (rx[6] !== 8'h04 || rx[8] !== 8'h90) begin $display("FAIL registers"); errs=errs+1; end
    pair(h); $display("first pair right after the writes: handed over = %0d (expect 0, capture still filling)", h);
    #40000;
    for (n=0; n<3; n=n+1) begin
      pair(h); $display("pair %0d: handed over = %0d", n, h);
      if (h) check_record(8'h90); else begin $display("  FAIL expected a held record"); errs=errs+1; end
      #30000;
    end
    frame(8'h03, 8'hFF, 4); $display("op03: %h %h [A=%h] %h [B=%h]  (model now: A=%h B=%h)", rx[0],rx[1],rx[2],rx[3],rx[4], a, b);
    // slower rate, trigger on B, falling crossings count too
    frame(8'h01, 8'h06, 1); frame(8'h06, 8'h01, 1); frame(8'h08, 8'hA0, 1);
    #250000; pair(h); $display("25 MS/s, source B, level A0: handed over = %0d", h);
    if (h) begin
      seam=-1; for (k=0;k<1024;k=k+1) begin steps = (B[(k+1)%1024] > B[k]) ? B[(k+1)%1024]-B[k] : B[k]-B[(k+1)%1024]; if (steps > 6) seam=(k+1)%1024; end
      if (hseam != seam) begin $display("  FAIL the seam bytes say %0d, the data %0d", hseam, seam); errs=errs+1; end
      hdr_checked = hdr_checked + 1;
      $display("  seam %0d, B at seam+511/+512: %h/%h, step between samples about %0d codes", seam, B[(seam+511)%1024], B[(seam+512)%1024], B[(seam+2)%1024] > B[(seam+1)%1024] ? B[(seam+2)%1024]-B[(seam+1)%1024] : B[(seam+1)%1024]-B[(seam+2)%1024]);
    end else begin $display("  FAIL expected a held record"); errs=errs+1; end
    // a write drops a held record
    #250000; frame(8'h08, 8'hA1, 1); pair(h); $display("pair right after a level write: handed over = %0d (expect 0)", h);
    if (h) begin $display("  FAIL"); errs=errs+1; end
    // trigger edge (reg 07): rising only, then falling only
    frame(8'h01, 8'h04, 1); frame(8'h06, 8'h00, 1); frame(8'h08, 8'h90, 1); frame(8'h07, 8'h02, 1);
    #60000;
    for (m=0; m<2; m=m+1) begin
    if (m == 1) begin frame(8'h07, 8'h42, 1); #60000; $display("with hysteresis 4:"); end
    for (n=0; n<4; n=n+1) begin
      pair(h); $display("rising only, pair %0d: handed over = %0d", n, h);
      if (h) begin check_record(8'h90); check_dir(8'h90, 1); end else begin $display("  FAIL expected a held record"); errs=errs+1; end
      #(30000 + 700*n);
    end
    frame(8'h07, m ? 8'h43 : 8'h03, 1); #60000;
    for (n=0; n<4; n=n+1) begin
      pair(h); $display("falling only, pair %0d: handed over = %0d", n, h);
      if (h) begin check_record(8'h90); check_dir(8'h90, 0); end else begin $display("  FAIL expected a held record"); errs=errs+1; end
      #(30000 + 700*n);
    end
    end
    frame(8'hE0, 8'hFF, 13); $display("E0 state %h (edge bits = 11 expected)", rx[5]);
    if (rx[5][5:4] !== 2'b11) begin $display("FAIL edge bits"); errs=errs+1; end
    // 50 MS/s: the converters are clocked at 50 MHz, every converter sample is stored once
    frame(8'h07, 8'h00, 1); frame(8'h01, 8'h05, 1);
    #150000;
    for (n=0; n<3; n=n+1) begin
      pair(h); $display("50 MS/s, pair %0d: handed over = %0d", n, h);
      if (h) begin check_record(8'h90); check_steps; end else begin $display("  FAIL expected a held record"); errs=errs+1; end
      #80000;
    end
    // back to 125 MS/s: still one sample per clock
    frame(8'h01, 8'h04, 1); #60000; pair(h); $display("back at 125 MS/s: handed over = %0d", h);
    if (h) begin check_record(8'h90); check_steps; end else begin $display("  FAIL expected a held record"); errs=errs+1; end
    // The seam bytes against the core's own pointer, with the op 04 frame starting at every moment around the
    // instant the record becomes held (short frames: the pointer is compared, the samples are not read).
    frame(8'h07, 8'h02, 1); #60000; racev = 0; racen = 0; racenh = 0;
    for (n=0; n<700; n=n+1) begin
      f0 = pc0_falls;
      frame(8'h04, 8'hFF, 2); ha1 = rx[1]; ha2 = rx[2]; h = dut.u_cmd.pair_held; wpx = dut.u_cap.wp;   // frozen while the pair lasts
      if (h !== (pc0_falls != f0)) begin $display("  FAIL race %0d: PC0 and the held pair disagree", n); errs=errs+1; end
      frame(8'h05, 8'hFF, 2); hb1 = rx[1]; hb2 = rx[2];
      if (h) begin
        if (!hb1[2] || {hb1[1:0], hb2} !== wpx) begin $display("  FAIL race %0d: op 05 seam %h%h, pointer %h", n, hb1, hb2, wpx); errs=errs+1; end
        if (ha1[2] && {ha1[1:0], ha2} !== wpx) begin $display("  FAIL race %0d: op 04 seam %h%h, pointer %h", n, ha1, ha2, wpx); errs=errs+1; end
        if (ha1[2]) racev = racev + 1; else racen = racen + 1;
      end else begin
        racenh = racenh + 1;
        if (ha1 !== 8'h00 || ha2 !== 8'h00 || hb1 !== 8'h00 || hb2 !== 8'h00) begin $display("  FAIL race %0d: seam bytes without a held pair", n); errs=errs+1; end
      end
      #(7000 + 5*n);
    end
    $display("race sweep, 700 pairs: op 04 seam valid in %0d, withheld in %0d held pairs (hold arrived as the frame began); %0d pairs not held", racev, racen, racenh);
    if (racev < 100) begin $display("FAIL the sweep did not exercise held pairs"); errs=errs+1; end
    $display("seam bytes checked against the data on %0d records; op 04 valid on %0d, withheld on %0d", hdr_checked, v04, nv04);
    // identity
    frame(8'hE2, 8'hFF, 9);
    $display("E2: %h %h | %h %h ver %h tag %h caps %h depth %h check %h | %h", rx[0], rx[1], rx[2], rx[3], rx[4], rx[5], rx[6], rx[7], rx[8], rx[9]);
    if (rx[0] !== 8'h80 || rx[1] !== 8'h00 || rx[2] !== 8'h4F || rx[3] !== 8'h53 || rx[4] !== core_pkg::PROTO_VER || rx[5] !== dut.TAG || rx[6] !== core_pkg::CAPS || rx[7] !== 8'(core_pkg::ADDR_W)
        || rx[8] !== (rx[2] ^ rx[3] ^ rx[4] ^ rx[5] ^ rx[6] ^ rx[7]) || rx[9] !== 8'h00) begin $display("FAIL identity"); errs=errs+1; end
    frame(8'h04, 8'hFF, 2); if (rx[1][7] !== 1'b0) begin $display("FAIL byte 1 bit 7 after E2"); errs=errs+1; end
    frame(8'h05, 8'hFF, 2);
    // PLL loses lock: the capture is held at its start, PC0 idles, and it restarts by itself with the same settings
    frame(8'hE0, 8'hFF, 15); if (rx[15] !== 8'h00) begin $display("FAIL lock-loss count before any loss: %h", rx[15]); errs=errs+1; end
    force dut.u_clk.lock = 1'b0; #300;
    if (dut.rst !== 1'b1 || pc0 !== 1'b1) begin $display("FAIL no reset on loss of lock"); errs=errs+1; end
    pair(h); if (h) begin $display("FAIL a record handed over during reset"); errs=errs+1; end
    wpx = dut.u_cap.wp; #2000; if (dut.u_cap.wp !== wpx) begin $display("FAIL samples stored during reset"); errs=errs+1; end
    release dut.u_clk.lock; #1500;
    if (dut.rst !== 1'b1) begin $display("FAIL reset released before 255 locked cycles"); errs=errs+1; end
    #1000; if (dut.rst !== 1'b0) begin $display("FAIL reset not released"); errs=errs+1; end
    #60000; pair(h); $display("after a loss of lock: handed over = %0d", h);
    if (h) begin check_record(8'h90); check_dir(8'h90, 1); end else begin $display("  FAIL expected a held record"); errs=errs+1; end
    frame(8'hE0, 8'hFF, 15); $display("E0 after the loss: lock-loss count %h, edge/hys %h, tb %h", rx[15], rx[14], rx[6]);
    if (rx[15] !== 8'h01 || rx[6] !== 8'h04 || rx[14] !== 8'h02) begin $display("FAIL state after the loss"); errs=errs+1; end
    // ---- op 09: a record without a trigger
    // (a) level above the signal: no trigger ever. Not held until op 09; then held, forced, 1024 successive samples.
    frame(8'h07, 8'h02, 1); frame(8'h08, 8'hFC, 1); #60000;   // converter A reaches F8
    pair(h); if (h) begin $display("FAIL a record without a crossing and without op 09"); errs=errs+1; end
    frame(8'h09, 8'hFF, 0); #400; want_forced = 1;
    frame(8'hE0, 8'hFF, 13); if (rx[5][2:0] !== 3'b111) begin $display("FAIL E0 state %h after op 09: expected forced + held", rx[5]); errs=errs+1; end
    //     the state byte against the package's masks: locked, forced, held, edge mode 10 (reg 07 = 02), no pair
    if (rx[core_pkg::DBG_I_STATE] !== (core_pkg::DBG_STATE_LOCK | core_pkg::DBG_STATE_FORCED | (8'h02 << core_pkg::DBG_STATE_EDGE_SHIFT) | {6'b0, core_pkg::ST_HELD}))
      begin $display("FAIL E0 state byte %h is not what the package's masks say", rx[core_pkg::DBG_I_STATE]); errs=errs+1; end
    frame(8'h07, 8'h53, 1); frame(8'hE0, 8'hFF, 14);          // hysteresis 5, falling
    if (rx[core_pkg::DBG_I_EDGE] !== ((8'h05 << core_pkg::EDGE_HYS_SHIFT) | core_pkg::EDGE_FALLING))
      begin $display("FAIL E0 edge byte %h is not what the package's layout says", rx[core_pkg::DBG_I_EDGE]); errs=errs+1; end
    frame(8'h07, 8'h02, 1); frame(8'h09, 8'hFF, 0); #12000;    // the write restarted the capture: ask again, wait for the memory
    pair(h); $display("op 09 with no trigger possible: handed over = %0d, op 05 byte 1 = %h", h, hb1);
    if (h) check_forced; else begin $display("  FAIL expected a forced record"); errs=errs+1; end
    want_forced = 0;
    //     the request is used up: the next capture waits for a trigger again
    #60000; pair(h); if (h) begin $display("FAIL a second record from one op 09"); errs=errs+1; end
    frame(8'hE0, 8'hFF, 13); if (rx[5][2] !== 1'b0) begin $display("FAIL forced still set in E0"); errs=errs+1; end
    // (b) op 09 right after a restart: nothing is held until the whole memory is newer than the restart
    //     (1024 samples = 8.2 us here); then it is.
    frame(8'h08, 8'hFD, 1); frame(8'h09, 8'hFF, 0); #2000;
    wpx = dut.u_cap.wp;
    pair(h); if (h) begin $display("FAIL forced record before the memory was all new"); errs=errs+1; end
    #9000; want_forced = 1; pair(h); $display("op 09 right after a restart, read 9 us later: handed over = %0d", h);
    if (h) check_forced; else begin $display("  FAIL expected a forced record"); errs=errs+1; end
    want_forced = 0;
    // (c) a trigger wins: op 09 while a triggered record is already held, and op 09 before a trigger that comes
    frame(8'h08, 8'h90, 1); #60000; frame(8'h09, 8'hFF, 0); #400;
    pair(h); $display("op 09 while a triggered record is held: handed over = %0d, op 05 byte 1 = %h", h, hb1);
    if (h) begin check_record(8'h90); check_dir(8'h90, 1); end else begin $display("  FAIL expected a held record"); errs=errs+1; end
    #60000; pair(h); if (h) begin check_record(8'h90); check_dir(8'h90, 1); end else begin $display("  FAIL expected a held record"); errs=errs+1; end
    frame(8'h08, 8'h91, 1); frame(8'h09, 8'hFF, 0); #60000;
    pair(h); $display("op 09 during PRE, trigger arrives while armed: handed over = %0d, op 05 byte 1 = %h", h, hb1);
    if (h) begin check_record(8'h91); check_dir(8'h91, 1); end else begin $display("  FAIL expected a held record"); errs=errs+1; end
    // (d) op 09 is not a register write: it does not restart a capture in flight
    //     (new_n counts the samples since the restart down: a restart would set it back up)
    frame(8'h08, 8'h90, 1); #3000; wpx = dut.u_cap.new_n; frame(8'h09, 8'hFF, 0); #200;
    if (dut.u_cap.st !== 2'd0 || dut.u_cap.new_n >= wpx) begin $display("FAIL op 09 restarted the capture (state %0d)", dut.u_cap.st); errs=errs+1; end
    #60000; pair(h); if (h) begin check_record(8'h90); end else begin $display("  FAIL expected a held record"); errs=errs+1; end
    // ---- op 0A: the trigger position P (samples from the crossing on, the crossing included)
    // (a) P in TP_SET, the trigger on either converter, rising only and falling only: the crossing is DEPTH - P
    //     samples after the seam in the triggering converter's data, and E0 reads P back.
    frame(8'h01, 8'h04, 1); frame(8'h08, 8'h90, 1);
    for (ti = 0; ti < 5; ti = ti + 1)
      for (sb = 0; sb < 2; sb = sb + 1)
        for (m = 0; m < 2; m = m + 1) begin
          cur_p = tp_set[ti]; cur_srcb = sb;
          frame(8'h06, sb, 1); frame(8'h07, m ? core_pkg::EDGE_FALLING : core_pkg::EDGE_RISING, 1);
          frame2(core_pkg::OP_TPOS, 8'(cur_p >> 8), 8'(cur_p), 2);
          #30000; pair(h); $display("P %0d, trigger on %s, %s only: handed over = %0d", cur_p, sb ? "B" : "A", m ? "falling" : "rising", h);
          if (h) begin check_record(8'h90); check_dir(8'h90, !m); end else begin $display("  FAIL expected a held record"); errs=errs+1; end
          tpos_readback(cur_p);
        end
    // (b) requests outside TPOS_MIN..TPOS_MAX clamp to the nearer end, compared at all 16 bits (1030 is not 6)
    frame(8'h06, 8'h00, 1); frame(8'h07, core_pkg::EDGE_RISING, 1); cur_srcb = 0;
    for (ti = 0; ti < 5; ti = ti + 1) begin
      frame2(core_pkg::OP_TPOS, 8'(tp_req[ti] >> 8), 8'(tp_req[ti]), 2); cur_p = tp_clamped[ti];
      #30000; pair(h); $display("op 0A %h: P %0d, handed over = %0d", tp_req[ti][15:0], cur_p, h);
      if (h) begin check_record(8'h90); check_dir(8'h90, 1); end else begin $display("  FAIL expected a held record"); errs=errs+1; end
      tpos_readback(cur_p);
    end
    // (c) op 0A is a settings write: it drops a held record; a frame that ends after hh changes nothing
    frame2(core_pkg::OP_TPOS, 8'h00, 8'd100, 2); cur_p = 100; #30000;
    if (dut.u_cap.st !== core_pkg::ST_HELD) begin $display("FAIL no record held before the op 0A restart test"); errs=errs+1; end
    frame2(core_pkg::OP_TPOS, 8'h00, 8'd200, 2); cur_p = 200; #200;
    if (dut.u_cap.st !== core_pkg::ST_PRE) begin $display("FAIL op 0A did not restart the capture (state %0d)", dut.u_cap.st); errs=errs+1; end
    pair(h); $display("pair right after op 0A: handed over = %0d (expect 0)", h);
    if (h) begin $display("  FAIL"); errs=errs+1; end
    #30000; frame(core_pkg::OP_TPOS, 8'h01, 1); #200;          // opcode and hh only
    if (dut.u_cap.st !== core_pkg::ST_HELD) begin $display("FAIL an op 0A cut after hh restarted the capture"); errs=errs+1; end
    tpos_readback(200);
    pair(h); if (h) begin check_record(8'h90); check_dir(8'h90, 1); end else begin $display("  FAIL expected a held record"); errs=errs+1; end
    // (d) op 09 with P set: nothing before the whole memory is newer than the restart, then 1024 successive samples
    frame(8'h08, 8'hFC, 1); frame2(core_pkg::OP_TPOS, 8'h00, 8'd100, 2); cur_p = 100; frame(8'h09, 8'hFF, 0); #2000;
    pair(h); if (h) begin $display("FAIL forced record with P 100 before the memory was all new"); errs=errs+1; end
    #9000; want_forced = 1; pair(h); $display("op 09 with P 100, read 11 us later: handed over = %0d", h);
    if (h) check_forced; else begin $display("  FAIL expected a forced record"); errs=errs+1; end
    want_forced = 0;
    // (e) P stays across re-arms (a record read) and across other register writes
    frame(8'h08, 8'h90, 1); frame2(core_pkg::OP_TPOS, 8'(1000 >> 8), 8'(1000), 2); cur_p = 1000;
    for (n=0; n<3; n=n+1) begin
      #30000; pair(h); $display("P 1000, re-arm %0d: handed over = %0d", n, h);
      if (h) begin check_record(8'h90); check_dir(8'h90, 1); end else begin $display("  FAIL expected a held record"); errs=errs+1; end
    end
    frame(8'h08, 8'h91, 1); #30000; pair(h); $display("P 1000 after a level write: handed over = %0d", h);
    if (h) begin check_record(8'h91); check_dir(8'h91, 1); end else begin $display("  FAIL expected a held record"); errs=errs+1; end
    tpos_readback(1000);
    $display("records held by op 09: %0d; requested early: %0d, held exactly 1024 samples after the restart unless a FAIL says otherwise", forced_holds, exact_holds);
    roll_tests;
    if (errs == 0) $display("ALL CHECKS PASSED"); else $display("CHECKS FAILED: %0d", errs);
    $finish;
  end
endmodule
