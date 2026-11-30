// The waveform: a ring of 1024 pairs of both converters, written at the waveform tick until a decoder event stops
// it 512 samples later (the capture core's capture.sv, with the trigger coming from the decoders).
//   PRE 512 samples; ARMED waiting for the event; POST 511 more; HELD until read.
// force_ev (op 14): hold the ring as it is once it is all newer than the restart, if no event has come.
`default_nettype none
module wave_cap (
  input  wire                           clk,
  input  wire                           tick,
  input  wire                           fire,      // the sample being stored is the event
  input  wire                           restart,
  input  wire                           force_ev,
  output wire                           we,
  output logic [bus_pkg::WAVE_AW-1:0]   wp,
  output bus_pkg::wave_state_e          st,
  output logic                          forced
);
  logic [bus_pkg::WAVE_AW-1:0] cnt = '0;
  logic force_pend = 1'b0;
  initial begin wp = '0; st = bus_pkg::WS_PRE; forced = 1'b0; end
  assign we = tick && (st != bus_pkg::WS_HELD);
  always_ff @(posedge clk) begin
    if (we) wp <= wp + 1'b1;
    if (restart) begin st <= bus_pkg::WS_PRE; cnt <= '0; force_pend <= 1'b0; forced <= 1'b0; end
    else begin
      if (force_ev) force_pend <= 1'b1;
      if (we) case (st)
        bus_pkg::WS_PRE:   if (cnt == bus_pkg::WAVE_PRE_LAST) begin st <= bus_pkg::WS_ARMED; cnt <= '0; end else cnt <= cnt + 1'b1;
        bus_pkg::WS_ARMED: if (fire) begin st <= bus_pkg::WS_POST; cnt <= '0; end
                           else if (cnt != bus_pkg::WAVE_PRE_LAST) cnt <= cnt + 1'b1;
                           else if (force_pend) begin st <= bus_pkg::WS_HELD; forced <= 1'b1; end
        bus_pkg::WS_POST:  begin cnt <= cnt + 1'b1; if (cnt == bus_pkg::WAVE_POST_LAST) st <= bus_pkg::WS_HELD; end
        default: ;
      endcase
    end
  end
endmodule
`default_nettype wire
