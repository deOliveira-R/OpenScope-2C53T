// OpenScope capture core for the FNIRSI 2C53T: the constants and types every module shares.
// This file is the one place where the SPI protocol's numbers live.
`default_nettype none
package core_pkg;
  // ---- opcodes (first byte of a frame)
  localparam logic [7:0] OP_TIMEBASE = 8'h01;   // 01 vv  timebase code
  localparam logic [7:0] OP_LEGACY02 = 8'h02;   // 02 vv  accepted, no effect (the firmware's arm burst sends 02 03)
  localparam logic [7:0] OP_LIVE     = 8'h03;   // 03     byte 2 = converter A now, byte 4 = B now; 5..8 extremes since the op 03 before
  localparam logic [7:0] OP_REC_A    = 8'h04;   // 04     record of converter A
  localparam logic [7:0] OP_REC_B    = 8'h05;   // 05     record of converter B
  localparam logic [7:0] OP_SOURCE   = 8'h06;   // 06 vv  trigger source, bit 0: 0 = A, 1 = B
  localparam logic [7:0] OP_EDGE     = 8'h07;   // 07 vv  bits 1:0 edge mode, bits 7:4 hysteresis in codes
  localparam logic [7:0] OP_LEVEL    = 8'h08;   // 08 vv  trigger level, raw code
  localparam logic [7:0] OP_FORCE    = 8'h09;   // 09     hold a record without a trigger (see capture.sv); not a register
  localparam logic [7:0] OP_TPOS     = 8'h0A;   // 0A hh ll  trigger position P, hh = high byte (see TPOS_*); taken after ll
  localparam logic [7:0] OP_ACQ      = 8'h0B;   // 0B vv  acquisition mode (ACQ_*): peak-detect records (D9)
  // E0..EF exist only in OpenScope's core. Never send them to another design.
  localparam logic [7:0] OP_DBG_STAT = 8'hE0;   // E0     status block
  localparam logic [7:0] OP_DBG_T50  = 8'hE1;   // E1 vv  bench: 50 MS/s sample cycles
  localparam logic [7:0] OP_IDENT    = 8'hE2;   // E2     which core is this, and what can it do
  // (Every other opcode is ignored.)
  // Rule for every reply: bit 7 of byte 1 is 0. That bit leaves before the opcode has been taken in.

  localparam logic [7:0] REPLY_FIRST = 8'h80;   // byte 0 of every reply
  localparam logic [7:0] DBG_HEAD    = 8'hB5;   // E0 block: first and last byte
  localparam logic [7:0] DBG_TAIL    = 8'h5B;
  localparam logic [7:0] TB_50MS     = 8'h05;   // the timebase code with the converters at 50 MHz

  // ---- reg 07 (OP_EDGE): value = (hysteresis << EDGE_HYS_SHIFT) | edge mode
  localparam logic [7:0] EDGE_EITHER   = 8'h00;   // either direction (what the arm burst writes)
  localparam logic [7:0] EDGE_RISING   = 8'h02;   // rising only
  localparam logic [7:0] EDGE_FALLING  = 8'h03;   // falling only
  localparam logic [7:0] EDGE_MODE_MASK = 8'h03;
  localparam int EDGE_HYS_SHIFT = 4;              // hysteresis in codes, bits 7:4

  // ---- ops 04 / 05: bytes 1-2 of the reply (the seam), then the samples
  localparam logic [7:0] SEAM_VALID    = 8'h04;   // byte 1 bit 2: bytes 1-2 hold the seam of a held record
  localparam logic [7:0] SEAM_HI_MASK  = 8'h03;   // byte 1 bits 1:0 = seam bits 9:8; byte 2 = seam bits 7:0
  localparam logic [7:0] SEAM_FORCED   = 8'h08;   // byte 1 bit 3, with SEAM_VALID: the record was held by op 09, not by a trigger
  // SEAM_PEAK: the record holds (min, max) pairs of words, a peak-detect record (ACQ_PEAK).
  // Bits 5:4 stay free for seam bits 11:10 of a deeper record (the 4096 prototype put them there). A firmware that
  // knows only D8 masks bits 7:4 (F4) and so reads a peak record as "no seam given": it never takes the pairs for
  // samples. Every free bit of byte 1 lies in that mask, so no choice would show it a valid seam.
  localparam logic [7:0] SEAM_PEAK     = 8'h40;   // byte 1 bit 6, with SEAM_VALID: a peak-detect record (D9)
  localparam logic [7:0] SEAM_B1_MASK  = 8'hB4;   // byte 1 & this == SEAM_VALID, else no seam is given
  localparam int SEAM_I_HI = 1;                   // reply byte with the flags and seam bits 9:8
  localparam int SEAM_I_LO = 2;                   // reply byte with seam bits 7:0
  localparam int REC_FIRST_SAMPLE = 3;            // reply byte of sample 0
  localparam int LIVE_BYTE_A = 2;                 // op 03: reply byte of converter A
  localparam int LIVE_BYTE_B = 4;                 // op 03: reply byte of converter B
  // op 03 from D8 on (CAP_RPEAK): the minimum and maximum of every sample of each converter since the op 03 before
  // (live_peak.sv says which samples those are). An op 03 starts a new interval whether or not these bytes are read.
  localparam int LIVE_I_MIN_A = 5;                // op 03: reply byte of converter A's minimum
  localparam int LIVE_I_MAX_A = 6;                // ... A's maximum
  localparam int LIVE_I_MIN_B = 7;                // ... B's minimum
  localparam int LIVE_I_MAX_B = 8;                // ... B's maximum: the last byte of op 03
  // An interval without a sample (it lay wholly in a reset: PLL not locked) reads min > max: these two.
  localparam logic [7:0] LIVE_EMPTY_MIN = 8'hFF;  // the highest code: every sample is at or below it
  localparam logic [7:0] LIVE_EMPTY_MAX = 8'h00;  // the lowest code

  // ---- op E0: reply bytes of the status block
  localparam int DBG_I_HEAD = 3;                  // B5
  localparam int DBG_I_TAG = 4;
  localparam int DBG_I_STATE = 5;                 // lock, pair held, edge[1:0], 0, forced, capture state
  localparam int DBG_I_TB = 6;
  localparam int DBG_I_SRC = 7;
  localparam int DBG_I_LVL = 8;
  localparam int DBG_I_WP_HI = 9;
  localparam int DBG_I_WP_LO = 10;
  localparam int DBG_I_NHELD = 11;                // records held so far
  localparam int DBG_I_TAIL = 12;                 // 5B
  localparam int DBG_I_T50 = 13;
  localparam int DBG_I_EDGE = 14;                 // {hysteresis, 00, edge}
  localparam int DBG_I_NLOST = 15;                // times the PLL lost lock
  localparam int DBG_I_TPOS_HI = 16;              // trigger position P (op 0A, as clamped), bits 15:8
  localparam int DBG_I_TPOS_LO = 17;              // ... bits 7:0
  localparam int DBG_I_ACQ = 18;                  // reg 0B as written (ACQ_* bits; D9); the bytes after it are 00
  localparam logic [7:0] DBG_STATE_LOCK = 8'h80;  // state byte: PLL locked
  localparam logic [7:0] DBG_STATE_PAIR = 8'h40;  // state byte: this frame belongs to a held pair
  localparam logic [7:0] DBG_STATE_FORCED = 8'h04;   // state byte: the held record was forced (op 09)
  localparam logic [7:0] DBG_STATE_CAP_MASK = 8'h03;   // state byte: capture state (ST_*)
  localparam int DBG_STATE_EDGE_SHIFT = 4;        // state byte bits 5:4: edge mode

  // ---- identity (op E2): bytes 2..8 of the reply
  localparam logic [7:0] ID_MAGIC0   = 8'h4F;   // 'O'
  localparam logic [7:0] ID_MAGIC1   = 8'h53;   // 'S'
  localparam logic [7:0] PROTO_VER   = 8'h01;   // changes when a firmware written for the old one would misread
  localparam int ID_I_MAGIC0 = 2;                 // reply bytes of the identity
  localparam int ID_I_MAGIC1 = 3;
  localparam int ID_I_PROTO = 4;
  localparam int ID_I_TAG = 5;
  localparam int ID_I_CAPS = 6;
  localparam int ID_I_DEPTH = 7;                  // log2 of the record length
  localparam int ID_I_CHECK = 8;                  // XOR of bytes ID_I_MAGIC0..ID_I_DEPTH
  // capability bits
  localparam logic [7:0] CAP_SEAM    = 8'h01;   // ops 04/05 carry the seam in bytes 1-2
  localparam logic [7:0] CAP_EDGE    = 8'h02;   // reg 07: trigger direction and hysteresis
  localparam logic [7:0] CAP_REAL50  = 8'h04;   // timebase 05 clocks the converters at a real 50 MHz
  localparam logic [7:0] CAP_LOCKRST = 8'h08;   // capture held until the PLL has locked; E0 byte 15 counts losses
  localparam logic [7:0] CAP_FORCE   = 8'h10;   // op 09 holds a record without a trigger; byte 1 bit 3 of ops 04/05 marks it
  localparam logic [7:0] CAP_TPOS    = 8'h20;   // op 0A sets the trigger position; E0 bytes 16-17 read it back
  localparam logic [7:0] CAP_PEAK    = 8'h40;   // op 0B: peak-detect records; byte 1 bit 6 of ops 04/05 marks one; E0 byte 18
  localparam logic [7:0] CAP_RPEAK   = 8'h80;   // op 03 bytes 5-8: each converter's min and max since the op 03 before
  // Every bit of this byte is now taken: a further capability needs a second capability byte.
  localparam logic [7:0] CAPS        = CAP_SEAM | CAP_EDGE | CAP_REAL50 | CAP_LOCKRST | CAP_FORCE | CAP_TPOS | CAP_PEAK | CAP_RPEAK;

  // ---- SPI framing
  // The SPI slave tells reply bytes 0 .. 2^BYTE_I_W - 1 apart; later ones count as the last. It must reach the
  // highest single byte position above (DBG_I_ACQ); the samples of ops 04/05 need only "REC_FIRST_SAMPLE or later".
  localparam int BYTE_I_W = 5;                    // reply bytes 0..31 told apart

  // ---- clock and record geometry
  localparam int CLK_HZ = 125000000;             // the core clock: 25 MHz reference x 5
  localparam int RATE50_HZ = 50000000;           // sample rate at TB_50MS (converters clocked at 50 MHz)
  localparam int TB_CODES = 21;                  // timebase codes 0x00..0x14; larger codes act as 0x14
  localparam int ADDR_W = 10;                               // 1024 samples per record
  localparam int DEPTH = 1 << ADDR_W;            // samples per record
  // Trigger position (op 0A): P = samples stored from the trigger crossing on, the crossing included. A held
  // record then has DEPTH - P samples before the crossing, which sits at (seam + DEPTH - P) mod DEPTH.
  // A request outside TPOS_MIN..TPOS_MAX is clamped to the nearer end (cmd.sv, tpos_clamp below).
  localparam int TPOS_MIN = 2;                   // the crossing and at least one sample after it
  localparam int TPOS_MAX = DEPTH - 1;           // at least one sample before the crossing
  localparam logic [ADDR_W-1:0] RST_TPOS = DEPTH / 2;   // until op 0A: the crossing in the middle, as in D6 and before
  localparam int TRIG_INDEX = DEPTH - RST_TPOS;  // a held record's trigger crossing, counted from the seam, until op 0A
  // ---- peak detect (op 0B, ACQ_PEAK; D9)
  // A peak-detect record stores per point the minimum and the maximum of each converter over every converter sample
  // since the point before (peak.sv says which samples exactly): two words, {B min, A min} at an even address,
  // then {B max, A max}. A record then holds DEPTH / 2 points. P (op 0A) counts points in such a record: the register
  // keeps the request clamped to TPOS_MIN..TPOS_MAX whatever the mode, and a peak record uses P or TPOS_MAX_PEAK,
  // whichever is smaller (P = 600 is 511 points in a peak record and 600 samples again in a normal one; E0 reads
  // the register, 600). The crossing point's min word is at (seam + DEPTH - 2P) mod DEPTH, its max word after it.
  // A point with no converter sample in it (only right after the converter clocks change from 50 MS/s:
  // M50_SWITCH_CYCLES) reads min > max: LIVE_EMPTY_MIN, LIVE_EMPTY_MAX.
  localparam logic [7:0] ACQ_PEAK = 8'h01;       // reg 0B bit 0: peak-detect records where the timebase allows them
  // Two memory writes per point need two core clock cycles per point: a divider of at least this, and not the
  // 50 MS/s timebase (its samples follow the converter clock, two or three cycles apart). Below it, and at
  // TB_50MS, ACQ_PEAK is ignored: the records are normal and their header says so (tb_room below).
  localparam int PEAK_MIN_DIV = 2;               // core clock cycles per point that its two writes need
  localparam int TPOS_MAX_PEAK = DEPTH / 2 - 1;  // at least one point before the crossing point
  localparam int READY_PULSE_CYCLES = 1023;      // PC0 low for this many core clock cycles (8.2 us) when a pair starts
  // After the converter clocks change between 125 and 50 MHz, the input registers hold no sample for this many cycles
  // (adc_front.sv va/vb). In tb/tb.sv (converter output delay 2..4 ns, outputs in mid-change for 4 ns after each
  // 50 MHz period) an output in mid-change reached cha_q/chb_q up to 9 cycles after m50 fell (the last 50 MHz edges
  // and the first 125 MHz one); 10 keeps every one out; one more for margin.
  localparam int M50_SWITCH_CYCLES = 11;
  localparam int LOCK_OK_CYCLES = 255;           // the PLL must stay locked this many cycles (2 us) before the capture runs

  // ---- capture state, as the E0 block shows it
  typedef enum logic [1:0] {
    ST_PRE   = 2'd0,    // filling the part before the trigger
    ST_ARMED = 2'd1,    // waiting for the trigger
    ST_POST  = 2'd2,    // filling the part after it
    ST_HELD  = 2'd3     // record frozen until it has been read
  } cap_state_e;

  // ---- the registers the firmware writes
  typedef struct packed {
    logic [7:0] tb;          // timebase code
    logic [7:0] src;         // trigger source (bit 0)
    logic [7:0] lvl;         // trigger level
    logic [1:0] edge_mode;   // 00 either direction, 10 rising only, 11 falling only
    logic [3:0] hys;         // hysteresis of the one-direction modes, in codes
    logic [2:0] t50a;        // 50 MS/s: sample cycle of converter A (debug)
    logic [2:0] t50b;        // 50 MS/s: sample cycle of converter B (debug)
    logic [ADDR_W-1:0] tpos; // trigger position P (op 0A), already clamped to TPOS_MIN..TPOS_MAX
    logic       acq_peak;    // reg 0B: ACQ_PEAK requested
    logic       tb_room;     // tb_room(tb): the timebase leaves room for peak (kept with tb by cmd.sv)
  } cfg_t;
  localparam logic [7:0] RST_TB  = 8'h08;
  localparam logic [7:0] RST_SRC = 8'h00;
  localparam logic [7:0] RST_LVL = 8'h80;

  // op 0A: the 16-bit request -> P. Compared at its full width, so a request above TPOS_MAX clamps to it
  // instead of wrapping into the record.
  function automatic logic [ADDR_W-1:0] tpos_clamp(input logic [15:0] v);
    if ((v >> ADDR_W) != 0 || v[ADDR_W-1:0] > ADDR_W'(TPOS_MAX)) tpos_clamp = ADDR_W'(TPOS_MAX);
    else if (v[ADDR_W-1:0] < ADDR_W'(TPOS_MIN))                  tpos_clamp = ADDR_W'(TPOS_MIN);
    else                                                         tpos_clamp = v[ADDR_W-1:0];
  endfunction

  // timebase code -> how many 125 MHz cycles per stored sample
  function automatic logic [17:0] tb_divider(input logic [7:0] tb);
    case (tb)
      8'h00, 8'h01, 8'h02, 8'h03, 8'h04: tb_divider = 18'd1;
      8'h05: tb_divider = 18'd2;        // 50 MS/s: not used, the samples follow the converter clock
      8'h06: tb_divider = 18'd5;       8'h07: tb_divider = 18'd10;
      8'h08: tb_divider = 18'd25;      8'h09: tb_divider = 18'd50;
      8'h0A: tb_divider = 18'd100;     8'h0B: tb_divider = 18'd250;
      8'h0C: tb_divider = 18'd500;     8'h0D: tb_divider = 18'd1000;
      8'h0E: tb_divider = 18'd2500;    8'h0F: tb_divider = 18'd5000;
      8'h10: tb_divider = 18'd10000;   8'h11: tb_divider = 18'd25000;
      8'h12: tb_divider = 18'd50000;   8'h13: tb_divider = 18'd100000;
      default: tb_divider = 18'd250000; // 0x14 and the roll codes: 500 S/s
    endcase
  endfunction

  // The timebase code leaves room for peak-detect records (PEAK_MIN_DIV, not TB_50MS): a table of all 256 codes made
  // from tb_divider when the design is built, so in hardware it is a plain function of the code's 8 bits, with no
  // divider and no compare. cmd.sv keeps it with the timebase (cfg_t tb_room), so only a still bit crosses to the
  // core clock.
  function automatic logic tb_room(input logic [7:0] tb);
    integer c;
    tb_room = 1'b0;
    for (c = 0; c < 256; c = c + 1)
      if (tb == 8'(c)) tb_room = (tb_divider(8'(c)) >= 18'(PEAK_MIN_DIV)) && (8'(c) != TB_50MS);
  endfunction

  // P -> the words a capture stores from the crossing on (the crossing's own included): P samples in a normal
  // record, 2 min(P, TPOS_MAX_PEAK) words in a peak record.
  function automatic logic [ADDR_W-1:0] tpos_words(input logic [ADDR_W-1:0] p, input logic peak);
    if (!peak)                                 tpos_words = p;
    else if (p > ADDR_W'(TPOS_MAX_PEAK))       tpos_words = ADDR_W'(2 * TPOS_MAX_PEAK);
    else                                       tpos_words = {p[ADDR_W-2:0], 1'b0};
  endfunction
endpackage
`default_nettype wire
