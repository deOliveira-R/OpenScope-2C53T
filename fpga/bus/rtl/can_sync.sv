// What crosses between the SPI clock and the core clock for the CAN core's deep capture (bus_sync does the rest):
//   SCLK -> clk: op 18 (a toggle; its edge is the re-arm);
//   clk -> SCLK: op E3's state byte, a snapshot taken while chip select is high, still for the whole frame. E3's other
//                bytes are read as they stand: each holds still from the moment its part has held, which the state
//                byte says (can_pkg, deep status), so a reader that takes them only then reads them whole.
`default_nettype none
module can_sync (
  input  wire          clk,
  input  wire          cs_n,
  input  wire          arm_tog,
  output wire          arm_ev,
  input  can_pkg::log_state_e log_st,
  input  wire          log_wrap,
  input  wire          win_held,
  output can_pkg::log_state_e snap_log_st,
  output logic         snap_log_wrap,
  output logic         snap_win_held
);
  logic [2:0] arm_s = 3'b000, cs_s = 3'b111;
  assign arm_ev = arm_s[2] ^ arm_s[1];
  initial begin snap_log_st = can_pkg::LS_OFF; snap_log_wrap = 1'b0; snap_win_held = 1'b0; end
  always_ff @(posedge clk) begin
    arm_s <= {arm_s[1:0], arm_tog}; cs_s <= {cs_s[1:0], cs_n};
    if (cs_s[2]) begin snap_log_st <= log_st; snap_log_wrap <= log_wrap; snap_win_held <= win_held; end
  end
endmodule
`default_nettype wire
