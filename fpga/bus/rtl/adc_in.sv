// The two converters for the bus core: their clocks out (125 MHz, in antiphase, as the capture core's normal mode)
// and their data in. The input cells' registers are the only stage: the threshold front ends compare their
// outputs (into registers) and the waveform memory stores them. (The capture core's adc_front adds the 50 MS/s mode and two more stages it needs for
// its trigger alignment; the bus core needs neither.)
`default_nettype none
module adc_in (
  input  wire        clk,
  output wire        cha_clk,
  output wire        chb_clk,
  input  wire [7:0]  cha_d,
  input  wire [7:0]  chb_d,
  output wire  [7:0] cha_q,
  output wire  [7:0] chb_q
);
  genvar i;
  generate for (i = 0; i < 8; i = i + 1) begin : g_in
    IDDRC ia (.Q0(cha_q[i]), .Q1(), .D(cha_d[i]), .CLK(clk), .CLEAR(1'b0));
    IDDRC ib (.Q0(chb_q[i]), .Q1(), .D(chb_d[i]), .CLK(clk), .CLEAR(1'b0));
  end endgenerate
  // DDR outputs: (1,0) is the clock, (0,1) the inverted clock
  ODDRC oa (.Q0(cha_clk), .Q1(), .D0(1'b1), .D1(1'b0), .TX(1'b0), .CLK(clk), .CLEAR(1'b0));
  ODDRC ob (.Q0(chb_clk), .Q1(), .D0(1'b0), .D1(1'b1), .TX(1'b0), .CLK(clk), .CLEAR(1'b0));
endmodule
`default_nettype wire
