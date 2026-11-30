// A tick every 2^sh clocks, taken from the free-running timestamp: bit sh - 1 of it falling (sh = 0: every clock).
// Cheaper than a divider of its own; the rates are powers of two. The chosen bit is registered before its edge is
// found, so the tick comes two clocks after the edge (a fixed delay).
`default_nettype none
module ts_tick #(parameter int W = 16) (
  input  wire                   clk,
  input  wire  [W-1:0]          ts,
  input  wire  [$clog2(W+1)-1:0] sh,
  output logic                  tick
);
  logic b = 1'b0, b_d = 1'b0, every = 1'b0;
  initial tick = 1'b0;
  always_ff @(posedge clk) begin
    b     <= (sh == '0) ? 1'b0 : ts[sh - 1'b1];
    every <= (sh == '0);
    b_d   <= b;
    tick  <= every || (b_d && !b);
  end
endmodule
`default_nettype wire
