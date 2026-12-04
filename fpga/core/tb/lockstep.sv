`timescale 1ns/1ps
// Lockstep: core D4 (the one-file Verilog, module renamed top_d4) and the restructured core on the same pins,
// under random traffic. Every output must be equal at every instant.
//   +seed=N   random seed          +frames=N   number of frames
//   +force    op 09 in the traffic   +peak     peak-detect episodes (op 0B, op 0A); see "+peak" below
//   (with +force or +peak core D4, which knows neither, is not compared: the netlist against the source is checked)
module lockstep;
  reg clk25 = 0; always #20 clk25 = ~clk25;
  reg sclk = 1, cs = 1, mosi = 1;
  wire miso_o, miso_n, cka_o, ckb_o, cka_n, ckb_n, rdy_o, rdy_n;
  reg [7:0] da = 8'h40, db = 8'h68;            // converter A (pins 39..46) and B (pins 18..27) outputs
  GSR GSR(.GSRI(1'b1));
  // old port names: adc_clk_a/adc_a = pins 17, 18..27 = the firmware's converter B
  top_d4 old_c (.clk25(clk25), .adc_clk_a(ckb_o), .adc_clk_b(cka_o), .adc_a(db), .adc_b(da),
                .spi_miso(miso_o), .spi_sclk(sclk), .spi_cs_n(cs), .spi_mosi(mosi), .ready_n(rdy_o), .ctl30(1'b1));
  top #(.TAG(8'hD4))
      new_c (.clk25(clk25), .cha_clk(cka_n), .cha_d(da), .chb_clk(ckb_n), .chb_d(db),
             .spi_miso(miso_n), .spi_sclk(sclk), .spi_cs_n(cs), .spi_mosi(mosi), .ready_n(rdy_n), .ctl30(1'b1));
  // -DNETLIST: a third copy, the Yosys netlist of the new core (module renamed top_syn, TAG D4). It must equal
  // the new core's source with no alignment at all.
  wire miso_s, cka_s, ckb_s, rdy_s;
`ifdef NETLIST
  top_syn syn_c (.clk25(clk25), .cha_clk(cka_s), .cha_d(da), .chb_clk(ckb_s), .chb_d(db),
                 .spi_miso(miso_s), .spi_sclk(sclk), .spi_cs_n(cs), .spi_mosi(mosi), .ready_n(rdy_s), .ctl30(1'b1));
  wire [3:0] vs = {miso_s, cka_s, ckb_s, rdy_s};
`else
  wire [3:0] vs = {miso_n, cka_n, ckb_n, rdy_n};
`endif

  // ---- comparison: on any change, let the instant settle, then compare
  integer errs = 0; longint unsigned checks = 0; reg aligned = 0;
  integer fmode = 0, nforce = 0, nforced = 0;
  initial if ($test$plusargs("force")) fmode = 1;
  integer pmode = 0;
  initial if ($test$plusargs("peak")) pmode = 1;
  wire [3:0] vo = {miso_o, cka_o, ckb_o, rdy_o}, vn = {miso_n, cka_n, ckb_n, rdy_n};
  integer errs_s = 0; reg lockd = 0;
  always @(vn or vs) begin
    #0.002;
    if (vn !== vs && new_c.lock === 1'b1) begin
      errs_s = errs_s + 1;
      if (errs_s <= 10) $display("NETLIST MISMATCH at %0t ps: source %b, netlist %b", $time, vn, vs);
    end
  end
  // After the last SCLK edge of an op 03 frame that stops at byte LIVE_BYTE_B, MISO already shows the first bit of
  // byte 5, new since D8 (CAP_RPEAK; D4 sends 00 there). No reader samples it: it is left out until chip select rises.
  reg live_tail = 1'b0;
  wire [3:0] cmp_mask = live_tail ? 4'b0111 : 4'b1111;
  always @(vo or vn) begin
    #0.002;
    checks = checks + 1;
    if (aligned && !fmode && !pmode && (vo & cmp_mask) !== (vn & cmp_mask)) begin
      errs = errs + 1;
      if (errs <= 10) $display("MISMATCH at %0t ps: old {miso,ckA,ckB,rdy} = %b, new = %b", $time, vo, vn);
    end
  end

  // ---- converters: outputs change a little after their clock; the waveform changes from time to time
  integer seed, seed0, mode = 0; reg [7:0] w = 8'h40; reg up = 1; integer slow = 0;
  function [7:0] next_sample(input integer dummy);
    begin
      case (mode)
        0: begin if (up) begin if (w >= 8'hD0) up = 0; else w = w + 1; end else begin if (w <= 8'h30) up = 1; else w = w - 1; end end
        1: w = $urandom(seed);                                              // noise, full range
        2: w = 8'h80 + ($urandom(seed) % 7) - 3;                            // small noise around mid-scale
        3: begin slow = slow + 1; if (slow % 97 == 0) w = w + 1; end        // slow ramp
        default: w = (($urandom(seed) % 40) == 0) ? ~w : w;                 // square with random period
      endcase
      next_sample = w;
    end
  endfunction
  always @(posedge cka_o) da <= #3 next_sample(0);
  always @(negedge ckb_o) db <= #3 w + 8'd40;

  // ---- SPI traffic
  integer nfr, f, t, j, len, per, kind, abort_at, nrec = 0, nheldpairs = 0, r;
  reg [7:0] op, val, o, rx, hb1; real jit;
  reg [7:0] rxn, hb1n;                         // the same bytes from the new core (hb1 is core D4's)
  reg [7:0] fval2 = 8'hFF;                     // byte 2 of a frame (op 0A's low byte); FF in every other frame
  task automatic frame(input [7:0] fop, input [7:0] fval, input integer flen, input integer half, input integer cut);
    // flen = bytes after the opcode; half = SCLK half period in 0.5 ns steps; cut >= 0: CS rises after that many bits
    integer nb; real h;
    begin
      h = half * 0.5; nb = 0;
      cs = 0; #(4 + ($urandom(seed) % 4000) * 0.01);                       // CS at any phase of the core clock
      begin : bits
        for (t = 0; t < flen + 1; t = t + 1) begin
          o = (t == 0) ? fop : (t == 1 ? fval : (t == 2 ? fval2 : 8'hFF));
          for (j = 7; j >= 0; j = j - 1) begin
            if (nb == cut) disable bits;
            sclk = 0; mosi = o[j]; #(h);
            if (fop == core_pkg::OP_LIVE && nb + 1 == 8 * (core_pkg::LIVE_BYTE_B + 1)) live_tail = 1'b1;   // see cmp_mask
            sclk = 1; rx[j] = miso_o; rxn[j] = miso_n; #(h); nb = nb + 1;
          end
          if (t == 1) begin hb1 = rx; hb1n = rxn; end
          if (($urandom(seed) % 3) == 0) #(($urandom(seed) % 60) * 1.0);    // the MCU's gaps between bytes
        end
      end
      sclk = 1; #(2 + ($urandom(seed) % 30)); cs = 1; live_tail = 1'b0;
      #(20 + ($urandom(seed) % 400));
    end
  endtask

  // ---- +peak: peak-detect acquisition (op 0B, new since D9) with the trigger position (op 0A). Core D4 knows neither,
  // so it is not compared in such a run; the netlist against the source is what is checked. An episode sets a trigger
  // the waveform certainly crosses, a timebase with room for peak, ACQ_PEAK, then one capture per class of P: small,
  // middle, large, and above TPOS_MAX_PEAK (the register keeps it, a peak record clamps it). Each capture is read in
  // full (04 then 05, a pair) with the status block (E0 to DBG_I_ACQ). Then, three times in four, 0B = 0 and one more
  // capture, a normal record; otherwise peak stays on through the random traffic, whose timebase writes take it to
  // dividers where it is ignored (core_pkg PEAK_MIN_DIV, TB_50MS).
  localparam int PEAK_EVERY = 8;                    // one frame in PEAK_EVERY opens an episode
  localparam logic [7:0] PEAK_TB_FIRST = 8'h06;     // the first timebase code with a divider of 5 (core_pkg tb_divider)
  localparam int PEAK_TB_CODES = 3;                 // codes 06..08, dividers 5, 10, 25: slower ones cost only time
  localparam int PEAK_WAVE = 0;                     // next_sample mode 0: A a triangle 30..D0, B the same plus 40 (58..F8),
  localparam logic [7:0] PEAK_LVL_LO = 8'h60;       // so both cross every level PEAK_LVL_LO .. PEAK_LVL_LO + PEAK_LVL_SPAN - 1
  localparam int PEAK_LVL_SPAN = 64;                //   in both directions (the levels the random traffic favours too)
  localparam int PEAK_HYS_SPAN = 4;                 // hysteresis 0..3 codes: far below the triangle's swing
  localparam logic [7:0] ACQ_NORMAL = 8'h00;        // reg 0B with ACQ_PEAK clear: normal records (core_pkg ACQ_*)
  localparam int PEAK_BACK_ODDS = 4;                // 0B = 0 after an episode unless a 1-in-PEAK_BACK_ODDS draw says no
  localparam int TPOS_SPREAD = 8;                   // P is drawn among this many values at its class's anchor
  localparam int TPOS_CLASSES = 4;                  // small, middle, large, above TPOS_MAX_PEAK
  localparam real CLK_NS = 1.0e9 / core_pkg::CLK_HZ;   // core clock period: 8 ns
  localparam int HELD_LIMIT_RECORDS = 2;            // wait for a held record at most this many normal-record times
  localparam real SETTLE_NS = 200.0;                // a register write or a pair's end reaches the core clock (a few cycles)
  localparam real HELD_POLL_NS = 1000.0;            // poll step while waiting for the hold
  localparam int HELD_JITTER_NS = 2000;             // then read up to this much later, at any phase
  localparam int REC_FULL = core_pkg::REC_FIRST_SAMPLE - 1 + core_pkg::DEPTH;   // ops 04/05: seam (2) + every sample
  integer pk_ep = 0, pk_rise = 0, pk_fall = 0, pk_back = 0, pk_norm = 0, pk_div, k;
  integer pk_held [0:TPOS_CLASSES-1];
  initial for (k = 0; k < TPOS_CLASSES; k = k + 1) pk_held[k] = 0;
  reg [7:0] pk_edge; reg [15:0] pk_p; real pk_waited, pk_lim;
  task automatic tpos_frame(input [15:0] p, input integer half);   // 0A hh ll
    begin fval2 = p[7:0]; frame(core_pkg::OP_TPOS, p[15:8], 2, half, -1); fval2 = 8'hFF; end
  endtask
  // The stimulus is timed from the source core's own state (the same pins drive both copies): until it holds a record.
  task automatic await_held(input integer div);
    begin
      #(SETTLE_NS); pk_waited = 0; pk_lim = HELD_LIMIT_RECORDS * core_pkg::DEPTH * div * CLK_NS;
      while (new_c.held !== 1'b1 && pk_waited < pk_lim) begin #(HELD_POLL_NS); pk_waited = pk_waited + HELD_POLL_NS; end
      #(($urandom(seed) % HELD_JITTER_NS) * 1.0);
    end
  endtask
  // byte 1 of the last record frame (the new core's): a held record's seam, and of which kind
  function automatic logic seam_valid(input [7:0] b1); seam_valid = (b1 & core_pkg::SEAM_B1_MASK) == core_pkg::SEAM_VALID; endfunction
  function automatic logic seam_peak(input [7:0] b1); seam_peak = seam_valid(b1) && (b1 & core_pkg::SEAM_PEAK) != 0 && (b1 & core_pkg::SEAM_FORCED) == 0; endfunction
  function automatic logic seam_normal(input [7:0] b1); seam_normal = seam_valid(b1) && (b1 & (core_pkg::SEAM_PEAK | core_pkg::SEAM_FORCED)) == 0; endfunction
  task automatic read_pair(input integer half);
    begin
      frame(core_pkg::OP_REC_A, 8'hFF, REC_FULL, half, -1);
      frame(core_pkg::OP_REC_B, 8'hFF, REC_FULL, half, -1); nrec = nrec + 1; if (seam_valid(hb1n)) nheldpairs = nheldpairs + 1;
    end
  endtask
  task automatic peak_episode(input integer half);
    integer c;
    begin
      pk_ep = pk_ep + 1; mode = PEAK_WAVE;
      pk_edge = (($urandom(seed) % 2) == 0) ? core_pkg::EDGE_RISING : core_pkg::EDGE_FALLING;
      frame(core_pkg::OP_EDGE, pk_edge | 8'(($urandom(seed) % PEAK_HYS_SPAN) << core_pkg::EDGE_HYS_SHIFT), 1, half, -1);
      frame(core_pkg::OP_LEVEL, PEAK_LVL_LO + ($urandom(seed) % PEAK_LVL_SPAN), 1, half, -1);
      val = PEAK_TB_FIRST + ($urandom(seed) % PEAK_TB_CODES); pk_div = core_pkg::tb_divider(val);
      frame(core_pkg::OP_TIMEBASE, val, 1, half, -1);
      // the first capture's P goes before 0B = 1, so that capture starts from the switch to peak itself
      for (c = 0; c < TPOS_CLASSES; c = c + 1) begin
        case (c)
          0: pk_p = core_pkg::TPOS_MIN + ($urandom(seed) % TPOS_SPREAD);
          1: pk_p = core_pkg::TPOS_MAX_PEAK / 2 - TPOS_SPREAD / 2 + ($urandom(seed) % TPOS_SPREAD);
          2: pk_p = core_pkg::TPOS_MAX_PEAK - ($urandom(seed) % TPOS_SPREAD);
          default: pk_p = core_pkg::TPOS_MAX_PEAK + 1 + ($urandom(seed) % (core_pkg::TPOS_MAX - core_pkg::TPOS_MAX_PEAK));
        endcase
        tpos_frame(pk_p, half);
        if (c == 0) frame(core_pkg::OP_ACQ, core_pkg::ACQ_PEAK, 1, half, -1);
        await_held(pk_div);
        read_pair(half);
        if (seam_peak(hb1n)) begin pk_held[c] = pk_held[c] + 1; if (pk_edge == core_pkg::EDGE_RISING) pk_rise = pk_rise + 1; else pk_fall = pk_fall + 1; end
        frame(core_pkg::OP_DBG_STAT, 8'hFF, core_pkg::DBG_I_ACQ, half, -1);
      end
      if (($urandom(seed) % PEAK_BACK_ODDS) != 0) begin
        frame(core_pkg::OP_ACQ, ACQ_NORMAL, 1, half, -1); pk_back = pk_back + 1;
        await_held(pk_div);
        read_pair(half);
        if (seam_normal(hb1n)) pk_norm = pk_norm + 1;
        frame(core_pkg::OP_DBG_STAT, 8'hFF, core_pkg::DBG_I_ACQ, half, -1);
      end
    end
  endtask
  initial begin
    if (!$value$plusargs("seed=%d", seed)) seed = 1;
    if (!$value$plusargs("frames=%d", nfr)) nfr = 400;
    seed0 = seed;
    #300000;
    // The new core holds its capture until the PLL has locked; D4 ran a few samples earlier. Bring D4's
    // history-dependent state to the new core's once (between two clock edges), restart both with a second write
    // and let the ring fill. From here on the two must be equal.
    frame(8'h01, 8'h04, 1, 16, -1);
    @(negedge old_c.clk);
    old_c.wp = new_c.u_cap.wp; old_c.prev_ge = new_c.u_trg.prev_ge; old_c.arm_r = new_c.u_trg.arm_r;
    old_c.arm_f = new_c.u_trg.arm_f; old_c.nheld = new_c.u_cap.nheld;
    frame(8'h08, 8'h80, 1, 16, -1);
    #20000; aligned = 1;
    for (f = 0; f < nfr; f = f + 1) begin
      kind = $urandom(seed) % 100;
      per  = (($urandom(seed) % 4) == 0) ? 17 + ($urandom(seed) % 40) : 16;  // half period 8 ns (60 MHz) or slower
      if (($urandom(seed) % 25) == 0) mode = $urandom(seed) % 5;
      // +force (netlist runs): op 09 in one frame out of eight. Core D4 does not know it, so the comparison with
      // D4 is off in such a run; the netlist against the source is what is checked.
      if (fmode && ($urandom(seed) % 8) == 0) begin frame(8'h09, $urandom(seed), $urandom(seed) % 3, per, -1); nforce = nforce + 1; end
      // ... and now and then the case op 09 is for: a level no sample reaches, fast timebase, time for the memory
      // to fill, the request (before or after that time), then the pair.
      if (fmode && ($urandom(seed) % 6) == 0) begin
        frame(8'h07, 8'h02 | ($urandom(seed) & 8'h01), 1, per, -1); frame(8'h01, $urandom(seed) % 5, 1, per, -1); frame(8'h08, 8'hFF, 1, per, -1);
        if (($urandom(seed) % 2) == 0) begin frame(8'h09, 8'hFF, 0, per, -1); nforce = nforce + 1; #(12000.0 + ($urandom(seed) % 4000)); end
        else begin #(($urandom(seed) % 14000) * 1.0); frame(8'h09, 8'hFF, 0, per, -1); nforce = nforce + 1; #(($urandom(seed) % 12000) * 1.0); end
        frame(8'h04, 8'hFF, (($urandom(seed) % 2) == 0) ? 1026 : 8, per, -1); nrec = nrec + 1;
        frame(8'h05, 8'hFF, (($urandom(seed) % 2) == 0) ? 1026 : 8, per, -1); if (hb1n[2]) nheldpairs = nheldpairs + 1; if (hb1n[2] && hb1n[3]) nforced = nforced + 1;
      end
      // +peak: now and then a peak-detect episode (peak_episode above)
      if (pmode) begin if (($urandom(seed) % PEAK_EVERY) == 0) peak_episode(per); end
      if (kind < 30) begin                                                  // a record pair
        len = (($urandom(seed) % 3) == 0) ? 1026 : 2 + ($urandom(seed) % 40);
        frame(8'h04, 8'hFF, len, per, -1); nrec = nrec + 1;
        if (($urandom(seed) % 10) != 0) begin frame(8'h05, 8'hFF, len, per, -1); if (hb1[2]) nheldpairs = nheldpairs + 1; if (hb1n[2] && hb1n[3]) nforced = nforced + 1; end
      end else if (kind < 45) begin                                         // timebase: fast ones mostly, sometimes any
        r = $urandom(seed) % 10;
        val = (r < 6) ? ($urandom(seed) % 8) : (r < 9) ? ($urandom(seed) % 21) : $urandom(seed);
        frame(8'h01, val, 1, per, -1);
      end else if (kind < 53) frame(8'h06, $urandom(seed), 1, per, -1);
      else if (kind < 63) begin val = $urandom(seed); if (($urandom(seed) % 2) == 0) val[3:2] = 0; frame(8'h07, val, 1, per, -1); end
      else if (kind < 73) frame(8'h08, (($urandom(seed) % 3) == 0) ? $urandom(seed) : 8'h60 + ($urandom(seed) % 64), 1, per, -1);
      // op 03 to byte 4 (bytes 5-8 are new since D8); in +force and +peak runs, where D4 is not compared, to its last byte
      else if (kind < 78) frame(8'h03, 8'hFF, (fmode || pmode) ? core_pkg::LIVE_I_MAX_B : core_pkg::LIVE_BYTE_B, per, -1);
      // E0 up to byte 15 only: bytes 16-17 read back the trigger position (new since D4, where byte 15 repeated), byte 18
      // reg 0B (D9); in +peak runs to byte 18 (the +force run keeps its D8 traffic)
      else if (kind < 84) frame(8'hE0, 8'hFF, pmode ? core_pkg::DBG_I_ACQ : core_pkg::DBG_I_NLOST, per, -1);
      else if (kind < 88) begin val = $urandom(seed); val[2:0] = val[2:0] % 5; val[6:4] = val[6:4] % 5; frame(8'hE1, val, 1, per, -1); end
      else if (kind < 92) frame(8'h02, $urandom(seed), 1, per, -1);
      else if (kind < 96) begin                                            // any opcode but E2, 09, 0A and 0B (new since D4)
        op = $urandom(seed); if (op == 8'hE2 || op == 8'h09 || op == 8'h0A || op == core_pkg::OP_ACQ) op = 8'hE3;
        val = $urandom(seed); len = $urandom(seed) % 8;
        if (op == core_pkg::OP_LIVE && len > core_pkg::LIVE_BYTE_B) len = core_pkg::LIVE_BYTE_B;   // op 03 bytes 5-8 are new since D8
        frame(op, val, len, per, -1);
      end
      else begin                                                           // a frame cut short at any bit
        r = $urandom(seed) % 6; op = (r == 0) ? 8'h04 : (r == 1) ? 8'h05 : (r == 2) ? 8'h01 : (r == 3) ? 8'h08 : (r == 4) ? 8'h07 : 8'hE0;
        frame(op, $urandom(seed), 6, per, $urandom(seed) % 40);
      end
      if (($urandom(seed) % 4) == 0) #(($urandom(seed) % 60000) * 1.0);     // idle, so captures complete
    end
    #20000;
    $display("lockstep seed %0d: %0d frames, %0d record reads, %0d held pairs, %0d comparisons, %0d mismatches",
             seed0, nfr, nrec, nheldpairs, checks, errs);
`ifdef NETLIST
    $display("netlist against source: %0d mismatches", errs_s);
`endif
    if (fmode) $display("(+force: %0d op 09 frames, %0d forced records read; core D4 not compared)", nforce, nforced);
    if (pmode) begin
      $display("(+peak: %0d episodes; peak records held by a trigger and read: P small %0d, middle %0d, large %0d, above TPOS_MAX_PEAK %0d; rising %0d, falling %0d; core D4 not compared)",
               pk_ep, pk_held[0], pk_held[1], pk_held[2], pk_held[3], pk_rise, pk_fall);
      $display("(+peak: 0B = 0 after %0d episodes, normal records held by a trigger and read after it: %0d)", pk_back, pk_norm);
    end
    if (nheldpairs < 5) $display("(few held pairs in this seed: %0d)", nheldpairs);
`ifndef NETLIST
    // +force / +peak leave D4 out; without the netlist nothing was compared at all
    if (fmode || pmode) begin $display("(+force / +peak without -DNETLIST: nothing compared)"); errs = errs + 1; end
`endif
    if (errs == 0 && errs_s == 0) $display("LOCKSTEP PASS"); else $display("LOCKSTEP FAIL");
    $finish;
  end
endmodule
