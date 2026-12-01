// The CAN core's own registers (can_pkg REG_DIFF_CFG .. REG_WIN_FIRST), on the 125 MHz side, beside bus_regs (which
// ignores these addresses). wr: one cycle, the address and value still.
`default_nettype none
module can_regs (
  input  wire            clk,
  input  wire            wr,
  input  wire  [5:0]     addr,
  input  wire  [7:0]     data,
  output can_pkg::ccfg_t ccfg
);
  initial begin
    ccfg = '0;
    ccfg.dth_hi = can_pkg::RST_DTH_HI; ccfg.dth_lo = can_pkg::RST_DTH_LO;
    ccfg.log_post = can_pkg::RST_LOG_POST;
    ccfg.win_post = can_pkg::RST_WIN_POST[can_pkg::WIN_SW-1:0];
  end
  always_ff @(posedge clk) if (wr) case (addr)
    can_pkg::REG_DIFF_CFG:  begin ccfg.diff_on <= data[can_pkg::DIFF_ON]; ccfg.diff_h_b <= data[can_pkg::DIFF_H_ON_B];
                                  ccfg.diff_gl <= data[can_pkg::DIFF_GLITCH +: 4]; end
    can_pkg::REG_DTH_HI:    ccfg.dth_hi <= data;
    can_pkg::REG_DTH_LO:    ccfg.dth_lo <= data;
    can_pkg::REG_LOG_CFG:   begin ccfg.log_on <= {data[can_pkg::LOG_ON_A], data[can_pkg::LOG_ON_B]};
                                  ccfg.log_a_can <= data[can_pkg::LOG_A_IS_CAN]; end
    can_pkg::REG_LOG_POST:  ccfg.log_post <= data;
    can_pkg::REG_WIN_CFG:   begin ccfg.win_wrap <= data[can_pkg::WIN_WRAP]; ccfg.win_on <= data[can_pkg::WIN_ON]; end
    can_pkg::REG_WIN_POST:  ccfg.win_post <= data[can_pkg::WIN_SW-1:0];
    can_pkg::REG_WIN_FIRST: ccfg.win_first <= data;
    default: ;
  endcase
endmodule
`default_nettype wire
