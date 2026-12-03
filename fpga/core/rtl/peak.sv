// The word the record memory stores in this cycle, for both kinds of record (core_pkg ACQ_PEAK).
//   normal:  one word per point, {B, A} of the tick: cha_s / chb_s, in the tick's cycle (as every core before D9);
//   peak:    two words per point: {B min, A min} in the tick's cycle, {B max, A max} in the cycle after ("sec").
//            The ticks of a peak timebase are at least core_pkg PEAK_MIN_DIV cycles apart, so the max word's
//            cycle never holds the next tick.
// Which samples a peak point holds: those live_peak takes (va / vb: every converter sample, none while the
// converter clocks change over), from the cycle of the tick before (or the cycle after a restart, if later: "cut")
// up to the cycle before its own tick, in cha_q / chb_q. In cha_s / chb_s, which the normal record stores, that is
// one cycle later: from the cycle after the tick before up to the tick, so the point ends with the sample a normal
// record would store at that tick. Every sample after a restart is in exactly one point; the samples of a point
// cut by a restart are in none (the record is what was stored after the restart). So the first point after a
// restart spans less or more than the others: a re-arm cuts it short; after a settings write the timebase starts
// over and ticks first about 8 cycles after it, so that point holds about 7 samples whatever the divider. A point
// without a sample reads min > max (LIVE_EMPTY_MIN / LIVE_EMPTY_MAX). The trigger (trigger.sv) looks at the same samples, with the same cut.
// The cut is the restart one cycle late, a flop: so the restart's own logic is not in front of the extremes.
// A restart in the cycle of a min word drops its max word, so the words after a restart begin with a whole point
// (capture.sv puts the write pointer on an even address there).
`default_nettype none
module peak (
  input  wire        clk,
  input  wire        rst,          // PLL not locked: no sample counts
  input  wire        restart,
  input  wire        tick,         // a point is due (timebase)
  input  wire        held,         // a record is held: nothing is stored
  input  wire        peak,         // peak-detect records (peak_on: changes only with a restart)
  input  wire [7:0]  cha_q,        // the pair as adc_front gives it to the trigger
  input  wire [7:0]  chb_q,
  input  wire        va,
  input  wire        vb,
  input  wire [7:0]  cha_s,        // ... and one cycle later, as a normal record stores it
  input  wire [7:0]  chb_s,
  output logic       cut,          // there was a restart in the cycle before: the point in progress starts over
  output logic       sec,          // this cycle stores the max word of the point ticked in the cycle before
  output wire        wlast,        // the word stored in this cycle ends its point
  output wire [15:0] wd            // the word stored in this cycle
);
  wire  [7:0] mn_a, mx_a, mn_b, mx_b;                 // the extremes of the point so far
  logic [15:0] hi = {core_pkg::LIVE_EMPTY_MAX, core_pkg::LIVE_EMPTY_MAX};   // the point's max word, for its cycle
  live_peak u_pt (.clk(clk), .rst(rst), .take(tick || cut), .cha_q(cha_q), .chb_q(chb_q), .va(va), .vb(vb),
                  .mn_a(mn_a), .mx_a(mx_a), .mn_b(mn_b), .mx_b(mx_b));
  initial begin sec = 1'b0; cut = 1'b0; end
  always_ff @(posedge clk) begin
    cut <= restart;
    sec <= tick && !held && peak && !restart;
    if (tick) hi <= {mx_b, mx_a};
  end
  assign wlast = sec || !peak;
  assign wd    = sec ? hi : (peak ? {mn_b, mn_a} : {chb_s, cha_s});
endmodule
`default_nettype wire
