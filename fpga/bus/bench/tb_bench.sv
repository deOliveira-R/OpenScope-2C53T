`timescale 1ns/1ps
// Bus core bench: drives the converter inputs from a stimulus file (gen.py), sets the core up over SPI, and drains
// the FIFO over SPI (op 11) every DRAIN_US plus a random part, at a random phase against the core's clock, while the
// signal runs. Writes every FIFO word to the output file.
//   vvp tb.vvp (or Verilator's Vtb_bench) +stim=CASE.stim +out=CASE.rtl [+seed=N] [+drain_us=N] [+drain_jit_ns=N] [+drain_max=N]
// Either core's top: the bus core's (rtl/files.f) or the CAN core's (rtl/files_can.f), both module top.
// Output lines: "id B0 .. B11" (op E2's reply, before the setup), "wv TS S1 S0" per op 13 read (TS: the core's
// timestamp when its chip select fell; S1 S0: the seam bytes), after a "wt N" (op E0's time of the newest sample, read
// just before), followed by "p HI LO" per pair (1024), "f TS" per op 14, "ts0 N" (the core's timestamp when the signal starts), "d N M" per FIFO read (the count, the words
// read), "w HHHH" per FIFO word, "r TS REG VALUE" per
// register write after the start (TS: the core's timestamp when its chip select rose), "end". The CAN core's ops:
// "s3 TS B1 .. B8" per op E3 read, "ra OP ADDR N TS B1 B2 B3" per addressed read (ops 15-17) followed by "rw HHHH" per
// word, "arm TS" per op 18. "tclk TSN T_PS POS_PS PER_PS" at the start: the core's whole timestamp (ts_now), the time
// (ps), the last core clock edge before it and the clock's period, so a stimulus time names the clock edge that samples it.
// Register writes before the start are made in line; after it they go to a queue that one process writes in order,
// so a write (which may wait for a FIFO read to finish) never delays the signal.
module tb_bench #(parameter int FIFO_BLOCKS = 1);       // iverilog -P tb_bench.FIFO_BLOCKS=2: the 2048-word FIFO (bus core)
  localparam real SCLK_HALF_NS = 8.0;                  // 62.5 MHz SPI, the core's SCLK constraint
  localparam integer DRAIN_US = 40;                    // FIFO read every 40 us + up to 20 us (1024 words: a full
                                                       // 500 kbit/s CAN bus fills ~1/4 of it in that time)
  localparam integer DRAIN_JIT_NS = 20000;             // ... the random part's range
  localparam integer LOCK_WAIT_NS = 70000;
  localparam integer FIFO_WORDS_MAX = 1024 * FIFO_BLOCKS;   // a count above this is wrong             // PLL model locks after 50 us, + the core's lock count
  reg clk = 0; always #20 clk = ~clk;                  // 25 MHz reference
  reg sclk = 1, cs = 1, mosi = 1; wire miso, ca, cb, rdy;
  reg [7:0] a = 8'hC0, b = 8'hC0;
  GSR GSR(.GSRI(1'b1));
`ifdef TOP_FIXED                                          // run.py: the CAN core's top (one FIFO block, no parameter)
  top dut(
`else
  top #(.FIFO_BLOCKS(FIFO_BLOCKS)) dut(
`endif
          .clk25(clk), .cha_clk(ca), .cha_d(a), .chb_clk(cb), .chb_d(b), .spi_miso(miso), .spi_sclk(sclk),
          .spi_cs_n(cs), .spi_mosi(mosi), .ready_n(rdy), .ctl30(1'b1));
  integer fo, seed = 1, drain_us = DRAIN_US;           // +drain_us=0: no reads until the signal has ended
  // The testbench's own random numbers (+seed): the same sequence in every simulator ($urandom(seed) is not: Icarus
  // steps seed, Verilator restarts from it on every call). xorshift32 (Marsaglia 2003); seed 0 would stay 0.
  logic [31:0] rng = 32'd1;
  logic        seeded = 1'b0;                          // rng holds +seed (the reads wait for it: no race at time 0)
  function automatic logic [31:0] rnd();
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return rng;
  endfunction
  integer drain_jit_ns = DRAIN_JIT_NS;
  integer drain_max = 0;                               // +drain_max=N: a read takes at most N words (0: the count)
  integer last_n = 0;                                  // the last read's count
  reg spi_busy = 0;
  task automatic xfer(input [7:0] o, output [7:0] r);
    integer j;
    for (j = 7; j >= 0; j = j - 1) begin sclk = 0; mosi = o[j]; #(SCLK_HALF_NS); sclk = 1; r[j] = miso; #(SCLK_HALF_NS); end
  endtask
  reg [63:0] wr_ts = 0;                                // the core's timestamp when the last write's chip select rose
  task automatic wr(input [7:0] ad, input [7:0] v);
    reg [7:0] r;
    begin
      wait (!spi_busy); spi_busy = 1;
      cs = 0; #20; xfer(8'h10, r); xfer(ad, r); xfer(v, r); #20; cs = 1; wr_ts = dut.ts; #200;
      spi_busy = 0;
    end
  endtask
  localparam integer WQ = 256;                         // register writes (and ops 13, 14) queued after the start
  reg [7:0] wq_a [0:WQ-1];
  integer wq_v [0:WQ-1];                               // a write's value, an addressed read's address
  integer wq_k [0:WQ-1];                               // stimulus kind: 1 write, 5 op 13, 6 op 14, 7 op E3, 8 an
                                                       // addressed read (a = op, v = address, n = words), 9 op 18
  integer wq_n [0:WQ-1];
  integer wq_h = 0, wq_t = 0;
  always begin
    wait (wq_h != wq_t);
    if (wq_k[wq_h % WQ] == 5) wave_read;
    else if (wq_k[wq_h % WQ] == 6) wave_force;
    else if (wq_k[wq_h % WQ] == 7) deep_status;
    else if (wq_k[wq_h % WQ] == 8) addr_read(wq_a[wq_h % WQ], wq_v[wq_h % WQ], wq_n[wq_h % WQ]);
    else if (wq_k[wq_h % WQ] == 9) deep_arm;
    else begin
      wr(wq_a[wq_h % WQ], 8'(wq_v[wq_h % WQ]));
      $fdisplay(fo, "r %0d %0d %0d", wr_ts, wq_a[wq_h % WQ], wq_v[wq_h % WQ]);
    end
    wq_h = wq_h + 1;
  end
  localparam integer WAVE_PAIRS = 1024;                // op 13: pairs after the seam (bus_pkg WAVE_AW)
  localparam integer ST_WTS_AT = 10, ST_WTS_END = 14;   // bus_pkg ST_I_WTS, 4 bytes
  task automatic wave_read;                            // op E0's time, then op 13: seam, then every pair
    reg [7:0] r, hi, lo; integer j; reg [31:0] wts;
    begin
      wait (!spi_busy); spi_busy = 1;
      cs = 0; #20; xfer(8'hE0, r);                     // E0 first: the newest sample's time (bus_pkg ST_I_WTS)
      for (j = 1; j < ST_WTS_END; j = j + 1) begin xfer(8'hFF, r); if (j >= ST_WTS_AT) wts = {wts[23:0], r}; end
      #20; cs = 1; #200; $fdisplay(fo, "wt %0d", wts);
      cs = 0; $fwrite(fo, "wv %0d", dut.ts); #20; xfer(8'h13, r); xfer(8'hFF, hi); xfer(8'hFF, lo); $fdisplay(fo, " %0d %0d", hi, lo);
      for (j = 0; j < WAVE_PAIRS; j = j + 1) begin xfer(8'hFF, hi); xfer(8'hFF, lo); $fdisplay(fo, "p %0d %0d", hi, lo); end
      $fflush(fo); #20; cs = 1; #200;
      spi_busy = 0;
    end
  endtask
  localparam integer ST3_LEN = 9;                      // can_pkg ST3_LEN
  task automatic deep_status;                          // op E3
    reg [7:0] r; integer j;
    begin
      wait (!spi_busy); spi_busy = 1;
      cs = 0; $fwrite(fo, "s3 %0d", dut.ts); #20; xfer(8'hE3, r);
      for (j = 1; j < ST3_LEN; j = j + 1) begin xfer(8'hFF, r); $fwrite(fo, " %0d", r); end
      $fdisplay(fo, ""); $fflush(fo); #20; cs = 1; #200;
      spi_busy = 0;
    end
  endtask
  task automatic addr_read(input [7:0] op, input integer ad, input integer n);   // ops 15-17: from address ad, n words
    reg [7:0] r, b1, b2, b3, hi, lo; integer j;
    begin
      wait (!spi_busy); spi_busy = 1;
      cs = 0; $fwrite(fo, "ra %0d %0d %0d %0d", op, ad, n, dut.ts); #20; xfer(op, r);
      xfer(8'(ad >> 8), b1); xfer(8'(ad), b2); xfer(8'hFF, b3); $fdisplay(fo, " %0d %0d %0d", b1, b2, b3);
      for (j = 0; j < n; j = j + 1) begin xfer(8'hFF, hi); xfer(8'hFF, lo); $fdisplay(fo, "rw %02h%02h", hi, lo); end
      $fflush(fo); #20; cs = 1; #200;
      spi_busy = 0;
    end
  endtask
  task automatic deep_arm;                             // op 18
    reg [7:0] r;
    begin
      wait (!spi_busy); spi_busy = 1;
      cs = 0; $fdisplay(fo, "arm %0d", dut.ts); #20; xfer(8'h18, r); #20; cs = 1; #200;
      spi_busy = 0;
    end
  endtask
  task automatic wave_force;                           // op 14
    reg [7:0] r;
    begin
      wait (!spi_busy); spi_busy = 1;
      cs = 0; $fdisplay(fo, "f %0d", dut.ts); #20; xfer(8'h14, r); #20; cs = 1; #200;
      spi_busy = 0;
    end
  endtask
  // The newest waveform sample's time (bus_pkg ST_I_WTS) after every stored sample, against the testbench's own count
  // of the core's clocks (its timestamp, the carry taken at once): at the low half's wrap a time made of the two
  // registered halves as they stand would be 65536 clocks low. First mismatch: an "error wts" line.
  longint nclk = 0;
  always @(posedge dut.clk) nclk <= nclk + 1;
  reg [31:0] wts_want = 0; reg wts_check = 0, wts_bad = 0;
  always @(negedge dut.clk) begin
    if (wts_check && !wts_bad && dut.wts !== wts_want) begin
      wts_bad = 1; $fdisplay(fo, "error wts %0d want %0d", dut.wts, wts_want);
    end
    wts_check = dut.wwe; wts_want = 32'(nclk);                // a sample stored at the next edge: its clock's time
  end
  integer ts_on_a = -1;                                // +ts_on_a=SH: converter A carries the core's timestamp >> SH (each
  always @(negedge dut.clk) if (ts_on_a >= 0) a = 8'(dut.ts >> ts_on_a);   // waveform sample names its own time)
  task automatic drain;                                // op 11: count, then that many words
    reg [7:0] r, hi, lo; integer n, m, k;
    begin
      wait (!spi_busy); spi_busy = 1;
      #((rnd() % 1000) * 0.017);              // random phase against the 125 MHz clock
      cs = 0; #20; xfer(8'h11, r); xfer(8'hFF, hi); xfer(8'hFF, lo); n = {hi, lo};
      if (n > FIFO_WORDS_MAX) begin
        $display("BENCH ERROR at %0.3f us: FIFO count %0d, more than the FIFO holds", $realtime / 1000.0, n);
        $fdisplay(fo, "error fifo_count %0d", n); n = 0;
      end
      m = (drain_max > 0 && n > drain_max) ? drain_max : n; last_n = n;
      $fdisplay(fo, "d %0d %0d", n, m);
      for (k = 0; k < m; k = k + 1) begin xfer(8'hFF, hi); xfer(8'hFF, lo); $fdisplay(fo, "w %02h%02h", hi, lo); end
      $fflush(fo);
      #20; cs = 1; #200;
      spi_busy = 0;
    end
  endtask
  localparam integer ID_LEN = 12;                      // op E2's reply (can_pkg ID_LEN; the bus core sends zeros past byte 8)
  task automatic ident;                               // op E2: identity, depth, check byte
    reg [7:0] r; integer j;
    begin
      cs = 0; #20; $fwrite(fo, "id");
      for (j = 0; j < ID_LEN; j = j + 1) begin xfer(j == 0 ? 8'hE2 : 8'hFF, r); $fwrite(fo, " %0d", r); end
      $fdisplay(fo, ""); #20; cs = 1; #200;
    end
  endtask
  // the core's clock edges, for "tclk": the last one and the period
  realtime t_pos = 0, t_per = 0;
  always @(posedge dut.clk) begin if (t_pos > 0) t_per = $realtime - t_pos; t_pos = $realtime; end
  integer start_phase_ps = -1;
  integer start_ts_bits = 0, start_ts_low = 0;          // +start_ts_bits=N +start_ts_low=V: the signal starts at the first
                                                        // core clock edge at which the timestamp's low N bits read V (read
                                                        // at the edge, before it counts), then start_phase_ps after it
  string stim, outf;
  integer fd, k, y, z, rc, running = 0, done = 0;
  longint x;                                           // a wait in ps: more than 32 bits from 2.1 ms on
  initial begin
    if (!$value$plusargs("stim=%s", stim) || !$value$plusargs("out=%s", outf)) begin $display("need +stim= +out="); $finish; end
    void'($value$plusargs("seed=%d", seed));
    rng = (seed == 0) ? 32'd1 : 32'(seed); seeded = 1'b1;
    void'($value$plusargs("drain_us=%d", drain_us));
    void'($value$plusargs("drain_jit_ns=%d", drain_jit_ns));
    void'($value$plusargs("drain_max=%d", drain_max));
    void'($value$plusargs("ts_on_a=%d", ts_on_a));
    void'($value$plusargs("start_phase_ps=%d", start_phase_ps));
    void'($value$plusargs("start_ts_bits=%d", start_ts_bits));
    void'($value$plusargs("start_ts_low=%d", start_ts_low));
    fd = $fopen(stim, "r"); fo = $fopen(outf, "w");
    #(LOCK_WAIT_NS);
    ident;
    while (!done) begin
      rc = $fscanf(fd, "%d %d %d %d\n", k, x, y, z);
      if (rc != 4) done = 1;
      else case (k)
        1, 5, 6, 7, 8, 9: if (!running && k == 1) wr(x[7:0], y[7:0]);
           else begin
             if (wq_t - wq_h >= WQ) begin $display("BENCH ERROR: register write queue full"); $fdisplay(fo, "error wq_full"); end
             wq_a[wq_t % WQ] = x[7:0]; wq_v[wq_t % WQ] = (k == 8) ? y : integer'(y[7:0]); wq_n[wq_t % WQ] = z; wq_k[wq_t % WQ] = k; wq_t = wq_t + 1;
           end
        2: begin
             // +start_phase_ps=N: the signal starts N ps after a core clock edge (a case that checks its edges to the
             // clock keeps them off the clock edges this way)
             if (start_ts_bits > 0) begin
               @(posedge dut.clk);
               while ((dut.ts & ((32'd1 << start_ts_bits) - 1)) != start_ts_low) @(posedge dut.clk);
               if (start_phase_ps >= 0) #(start_phase_ps / 1000.0);
             end else if (start_phase_ps >= 0) begin @(posedge dut.clk); #(start_phase_ps / 1000.0); end
             $fdisplay(fo, "ts0 %0d", dut.ts); running = 1;
             $fdisplay(fo, "tclk %0d %0d %0d %0d", {dut.ts_hi + dut.ts_cy, dut.ts_lo}, longint'($realtime * 1000.0), longint'(t_pos * 1000.0), longint'(t_per * 1000.0));
           end
        3: begin #(x / 1000.0); if (ts_on_a < 0) a = y[7:0]; b = z[7:0]; end
        4: begin #(x / 1000.0); if (running) done = 1; end   // before the start: a wait; after it: the end
      endcase
    end
    wait (wq_h == wq_t);
    running = 0;
    drain; drain;
    for (k = 0; last_n > 0 && k < FIFO_WORDS_MAX; k = k + 1) drain;   // +drain_max: until a read finds it empty
    if (last_n > 0) begin $display("BENCH ERROR: the FIFO count did not reach 0"); $fdisplay(fo, "error fifo_not_empty %0d", last_n); end
    $fdisplay(fo, "end"); $fclose(fo); $finish;
  end
  integer progress_ms = 0;                             // +progress=N: a line every N ms of simulated time
  initial if ($value$plusargs("progress=%d", progress_ms) && progress_ms > 0)
    forever begin #(progress_ms * 1000000.0); $display("t = %0.0f ms", $realtime / 1.0e6); $fflush(); end
  always begin                                         // reads while the signal runs
    wait (seeded);
    #((drain_us > 0 ? drain_us : DRAIN_US) * 1000 + (rnd() % drain_jit_ns));
    if (running && drain_us > 0) drain;
  end
endmodule
