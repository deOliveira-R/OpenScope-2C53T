// I2C, listen only: START (SDA falls while SCL is high), repeated START, STOP (SDA rises while SCL is high),
// bytes of 8 bits plus ACK taken on SCL rising. The first byte after a (repeated) START is the address byte
// (with the R/W bit in bit 0).
`default_nettype none
module i2c_dec (
  input  wire       clk,
  input  wire       en_in,         // decoder enable (registered here, next to its loads)
  input  wire       sen_in,       // sample tick (registered here as well)
  input  wire       scl,
  input  wire       sda,
  output logic      ev,            // a byte with its ACK, or a STOP
  output logic      ev_stop,       // the event is a STOP (held until the next event)
  output wire  [7:0] data,           // the shift register: still until the next byte's first bit
  output logic      ack,           // 1 = acknowledged (SDA low in the 9th bit)
  output logic      f_start,
  output logic      f_rstart,
  output logic      f_addr
);
  (* keep *) logic en = 1'b0;                         // local copies: kept apart from the other decoders'
  (* keep *) logic sen = 1'b0;
  always_ff @(posedge clk) begin en <= en_in; sen <= sen_in; end
  logic scl_d = 1'b1, sda_d = 1'b1, busy = 1'b0, nxt_addr = 1'b0, nxt_start = 1'b0, nxt_rstart = 1'b0;
  logic [3:0] nb = 4'd0;
  logic [7:0] sh = 8'd0;
  assign data = sh;
  initial begin ev = 1'b0; ev_stop = 1'b0; ack = 1'b0; f_start = 1'b0; f_rstart = 1'b0; f_addr = 1'b0; end
  always_ff @(posedge clk) begin
    ev <= 1'b0;                                        // ev_stop is held with the other outputs (rec_wr reads it later)
    if (sen) begin scl_d <= scl; sda_d <= sda; end     // followed while off too: no START or STOP from a stale level
    if (!en) begin busy <= 1'b0; nb <= 4'd0; end
    else if (sen) begin
      if (scl && scl_d && sda_d && !sda) begin         // START or repeated START
        nxt_rstart <= busy; nxt_start <= !busy; busy <= 1'b1; nxt_addr <= 1'b1; nb <= 4'd0;
      end else if (scl && scl_d && !sda_d && sda) begin   // STOP
        if (busy) begin ev <= 1'b1; ev_stop <= 1'b1; end
        busy <= 1'b0; nb <= 4'd0;
      end else if (busy && !scl_d && scl) begin         // SCL rising: a bit
        if (nb == 4'(bus_pkg::I2C_BITS - 1)) begin
          ev <= 1'b1; ev_stop <= 1'b0; ack <= !sda; f_addr <= nxt_addr; f_start <= nxt_start; f_rstart <= nxt_rstart;
          nxt_addr <= 1'b0; nxt_start <= 1'b0; nxt_rstart <= 1'b0; nb <= 4'd0;
        end else begin
          sh <= {sh[6:0], sda}; nb <= nb + 4'd1;
        end
      end
    end
  end
endmodule
`default_nettype wire
