// Roll extremes (op 03, CAP_RPEAK): the running minimum and maximum of every sample of each converter since the
// last op 03. (peak.sv uses a second one, taken at every point, for the points of a peak-detect record.) In roll mode the firmware polls op 03 once per roll step (a few ms to 800 ms) and gets one sample
// per converter from bytes 2 and 4; anything faster than the step would alias. These extremes cover every
// sample in between, so the trace shows the envelope instead.
//
// Which samples. A sample is the value in cha_q (chb_q) in a cycle where va (vb) is high: every cycle while the
// converters run at 125 MHz, whatever the timebase (the timebase only decides what the record keeps), and at
// 50 MS/s only the cycles in which adc_front takes that converter's new value (the other cycles may hold an
// output in mid-change), and none for M50_SWITCH_CYCLES after the converter clocks change between the two (the
// old clock's outputs are still on their way in). Nothing here depends on the capture: a held record, a restart
// or a record read changes nothing. In reset (PLL not locked) no sample counts.
//
// Which interval. "take" is high for one cycle per op 03 (cmd_sync). With T(k) the cycle of the k-th take, the
// k-th op 03 returns the samples of cycles T(k-1) .. T(k) - 1 and the next interval begins with the sample of
// cycle T(k): cmd_sync copies mn_*/mx_* (the extremes of the cycles before this one) in the take cycle, and
// in that same cycle they restart from this cycle's sample. Every sample lies in exactly one interval. The
// first interval begins when the core leaves reset; a reset (PLL lock lost) drops the interval in progress, and an
// op 03 that arrives in one, or whose interval lay wholly in one, reads LIVE_EMPTY_MIN / LIVE_EMPTY_MAX (min > max).
`default_nettype none
module live_peak (
  input  wire        clk,
  input  wire        rst,          // PLL not locked: no sample counts, the interval starts empty
  input  wire        take,         // an op 03 arrived: this cycle's sample starts the next interval
  input  wire  [7:0] cha_q,        // the pair as adc_front gives it to the trigger
  input  wire  [7:0] chb_q,
  input  wire        va,           // cha_q holds a sample of A not offered before
  input  wire        vb,
  output logic [7:0] mn_a,         // the extremes of the samples since the last take, this cycle's not yet in
  output logic [7:0] mx_a,
  output logic [7:0] mn_b,
  output logic [7:0] mx_b
);
  // A new interval starts from the sample of its first cycle, or empty when that cycle has none. The compare
  // works on the running value in parallel with the restart, so "take" is not in front of the comparator.
  function automatic logic [7:0] next_min(input logic [7:0] run, input logic [7:0] s, input logic v, input logic fresh);
    if (fresh) next_min = v ? s : core_pkg::LIVE_EMPTY_MIN;
    else       next_min = (v && s < run) ? s : run;
  endfunction
  function automatic logic [7:0] next_max(input logic [7:0] run, input logic [7:0] s, input logic v, input logic fresh);
    if (fresh) next_max = v ? s : core_pkg::LIVE_EMPTY_MAX;
    else       next_max = (v && s > run) ? s : run;
  endfunction
  wire fresh = take || rst;
  wire sa = va && !rst, sb = vb && !rst;
  initial begin
    mn_a = core_pkg::LIVE_EMPTY_MIN; mx_a = core_pkg::LIVE_EMPTY_MAX;
    mn_b = core_pkg::LIVE_EMPTY_MIN; mx_b = core_pkg::LIVE_EMPTY_MAX;
  end
  always_ff @(posedge clk) begin
    mn_a <= next_min(mn_a, cha_q, sa, fresh); mx_a <= next_max(mx_a, cha_q, sa, fresh);
    mn_b <= next_min(mn_b, chb_q, sb, fresh); mx_b <= next_max(mx_b, chb_q, sb, fresh);
  end
endmodule
`default_nettype wire
