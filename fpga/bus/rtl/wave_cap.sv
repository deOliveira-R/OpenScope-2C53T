// The waveform: a ring of 1024 pairs of both converters, written at the waveform tick until a decoder event stops
// it, keeping PRE samples before the event and 1024 - PRE from it on (the capture core's capture.sv, with the trigger
// coming from the decoders and a trigger position: bus_pkg REG_WAVE_PRE).
//   PRE: PRE samples; ARMED waiting for the event; POST 1023 - PRE more; HELD until read.
// force_ev (op 14): hold the ring as it is once it is all newer than the restart, if no event has come.
// The counts are taken modulo 1024 (the ring's own width): PRE = 0 waits a whole ring before it arms (pre_last 1023),
// which is harmless, and stores 1023 more after the event, so the event is the oldest sample.
`default_nettype none
module wave_cap (
  input  wire                           clk,
  input  wire                           tick,
  input  wire                           fire,      // the sample being stored is the event
  input  wire                           restart,
  input  wire                           force_ev,
  input  wire  [7:0]                    pre,       // REG_WAVE_PRE: PRE = pre * 2^WAVE_PRE_STEP_SH (written only with a restart)
  output wire                           we,
  output logic [bus_pkg::WAVE_AW-1:0]   wp,
  output bus_pkg::wave_state_e          st,
  output logic                          forced
);
  localparam int AW = bus_pkg::WAVE_AW;
  localparam logic [AW-1:0] POST_OFS = AW'((1 << AW) - 2);   // POST's last count = 1024 - PRE - 2: the event is stored
                                                             // as ARMED ends, then POST counts from 0
  wire [AW-1:0] pre_n = AW'({pre, {bus_pkg::WAVE_PRE_STEP_SH{1'b0}}});
  // the three ends, registered: pre changes only with a write, which restarts the capture a clock later; the first of
  // them is needed PRE ticks after that (at least 3 clocks: pre_last is 3 or more, or 1023)
  logic [AW-1:0] pre_last = '1, post_last = '0, arm_last = '0;
  always_ff @(posedge clk) begin
    pre_last  <= pre_n - 1'b1;                       // PRE samples, counted from 0
    post_last <= POST_OFS - pre_n;
    arm_last  <= ~pre_n;                             // 1023 - PRE: PRE + this + 1 = 1024 samples since the restart
  end
  logic [AW-1:0] cnt = '0;
  logic force_pend = 1'b0;
  initial begin wp = '0; st = bus_pkg::WS_PRE; forced = 1'b0; end
  assign we = tick && (st != bus_pkg::WS_HELD);
  always_ff @(posedge clk) begin
    if (we) wp <= wp + 1'b1;
    if (restart) begin st <= bus_pkg::WS_PRE; cnt <= '0; force_pend <= 1'b0; forced <= 1'b0; end
    else begin
      if (force_ev) force_pend <= 1'b1;
      if (we) case (st)
        bus_pkg::WS_PRE:   if (cnt == pre_last) begin st <= bus_pkg::WS_ARMED; cnt <= '0; end else cnt <= cnt + 1'b1;
        bus_pkg::WS_ARMED: if (fire) begin st <= bus_pkg::WS_POST; cnt <= '0; end
                           else if (cnt != arm_last) cnt <= cnt + 1'b1;
                           else if (force_pend) begin st <= bus_pkg::WS_HELD; forced <= 1'b1; end
        bus_pkg::WS_POST:  begin cnt <= cnt + 1'b1; if (cnt == post_last) st <= bus_pkg::WS_HELD; end
        default: ;
      endcase
    end
  end
endmodule
`default_nettype wire
