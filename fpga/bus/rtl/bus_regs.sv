// The registers, on the 125 MHz side only (the SCLK side holds just the last address and value written).
// wr: one cycle, the address and value are still.
`default_nettype none
module bus_regs (
  input  wire           clk,
  input  wire           wr,
  input  wire  [5:0]    addr,
  input  wire  [7:0]    data,
  output bus_pkg::cfg_t cfg
);
  initial begin
    cfg = '0;
    cfg.th_hi_a = bus_pkg::RST_TH_HI; cfg.th_lo_a = bus_pkg::RST_TH_LO;
    cfg.th_hi_b = bus_pkg::RST_TH_HI; cfg.th_lo_b = bus_pkg::RST_TH_LO;
    cfg.ua_bit = bus_pkg::RST_UART_BIT; cfg.ub_bit = bus_pkg::RST_UART_BIT;
    cfg.wave_sh = bus_pkg::RST_WAVE_SH;
    cfg.wave_pre = bus_pkg::RST_WAVE_PRE;
  end
  always_ff @(posedge clk) if (wr) case (addr)
    bus_pkg::REG_EN:         cfg.en <= data;
    bus_pkg::REG_FE_INV:     cfg.inv <= data[1:0];
    bus_pkg::REG_TH_HI_A:    cfg.th_hi_a <= data;
    bus_pkg::REG_TH_LO_A:    cfg.th_lo_a <= data;
    bus_pkg::REG_TH_HI_B:    cfg.th_hi_b <= data;
    bus_pkg::REG_TH_LO_B:    cfg.th_lo_b <= data;
    bus_pkg::REG_GLITCH:     begin cfg.gl_a <= data[3:0]; cfg.gl_b <= data[7:4]; end
    bus_pkg::REG_SEN_SH:     cfg.sen_sh <= data[3:0];
    bus_pkg::REG_UA_BIT_LO:  cfg.ua_bit[7:0] <= data;
    bus_pkg::REG_UA_BIT_HI:  cfg.ua_bit[15:8] <= data;
    bus_pkg::REG_UA_CFG:     cfg.ua_cfg <= data[4:0];
    bus_pkg::REG_UB_BIT_LO:  cfg.ub_bit[7:0] <= data;
    bus_pkg::REG_UB_BIT_HI:  cfg.ub_bit[15:8] <= data;
    bus_pkg::REG_UB_CFG:     cfg.ub_cfg <= data[4:0];
    bus_pkg::REG_SPI_CFG:    cfg.spi_cfg <= data[3:0];
    bus_pkg::REG_I2C_CFG:    cfg.i2c_scl_b <= data[0];
    bus_pkg::REG_CAN_CFG:    cfg.can_b <= data[0];
    bus_pkg::REG_WAVE_TRIG:  cfg.wave_trig <= data[bus_pkg::WTRIG_W-1:0];
    bus_pkg::REG_WAVE_SH:    cfg.wave_sh <= data[3:0];
    bus_pkg::REG_WAVE_PRE:   cfg.wave_pre <= data;
    default: ;
  endcase
endmodule
`default_nettype wire
