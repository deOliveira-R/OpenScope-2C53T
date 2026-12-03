// Trigger: the source converter crossing the level.
//   either direction: the comparison "sample >= level" changed between two samples;
//   rising only:  the first sample >= level after one < level - H  (H = hysteresis);
//   falling only: the first sample <  level after one >= level + H.
// Without the hysteresis, noise on a slow edge fires the trigger on the wrong slope.
// The comparisons are registered in the cycle the pair moves from *_q to *_s, so "ge" belongs to the sample the
// memory is about to store (cha_s / chb_s).
//
// Which samples. Normal records: the stored ones (one per tick), so a crossing is a crossing of the record.
// Peak-detect records: every converter sample (va / vb, the samples the points' extremes take: peak.sv), and a
// point holds the crossing when the crossing sample is one of its samples. A glitch narrower than a point, which
// the point's min or max shows, triggers like any other crossing, and a crossing is in one point only. In both
// cases the trigger looks at nothing while a record is held.
//   fire: the point stored in this cycle (its only word, or the min word of a peak point) holds the crossing.
//   A peak point's samples are those cha_s / chb_s hold in the cycles after the tick before it, up to and with
//   its own tick: "seen" gathers the crossings of the cycles before its tick, the tick's own sample is "hit".
`default_nettype none
module trigger (
  input  wire        clk,
  input  wire        tick,         // a point is due (timebase)
  input  wire        held,         // a record is held: nothing is stored or looked at
  input  wire        cut,          // the point in progress starts over (peak.sv: a restart in the cycle before)
  input  wire        peak,         // peak-detect records: every converter sample is looked at
  input  wire        va,           // cha_q holds a sample of A not offered before (adc_front)
  input  wire        vb,
  input  wire [7:0]  cha_q,
  input  wire [7:0]  chb_q,
  input  wire        src,          // 0 = converter A, 1 = B
  input  wire [7:0]  lvl,
  input  wire [3:0]  hys,
  input  wire [1:0]  edge_mode,
  output wire        fire          // the point stored now holds the trigger crossing
);
  wire  [7:0] ts = src ? chb_q : cha_q;
  logic [8:0] lvl_lo = 9'h080, lvl_hi = 9'h080;        // level -/+ hysteresis; bit 8 set = outside 0..255
  logic ge = 1'b0, gl = 1'b0, gh = 1'b0, prev_ge = 1'b0;
  logic arm_r = 1'b0, arm_f = 1'b0;
  // vs: ge belongs to a sample the trigger looks at outside a hold: every one in a normal record (the capture takes
  // fire only with a tick), a converter sample (va / vb, one cycle on) in a peak record. A flop, so it adds no logic
  // in front of fire; it follows peak one cycle late, a cycle the cut after the restart drops anyway.
  logic vs = 1'b1;
  logic seen = 1'b0;                                   // peak: a crossing among this point's samples so far
  wire  look = (peak ? vs : tick) && !held;            // ge's sample moves the trigger's state
  // A crossing at ge's sample, if the trigger looks at it. Not gated by held or tick, so the capture's state is not
  // in front of its own input: the capture takes fire only with a tick it stores, and the cut after a restart
  // clears "seen".
  wire  hit  = vs && (edge_mode[1] ? (edge_mode[0] ? (arm_f && !ge) : (arm_r && ge)) : (prev_ge != ge));
  always_ff @(posedge clk) begin
    ge <= (ts >= lvl);
    gl <= lvl_lo[8] || (ts >= lvl_lo[7:0]);            // "not below level - H"
    gh <= !lvl_hi[8] && (ts >= lvl_hi[7:0]);           // "at or above level + H"
    vs <= !peak || (src ? vb : va);
    lvl_lo <= {1'b0, lvl} - {5'b0, hys};
    lvl_hi <= {1'b0, lvl} + {5'b0, hys};
    if (look) begin
      prev_ge <= ge;
      // armed for a rising trigger once the signal has been below level - H; the first sample at or above the
      // level then fires and disarms. Mirror image for falling.
      if (ge) arm_r <= 1'b0; else if (!gl) arm_r <= 1'b1;
      if (!ge) arm_f <= 1'b0; else if (gh) arm_f <= 1'b1;
    end
    // a tick ends the point (its own sample is "hit" in that cycle). A normal record has only the tick's sample:
    // nothing is gathered.
    seen <= (tick || cut || !peak) ? 1'b0 : (seen || hit);
  end
  assign fire = seen || hit;
endmodule
`default_nettype wire
