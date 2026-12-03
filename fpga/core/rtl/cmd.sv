// The commands (SCLK side): the registers the firmware writes and the bytes it reads back.
//
//   01 / 06 / 07 / 08 vv   write a register (see core_pkg). Each write drops the capture in flight.
//   0A hh ll  trigger position P = hh * 256 + ll: samples stored from the trigger crossing on, the crossing
//             included (core_pkg TPOS_*). Clamped to TPOS_MIN..TPOS_MAX, compared at all 16 bits. Taken after
//             ll, as one register write: it drops the capture in flight; a frame that ends before ll changes
//             nothing. Until the first op 0A, P = DEPTH / 2, the crossing in the middle as in every core before.
//   0B vv     acquisition mode (D9, CAP_PEAK): bit 0 = ACQ_PEAK, peak-detect records; the other bits are ignored.
//             A register write like 01: it drops the capture in flight. Where two writes per point do not fit
//             (core_pkg PEAK_MIN_DIV: timebases with divider 1, and 50 MS/s) the bit is kept but has no effect.
//   04 / 05   record of converter A / B: byte 0 = 80, bytes 1-2 = the seam, then 1024 samples from memory
//             address 0. The seam: byte 1 = 0 K 00 F V s9 s8, byte 2 = s7..s0. V = 1: this frame reads a held
//             record whose oldest sample is at index s; the trigger crossing is at (s + 1024 - P) mod 1024. V = 0: no
//             pointer is given (no held record, or the record was held only after this frame had begun: V and s
//             come from one snapshot taken before the frame). The op 05 of a pair always has V = 1.
//             An op 04 that finds a held record starts a "pair": the record stays frozen until the op 05 frame
//             that follows has ended. With V = 1, byte 1 bit 3 = 1 says the record was held by op 09, not by a
//             trigger: it has no crossing at s + 1024 - P. With V = 1, K = 1 (bit 6) says the record is a
//             peak-detect record (core_pkg ACQ_PEAK): 512 points of two words, {B min, A min} at even indices,
//             then {B max, A max}; s is then even and the crossing point's min word is at (s + 1024 - 2P) mod 1024,
//             P limited to TPOS_MAX_PEAK. The firmware takes the kind of a record from K, never from what it wrote.
//   09        hold a record without a trigger, as soon as the memory is all newer than the last restart
//             (capture.sv). Not a register write: the capture in flight is not dropped.
//   03        byte 2 = converter A now, byte 4 = converter B now (the latest samples before the frame began).
//             From D8 (CAP_RPEAK): bytes 5, 6 = min, max of converter A, bytes 7, 8 = min, max of B, over every
//             sample since the op 03 before (live_peak.sv defines the interval exactly). Every op 03 whose
//             opcode byte completes ends one interval and starts the next, however many bytes it reads.
//             min > max (FF, 00): no sample in the interval (it lay wholly in a reset).
//   E0        debug: B5, TAG, state (lock, pair held, edge[1:0], 0, forced, capture state), timebase, source, level,
//             write pointer (2), records held so far, 5B, 50 MS/s cycles, {hysteresis, 00, edge},
//             times the PLL lost lock, P (2: high byte first), reg 0B (D9), then 00 to the end of the frame. Byte 15
//             repeated to the end of the frame before P was added (D6 and older).
//   E1 vv     bench: 50 MS/s sample cycles, bits 2:0 for converter A and 6:4 for B (0..4 each).
//   E2        identity: bytes 2.. = 'O', 'S', protocol version, TAG, capability bits, log2 of the record length,
//             then the XOR of those six bytes (a check of the link as well: the content never changes).
`default_nettype none
module cmd #(
  parameter logic [7:0] TAG  = 8'hD4,
  parameter logic [2:0] T50A = 3'd0,
  parameter logic [2:0] T50B = 3'd0
) (
  input  wire                          sclk,
  input  wire                          cs_n,
  // from the SPI slave
  input  wire  [2:0]                   bit_i,
  input  wire  [core_pkg::BYTE_I_W-1:0] byte_i,
  input  wire  [7:0]                   rx_byte,
  input  wire  [core_pkg::BYTE_I_W-1:0] tx_byte_i,
  output logic [7:0]                   tx_byte,
  // record memory, read side
  output logic [core_pkg::ADDR_W-1:0]  rd_addr,
  input  wire  [15:0]                  rd_data,     // {B, A}
  // to the 125 MHz side
  output core_pkg::cfg_t               regs,
  output logic                         cfg_tog,     // toggles with every register write
  output logic                         rd04_tog,    // toggles when an op 04 starts a pair
  output logic                         pair_op05,   // this frame is the op 05 of a pair (a flop: it crosses)
  output logic                         force_tog,   // toggles with every op 09
  output logic                         live_tog,    // toggles with every op 03
  // from the 125 MHz side
  input  wire                          held,        // live (synchronised here)
  input  wire                          lock,
  input  wire  [7:0]                   nheld,
  input  wire  [7:0]                   nlost,
  input  wire  [core_pkg::ADDR_W-1:0]  snap_wp,     // snapshot taken before the frame: still while it runs
  input  wire  core_pkg::cap_state_e   snap_st,
  input  wire                          snap_forced,
  input  wire                          snap_peak,   // the snapshot's record is a peak-detect record
  input  wire  [7:0]                   snap_a,
  input  wire  [7:0]                   snap_b,
  input  wire  [7:0]                   live_mn_a,   // roll extremes: still from 32 SCLK edges after the opcode on (cmd_sync)
  input  wire  [7:0]                   live_mx_a,
  input  wire  [7:0]                   live_mn_b,
  input  wire  [7:0]                   live_mx_b
);
  logic [7:0] op = 8'd0;
  logic       pair_held = 1'b0;
  logic       h1 = 1'b0, h2 = 1'b0;
  logic [7:0] tpos_hi = 8'd0;                          // op 0A: the high byte, kept until the low byte arrives
  initial begin
    regs = {core_pkg::RST_TB, core_pkg::RST_SRC, core_pkg::RST_LVL, 2'b00, 4'd0, T50A, T50B, core_pkg::RST_TPOS, 1'b0,
            core_pkg::tb_room(core_pkg::RST_TB)};
    cfg_tog = 1'b0; rd04_tog = 1'b0; rd_addr = '0; pair_op05 = 1'b0; force_tog = 1'b0; live_tog = 1'b0;
  end

  // ---- opcode and register writes
  always_ff @(posedge sclk) begin
    h1 <= held; h2 <= h1;
    if (!cs_n && byte_i == 0 && bit_i == 3'd7) begin
      op <= rx_byte;
      pair_op05 <= (rx_byte == core_pkg::OP_REC_B) && pair_held;   // an op 04 changes pair_held and clears this
      if (rx_byte == core_pkg::OP_REC_A) begin pair_held <= h2; if (h2) rd04_tog <= ~rd04_tog; end
      if (rx_byte == core_pkg::OP_FORCE) force_tog <= ~force_tog;
      if (rx_byte == core_pkg::OP_LIVE)  live_tog <= ~live_tog;
    end
    if (!cs_n && byte_i == 1 && bit_i == 3'd7) begin
      if (op == core_pkg::OP_TIMEBASE) begin regs.tb  <= rx_byte; regs.tb_room <= core_pkg::tb_room(rx_byte); cfg_tog <= ~cfg_tog; end
      if (op == core_pkg::OP_SOURCE)   begin regs.src <= rx_byte; cfg_tog <= ~cfg_tog; end
      if (op == core_pkg::OP_EDGE)     begin regs.edge_mode <= rx_byte[1:0]; regs.hys <= rx_byte[7:4]; cfg_tog <= ~cfg_tog; end
      if (op == core_pkg::OP_DBG_T50)  begin regs.t50a <= rx_byte[2:0]; regs.t50b <= rx_byte[6:4]; cfg_tog <= ~cfg_tog; end
      if (op == core_pkg::OP_LEVEL)    begin regs.lvl <= rx_byte; cfg_tog <= ~cfg_tog; end
      if (op == core_pkg::OP_ACQ)      begin regs.acq_peak <= |(rx_byte & core_pkg::ACQ_PEAK); cfg_tog <= ~cfg_tog; end
      if (op == core_pkg::OP_TPOS)     tpos_hi <= rx_byte;
    end
    // a two-byte register: one settings change, after its second byte
    if (!cs_n && byte_i == 2 && bit_i == 3'd7 && op == core_pkg::OP_TPOS) begin
      regs.tpos <= core_pkg::tpos_clamp({tpos_hi, rx_byte}); cfg_tog <= ~cfg_tog;
    end
  end

  // ---- record read-out. rd_addr = sample index of the NEXT byte: 0 while bytes 0..2 go out, then one more per byte.
  logic [15:0] rd_q = 16'd0;
  always_ff @(posedge sclk or posedge cs_n)
    if (cs_n) rd_addr <= '0;
    else if (bit_i == 3'd7 && byte_i >= core_pkg::REC_FIRST_SAMPLE - 1) rd_addr <= rd_addr + 1'b1;
  always_ff @(posedge sclk) if (bit_i == 3'd6) rd_q <= rd_data;         // one edge before the next byte starts

  // ---- reply
  // Three reply bytes are written as bit concatenations, not from core_pkg's masks: the state byte here (lock,
  // pair, edge mode at DBG_STATE_EDGE_SHIFT, 0, forced, capture state), the seam's first byte (SEAM_PEAK at bit 6)
  // and the edge register's
  // read-back below. Built from the masks they synthesise to an equivalent but different netlist, and the build is
  // kept bit-identical. tb/tb.sv checks all three against the masks.
  wire [7:0] state  = {lock, pair_held, regs.edge_mode, 1'b0, snap_forced, snap_st};
  // The seam is valid only when the snapshot taken before this frame already showed the record held (snap_wp and
  // snap_st are one snapshot) and the frame is part of a pair. Bit 7 of byte 1 goes out before pair_held of an
  // op 04 is known, so it is a constant 0.
  wire       seam_v = pair_held && (snap_st == core_pkg::ST_HELD);
  wire       is_rec = (op == core_pkg::OP_REC_A) || (op == core_pkg::OP_REC_B);
  localparam logic [7:0] ID_DEPTH = core_pkg::ADDR_W;
  localparam logic [7:0] ID_CHECK = core_pkg::ID_MAGIC0 ^ core_pkg::ID_MAGIC1 ^ core_pkg::PROTO_VER ^ TAG ^ core_pkg::CAPS ^ ID_DEPTH;
  always_comb begin
    tx_byte = 8'h00;
    if (tx_byte_i == 0) tx_byte = core_pkg::REPLY_FIRST;
    else if (op == core_pkg::OP_REC_A && tx_byte_i >= core_pkg::REC_FIRST_SAMPLE) tx_byte = rd_q[7:0];
    else if (op == core_pkg::OP_REC_B && tx_byte_i >= core_pkg::REC_FIRST_SAMPLE) tx_byte = rd_q[15:8];
    else if (is_rec && tx_byte_i == core_pkg::SEAM_I_HI) tx_byte = seam_v ? {1'b0, snap_peak, 2'b0, snap_forced, 1'b1, snap_wp[9:8]} : 8'h00;   // SEAM_PEAK, SEAM_FORCED, SEAM_VALID, seam 9:8
    else if (is_rec && tx_byte_i == core_pkg::SEAM_I_LO) tx_byte = seam_v ? snap_wp[7:0] : 8'h00;
    else if (op == core_pkg::OP_LIVE) case (tx_byte_i)
        core_pkg::LIVE_BYTE_A:  tx_byte = snap_a;
        core_pkg::LIVE_BYTE_B:  tx_byte = snap_b;
        core_pkg::LIVE_I_MIN_A: tx_byte = live_mn_a;
        core_pkg::LIVE_I_MAX_A: tx_byte = live_mx_a;
        core_pkg::LIVE_I_MIN_B: tx_byte = live_mn_b;
        core_pkg::LIVE_I_MAX_B: tx_byte = live_mx_b;
        default: tx_byte = 8'h00;
      endcase
    else if (op == core_pkg::OP_DBG_STAT) case (tx_byte_i)
        core_pkg::DBG_I_HEAD:  tx_byte = core_pkg::DBG_HEAD;
        core_pkg::DBG_I_TAG:   tx_byte = TAG;
        core_pkg::DBG_I_STATE: tx_byte = state;
        core_pkg::DBG_I_TB:    tx_byte = regs.tb;
        core_pkg::DBG_I_SRC:   tx_byte = regs.src;
        core_pkg::DBG_I_LVL:   tx_byte = regs.lvl;
        core_pkg::DBG_I_WP_HI: tx_byte = {6'b0, snap_wp[9:8]};
        core_pkg::DBG_I_WP_LO: tx_byte = snap_wp[7:0];
        core_pkg::DBG_I_NHELD: tx_byte = nheld;
        core_pkg::DBG_I_TAIL:  tx_byte = core_pkg::DBG_TAIL;
        core_pkg::DBG_I_T50:   tx_byte = {1'b0, regs.t50b, 1'b0, regs.t50a};
        core_pkg::DBG_I_EDGE:  tx_byte = {regs.hys, 2'b00, regs.edge_mode};   // reg 07 as written (EDGE_HYS_SHIFT)
        core_pkg::DBG_I_NLOST: tx_byte = nlost;
        core_pkg::DBG_I_TPOS_HI: tx_byte = 8'(regs.tpos >> 8);
        core_pkg::DBG_I_TPOS_LO: tx_byte = regs.tpos[7:0];
        core_pkg::DBG_I_ACQ:     tx_byte = regs.acq_peak ? core_pkg::ACQ_PEAK : 8'h00;
        default: tx_byte = 8'h00;
      endcase
    else if (op == core_pkg::OP_IDENT) case (tx_byte_i)
        core_pkg::ID_I_MAGIC0: tx_byte = core_pkg::ID_MAGIC0;
        core_pkg::ID_I_MAGIC1: tx_byte = core_pkg::ID_MAGIC1;
        core_pkg::ID_I_PROTO:  tx_byte = core_pkg::PROTO_VER;
        core_pkg::ID_I_TAG:    tx_byte = TAG;
        core_pkg::ID_I_CAPS:   tx_byte = core_pkg::CAPS;
        core_pkg::ID_I_DEPTH:  tx_byte = ID_DEPTH;
        core_pkg::ID_I_CHECK:  tx_byte = ID_CHECK;
        default: tx_byte = 8'h00;
      endcase
  end
endmodule
`default_nettype wire
