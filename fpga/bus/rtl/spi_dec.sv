// SPI, one data line: SCK on one converter, data on the other (MOSI or MISO, whichever the probe is on). There is no
// chip select: a frame ends when SCK has been still for gap + TIMER_OFS sample ticks. Data is taken on the sampling edge
// (rising when CPOL = CPHA, else falling) and grouped in 8-bit words; a frame that ends inside a word reports the
// bits it got (partial). The first word of a frame is marked. Turned on, it takes nothing until SCK has been still for
// the gap (sync): a decoder turned on inside a frame does not start counting bits in the middle of a word.
`default_nettype none
module spi_dec (
  input  wire        clk,
  input  wire        en_in,        // decoder enable (registered here, next to its loads)
  input  wire        sen_in,       // sample tick (registered here as well)
  input  wire        sck,
  input  wire        sdi,
  input  wire        cpol,
  input  wire        cpha,
  input  wire        lsb_first,
  input  wire [15:0] gap,          // idle time in sample ticks - TIMER_OFS
  output logic       ev,           // a word (or the end of a frame) is ready
  output logic       ev_end,       // ... it is the end of a frame with no partial word: REC_SPI_END (held to the next event)
  output logic [7:0] data,
  output logic [3:0] nbits,
  output logic       first,
  output logic       part
);
  (* keep *) logic en = 1'b0;                         // local copies: kept apart from the other decoders'
  (* keep *) logic sen = 1'b0;
  always_ff @(posedge clk) begin en <= en_in; sen <= sen_in; end
  logic sck_d = 1'b0, active = 1'b0, in_first = 1'b1, sync = 1'b0;
  logic [16:0] gcnt = '1;                              // count-down; the top bit is set once it has run out
  wire         gzero = gcnt[16];                       // SCK has been still for the gap
  logic [2:0]  nb = 3'd0;
  logic [7:0]  sh = 8'd0;
  initial begin ev = 1'b0; ev_end = 1'b0; data = 8'd0; nbits = 4'd0; first = 1'b0; part = 1'b0; end
  wire samp_edge = (cpol == cpha) ? (!sck_d && sck) : (sck_d && !sck);
  wire any_edge  = sck_d != sck;
  wire [7:0] sh_n = lsb_first ? {sdi, sh[7:1]} : {sh[6:0], sdi};
  always_ff @(posedge clk) begin
    ev <= 1'b0;
    if (sen) sck_d <= sck;                             // followed while off too: no edge from a stale level at enable
    if (!en) begin active <= 1'b0; nb <= 3'd0; in_first <= 1'b1; sync <= 1'b0; gcnt <= {1'b0, gap}; end
    else if (sen) begin
      if (any_edge) begin gcnt <= {1'b0, gap}; active <= sync; end
      else if (!gzero) gcnt <= gcnt - 1'b1;
      else sync <= 1'b1;                               // SCK still for the gap: a frame boundary
      if (samp_edge && sync) begin
        sh <= sh_n; nb <= nb + 3'd1;
        if (nb == 3'(bus_pkg::SPI_WORD_BITS - 1)) begin
          ev <= 1'b1; ev_end <= 1'b0; data <= sh_n; nbits <= 4'(bus_pkg::SPI_WORD_BITS);
          first <= in_first; part <= 1'b0; in_first <= 1'b0;
        end
      end else if (active && gzero) begin             // SCK still for the gap: the frame has ended
        active <= 1'b0; in_first <= 1'b1; nb <= 3'd0;
        ev <= 1'b1; ev_end <= (nb == 3'd0); data <= sh; nbits <= {1'b0, nb}; first <= in_first; part <= (nb != 3'd0);
      end
    end
  end
endmodule
`default_nettype wire
