// K-line wake-up patterns (ISO 9141-2 / ISO 14230-2), timing only. Measures each low pulse that lasts at
// least KL_WMIN wake ticks (1.049 ms, see bus_pkg) and the high time after it, and classes the pair (windows in
// bus_pkg, in wake ticks). The bytes themselves are UART A's (same converter, the K-line bit time in its register):
//   fast init:   low in KL_FI_L and high in KL_FI_H  (TiniL = 25 ms, Twup - TiniL = 25 ms);
//   5-baud init: low in KL_FB (the start bit of the address byte at 5 baud, 200 ms).
// The high time ends at the next falling edge, or when it passes both windows' maxima. The counters stop at their
// maximum (255 ticks).
// 5-baud address byte (ISO 9141-2): after a start bit in KL_FB the detector reads the byte at that bit's measured
// length (5 baud +/- 5 %, so the tester's own rate): each bit at its middle (half a bit after the start bit's end,
// then a bit apart, in wake ticks), LSB first, then the stop bit. The lows inside the byte are its bits, not
// wake-ups. The record goes out after the stop bit: t_high carries the address, five is set, fe if the stop bit was
// low; a low running then is not measured.
`default_nettype none
module kline_wake (
  input  wire        clk,
  input  wire        en_in,        // decoder enable (registered here, next to its loads)
  input  wire        sen_in,       // sample tick (registered here as well)
  input  wire        rx,
  input  wire        wt,           // wake tick
  output logic       ev,
  output logic [bus_pkg::KL_T_W-1:0] t_low,
  output logic [bus_pkg::KL_T_W-1:0] t_high,     // the high time; with five: the address byte
  output logic       fast,
  output logic       five,
  output logic       fe            // five: the address byte's stop bit was low
);
  (* keep *) logic en = 1'b0;                         // local copies: kept apart from the other decoders'
  (* keep *) logic sen = 1'b0;
  always_ff @(posedge clk) begin en <= en_in; sen <= sen_in; end
  localparam int W = bus_pkg::KL_T_W;
  logic [W-1:0] lc = '0, hc = '0;
  logic rx_d = 1'b1, meas_h = 1'b0, fin = 1'b0;
  // The counters go up by one from 0, so "count >= X" is "count has been X": every window edge is an equality with a
  // constant that sets a flag (no comparator), cleared when its counter restarts.
  logic l_wmin = 1'b0, l_fi_min = 1'b0, l_fi_over = 1'b0, l_fb_min = 1'b0, l_fb_over = 1'b0;   // low time
  logic h_fi_min = 1'b0, h_fi_over = 1'b0, h_fb_over = 1'b0;                                  // high time
  logic fl_ok = 1'b0;                                                                         // of the low just ended
  // The address byte's sampler (its own block below): started by a_go, ends with a_end. Its decisions are registered
  // one clock ahead (asc_z, abi8, abt_m1): they act only at wake ticks, 2^KL_TICK_SH clocks apart. Its registers are
  // written in that block alone: a register written from two blocks simulates as meant, but synthesis makes two
  // flip-flops on one net and drops what hangs on it (build.sh refuses Yosys's warning of it).
  logic adr = 1'b0;                                    // reading a 5-baud address byte
  logic a_go = 1'b0, a_end = 1'b0, a_fe = 1'b0;        // start (abt holds the start bit's time); the stop bit, low?
  logic [W-1:0] abt = '0, abt_m1 = '0, asc = '0;       // its bit time; that - 1; wake ticks to the next sample
  logic asc_z = 1'b0, abi8 = 1'b0;                     // asc == 0; abi == 8
  logic [3:0] abi = 4'd0;                              // bits read (8: the stop bit is next)
  logic [7:0] ash = 8'd0;                              // the byte, LSB first (shifted in from the top)
  always_ff @(posedge clk) begin
    a_end <= 1'b0; asc_z <= (asc == '0); abi8 <= (abi == 4'd8); abt_m1 <= abt - 1'b1;
    if (!en) adr <= 1'b0;
    else if (a_go) begin adr <= 1'b1; asc <= abt >> 1; abi <= 4'd0; end   // the first sample half a bit on
    else if (wt && adr) begin
      if (!asc_z) asc <= asc - 1'b1;
      else if (!abi8) begin ash <= {rx_d, ash[7:1]}; abi <= abi + 1'b1; asc <= abt_m1; end
      else begin adr <= 1'b0; a_end <= 1'b1; a_fe <= !rx_d; end
    end
  end
  initial begin ev = 1'b0; t_low = '0; t_high = '0; fast = 1'b0; five = 1'b0; fe = 1'b0; end
  always_ff @(posedge clk) begin
    ev <= 1'b0; fin <= 1'b0; a_go <= 1'b0;
    if (lc == W'(bus_pkg::KL_WMIN))         l_wmin <= 1'b1;
    if (lc == W'(bus_pkg::KL_FI_L_MIN))     l_fi_min <= 1'b1;
    if (lc == W'(bus_pkg::KL_FI_L_MAX + 1)) l_fi_over <= 1'b1;
    if (lc == W'(bus_pkg::KL_FB_MIN))       l_fb_min <= 1'b1;
    if (lc == W'(bus_pkg::KL_FB_MAX + 1))   l_fb_over <= 1'b1;
    if (hc == W'(bus_pkg::KL_FI_H_MIN))     h_fi_min <= 1'b1;
    if (hc == W'(bus_pkg::KL_FI_H_MAX + 1)) h_fi_over <= 1'b1;
    if (hc == W'(bus_pkg::KL_FB_MAX + 1))   h_fb_over <= 1'b1;
    if (sen) rx_d <= rx;                               // followed while off too: no edge from a stale level
    if (!en) begin                                     // a low that began before the decoder came on is not measured:
      meas_h <= 1'b0; lc <= '1; hc <= '0;              // lc stays saturated (no window flag sets) until a falling edge
      {l_wmin, l_fi_min, l_fi_over, l_fb_min, l_fb_over} <= '0;
    end else begin
      if (wt) begin                                    // an edge in the same clock (below) wins over the tick
        if (!rx_d && lc != '1) lc <= lc + 1'b1;
        if (rx_d && meas_h && hc != '1) hc <= hc + 1'b1;
      end
      if (sen && !adr) begin
        if (rx_d && !rx) begin                         // falling edge: a low starts
          if (meas_h) fin <= 1'b1;
          lc <= '0; {l_wmin, l_fi_min, l_fi_over, l_fb_min, l_fb_over} <= '0;
        end else if (!rx_d && rx) begin                // rising edge: a low ends
          if (l_wmin && l_fb_min && !l_fb_over) begin  // a 5-baud start bit: read the address byte
            a_go <= 1'b1; t_low <= lc; abt <= lc;
          end else if (l_wmin) begin
            meas_h <= 1'b1; t_low <= lc; hc <= '0; {h_fi_min, h_fi_over, h_fb_over} <= '0;
            fl_ok <= l_fi_min && !l_fi_over;
          end
        end
      end
      if (meas_h && h_fi_over && h_fb_over) fin <= 1'b1;
      if (fin && meas_h) begin
        meas_h <= 1'b0; ev <= 1'b1; t_high <= hc; fast <= fl_ok && h_fi_min && !h_fi_over; five <= 1'b0; fe <= 1'b0;
      end
      if (a_end) begin                                 // the stop bit read: the record
        ev <= 1'b1; t_high <= ash; fast <= 1'b0; five <= 1'b1; fe <= a_fe;
        lc <= '1; {l_wmin, l_fi_min, l_fi_over, l_fb_min, l_fb_over} <= '0;
      end
    end
  end
endmodule
`default_nettype wire
