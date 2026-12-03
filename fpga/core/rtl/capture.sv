// The record: a ring of DEPTH (1024) sample pairs that keeps being written until a trigger stops it. P = the
// trigger position (op 0A): samples stored from the trigger crossing on, the crossing included.
//   PRE    DEPTH - P samples, so there is something before the trigger;
//   ARMED  writing, waiting for the trigger;
//   POST   P - 1 more samples after the crossing, then
//   HELD   nothing is written; the oldest sample is at the write pointer and the trigger crossing DEPTH - P after it.
// "restart" (a settings write, or the record has been read) starts over.
// "force" (op 09): the firmware has waited long enough for a trigger. The request is kept until DEPTH samples have
// been stored since the restart (PRE's DEPTH - P and P while ARMED: the whole ring is then newer than the restart);
// if no trigger has come by then the record is HELD as it is and marked forced: DEPTH successive samples, both
// converters at the same moments, oldest at the write pointer, and no trigger crossing in it. A trigger always wins.
`default_nettype none
module capture (
  input  wire                           clk,
  input  wire                           tick,      // a sample is due
  input  wire                           fire,      // ... and it is the trigger crossing
  input  wire                           restart,
  input  wire                           force_ev,  // op 09 arrived (one cycle)
  input  wire  [core_pkg::ADDR_W-1:0]   tpos,      // P of the capture a restart in this cycle starts (cmd_sync.sv)
  output wire                           we,        // write the pair at wp
  output logic [core_pkg::ADDR_W-1:0]   wp,
  output core_pkg::cap_state_e          st,
  output wire                           held,
  output logic                          forced,    // the held record was forced, not triggered
  output logic [7:0]                    nheld      // records held so far (debug)
);
  // Three down-counters, each loaded only at the restart and each ending on a compare with a constant: P is only a
  // load value, never compared with and never chosen by a compare, so it adds no logic to the paths that end a state.
  //   pre_n   DEPTH - 1 - P (= ~P, no adder): the PRE sample stored with pre_n = 0 is its last (DEPTH - P samples);
  //   post_n  P: counts in POST only, the crossing being sample 1 from it, so the P-th sample sees POST_END;
  //   new_n   DEPTH - 1: the DEPTH-th sample since the restart sees 0, and from there on the ring is all new.
  localparam logic [core_pkg::ADDR_W-1:0] POST_END = 2;     // also why P >= TPOS_MIN = 2: the crossing and one more
  logic [core_pkg::ADDR_W-1:0] pre_n = ~core_pkg::RST_TPOS, post_n = core_pkg::RST_TPOS, new_n = '1;
  logic force_pend = 1'b0;
  initial begin wp = '0; st = core_pkg::ST_PRE; nheld = 8'd0; forced = 1'b0; end
  assign held = (st == core_pkg::ST_HELD);
  assign we   = tick && !held;
  always_ff @(posedge clk) begin
    if (we) wp <= wp + 1'b1;
    if (restart) begin
      st <= core_pkg::ST_PRE; force_pend <= 1'b0; forced <= 1'b0;
      pre_n <= ~tpos; post_n <= tpos; new_n <= '1;
    end else begin
      if (force_ev) force_pend <= 1'b1;
      if (we && new_n != '0) new_n <= new_n - 1'b1;
      if (we) case (st)
        core_pkg::ST_PRE:   begin pre_n <= pre_n - 1'b1; if (pre_n == '0) st <= core_pkg::ST_ARMED; end
        core_pkg::ST_ARMED: if (fire) st <= core_pkg::ST_POST;
                            else if (new_n == '0 && force_pend) begin st <= core_pkg::ST_HELD; forced <= 1'b1; nheld <= nheld + 1'b1; end
        core_pkg::ST_POST:  begin post_n <= post_n - 1'b1; if (post_n == POST_END) begin st <= core_pkg::ST_HELD; nheld <= nheld + 1'b1; end end
        default: ;
      endcase
    end
  end
endmodule
`default_nettype wire
