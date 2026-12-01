// The level log of the CAN core (can_pkg, "Level log"): one 16-bit entry per level change of either of two lines, with
// the clocks since the entry before, in a ring of 1024 entries (a block RAM), so a whole frame's edges are kept to
// the clock in a few hundred words. Held some entries after the capture's trigger, until a restart; off (nothing
// written, no trigger taken) while no line is on (REG_LOG_CFG, or EN_WAVE off).
// Every decision is registered: a change is seen two clocks after the level (stage 1 the levels, stage 2 the compare),
// the entry is written the clock after (we/wa/wd registered: the block RAM's write port is a long way off).
`default_nettype none
module lvl_log #(
  parameter int AW = can_pkg::MEM_AW,
  parameter int DW = can_pkg::LOG_DT_W
) (
  input  wire          clk,
  input  wire  [1:0]   lv,          // {line A, line B}
  input  wire  [1:0]   on,          // REG_LOG_CFG LOG_ON_A/B (and EN_WAVE): a line off reads 0; neither: off
  input  wire          restart,     // entry 0 (the levels, DT 0); RUN
  input  wire          fire,        // the trigger was taken: POST (n entries more), then HELD
  input  wire          hold,        // op 14 held the capture: HELD now
  input  wire  [AW-1:0] post_n,     // entries after the trigger
  input  wire  [bus_pkg::TS_W-1:0] ts,   // the timestamp (both halves of the same clock)
  output logic         we,
  output logic [AW-1:0] wa,
  output logic [15:0]  wd,
  output can_pkg::log_state_e st,
  output logic [bus_pkg::TS_W-1:0] t_last,   // the timestamp of the clock the newest entry was written
  output logic [AW-1:0] wp,         // the next entry
  output logic         wrapped      // the ring has gone round since the restart
);
  localparam logic [DW-1:0] DT_MAX = DW'(can_pkg::LOG_DT_MAX);
  logic [1:0]    lv_r = 2'b00, lv_q = 2'b00, lv_new = 2'b00;
  logic          chg = 1'b0, sat = 1'b0, any_on = 1'b0, rst_r = 1'b0, fire_r = 1'b0, hold_r = 1'b0;
  logic [DW-1:0] dt = '0;
  logic [AW:0]   pcnt = '1;        // POST: entries still to write, counting down until its top bit sets
  initial begin we = 1'b0; wa = '0; wd = 16'd0; st = can_pkg::LS_OFF; t_last = '0; wp = '0; wrapped = 1'b0; end
  // an entry this clock: a change, or the run at its longest (RUN, or POST with entries left); entry 0 at a restart
  wire may   = (st == can_pkg::LS_RUN) || (st == can_pkg::LS_POST && !pcnt[AW]);
  wire entry = may && (chg || sat);
  always_ff @(posedge clk) begin
    we <= rst_r ? any_on : entry; wa <= rst_r ? '0 : wp; wd <= {lv_new, rst_r ? DW'(0) : dt};
  end
  always_ff @(posedge clk) begin
    lv_r <= lv & on; lv_q <= lv_r; lv_new <= lv_r;
    chg <= (lv_r != lv_q);
    any_on <= (on != 2'b00);
    rst_r <= restart; fire_r <= fire; hold_r <= hold;
    if (rst_r) begin                                   // entry 0: the levels at the restart, DT 0
      if (any_on) st <= can_pkg::LS_RUN; else st <= can_pkg::LS_OFF;
      pcnt <= '1;
      if (any_on) begin wp <= AW'(1); t_last <= ts; end
      else wp <= '0;
      wrapped <= 1'b0; dt <= DW'(1); sat <= 1'b0;      // (a change on this clock is the next entry, DT 1)
    end else begin
      if (entry) begin
        wp <= wp + 1'b1; t_last <= ts; dt <= DW'(1);
        if (wp == '1) wrapped <= 1'b1;
        if (st == can_pkg::LS_POST) pcnt <= (sat && !chg) ? '1 : pcnt - 1'b1;   // a saturation entry: the bus went quiet
      end else if (dt != DT_MAX) dt <= dt + 1'b1;
      sat <= !entry && (dt == DT_MAX - 1'b1);         // the next clock's dt is DT_MAX: a saturation entry then
      if (!any_on) st <= can_pkg::LS_OFF;              // EN_WAVE off: the log idles (turning it on restarts)
      else if (hold_r && st != can_pkg::LS_OFF) st <= can_pkg::LS_HELD;
      else if (fire_r && st == can_pkg::LS_RUN) begin st <= can_pkg::LS_POST; pcnt <= {1'b0, post_n} - 1'b1; end
      else if (st == can_pkg::LS_POST && pcnt[AW]) st <= can_pkg::LS_HELD;
    end
  end
endmodule
`default_nettype wire
