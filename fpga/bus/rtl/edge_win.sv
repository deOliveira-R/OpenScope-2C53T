// The edge windows of the CAN core (can_pkg, "Edge windows"): both converters at every clock in short windows
// around chosen edges of the CAN decoder's line, one frame at a time, in a block RAM of WIN_SLOTS slots. Each window
// is a ring of sample pairs that runs until a selected edge, then REG_WIN_POST samples more, then its info words (the
// edge's time; its number and the ring's seam). Every frame starts at slot 0, and the slot moves on only when a window
// is complete: the slots below it hold the frame's windows (all once it is full, or with WIN_WRAP once it has gone
// round, all but the one it points at).
//   PARK   nothing written: after a frame's end (DEEP_PARK_CLKS, for its trigger), after a restart, while off; then
//          slot 0 fills (between frames)
//   FILL   the slot's ring; between frames only a recessive-to-dominant edge (the next frame's edge 0) is taken
//   POST   the samples after the edge; CLOSE one clock (the seam); INFO the info words; DONE every slot used (the first
//          ones kept), until the frame's end
//   HELD   from the trigger on, until a restart (a window being written is cut: its slot is not counted)
// The frame's end waits for a window being finished (POST to INFO, at most REG_WIN_POST + 4 clocks).
// Timing: the states are one-hot; an edge is taken when it comes on a clock that was ready the clock before (ready:
// filling, its number selected, the ring full enough), so the take is one gate. Each count runs in its state and is
// loaded in every other (PARK's from 0, FILL's from REG_WIN_POST, POST's from REG_WIN_POST down), and so are the
// ring's place and the slot: their next values depend on the state flags (registers), not on the transitions. The
// ring's last place and the last info word are known a clock ahead. The write port comes from registers through a
// gate level or two (the block RAM registers its inputs).
`default_nettype none
module edge_win (
  input  wire          clk,
  input  wire  [15:0]  code,        // {converter A, converter B}, as the waveform stores them
  input  wire          lvl,         // the CAN decoder's line (1 = recessive)
  input  wire          outside,     // can_rx: between frames (an edge there hard-syncs)
  input  wire          fend,        // can_rx: a frame (or what came of it) has ended
  input  wire          on,          // REG_WIN_CFG WIN_ON (and the waveform on)
  input  wire          wrap,
  input  wire  [can_pkg::WIN_SW-1:0] post,
  input  wire  [7:0]   first,
  input  wire          restart,
  input  wire          hold,        // the trigger taken, or op 14's hold
  input  wire  [bus_pkg::TS_W-1:0] ts,
  output wire          we,
  output wire  [can_pkg::MEM_AW-1:0] wa,
  output wire  [15:0]  wd,
  output wire          held,
  output wire  [can_pkg::MEM_AW-can_pkg::WIN_SW-1:0] slot,   // the slot being filled (the frame's windows are below it)
  output logic         full         // every slot holds one of the frame's windows (but the one being filled, with wrap)
);
  localparam int SW = can_pkg::WIN_SW;
  localparam int GW = can_pkg::MEM_AW - SW;            // slot number bits
  localparam int LD = can_pkg::WIN_LD;
  localparam int TSH = bus_pkg::TS_W / 2;
  localparam logic [GW-1:0] SEG_LAST = GW'(can_pkg::WIN_SLOTS - 1);
  localparam logic [SW-1:0] P_ILAST = SW'(LD + can_pkg::WIN_INFO_W - 1);   // the last info word's place
  if (can_pkg::WIN_I_THI != 0 || can_pkg::WIN_I_TLO != 1 || can_pkg::WIN_I_EDGE != 2) $error("edge_win: info words out of order");
  localparam logic [SW-1:0] PARK_LAST = SW'(can_pkg::DEEP_PARK_CLKS - 2);   // (PARK's count is registered: 2 clocks)
  // the register's derived values (it changes only with a restart, which parks)
  logic on_r = 1'b0, wrap_r = 1'b0, post_0 = 1'b0, post_1 = 1'b0, post_big = 1'b0;
  always_ff @(posedge clk) begin
    on_r <= on; wrap_r <= wrap; post_0 <= (post == '0); post_1 <= (post == SW'(1));
    post_big <= (post >= SW'(LD - 1));                 // no sample needed before the edge's own
  end

  // ---- the line: its edges, edge 0, their numbers and their selection
  logic lvl_d = 1'b1, edge_r = 1'b0, fall_r = 1'b0, out_r = 1'b1;
  logic [7:0] eidx = '0;                               // the next edge's number in the frame
  logic in_frame = 1'b0;
  logic sel = 1'b0;                                    // the next edge's number is REG_WIN_FIRST or more (it only grows
                                                       // in a frame: set at equality; between frames, for edge 0)
  logic first0 = 1'b0, eq = 1'b0;
  wire  sof_e = fall_r && out_r;                       // a frame's edge 0
  always_ff @(posedge clk) begin
    lvl_d <= lvl; edge_r <= (lvl != lvl_d); fall_r <= lvl_d && !lvl;
    out_r <= outside;
    first0 <= (first == 8'd0); eq <= (eidx == first);
    sel <= out_r ? first0 : (sel || eq);
  end

  // ---- the windows (one-hot states)
  logic s_park = 1'b1, s_fill = 1'b0, s_post = 1'b0, s_close = 1'b0, s_info = 1'b0, s_done = 1'b0, s_held = 1'b0;
  logic [GW-1:0] seg = '0;
  logic          seg_last = 1'b0;                      // seg is the last slot (registered: seg moves once a window)
  logic [SW-1:0] pos = '0, seam = '0;
  logic          pw = 1'b0;                            // pos is at the ring's last place (registered a clock ahead)
  logic          ilast = 1'b0;                         // INFO: this word is the last (registered a clock ahead)
  logic [can_pkg::WIN_INFO_W-1:0] iw = '0;             // INFO: which word (one-hot, from WIN_I_THI)
  logic [SW-1:0] pk = '0;                              // PARK: clocks
  logic          pdone = 1'b0;                         // ... DEEP_PARK_CLKS have passed
  logic [SW-1:0] fc = '0;                              // FILL: samples in the ring, counted from REG_WIN_POST
  logic          filled = 1'b0;                        // ... enough of them (sticky)
  logic [SW-1:0] pc = '0;                              // POST: REG_WIN_POST less the samples before this one
  logic          plast = 1'b0;                         // ... this sample is the last
  logic          ready = 1'b0;                         // an edge this clock is taken
  logic [bus_pkg::TS_W-1:0] te = '0;                   // the window's edge: time and number
  logic [7:0]    e_take = '0;
  logic          end_pend = 1'b0, rst_r = 1'b0, hold_r = 1'b0, fend_r = 1'b0;
  wire  run    = s_fill || s_post;
  wire  take   = edge_r && ready && (in_frame || fall_r);   // between frames only a falling edge: edge 0
  wire  [15:0]   info = iw[can_pkg::WIN_I_THI] ? te[TSH +: TSH] : iw[can_pkg::WIN_I_TLO] ? te[0 +: TSH]
                                                     : {e_take, {(8 - SW){1'b0}}, seam};   // WIN_I_EDGE
  assign held = s_held;
  assign slot = seg;
  assign we = run || s_info;
  assign wa = {seg, pos};
  assign wd = s_info ? info : code;
  initial full = 1'b0;
  // the next state, one-hot: a restart or off parks; the trigger holds; else as the header says
  wire stop    = rst_r || !on_r;
  wire go      = !stop && !hold_r && !s_held;          // the states below move only then
  wire w_end   = s_info && ilast;                      // a window complete
  wire ended   = end_pend || fend_r;                   // the frame has ended
  wire to_park = stop || (!s_held && !hold_r && ((fend_r && (s_fill || s_done)) || (w_end && ended)));
  wire w_more  = !(seg_last && !wrap_r);               // a slot to go on in
  wire p_go    = go && s_park && pdone && out_r;        // PARK ends: slot 0 fills, between frames
  always_ff @(posedge clk) begin
    rst_r <= restart; hold_r <= hold; fend_r <= fend;
    pw <= run && (pos == SW'(LD - 2));
    ilast <= s_info && (pos == P_ILAST - 1'b1);
    iw <= s_close ? can_pkg::WIN_INFO_W'(1) : iw << 1;
    seg_last <= (seg == SEG_LAST);
    ready <= s_fill && !take && sel && filled && (in_frame || out_r);
    // the frame: edge 0 and the edges' numbers (still once held)
    if (!s_held) begin
      if (sof_e) begin eidx <= 8'd1; in_frame <= 1'b1; end
      else if (edge_r && in_frame) eidx <= eidx + 1'b1;
    end
    if (to_park) in_frame <= 1'b0;
    if (take) begin te <= ts; e_take <= sof_e ? 8'd0 : eidx; end
    // the counts: each runs in its state and is loaded in the others
    if (s_park) begin if (!pdone) pk <= pk + 1'b1; pdone <= pdone || (pk == PARK_LAST); end
    else begin pk <= '0; pdone <= 1'b0; end
    if (s_fill) begin if (!filled) fc <= fc + 1'b1; filled <= filled || (fc >= SW'(LD - 2)); end
    else begin fc <= post; filled <= post_big; end
    if (s_post) begin pc <= pc - 1'b1; plast <= (pc == SW'(2)); end
    else begin pc <= post; plast <= post_1; end
    // the ring's place: round the ring while filling, past the samples in INFO, from 0 in the next slot
    if (run) pos <= pw ? '0 : pos + 1'b1;
    else if (s_close) begin seam <= pos; pos <= SW'(LD); end   // pos: the next place, the oldest sample's
    else if (s_info) pos <= ilast ? '0 : pos + 1'b1;
    else if (s_park) pos <= '0;
    // the slot: 0 when a frame's filling starts (PARK keeps the frame before, for a trigger at its end) and at a restart
    // (a hold before PARK ends, in the frame the restart came in, has no windows); the next after each window (DONE
    // keeps the last)
    if (rst_r || p_go) begin seg <= '0; full <= 1'b0; end
    else begin
      if (w_end && w_more) seg <= seg + 1'b1;
      if (w_end && seg_last) full <= 1'b1;
    end
    if (fend_r && (s_post || s_close || s_info)) end_pend <= 1'b1;
    else if (s_park) end_pend <= 1'b0;
    // transitions
    s_held  <= !stop && (s_held || hold_r);
    s_park  <= to_park || (s_park && !p_go && !(!stop && hold_r));
    s_fill  <= go && !to_park && (p_go || (s_fill && !take) || (w_end && !ended && w_more));
    s_post  <= go && !to_park && ((s_fill && take && !post_0) || (s_post && !plast));
    s_close <= go && !to_park && ((s_fill && take && post_0) || (s_post && plast));
    s_info  <= go && !to_park && (s_close || (s_info && !ilast));
    s_done  <= go && !to_park && ((w_end && !ended && !w_more) || (s_done && !fend_r));
  end
endmodule
`default_nettype wire
