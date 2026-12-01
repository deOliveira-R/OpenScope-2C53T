// The record writer: takes the records the decoders hold and writes them into the FIFO memory, one 16-bit word per
// clock. Word 0 = {type, number of words, overrun, flags}, words 1-2 = the record's timestamp (LOW half first),
// then the payload.
// A decoder keeps its outputs still from its event until its next one (at least a few bit times), far longer than
// the at most REC_WORDS_MAX clocks a record takes here; a second event while the first still waits sets the overrun
// flag of the record that goes out. When the FIFO has no room for a whole record, the record is dropped and counted;
// a REC_LOST record with that count goes out before anything else once the FIFO holds fewer than LOST_RESUME words
// (hysteresis: resuming at room for one record, under sustained overload, filled the FIFO with REC_LOST records, one
// per freed slot, and kept no data; now each gap gets one REC_LOST, then a run of records).
// Source 0 has the highest priority. Source N_SRC is the writer's own REC_LOST.
// One source (RAM_SRC, CAN) keeps its timestamp and its long payload in a record memory of its own (a BSRAM,
// RAM_* words in bus_pkg): its words 1-2 and from RAM_PAY_FIRST on are read from there, one clock ahead.
// Timestamps: RAM_SRC brings its own (CAN: the SOF edge); every other record gets the time its word 1 is
// written, at most (records waiting before it) x REC_WORDS_MAX clocks after its event (UART: the end of the stop
// bit; I2C and SPI: the last bit of the byte). The timestamp's high half follows its low half one clock late (see
// top.sv), so word 2, written one clock after word 1, belongs to the same instant.
// The pending source with the highest priority is chosen from the registered pending set (pick, one clock old);
// after a take the next clock does not take again (cool), as pick still names the source just taken; that clock
// writes the record taken (its source, length and overrun flag held from the take) or, with no room, drops and
// counts it: the room decision is off the take path.
// The word goes out through two registered stages: header, timestamp and payload candidates, then the one idx names.
`default_nettype none
module rec_wr #(
  parameter int N_SRC = 7,
  parameter int AW = 10,                               // FIFO address bits (words)
  parameter int RAM_SRC = 0,
  parameter int RAM_PAY_FIRST = 6                      // first record word read from RAM_SRC's memory after the timestamp
) (
  input  wire                                  clk,
  input  wire  [N_SRC-1:0]                     ev,
  input  wire  [N_SRC*4-1:0]                   typ,
  input  wire  [N_SRC*4-1:0]                   len,
  input  wire  [N_SRC*7-1:0]                   flags,
  input  wire  [N_SRC*bus_pkg::REC_PAY_MAX*16-1:0] pay,
  input  wire  [bus_pkg::TS_W-1:0]             ts_now,
  input  wire  [AW:0]                          rp,   // read pointer, from the SCLK side (still while it is used)
  output logic [3:0]                           ram_ra, // RAM_SRC's record memory: address (its data one clock later)
  input  wire  [15:0]                          ram_rd,
  output wire  [3:0]                           ram_idx, // the record word whose memory word ram_rd must hold now (the
                                                        // address's word, a clock later: a record memory in registers
                                                        // is read through a mux on it, top.sv)
  output logic                                 we,
  output wire  [AW-1:0]                        wa,
  output logic [15:0]                          wd,
  output logic [AW:0]                          wp,   // the next word to write (wa); counts the words written
  output logic                                 rec_ev     // a record has been written (one cycle)
);
  localparam int SW = $clog2(N_SRC + 1);
  localparam int WI = 4;                               // word index bits (REC_WORDS_MAX <= 16)
  localparam int FIT_MAX = (1 << AW) - bus_pkg::REC_WORDS_MAX - bus_pkg::FIT_LAG;   // used words that leave room for any record
  localparam int LOST_RESUME = (1 << AW) >> bus_pkg::LOST_RESUME_SH;               // losing ends below this many used words
  localparam int TSH = bus_pkg::TS_W / 2;
  localparam int PM = bus_pkg::REC_PAY_MAX;
  logic [N_SRC-1:0] pend = '0, ovr = '0;
  logic [AW:0]  used = '0;
  logic         fits = 1'b0, room = 1'b0, busy = 1'b0, ovr_q = 1'b0, any_r = 1'b0, cool = 1'b0;
  logic [SW-1:0] sel = '0, pick_r = '0;
  logic [WI-1:0] idx = '0, last_q = '0;               // last_q: index of the record's last word
  logic [4*N_SRC-1:0] last_s = '0;                     // every source's last index (its length is still while it waits)
  logic [15:0]  lost_n = 16'd0;
  logic         lost_any = 1'b0;                     // lost_n != 0 (a flag of its own: off the take path)
  logic         lost_sat = 1'b0;                     // lost_n is at its maximum, one clock late: it cannot count on two
                                                     // clocks in a row (a take is followed by cool)
  logic [SW-1:0] t_sel = '0;                         // the source taken, its last word index and overrun flag
  logic [WI-1:0] t_last = '0;
  logic         t_ovr = 1'b0;
  logic         at_last = 1'b0;                      // idx == last_q, one clock early (idx steps by one while busy)
  assign wa = wp[AW-1:0];
  initial begin we = 1'b0; wd = 16'd0; wp = '0; rec_ev = 1'b0; end

  // the word at (sel, idx): header, timestamp, or payload
  wire lost_sel = (sel == SW'(N_SRC));
  logic [15:0] w_hdr, w_ts_lo, w_ts_hi, w_pay;
  logic [15:0] q_hdr = '0, q_lo = '0, q_hi = '0, q_pay = '0;   // stage 1
  logic [WI-1:0] idx_d = '0;
  logic        busy_d = 1'b0, from_ram = 1'b0;
  assign ram_idx = idx_d;
  // record word -> RAM_SRC memory word: 1, 2 -> the timestamp; RAM_PAY_FIRST.. -> the data
  always_comb ram_ra = (idx < 4'(bus_pkg::REC_HDR_W)) ? 4'(idx - 1 + bus_pkg::CAN_RAM_TS)
                                                     : 4'(idx - RAM_PAY_FIRST + bus_pkg::CAN_RAM_DATA);
  always_comb begin
    w_hdr = {bus_pkg::REC_LOST, bus_pkg::LEN_LOST, 8'd0};
    w_ts_lo = ts_now[0 +: TSH]; w_ts_hi = ts_now[TSH +: TSH];
    w_pay = lost_sel && idx == 4'(bus_pkg::REC_HDR_W) ? lost_n : 16'd0;
    for (int s = 0; s < N_SRC; s++) if (sel == SW'(s)) begin
      w_hdr = {typ[4*s +: 4], len[4*s +: 4], ovr_q, flags[7*s +: 7]};
      for (int k = 0; k < PM; k++) if (idx == 4'(bus_pkg::REC_HDR_W + k)) w_pay = pay[16*(PM*s + k) +: 16];
    end
  end

  // take (or drop) the chosen source now? While records are being lost, every pending one is dropped and counted
  // until there is room again; then the REC_LOST record goes out before anything else.
  wire take = !busy && any_r && !cool && !(lost_any && room);
  logic [N_SRC-1:0] clr;
  always_comb begin
    clr = '0;
    if (take) clr[pick_r] = 1'b1;
  end
  logic [SW-1:0] pick_n;
  always_comb begin
    pick_n = '0;
    for (int s = N_SRC - 1; s >= 0; s--) if (pend[s]) pick_n = SW'(s);
  end

  always_ff @(posedge clk) begin
    for (int s = 0; s < N_SRC; s++) last_s[4*s +: 4] <= len[4*s +: 4] - 1'b1;
    used <= wp - rp;
    fits <= (used <= (AW+1)'(FIT_MAX));
    room <= (used < (AW+1)'(LOST_RESUME));                // a power of two: the top bits only
    pend <= (pend & ~clr) | ev; pick_r <= pick_n; any_r <= (pend != '0); cool <= take;
    ovr  <= (ovr & ~clr) | (ev & pend & ~clr);
    if (we) wp <= wp + 1'b1;
    q_hdr <= w_hdr; q_lo <= w_ts_lo; q_hi <= w_ts_hi; q_pay <= w_pay; idx_d <= idx; busy_d <= busy;
    from_ram <= (sel == SW'(RAM_SRC)) && (idx == 4'd1 || idx == 4'd2 || idx >= 4'(RAM_PAY_FIRST));
    if (from_ram) wd <= ram_rd;
    else case (idx_d)
      4'd0: wd <= q_hdr;
      4'd1: wd <= q_lo;
      4'd2: wd <= q_hi;
      default: wd <= q_pay;
    endcase
    we <= busy_d; rec_ev <= 1'b0;
    lost_sat <= (lost_n == '1);
    at_last <= busy && (idx + 1'b1 == last_q);         // a record is at least REC_HDR_W words: never at its first
    if (take) begin t_sel <= pick_r; t_last <= last_s[4*pick_r +: 4]; t_ovr <= ovr[pick_r]; end
    if (busy) begin
      idx <= idx + 1'b1;
      if (at_last) begin
        busy <= 1'b0; rec_ev <= 1'b1;
        if (lost_sel) begin lost_n <= 16'd0; lost_any <= 1'b0; lost_sat <= 1'b0; end   // REC_LOST has gone out
      end
    end else if (cool) begin                            // the record taken last clock: written, or dropped and counted
      if (fits && !lost_any) begin busy <= 1'b1; sel <= t_sel; idx <= '0; last_q <= t_last; ovr_q <= t_ovr; end
      else begin if (!lost_sat) lost_n <= lost_n + 16'd1; lost_any <= 1'b1; end   // (stops at 65535)
    end else if (lost_any && room) begin                // room again: the REC_LOST record first
      busy <= 1'b1; sel <= SW'(N_SRC); idx <= '0; last_q <= bus_pkg::LEN_LOST - 1'b1; ovr_q <= 1'b0;
    end
  end
endmodule
`default_nettype wire
