// Everything that crosses between the SPI clock and the core clock in the bus core.
//   SCLK -> clk: register address and value (still when their toggle arrives), op 14, "this frame read a held
//                waveform", the FIFO read pointer (sampled while chip select is high: it only moves inside frames).
//   clk -> SCLK: snapshots taken while chip select is high, still for the whole frame.
// PC0 (ready_n) is low while the FIFO holds words.
`default_nettype none
module bus_sync #(parameter int FAW = 10) (
  input  wire                    clk,
  input  wire                    cs_n,
  input  wire  [5:0]             wr_addr,
  input  wire  [7:0]             wr_data,
  input  wire                    wr_tog,
  input  wire                    wforce_tog,
  input  wire                    wave_pair,
  input  wire  [FAW:0]           rp,
  output wire                    reg_wr,
  output wire  [5:0]             reg_addr,
  output wire  [7:0]             reg_data,
  output wire                    force_ev,
  output wire                    rearm_ev,
  output logic [FAW:0]           rp_c,
  output logic                   ready_n,
  input  wire  [FAW:0]           wp,
  input  wire  [bus_pkg::WAVE_AW-1:0] wwp,
  input  wire  bus_pkg::wave_state_e  wst,
  input  wire                    wforced,
  input  wire  [bus_pkg::TS_W-1:0] wts,
  output logic [FAW:0]           snap_wp,
  output logic [FAW:0]           snap_used,
  output logic [bus_pkg::WAVE_AW-1:0] snap_wwp,
  output bus_pkg::wave_state_e   snap_wst,
  output logic                   snap_wforced,
  output logic [bus_pkg::TS_W-1:0] snap_wts
);
  logic [2:0] wr_s = 3'b000, cs_s = 3'b111, frc_s = 3'b000;
  logic [1:0] wp_s = 2'b00;
  initial begin rp_c = '0; ready_n = 1'b1; snap_wp = '0; snap_used = '0; snap_wwp = '0;
                snap_wst = bus_pkg::WS_PRE; snap_wforced = 1'b0; snap_wts = '0; end
  assign reg_wr = wr_s[2] ^ wr_s[1];
  assign reg_addr = wr_addr;
  assign reg_data = wr_data;
  assign force_ev = frc_s[2] ^ frc_s[1];
  assign rearm_ev = (cs_s[2:1] == 2'b01) && wp_s[1];
  always_ff @(posedge clk) begin
    wr_s <= {wr_s[1:0], wr_tog}; cs_s <= {cs_s[1:0], cs_n}; frc_s <= {frc_s[1:0], wforce_tog};
    wp_s <= {wp_s[0], wave_pair};
    if (cs_s[2]) begin
      rp_c <= rp;
      snap_wp <= wp; snap_used <= wp - rp_c; snap_wwp <= wwp; snap_wst <= wst; snap_wforced <= wforced; snap_wts <= wts;
    end
    ready_n <= (wp == rp_c);
  end
endmodule
`default_nettype wire
