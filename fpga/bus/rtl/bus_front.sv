// Threshold front end of one converter: code -> logic level.
//   hysteresis: the level goes 1 at a code >= th_hi and 0 at a code < th_lo (th_lo <= th_hi);
//   glitch filter: a new level is taken only when the comparator has shown it for glitch + 1 clocks in a row;
//   inv: the level is inverted after that (CAN-H against ground: dominant = high voltage = logic 0).
// Every comparison is registered; the output is three clocks after the code.
`default_nettype none
module bus_front (
  input  wire       clk,
  input  wire [7:0] code,
  input  wire [7:0] th_hi,
  input  wire [7:0] th_lo,
  input  wire [3:0] glitch,
  input  wire       inv,
  output logic      lvl
);
  logic ge_hi = 1'b0, lt_lo = 1'b0, cmp = 1'b1, filt = 1'b1;
  logic [3:0] run = 4'd0;
  initial lvl = 1'b1;
  always_ff @(posedge clk) begin
    ge_hi <= (code >= th_hi);
    lt_lo <= (code < th_lo);
    if (ge_hi) cmp <= 1'b1; else if (lt_lo) cmp <= 1'b0;
    if (cmp == filt) run <= 4'd0;
    else if (run == glitch) begin filt <= cmp; run <= 4'd0; end
    else run <= run + 4'd1;
    lvl <= filt ^ inv;
  end
endmodule
`default_nettype wire
