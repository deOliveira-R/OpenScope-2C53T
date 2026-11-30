// CAN match: which frames set F_CAN_MATCH and fire the waveform's WTRIG_CAN_MATCH (the contract is in bus_pkg,
// REG_CAN_M_*). The registers are written into a staging copy; a write to REG_CAN_M_ERR commits it, and the active copy
// takes it at the next SOF (at once while CAN is off), so a frame never sees half of a change.
// The ID word and the error kinds are compared at the frame's end; the data bit by bit as they come (the pattern's bit
// for the next data bit is registered from can_rx's bit number between sample points), so the data compare costs a
// bit mux, not 64 comparators. A masked byte that did not come (the DLC was shorter, the frame broke first) fails.
// Everything is registered: the match comes CAN_M_LAT clocks after can_rx's frame end, while its outputs still hold
// the frame (they change at the next SOF, an intermission later at least).
`default_nettype none
module can_match (
  input  wire        clk,
  input  wire        wr,          // a register write (bus_regs' strobe)
  input  wire [5:0]  addr,
  input  wire [7:0]  data,
  input  wire        en_can,
  input  wire        sof,         // can_rx ev_sof
  input  wire        d_take,      // can_rx: a data bit was sampled (one clock ago)
  input  wire        d_bit,
  input  wire        d_byte_end,  // ... and it was a byte's last
  input  wire [5:0]  d_idx,       // the next data bit's number (d_take's own until the clock d_take comes)
  input  wire        ev,          // can_rx: the frame (or what came of it) has ended
  input  wire [28:0] id,
  input  wire        ide,
  input  wire        rtr,
  input  wire [3:0]  flags,       // F_CAN_STUFF .. F_CAN_ACK
  output logic       match_ev,    // CAN_M_LAT clocks after ev
  output logic       match        // with match_ev, held to the next one
);
  localparam int MW = bus_pkg::CAN_MW_W;
  localparam int DB = 8 * bus_pkg::CAN_DATA_MAX;
  // staging (written over SPI) and active (what frames are matched against)
  logic [MW-1:0] s_id = '0, s_idm = '0, a_id = '0, a_idm = '0;
  logic [DB-1:0] s_d = '0, s_dm = '0, a_d = '0, a_dm = '0;      // byte 0 in the top byte: the first data bit is bit DB-1
  logic [4:0]    s_err = '0, a_err = '0;
  logic          pend = 1'b0;
  // one write enable per byte, each a constant address (a byte at a computed place costs a shifter per bit)
  always_ff @(posedge clk) begin
    for (int i = 0; i < 4; i++) begin
      if (wr && addr == bus_pkg::REG_CAN_M_ID + 6'(i))  s_id[8*i +: 8]  <= data;
      if (wr && addr == bus_pkg::REG_CAN_M_IDM + 6'(i)) s_idm[8*i +: 8] <= data;
    end
    for (int i = 0; i < bus_pkg::CAN_DATA_MAX; i++) begin
      if (wr && addr == bus_pkg::REG_CAN_M_D + 6'(i))  s_d[DB - 8 - 8*i +: 8]  <= data;
      if (wr && addr == bus_pkg::REG_CAN_M_DM + 6'(i)) s_dm[DB - 8 - 8*i +: 8] <= data;
    end
    if (wr && addr == bus_pkg::REG_CAN_M_ERR) s_err <= data[4:0];
  end
  always_ff @(posedge clk) begin
    if (wr && addr == bus_pkg::REG_CAN_M_ERR) pend <= 1'b1;
    else if (wr && addr >= bus_pkg::REG_CAN_M_ID) pend <= 1'b0;   // a new filter's bytes: a commit not yet taken is
                                                                  // dropped (else a SOF among them takes half of it)
    else if (pend && (sof || !en_can)) begin
      pend <= 1'b0; a_id <= s_id; a_idm <= s_idm; a_d <= s_d; a_dm <= s_dm; a_err <= s_err;
    end
  end
  // data: the pattern's bit for the next data bit, in two registered stages (the bit within each byte, then the
  // byte): d_idx is still between sample points, which are a bit apart (>= 3 tq of >= CAN_TQ_MIN_CLKS clocks). d_idx
  // moves on at the sample point; wbit follows two clocks after that, so at d_take (one clock after) it is still the
  // sampled bit's
  logic wbit = 1'b0, mbit = 1'b0, mis = 1'b0, cnt_ok = 1'b0;
  logic [bus_pkg::CAN_DATA_MAX-1:0] wb = '0, mb = '0;            // each byte's bit d_idx[2:0] (byte 0 in bit 0)
  logic [3:0] nbyte = 4'd0, req = 4'd0;                          // data bytes complete; bytes the mask needs
  always_ff @(posedge clk) begin
    for (int i = 0; i < bus_pkg::CAN_DATA_MAX; i++) begin
      wb[i] <= a_d[DB - 1 - 8*i - d_idx[2:0]];                     // data bits come MSB first
      mb[i] <= a_dm[DB - 1 - 8*i - d_idx[2:0]];
    end
    wbit <= wb[d_idx[5:3]];
    mbit <= mb[d_idx[5:3]];
    req <= 4'd0;
    for (int i = 0; i < bus_pkg::CAN_DATA_MAX; i++) if (|a_dm[DB - 8 - 8*i +: 8]) req <= 4'(i + 1);
    cnt_ok <= (nbyte >= req);
    if (sof) begin mis <= 1'b0; nbyte <= 4'd0; end
    else if (d_take) begin
      if (mbit && (d_bit != wbit)) mis <= 1'b1;
      if (d_byte_end) nbyte <= nbyte + 4'd1;
    end
  end
  // the end: ID word and errors registered from the still frame, then the match
  logic id_ok = 1'b0, err_any = 1'b0, err_kind = 1'b0, ev_d = 1'b0;
  wire [MW-1:0] word = {rtr, ide, id};
  initial begin match_ev = 1'b0; match = 1'b0; end
  always_ff @(posedge clk) begin
    id_ok    <= ((word ^ a_id) & a_idm) == '0;
    err_any  <= |flags;
    err_kind <= |(flags & a_err[bus_pkg::CAN_M_ERR_KINDS-1:0]);
    ev_d     <= ev;
    match_ev <= ev_d;
    if (ev_d) match <= id_ok && !mis && cnt_ok
                       && (a_err[bus_pkg::CAN_M_ERR_CLEAN] ? !err_any : 1'b1)
                       && (a_err[bus_pkg::CAN_M_ERR_KINDS-1:0] == '0 || err_kind);
  end
endmodule
`default_nettype wire
