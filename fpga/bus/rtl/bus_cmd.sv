// The commands (SCLK side) of the bus core. Same framing as the capture core: SPI mode 3, one command per chip
// select, reply byte 0 = 80, bit 7 of byte 1 = 0.
//   10 aa vv  write register aa (bus_pkg REG_*) with vv. Only the address and value are held here; the registers
//             live on the 125 MHz side.
//   11        FIFO: bytes 1-2 = number of 16-bit words in it (a snapshot taken before the frame), then words from the
//             oldest on, high byte first. Every word whose high byte has gone out counts as read; reading past the
//             count returns undefined words and reads nothing.
//   12        discard the words of the snapshot.
//   13        waveform: bytes 1-2 = seam (byte 1 = 0000 F V s9 s8: V = held, F = held by op 14), then 1024 pairs
//             (converter A, converter B) from address 0. A frame that finds the waveform held re-arms it at its end.
//   14        hold the waveform without a trigger.
//   E0        status: B5, TAG, state (lock, 000, forced, 0, wave state), FIFO words (2), PLL losses, 5B, then the
//             waveform's newest sample's timestamp (4 bytes, high first; bus_pkg ST_I_WTS).
//   E2        identity: 'O', 'B', protocol version, TAG, capability bits, log2 FIFO depth, XOR of those six.
`default_nettype none
module bus_cmd #(
  parameter logic [7:0] TAG = 8'hB0,
  parameter int FAW = 10                               // FIFO address bits
) (
  input  wire                    sclk,
  input  wire                    cs_n,
  input  wire  [2:0]             bit_i,
  input  wire  [3:0]             byte_i,
  input  wire  [7:0]             rx_byte,
  input  wire  [3:0]             tx_byte_i,
  output logic [7:0]             tx_byte,
  // FIFO memory, read side
  output logic [FAW:0]           rp,          // also the read address (low FAW bits)
  input  wire  [15:0]            fifo_rd,
  // waveform memory, read side
  output logic [bus_pkg::WAVE_AW-1:0] wave_ra,
  input  wire  [15:0]            wave_rd,
  // to the 125 MHz side
  output logic [5:0]             wr_addr,
  output logic [7:0]             wr_data,
  output logic                   wr_tog,
  output logic                   wforce_tog,
  output logic                   wave_pair,   // this frame reads a held waveform (a flop: it crosses)
  // from the 125 MHz side (snapshots, still while chip select is low)
  input  wire                    lock,
  input  wire  [7:0]             nlost,
  input  wire  [FAW:0]           snap_wp,
  input  wire  [FAW:0]           snap_used,
  input  wire  [bus_pkg::WAVE_AW-1:0] snap_wwp,
  input  wire  bus_pkg::wave_state_e  snap_wst,
  input  wire                    snap_wforced,
  input  wire  [bus_pkg::TS_W-1:0] snap_wts
);
  logic [7:0]  op = 8'd0;
  logic        half = 1'b0;                            // data phase: 0 = high byte / converter A, 1 = low byte / B
  logic [15:0] rd_q = 16'd0;
  initial begin rp = '0; wave_ra = '0; wr_addr = 6'd0; wr_data = 8'd0; wr_tog = 1'b0; wforce_tog = 1'b0; wave_pair = 1'b0; end
  wire in_data = (byte_i >= 4'(bus_pkg::RD_FIRST));
  wire held    = (snap_wst == bus_pkg::WS_HELD);

  always_ff @(posedge sclk) begin
    if (!cs_n && byte_i == 4'd0 && bit_i == 3'd7) begin
      op <= rx_byte;
      wave_pair <= (rx_byte == bus_pkg::OP_WAVE_RD) && held;
      if (rx_byte == bus_pkg::OP_WAVE_FORCE) wforce_tog <= ~wforce_tog;
    end
    if (!cs_n && byte_i == 4'd1 && bit_i == 3'd7 && op == bus_pkg::OP_REG_WR) wr_addr <= rx_byte[5:0];
    if (!cs_n && byte_i == 4'd2 && bit_i == 3'd7 && op == bus_pkg::OP_REG_WR) begin wr_data <= rx_byte; wr_tog <= ~wr_tog; end
    // the FIFO's read pointer: dropped to the snapshot, or one word on when a word's high byte has gone out
    if (!cs_n && byte_i == 4'd0 && bit_i == 3'd7 && rx_byte == bus_pkg::OP_FIFO_DROP) rp <= snap_wp;
    else if (!cs_n && bit_i == 3'd7 && in_data && !half && op == bus_pkg::OP_FIFO_RD && rp != snap_wp) rp <= rp + 1'b1;
    // one edge before a word's first byte starts
    if (bit_i == 3'd6 && (byte_i == 4'(bus_pkg::RD_FIRST - 1) || (in_data && half)))
      rd_q <= (op == bus_pkg::OP_FIFO_RD) ? fifo_rd : wave_rd;
  end
  always_ff @(posedge sclk or posedge cs_n)
    if (cs_n) begin half <= 1'b0; wave_ra <= '0; end
    else if (bit_i == 3'd7 && in_data) begin
      half <= ~half;
      if (!half && op == bus_pkg::OP_WAVE_RD) wave_ra <= wave_ra + 1'b1;
    end

  // ---- reply
  wire tx_half = (bit_i == 3'd7 && in_data) ? ~half : half;   // the half of the byte tx_byte_i names
  wire seam_v  = wave_pair && held;
  localparam logic [7:0] ID_DEPTH = FAW;
  localparam logic [7:0] ID_CHECK = bus_pkg::ID_MAGIC0 ^ bus_pkg::ID_MAGIC1 ^ bus_pkg::PROTO_VER ^ TAG ^ bus_pkg::CAPS ^ ID_DEPTH;
  wire [15:0] used16 = 16'(snap_used);
  always_comb begin
    tx_byte = 8'h00;
    if (tx_byte_i == 4'd0) tx_byte = bus_pkg::REPLY_FIRST;
    else if ((op == bus_pkg::OP_FIFO_RD || op == bus_pkg::OP_WAVE_RD) && tx_byte_i >= 4'(bus_pkg::RD_FIRST))
      tx_byte = tx_half ? rd_q[7:0] : rd_q[15:8];
    else if (op == bus_pkg::OP_FIFO_RD && tx_byte_i == 4'(bus_pkg::RD_I_HI)) tx_byte = used16[15:8];
    else if (op == bus_pkg::OP_FIFO_RD && tx_byte_i == 4'(bus_pkg::RD_I_LO)) tx_byte = used16[7:0];
    else if (op == bus_pkg::OP_WAVE_RD && tx_byte_i == 4'(bus_pkg::RD_I_HI))
      tx_byte = seam_v ? (bus_pkg::SEAM_VALID | (snap_wforced ? bus_pkg::SEAM_FORCED : 8'h00) | {6'd0, snap_wwp[9:8]}) : 8'h00;
    else if (op == bus_pkg::OP_WAVE_RD && tx_byte_i == 4'(bus_pkg::RD_I_LO)) tx_byte = seam_v ? snap_wwp[7:0] : 8'h00;
    else if (op == bus_pkg::OP_STATUS) case (tx_byte_i)
        4'(bus_pkg::ST_I_HEAD):    tx_byte = bus_pkg::DBG_HEAD;
        4'(bus_pkg::ST_I_TAG):     tx_byte = TAG;
        4'(bus_pkg::ST_I_STATE):   tx_byte = {lock, 3'b000, snap_wforced, 1'b0, snap_wst};
        4'(bus_pkg::ST_I_USED_HI): tx_byte = used16[15:8];
        4'(bus_pkg::ST_I_USED_LO): tx_byte = used16[7:0];
        4'(bus_pkg::ST_I_NLOST):   tx_byte = nlost;
        4'(bus_pkg::ST_I_TAIL):    tx_byte = bus_pkg::DBG_TAIL;
        4'(bus_pkg::ST_I_WTS):     tx_byte = snap_wts[31:24];
        4'(bus_pkg::ST_I_WTS + 1): tx_byte = snap_wts[23:16];
        4'(bus_pkg::ST_I_WTS + 2): tx_byte = snap_wts[15:8];
        4'(bus_pkg::ST_I_WTS + 3): tx_byte = snap_wts[7:0];
        default: tx_byte = 8'h00;
      endcase
    else if (op == bus_pkg::OP_IDENT) case (tx_byte_i)
        4'(bus_pkg::ID_I_MAGIC0): tx_byte = bus_pkg::ID_MAGIC0;
        4'(bus_pkg::ID_I_MAGIC1): tx_byte = bus_pkg::ID_MAGIC1;
        4'(bus_pkg::ID_I_PROTO):  tx_byte = bus_pkg::PROTO_VER;
        4'(bus_pkg::ID_I_TAG):    tx_byte = TAG;
        4'(bus_pkg::ID_I_CAPS):   tx_byte = bus_pkg::CAPS;
        4'(bus_pkg::ID_I_DEPTH):  tx_byte = ID_DEPTH;
        4'(bus_pkg::ID_I_CHECK):  tx_byte = ID_CHECK;
        default: tx_byte = 8'h00;
      endcase
  end
endmodule
`default_nettype wire
