// CAN 2.0 receiver, listen only (classic frames, ISO 11898-1; no CAN FD). It never drives anything: the converter
// sees the bus, the decoder only watches. rx = 1 is recessive (the front end's invert makes that so for CAN-H).
//
// Bit timing. A time quantum (tq) is brp + TIMER_OFS sample ticks, at least CAN_TQ_MIN_CLKS clocks; a bit is SYNC (1 tq) + SEG1 (tseg1 + 1 tq: propagation
// and phase 1) + SEG2 (tseg2 + 1 tq), sampled once at the end of SEG1.
//   hard sync: a recessive-to-dominant edge while the bus is idle, waiting, or in the intermission restarts the bit
//              (the prescaler too: the sync is as fine as one sample tick);
//   resync:    the same edge inside a frame, at most once per bit, outside SYNC: in SEG1 it lengthens SEG1 by the
//              phase error, in SEG2 it shortens SEG2, both limited to SJW (sjw + 1 tq).
// Frame. Destuffing from SOF to the end of the CRC (a 6th equal bit is a stuff error); CRC-15 over SOF..data,
// checked by running the received CRC through it as well (remainder 0); fixed-form checks on the CRC delimiter,
// ACK delimiter and EOF; a recessive ACK slot (nobody acknowledged) is flagged, not fatal. A stuff or form error ends
// the frame: its record goes out with what was received and the field it failed in, and the decoder waits for 11
// recessive bits. The SOF timestamp and the data go to the record memory (rec_ram: one BSRAM shared with nothing
// else) as they come: word CAN_RAM_TS = timestamp low half (high half in the next word), then the data from
// CAN_RAM_DATA on, two bytes per word, the earlier byte high. Every byte is written as it completes: the first of a
// word lands in the word's low byte (the high byte then holds bits of the word before), and the second rewrites the
// whole word. So whatever count of whole bytes a frame stops at (nwhole), those bytes are in the memory: an odd
// count's last byte is the low byte of its word, as for a frame whose DLC is odd. A stuff error that comes fewer than
// CAN_FLAG_REACH bits after the last whole byte's last bit sets last_unsure: the error flag may have begun inside that
// byte (the 6th equal bit is the error, so at most CAN_FLAG_REACH flag bits come before it). A standard
// frame's 11 identifier bits are id[10:0]; the bits above are not cleared. Fault confinement (TEC/REC, error passive, bus off) is not here: a node that
// never transmits does not need it.
`default_nettype none
module can_rx (
  input  wire        clk,
  input  wire        en_in,        // decoder enable (registered here, next to its loads)
  input  wire        sen_in,       // sample tick (registered here as well)
  input  wire        rx,
  input  wire [bus_pkg::CAN_T_BRP_W-1:0] brp,
  input  wire [3:0]  tseg1,
  input  wire [2:0]  tseg2,
  input  wire [1:0]  sjw,
  input  wire [bus_pkg::TS_W-1:0] ts,
  output logic       ev_sof,       // one cycle: SOF sampled
  output logic       ev,           // one cycle: a frame (or what came of it) is complete
  output logic       ev_err,       // ... with an error flag set
  output logic [28:0] id,          // standard: id[10:0]; extended: {base 11, extension 18}
  output logic       ide,
  output logic       rtr,
  output logic [3:0] dlc,
  output logic [3:0] nbytes,       // data bytes in the record: 0 for RTR, DLC above 8 counts as 8
  output logic [3:0] nwhole,       // ... of those, the ones received whole (bus_pkg CAN_W2_NWHOLE)
  output logic       f_stuff, f_crc, f_form, f_ack,
  output bus_pkg::can_field_e field,   // where the frame ended (CF_EOF when complete)
  output logic       last_unsure,  // the last whole byte may hold error-flag bits (bus_pkg CAN_W2_LAST_UNSURE)
  // data bits for can_match, registered (one clock after the sample point): d_take (one clock) gives d_bit, and
  // d_byte_end when it was a byte's last; d_idx (not registered) names the next data bit from the first, still
  // between sample points (it has moved on when d_take comes)
  output logic       d_take,
  output logic       d_bit,
  output logic       d_byte_end,
  output wire  [5:0] d_idx,
  // record memory, write side
  output logic       ram_we,
  output logic [3:0] ram_wa,
  output logic [15:0] ram_wd
);
  (* keep *) logic en = 1'b0;                         // local copies: kept apart from the other decoders'
  (* keep *) logic sen = 1'b0;
  always_ff @(posedge clk) begin en <= en_in; sen <= sen_in; end
  // ---------------- bit timing
  bus_pkg::can_bitseg_e ph = bus_pkg::CB_SYNC;
  bus_pkg::can_field_e  fs = bus_pkg::CF_WAIT;
  localparam int BW = bus_pkg::CAN_T_BRP_W;
  logic [BW:0] pcnt = '1;                              // count-down; the top bit is set once it has run out
  wire        pzero = pcnt[BW];                      // this sample tick ends a tq
  logic [4:0] qc = 5'd0, s1_end = 5'd0;
  logic [2:0] s2_end = 3'd0;
  logic       rx_d = 1'b1, edge_seen = 1'b0, resynced = 1'b0, bit_ev = 1'b0, bit_v = 1'b1;
  logic hard_ok = 1'b1;                                // outside a frame: edges hard-sync (registered: fs changes
                                                       // one clock after a sample point, edges come much later)
  logic fall = 1'b0, rx_q = 1'b1;                      // recessive -> dominant at the last sample tick, and that
                                                       // tick's level (registered: the bit timing works one tick late)
  wire tq      = sen && pzero;
  wire do_rs   = edge_seen && !resynced && !hard_ok;
  // The resync arithmetic and the segment-end compares are registered (two stages): they depend only on values
  // that change at tq ticks, and a tq is at least CAN_TQ_MIN_CLKS clocks long, so they have settled by the next tick.
  logic [4:0] sj = 5'd1, s1_ext = 5'd0, s2_short = 5'd0;
  logic       s2_jump = 1'b0, hit1 = 1'b0, hit1x = 1'b0, hit2 = 1'b0;
  wire  [4:0] e1  = qc + 5'd1;                         // phase error of an edge in SEG1 (late edge)
  always_ff @(posedge clk) begin
    sj       <= {3'd0, sjw} + 5'd1;
    s1_ext   <= s1_end + ((e1 < sj) ? e1 : sj);        // SEG1 lengthened by min(error, SJW)
    s2_jump  <= ({2'd0, s2_end} - qc) <= sj;           // early edge: SEG2 can end here (error <= SJW)
    s2_short <= {2'd0, s2_end} - sj;                   // ... else SEG2 shortened by SJW
    hit1     <= (qc == s1_end);                        // the last tq of SEG1
    hit1x    <= (qc == s1_ext);                        // ... of SEG1 lengthened by this bit's resync
    hit2     <= (qc == {2'd0, s2_end});                // the last tq of SEG2
  end
  always_ff @(posedge clk) hard_ok <= (fs == bus_pkg::CF_WAIT) || (fs == bus_pkg::CF_IDLE) || (fs == bus_pkg::CF_IFS);
  logic ts_hi_take = 1'b0;                             // the timestamp's high half is written one clock after the low
  logic ts_lo_take = 1'b0;
  always_ff @(posedge clk) begin
    bit_ev <= 1'b0; ts_lo_take <= 1'b0; ts_hi_take <= ts_lo_take;
    // rx_d is not followed while off (unlike the other decoders): a stale level can only give one hard sync in CF_WAIT,
    // which waits for CAN_IDLE_BITS recessive bits anyway; following it cost the fs paths 15 of 16 seeds -> 10 (sweep).
    if (!en) begin ph <= bus_pkg::CB_SYNC; edge_seen <= 1'b0; end
    else if (sen) begin
      rx_d <= rx; rx_q <= rx_d; fall <= rx_d && !rx;
      if (fall && hard_ok) begin                       // hard sync: this tick starts SYNC
        pcnt <= {1'b0, brp}; ph <= bus_pkg::CB_SEG1; qc <= 5'd0;
        s1_end <= {1'b0, tseg1}; s2_end <= tseg2; resynced <= 1'b1; edge_seen <= 1'b0; ts_lo_take <= 1'b1;
      end else begin
        pcnt <= pzero ? {1'b0, brp} : pcnt - 1'b1;
        if (fall) edge_seen <= 1'b1;
        if (tq) begin
          edge_seen <= fall;
          case (ph)
            bus_pkg::CB_SYNC: begin ph <= bus_pkg::CB_SEG1; qc <= 5'd0; resynced <= 1'b0;
                                    s1_end <= {1'b0, tseg1}; s2_end <= tseg2; end
            bus_pkg::CB_SEG1: begin
              if (do_rs) begin s1_end <= s1_ext; resynced <= 1'b1; end
              if (do_rs ? hit1x : hit1) begin ph <= bus_pkg::CB_SEG2; qc <= 5'd0; bit_ev <= 1'b1; bit_v <= rx_q; end
              else qc <= qc + 5'd1;
            end
            default: begin                             // SEG2
              if (do_rs && s2_jump) begin              // the edge is the next bit's SYNC
                ph <= bus_pkg::CB_SEG1; qc <= 5'd0; resynced <= 1'b1; s1_end <= {1'b0, tseg1}; s2_end <= tseg2;
              end else begin
                if (do_rs) begin s2_end <= s2_short[2:0]; resynced <= 1'b1; end
                if (hit2 && !do_rs) ph <= bus_pkg::CB_SYNC; else qc <= qc + 5'd1;   // a shortened SEG2 still ends after qc
              end
            end
          endcase
        end
      end
    end
  end

  // ---------------- frame
  // The frame logic acts once per bit (bit_ev). What it decides from (field end, CRC on, the data length) is
  // registered from the still state between sample points: fs and fc change one clock after a sample point and
  // the next one is a whole bit later.
  logic [14:0] crc = 15'd0;
  logic [6:0]  fc = 7'd0;                              // bit within the field
  logic [3:0]  rc = 4'd0;                              // recessive bits in a row (CF_WAIT)
  logic [2:0]  run = 3'd0;                             // equal bits in a row (stuffing)
  logic        last = 1'b0, stuff_nxt = 1'b0, st_on = 1'b0, rtr_a = 1'b0;
  logic        f_end = 1'b0, crc_on = 1'b0, idle_ok = 1'b0, run_full = 1'b0;
  logic [6:0]  dbits_last = 7'd0, f_last, f_last_r = 7'd0;
  logic [15:0] dsh = 16'd0;                            // data bits of the current word
  // bits on the line since the last data byte's last bit (stuff bits too), up to CAN_FLAG_REACH: a stuff error that
  // comes sooner may have taken error-flag bits into that byte (bus_pkg CAN_W2_LAST_UNSURE)
  localparam int AFT_W = $clog2(bus_pkg::CAN_FLAG_REACH + 1);
  logic [AFT_W-1:0] aft = '0;
  logic        aft_full = 1'b0;                       // aft has reached CAN_FLAG_REACH (registered)
  logic        any_whole = 1'b0;                      // nwhole != 0 (registered)
  logic        d_we = 1'b0, dw_now = 1'b0;           // dw_now: a data bit at this sample point ends a byte
  logic        byte_end = 1'b0;                       // ... the bit within the field is a byte's last (any field)
  logic [3:0]  d_wa = 4'd0;
  logic [15:0] d_wd = 16'd0;
  wire  [14:0] crc_n = {crc[13:0], 1'b0} ^ ((bit_v ^ crc[14]) ? bus_pkg::CAN_CRC_POLY : 15'd0);
  always_comb case (fs)
      bus_pkg::CF_ID_A: f_last = 7'(bus_pkg::CAN_ID_A_BITS - 1);
      bus_pkg::CF_ID_B: f_last = 7'(bus_pkg::CAN_ID_B_BITS - 1);
      bus_pkg::CF_DLC:  f_last = 7'(bus_pkg::CAN_DLC_BITS - 1);
      bus_pkg::CF_DATA: f_last = dbits_last;
      bus_pkg::CF_CRC:  f_last = 7'(bus_pkg::CAN_CRC_BITS - 1);
      bus_pkg::CF_EOF:  f_last = 7'(bus_pkg::CAN_EOF_BITS - 1);
      bus_pkg::CF_IFS:  f_last = 7'(bus_pkg::CAN_IFS_BITS - 2);   // the last intermission bit is taken in CF_IDLE
      default:          f_last = 7'd0;                 // one-bit fields
    endcase
  // the next field for either value of the coming bit, registered between sample points, from the one-hot field
  // (in_f): an OR of one term per field, each a single bit of in_f gated by its condition
  function automatic bus_pkg::can_field_e can_next(input logic [bus_pkg::CAN_FIELDS-1:0] f, input logic b, input logic fend,
                                                   input logic idle, input logic nodata);    // nodata: no data field after this DLC bit
    logic [bus_pkg::CAN_FIELD_W-1:0] v;
    v = '0;                                              // CF_WAIT, also for no field (cannot happen)
    if (f[bus_pkg::CF_WAIT])    v = v | ((b && idle) ? bus_pkg::CF_IDLE : bus_pkg::CF_WAIT);
    if (f[bus_pkg::CF_IDLE])    v = v | (!b ? bus_pkg::CF_ID_A : bus_pkg::CF_IDLE);
    if (f[bus_pkg::CF_ID_A])    v = v | (fend ? bus_pkg::CF_SRR : bus_pkg::CF_ID_A);
    if (f[bus_pkg::CF_SRR])     v = v | bus_pkg::CF_IDE;
    if (f[bus_pkg::CF_IDE])     v = v | (b ? bus_pkg::CF_ID_B : bus_pkg::CF_R0);
    if (f[bus_pkg::CF_ID_B])    v = v | (fend ? bus_pkg::CF_RTR : bus_pkg::CF_ID_B);
    if (f[bus_pkg::CF_RTR])     v = v | bus_pkg::CF_R1;
    if (f[bus_pkg::CF_R1])      v = v | bus_pkg::CF_R0;
    if (f[bus_pkg::CF_R0])      v = v | bus_pkg::CF_DLC;
    if (f[bus_pkg::CF_DLC])     v = v | (!fend ? bus_pkg::CF_DLC : nodata ? bus_pkg::CF_CRC : bus_pkg::CF_DATA);
    if (f[bus_pkg::CF_DATA])    v = v | (fend ? bus_pkg::CF_CRC : bus_pkg::CF_DATA);
    if (f[bus_pkg::CF_CRC])     v = v | (fend ? bus_pkg::CF_CRC_DEL : bus_pkg::CF_CRC);
    if (f[bus_pkg::CF_CRC_DEL]) v = v | (b ? bus_pkg::CF_ACK : bus_pkg::CF_WAIT);
    if (f[bus_pkg::CF_ACK])     v = v | bus_pkg::CF_ACK_DEL;
    if (f[bus_pkg::CF_ACK_DEL]) v = v | (b ? bus_pkg::CF_EOF : bus_pkg::CF_WAIT);
    if (f[bus_pkg::CF_EOF])     v = v | (fend ? bus_pkg::CF_IFS : !b ? bus_pkg::CF_WAIT : bus_pkg::CF_EOF);
    if (f[bus_pkg::CF_IFS])     v = v | (!b ? bus_pkg::CF_WAIT : fend ? bus_pkg::CF_IDLE : bus_pkg::CF_IFS);
    can_next = bus_pkg::can_field_e'(v);
  endfunction
  bus_pkg::can_field_e nxt0 = bus_pkg::CF_WAIT, nxt1 = bus_pkg::CF_WAIT;
  logic form_if0 = 1'b0, eof_end = 1'b0;                // a 0 now is a form error; this bit ends the frame
  logic nodata0 = 1'b0;                                 // RTR, or the DLC so far is 0 (a 0 last DLC bit: no data)
  logic nodata1 = 1'b0;                                 // RTR (a 1 last DLC bit: data unless RTR)
  logic [bus_pkg::CAN_FIELDS-1:0] in_f = '0;   // fs one-hot, registered: the field's own update below tests
                                                       // one bit instead of decoding fs (still between sample points)
  initial begin ev_sof = 1'b0; ev = 1'b0; ev_err = 1'b0; id = '0; ide = 1'b0; rtr = 1'b0; dlc = 4'd0; nbytes = 4'd0; nwhole = 4'd0;
                f_stuff = 1'b0; f_crc = 1'b0; f_form = 1'b0; f_ack = 1'b0; field = bus_pkg::CF_WAIT;
                last_unsure = 1'b0; end
  always_ff @(posedge clk) begin
    // registered decisions (still between sample points)
    f_last_r   <= f_last;                              // (two stages: a bit is many clocks long)
    for (int f = 0; f < bus_pkg::CAN_FIELDS; f++) in_f[f] <= (fs == bus_pkg::can_field_e'(f));
    f_end      <= (fc == f_last_r);
    byte_end   <= (fc[2:0] == 3'd7);
    dw_now     <= (fs == bus_pkg::CF_DATA) && (fc[2:0] == 3'd7);
    crc_on     <= (fs >= bus_pkg::CF_ID_A) && (fs <= bus_pkg::CF_CRC);
    idle_ok    <= (rc == 4'(bus_pkg::CAN_IDLE_BITS - 1));
    run_full   <= (run == 3'(bus_pkg::CAN_STUFF_RUN - 1));
    aft_full   <= (aft == AFT_W'(bus_pkg::CAN_FLAG_REACH));
    any_whole  <= (nwhole != 4'd0);
    form_if0   <= (fs == bus_pkg::CF_CRC_DEL) || (fs == bus_pkg::CF_ACK_DEL) || (fs == bus_pkg::CF_EOF && !f_end);
    eof_end    <= (fs == bus_pkg::CF_EOF) && f_end;
    nodata0    <= rtr || (dlc[2:0] == 3'd0);
    nodata1    <= rtr;
    nxt0       <= can_next(in_f, 1'b0, f_end, idle_ok, nodata0);   // in_f: fs two clocks on, f_end three: a bit is
    nxt1       <= can_next(in_f, 1'b1, f_end, idle_ok, nodata1);   // >= 3 tq of >= CAN_TQ_MIN_CLKS clocks
    nbytes     <= rtr ? 4'd0 : (dlc > 4'(bus_pkg::CAN_DATA_MAX) ? 4'(bus_pkg::CAN_DATA_MAX) : dlc);
    dbits_last <= {nbytes, 3'd0} - 7'd1;
    ev_sof <= 1'b0; ev <= 1'b0; ev_err <= 1'b0;
    d_we <= bit_ev && !stuff_nxt && dw_now && en; d_wd <= {dsh[14:0], bit_v}; d_wa <= 4'(bus_pkg::CAN_RAM_DATA) + {2'd0, fc[5:4]};
    if (!en) begin fs <= bus_pkg::CF_WAIT; rc <= 4'd0; stuff_nxt <= 1'b0; st_on <= 1'b0; end
    else if (bit_ev) begin
      if (stuff_nxt) begin                             // a stuff bit: must differ, then it is dropped
        stuff_nxt <= 1'b0;
        if (bit_v == last) begin
          f_stuff <= 1'b1; field <= fs; ev <= 1'b1; ev_err <= 1'b1; last_unsure <= any_whole && !aft_full;
          fs <= bus_pkg::CF_WAIT; rc <= 4'd0; st_on <= 1'b0;
        end else begin last <= bit_v; run <= 3'd1; end
        if (!aft_full) aft <= aft + 1'b1;
      end else begin
        if (st_on) begin
          last <= bit_v;
          if (bit_v == last) begin run <= run + 3'd1; stuff_nxt <= run_full; end
          else run <= 3'd1;
        end
        if (crc_on) crc <= crc_n;
        fc <= f_end ? 7'd0 : fc + 7'd1;
        // one field each (in_f is one-hot): every branch is a test of one registered bit
        if (in_f[bus_pkg::CF_WAIT]) begin if (!bit_v) rc <= 4'd0; else if (!idle_ok) rc <= rc + 4'd1; end
        if (in_f[bus_pkg::CF_IDLE] && !bit_v) begin    // SOF (a 0 stepped into an all-zero CRC leaves it 0)
          fc <= 7'd0; crc <= 15'd0; st_on <= 1'b1; last <= 1'b0; run <= 3'd1;
          ev_sof <= 1'b1; id <= '0; ide <= 1'b0; rtr <= 1'b0; dlc <= 4'd0; nwhole <= 4'd0;
          f_stuff <= 1'b0; f_crc <= 1'b0; f_form <= 1'b0; f_ack <= 1'b0; last_unsure <= 1'b0;
        end
        if (in_f[bus_pkg::CF_ID_A] || in_f[bus_pkg::CF_ID_B]) id <= {id[27:0], bit_v};
        if (in_f[bus_pkg::CF_SRR]) rtr_a <= bit_v;
        if (in_f[bus_pkg::CF_IDE]) begin if (bit_v) ide <= 1'b1; else rtr <= rtr_a; end
        if (in_f[bus_pkg::CF_RTR]) rtr <= bit_v;
        if (in_f[bus_pkg::CF_DLC]) dlc <= {dlc[2:0], bit_v};
        if (in_f[bus_pkg::CF_DATA]) dsh <= {dsh[14:0], bit_v};
        if (in_f[bus_pkg::CF_DATA] && byte_end) begin nwhole <= nwhole + 4'd1; aft <= '0; end   // a data byte complete (not a stuff bit)
        else if (!aft_full) aft <= aft + 1'b1;
        if (in_f[bus_pkg::CF_CRC] && f_end) begin st_on <= 1'b0; f_crc <= (crc_n != 15'd0); end
        if (in_f[bus_pkg::CF_ACK]) f_ack <= bit_v;
        if (in_f[bus_pkg::CF_IFS] && !bit_v) rc <= 4'd0;   // overload frame: wait for idle
        if (bit_v) fs <= nxt1; else fs <= nxt0;
        // form error (a dominant delimiter or EOF bit; a dominant last EOF bit is an overload, not an error), or the
        // frame's end: the record goes out
        if (form_if0 && !bit_v) begin f_form <= 1'b1; field <= fs; ev <= 1'b1; ev_err <= 1'b1; rc <= 4'd0; end
        else if (eof_end) begin field <= fs; ev <= 1'b1; ev_err <= f_crc || f_ack; end
      end
    end
  end
  initial begin d_take = 1'b0; d_bit = 1'b0; d_byte_end = 1'b0; end
  always_ff @(posedge clk) begin
    d_take     <= en && bit_ev && !stuff_nxt && in_f[bus_pkg::CF_DATA];
    d_bit      <= bit_v;
    d_byte_end <= (fc[2:0] == 3'd7);
  end
  assign d_idx = fc[5:0];
  // record memory writes: the SOF timestamp (two clocks) or a data word
  initial begin ram_we = 1'b0; ram_wa = 4'd0; ram_wd = 16'd0; end
  always_ff @(posedge clk) begin
    ram_we <= ts_lo_take || ts_hi_take || d_we;
    if (ts_lo_take)      begin ram_wa <= 4'(bus_pkg::CAN_RAM_TS);     ram_wd <= ts[0 +: bus_pkg::TS_W/2]; end
    else if (ts_hi_take) begin ram_wa <= 4'(bus_pkg::CAN_RAM_TS + 1); ram_wd <= ts[bus_pkg::TS_W/2 +: bus_pkg::TS_W/2]; end
    else                 begin ram_wa <= d_wa; ram_wd <= d_wd; end
  end
endmodule
`default_nettype wire
