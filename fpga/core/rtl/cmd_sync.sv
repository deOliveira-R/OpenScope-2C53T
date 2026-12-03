// The 125 MHz end of the commands: everything that crosses between the SPI clock and the core clock goes
// through here.
//   SCLK -> clk:  the registers (still when their toggle arrives), "an op 04 started a pair", "an op 03 arrived",
//                 chip select.
//   clk -> SCLK:  a snapshot of the capture (write pointer, state, kind of record, the latest samples), taken
//                 while chip select is high so that it is still for the whole frame; the roll extremes of op 03 (live_*), handed
//                 over in the cycle the op 03 arrives here. That is at most 4 core cycles (32 ns) after the SCLK
//                 edge that completes the opcode, and they are first read 8 * (LIVE_I_MIN_A - 1) = 32 SCLK edges
//                 after it (512 ns at the fastest SCLK, 62.5 MHz); they then stay still until the next op 03.
// Also here: the PC0 pulse and the re-arm when a pair has been read.
// Reset (PLL not locked) acts as a settings change that lasts: the capture is held at its start and, on release,
// begins with whatever the registers hold then.
// What a capture needs from the settings at its restart (the kind of record, P in words) comes from regs in the
// cfg_ev cycle itself and from registers loaded with cfg after it, so a restart in any cycle loads the values of
// the settings it starts with: there is no cycle after a settings change in which a stale value could be taken.
`default_nettype none
module cmd_sync #(
  parameter logic [2:0] T50A = 3'd0,
  parameter logic [2:0] T50B = 3'd0
) (
  input  wire                          clk,
  input  wire                          rst,         // PLL not locked: no capture; the registers are taken over on release
  // from the SCLK side
  input  wire                          cs_n,
  input  wire  core_pkg::cfg_t         regs,
  input  wire                          cfg_tog,
  input  wire                          rd04_tog,
  input  wire                          pair_op05,
  input  wire                          force_tog,
  input  wire                          live_tog,
  // settings in the core clock
  output core_pkg::cfg_t               cfg,
  output wire                          cfg_ev,      // cfg changes at the end of this cycle
  output wire  [core_pkg::ADDR_W-1:0]  tpos,        // words from the crossing on (core_pkg tpos_words), as a restart now loads it
  output wire                          peak_ld,     // ... and the capture it starts stores a peak-detect record
  output logic                         peak_on,     // peak-detect records now (cfg: acq_peak and tb_room)
  output wire                          rearm_ev,    // the op 05 of a pair has ended
  output wire                          force_ev,    // an op 09 arrived
  output wire                          live_ev,     // an op 03 arrived: the roll extremes' interval ends (live_peak.sv)
  // PC0
  output wire                          ready_n,     // idle high; 8 us low when a held record starts going out
  // snapshot for the SCLK side
  input  wire  [core_pkg::ADDR_W-1:0]  wp,
  input  wire  core_pkg::cap_state_e   st,
  input  wire                          forced,
  input  wire  [7:0]                   cha_s,
  input  wire  [7:0]                   chb_s,
  output logic [core_pkg::ADDR_W-1:0]  snap_wp,
  output core_pkg::cap_state_e         snap_st,
  output logic                         snap_forced,
  output logic                         snap_peak,
  output logic [7:0]                   snap_a,
  output logic [7:0]                   snap_b,
  // roll extremes: the running ones (live_peak), and the interval the last op 03 ended, for the SCLK side
  input  wire  [7:0]                   run_mn_a,
  input  wire  [7:0]                   run_mx_a,
  input  wire  [7:0]                   run_mn_b,
  input  wire  [7:0]                   run_mx_b,
  output logic [7:0]                   live_mn_a,
  output logic [7:0]                   live_mx_a,
  output logic [7:0]                   live_mn_b,
  output logic [7:0]                   live_mx_b
);
  logic [2:0] cfg_s = 3'b000, r04_s = 3'b000, cs_s = 3'b111, frc_s = 3'b000, liv_s = 3'b000;
  logic [1:0] p05_s = 2'b00;
  logic [9:0] pc0   = 10'd0;                           // PC0 low while non-zero: 1023 cycles = 8.2 us
  logic [core_pkg::ADDR_W-1:0] tpos_w = core_pkg::RST_TPOS;   // tpos_words of cfg (no peak at power-up)
  initial begin
    cfg = {core_pkg::RST_TB, core_pkg::RST_SRC, core_pkg::RST_LVL, 2'b00, 4'd0, T50A, T50B, core_pkg::RST_TPOS, 1'b0,
           core_pkg::tb_room(core_pkg::RST_TB)};
    snap_wp = '0; snap_st = core_pkg::ST_PRE; snap_a = 8'h80; snap_b = 8'h80; snap_forced = 1'b0; snap_peak = 1'b0;
    peak_on = 1'b0;
    live_mn_a = core_pkg::LIVE_EMPTY_MIN; live_mx_a = core_pkg::LIVE_EMPTY_MAX;
    live_mn_b = core_pkg::LIVE_EMPTY_MIN; live_mx_b = core_pkg::LIVE_EMPTY_MAX;
  end
  assign cfg_ev   = cfg_s[2] ^ cfg_s[1];
  assign rearm_ev = (cs_s[2:1] == 2'b01) && p05_s[1];
  assign force_ev = frc_s[2] ^ frc_s[1];
  assign live_ev  = liv_s[2] ^ liv_s[1];
  // regs is still when cfg_ev comes (see cfg below)
  wire   peak_r   = regs.acq_peak && regs.tb_room;
  assign peak_ld  = cfg_ev ? peak_r : peak_on;
  assign tpos     = cfg_ev ? core_pkg::tpos_words(regs.tpos, peak_r) : tpos_w;
  assign ready_n  = (pc0 == 10'd0);
  always_ff @(posedge clk) begin
    // In reset the last stage takes the inverse: cfg_ev is then high in every cycle without another gate in its
    // path (it fans out to the whole capture), and the registers are taken over in the last cycle of the reset.
    cfg_s <= {rst ? ~cfg_s[1] : cfg_s[1], cfg_s[0], cfg_tog};
    r04_s <= {r04_s[1:0], rd04_tog}; cs_s <= {cs_s[1:0], cs_n}; frc_s <= {frc_s[1:0], force_tog};
    liv_s <= {liv_s[1:0], live_tog};
    p05_s <= {p05_s[0], pair_op05};
    if (cfg_ev) begin cfg <= regs; peak_on <= peak_r; tpos_w <= core_pkg::tpos_words(regs.tpos, peak_r); end
    if (rst) pc0 <= 10'd0; else if (r04_s[2] ^ r04_s[1]) pc0 <= core_pkg::READY_PULSE_CYCLES; else if (pc0 != 10'd0) pc0 <= pc0 - 1'b1;
    if (live_ev) begin live_mn_a <= run_mn_a; live_mx_a <= run_mx_a; live_mn_b <= run_mn_b; live_mx_b <= run_mx_b; end
    if (cs_s[2]) begin snap_a <= cha_s; snap_b <= chb_s; snap_wp <= wp; snap_st <= st; snap_forced <= forced; snap_peak <= peak_on; end
  end
endmodule
`default_nettype wire
