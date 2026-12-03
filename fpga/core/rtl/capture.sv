// The record: a ring of DEPTH (1024) words that keeps being written until a trigger stops it. A word is one
// sample pair {B, A} in a normal record, half of a point in a peak-detect record (peak.sv: {B min, A min} at an even
// address, then {B max, A max}). Here everything is counted in words; P in words is "tpos" (core_pkg tpos_words:
// P in a normal record, 2P in a peak record), the words stored from the trigger crossing on, the crossing included.
//   PRE    DEPTH - P words, so there is something before the trigger;
//   ARMED  writing, waiting for the trigger;
//   POST   P - 1 more words after the crossing's first, then
//   HELD   nothing is written; the oldest word is at the write pointer and the trigger crossing DEPTH - P after it.
// "restart" (a settings write, or the record has been read) starts over.
// "force" (op 09): the firmware has waited long enough for a trigger. The request is kept until DEPTH words have
// been stored since the restart (PRE's DEPTH - P and P while ARMED: the whole ring is then newer than the restart);
// if no trigger has come by then the record is HELD as it is, at the end of a point, and marked forced: DEPTH
// successive words, both converters at the same moments, oldest at the write pointer, and no trigger crossing in it.
// A trigger always wins.
//
// Peak records are whole points from the restart on, by construction: the restart that starts one puts the write
// pointer on an even address (peak.sv drops the max word of a point the restart cut), the words then come in
// (min, max) pairs, and every change of state falls between two points: PRE and POST end after an even number of
// words (P even), ARMED ends on a min word (fire counts only with a tick) or, forced, after a max word (wlast). So
// min words are at even addresses, the seam is even, and a record rotated by the seam starts with a min word. A
// normal record keeps the pointer as it is (as every core before D9).
`default_nettype none
module capture (
  input  wire                           clk,
  input  wire                           tick,      // a point is due
  input  wire                           sec,       // ... the second word of the point ticked before is due (peak.sv)
  input  wire                           wlast,     // the word due ends its point
  input  wire                           fire,      // the point due now holds the trigger crossing (with tick)
  input  wire                           restart,
  input  wire                           peak,      // the capture a restart in this cycle starts is a peak record
  input  wire                           force_ev,  // op 09 arrived (one cycle)
  input  wire  [core_pkg::ADDR_W-1:0]   tpos,      // P in words of the capture a restart in this cycle starts (cmd_sync.sv)
  output wire                           we,        // write the word at wp
  output logic [core_pkg::ADDR_W-1:0]   wp,
  output core_pkg::cap_state_e          st,
  output wire                           held,
  output logic                          forced,    // the held record was forced, not triggered
  output logic [7:0]                    nheld      // records held so far (debug)
);
  // Three down-counters, each loaded only at the restart and each ending on a compare with a constant: P is only a
  // load value, never compared with and never chosen by a compare, so it adds no logic to the paths that end a state.
  //   pre_n   DEPTH - 1 - P (= ~P, no adder): the PRE word stored with pre_n = 0 is its last (DEPTH - P words);
  //   post_n  P: counts in POST only, the crossing's first word being word 1 from it, so the P-th word sees POST_END;
  //   new_n   DEPTH - 2, one bit wider than an address: after DEPTH - 1 words it passes below zero and stops there,
  //           so its top bit is set from the DEPTH-th word since the restart on: the ring is then all new. A flop
  //           bit, not a compare, in front of the forced hold.
  localparam logic [core_pkg::ADDR_W-1:0] POST_END = 2;     // also why P >= TPOS_MIN = 2: the crossing and one more
  localparam logic [core_pkg::ADDR_W:0] NEW_LOAD = core_pkg::DEPTH - 2;
  logic [core_pkg::ADDR_W-1:0] pre_n = ~core_pkg::RST_TPOS, post_n = core_pkg::RST_TPOS;
  logic [core_pkg::ADDR_W:0]   new_n = NEW_LOAD;
  wire  all_new = new_n[core_pkg::ADDR_W];
  logic force_pend = 1'b0;
  initial begin wp = '0; st = core_pkg::ST_PRE; nheld = 8'd0; forced = 1'b0; end
  assign held = (st == core_pkg::ST_HELD);
  assign we   = (tick && !held) || sec;                     // sec follows a word stored in the cycle before: never held
  always_ff @(posedge clk) begin
    if (restart && peak) wp <= {wp[core_pkg::ADDR_W-1:1], 1'b0};
    else if (we) wp <= wp + 1'b1;
    if (restart) begin
      st <= core_pkg::ST_PRE; force_pend <= 1'b0; forced <= 1'b0;
      pre_n <= ~tpos; post_n <= tpos; new_n <= NEW_LOAD;
    end else begin
      if (force_ev) force_pend <= 1'b1;
      if (we && !all_new) new_n <= new_n - 1'b1;
      if (we) case (st)
        core_pkg::ST_PRE:   begin pre_n <= pre_n - 1'b1; if (pre_n == '0) st <= core_pkg::ST_ARMED; end
        core_pkg::ST_ARMED: if (fire && tick) st <= core_pkg::ST_POST;
                            else if (all_new && force_pend && wlast) begin st <= core_pkg::ST_HELD; forced <= 1'b1; nheld <= nheld + 1'b1; end
        core_pkg::ST_POST:  begin post_n <= post_n - 1'b1; if (post_n == POST_END) begin st <= core_pkg::ST_HELD; nheld <= nheld + 1'b1; end end
        default: ;
      endcase
    end
  end
endmodule
`default_nettype wire
