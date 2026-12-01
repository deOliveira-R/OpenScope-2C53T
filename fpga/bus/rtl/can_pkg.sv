// OpenScope bus analyser core: the CAN family build (build.sh FAMILY=can), the numbers it adds to bus_pkg's.
// The CAN core is the bus core's own sources built with the CAN decoder alone, plus:
//   - a deep capture of one frame, next to the plain waveform and taken by the same trigger: a level log (every level
//     change of the two lines, to the clock) and edge windows (both converters at every clock around chosen edges);
//   - a differential front end (CAN-H minus CAN-L, as a transceiver decides) for the CAN decoder;
//   - addressed reads (a chunk at a time, never re-arming) and an explicit re-arm, so a capture stays held across the
//     firmware's service turns;
//   - the CAN record's memory in registers (the fourth block RAM goes to the windows).
// Everything else (ops 10-14, E0, E2's bytes 0..8, the registers of bus_pkg, the records) is bus_pkg's, unchanged: a
// firmware that knows only the bus core drives the CAN core as a bus core with CAN only.
// This file is the one place where these numbers live; the firmware's fpga_can_regs.h is generated from it.
`default_nettype none
package can_pkg;
  // ---- build
  localparam logic [7:0] CAN_TAG = 8'hC2;       // the CAN core's build tag (op E2 byte 5): a series of its own from C1
                                                // (C2: a restart keeps the log's change on its clock, clears the windows'
                                                // slot; the log off with EN_WAVE)

  // ---- identity (op E2). Bytes 0..8 are bus_pkg's (magic 'O' 'B', PROTO_VER 1, the tag, CAPS, depth, check); the
  // CAN core's CAPS name only what it has: CAP_CAN, CAP_WAVE, CAP_CAN_MATCH, CAP_WAVE_PRE_NWHOLE (can_cmd.sv CAPS). Three
  // bytes follow, the family and its own capability bits:
  localparam int ID_I_FAMILY = 9;               // ID_FAM_*
  localparam int ID_I_CAPS2 = 10;               // CAP2_*
  localparam int ID_I_XCHECK = 11;              // FAMILY ^ CAPS2 ^ ID_XCHECK_SEED
  localparam logic [7:0] ID_XCHECK_SEED = 8'hA5; // not 0: the bus cores (B0..B3) answer zeros past byte 8, which then
                                                 // fail this check and read as "no extension" (the bus family)
  localparam logic [7:0] ID_FAM_BUS = 8'h00;    // (never sent: no extension means the bus family)
  localparam logic [7:0] ID_FAM_CAN = 8'h01;
  localparam logic [7:0] CAP2_DEEP = 8'h01;     // level log, edge windows, ops 15-18 and E3, REG_LOG_* and REG_WIN_*
  localparam logic [7:0] CAP2_DIFF = 8'h02;     // the differential front end, REG_DIFF_CFG and REG_DTH_*
  localparam logic [7:0] CAPS2_CAN = CAP2_DEEP | CAP2_DIFF;
  localparam int ID_LEN = 12;                   // reply bytes, byte 0 included

  // ---- opcodes (E0..EF exist only in OpenScope's cores; 15..18 only in the CAN core: the bus core reads zeros)
  // An addressed read: byte 1 = address high, byte 2 = address low, byte 3 = a turnaround byte (the first word is
  // fetched while it goes out), then 16-bit words from that address on, high byte first, wrapping at the memory's end.
  // A read never changes what it reads: the capture stays held until OP_DEEP_ARM (or a restart, below).
  localparam logic [7:0] OP_LOG_RD   = 8'h15;   // 15 ah al xx  level log entries from entry {ah[1:0], al} (LOG_*)
  localparam logic [7:0] OP_WIN_RD   = 8'h16;   // 16 ah al xx  edge windows' words from word {ah[1:0], al} (WIN_*)
  localparam logic [7:0] OP_WAVE_RDA = 8'h17;   // 17 ah al xx  the plain waveform from pair {ah[1:0], al}: converter A,
                                                //   then B, as op 13; its reply's bytes 1-2 are op 13's seam bytes (the
                                                //   oldest pair's address and the held flags)
  localparam logic [7:0] OP_DEEP_ARM = 8'h18;   // 18           re-arm: the waveform, the log and the windows restart
  localparam logic [7:0] OP_DEEP_STATUS = 8'hE3; // E3          deep status (ST3_I_*)
  localparam int RDA_I_AH = 1;                  // addressed reads: address bytes
  localparam int RDA_I_AL = 2;
  localparam int RDA_FIRST = 4;                 // first data byte (op 13 and 11: bus_pkg RD_FIRST, 3)
  localparam int MEM_AW = 10;                   // every memory: 1024 words (a block RAM of 1024 x 16)

  // ---- deep status (op E3). The state byte is a snapshot taken while chip select is high; the other bytes are read as
  // they stand, and hold still from the moment their part has held (the state byte says so): read them then. (E0's
  // waveform time, bytes 10-13, is read the same way in the CAN core: still once the waveform holds.)
  localparam int ST3_I_STATE = 1;               // 0, wave held, wave forced, log state (2: LS_*), windows held, log wrapped, 0
  localparam int ST3_STATE_WHELD = 6, ST3_STATE_WFORCED = 5, ST3_STATE_LOG = 3, ST3_STATE_WINHELD = 2, ST3_STATE_LOGWRAP = 1;
  localparam int ST3_I_LOG_WP = 2;              // 2 bytes: the log's next entry (10 bits): entries 0 .. WP - 1 are this
                                                //   capture's, or all 1024 from WP on (oldest first) once it has wrapped
  localparam int ST3_I_LOG_T = 4;               // 4 bytes, high first: the timestamp of the log's newest entry
  localparam int ST3_I_WIN = 8;                 // the windows: {FULL, 000, slot[3:0]} (Edge windows, below)
  localparam int ST3_WIN_FULL = 7;
  localparam int ST3_LEN = 9;                   // reply bytes, byte 0 included

  // ---- the capture. One trigger, one re-arm for all three parts: the plain waveform (bus_pkg), the level log and the
  // edge windows. The trigger is the waveform's (REG_WAVE_TRIG), taken when the waveform takes it (armed: PRE samples
  // in); op 14 holds all three at once (the waveform when its ring is all newer than the restart, the others then).
  // All three restart together on: a write of the waveform's settings (REG_WAVE_TRIG, any value: re-arming with it after
  // resting the trigger at 0 restarts the log and the windows too; REG_WAVE_SH, REG_WAVE_PRE), of REG_LOG_* or REG_WIN_*,
  // EN_WAVE turning on, an op 13 read of a held waveform (the bus core's way; a reader of the deep capture uses op 17),
  // and OP_DEEP_ARM. The log and the windows run only while EN_WAVE is set (the trigger is the waveform's): with it off
  // the log is off (LS_OFF, nothing written; a held log too) and the windows park; turning it on restarts all three.

  // ---- registers (bus_pkg op 10 aa vv; addresses the bus core leaves free). Reset: every part off.
  localparam logic [5:0] REG_DIFF_CFG = 6'h10;  // DIFF_* bits; bits 7:4 the differential level's glitch filter (as REG_GLITCH)
  localparam int DIFF_ON = 0;                   // the CAN decoder takes the differential level (REG_CAN_CFG's converter
                                                //   choice and REG_FE_INV are then not the decoder's)
  localparam int DIFF_H_ON_B = 1;               // CAN-H is on converter B: dominant is a low difference code (else a high)
  localparam int DIFF_GLITCH = 4;               // bits 7:4
  localparam logic [5:0] REG_DTH_HI = 6'h11;    // the difference's threshold front end (as REG_TH_HI_A / LO_A, on the
  localparam logic [5:0] REG_DTH_LO = 6'h12;    //   difference code below)
  // The difference code is converter A's minus converter B's, halved, in offset binary: DCODE = DIFF_MID + (A - B) / 2
  // (rounded down), registered: 0..255 for any two codes, DIFF_MID where both lines read the same (recessive: no
  // difference). CAN-H on A: dominant is DCODE >= REG_DTH_HI, recessive below REG_DTH_LO (the levels as bus_front, then
  // dominant = logic 0); CAN-H on B (DIFF_H_ON_B): dominant is DCODE < REG_DTH_LO, recessive >= REG_DTH_HI. A common-
  // mode step (both lines up or down) leaves DCODE where it was. It comes CAN_DIFF_LAT_CLKS later than a single-ended
  // level. The two converters sample half a clock apart (adc_in: antiphase): a common-mode step one converter sees a
  // sample before the other is a one-clock spike of DCODE, which the glitch filter takes out.
  localparam logic [7:0] DIFF_MID = 8'd128;
  localparam int CAN_DIFF_LAT_CLKS = 1;
  localparam logic [7:0] RST_DTH_HI = 8'd143;   // CAN-H on A: DIFF_MID + 15, ~3/5 of the dominant difference's half
  localparam logic [7:0] RST_DTH_LO = 8'd138;   // (51 codes on a unit: CAN-H +16, CAN-L -35 from 185) and DIFF_MID + 10;
                                                // the firmware sets its own from the levels

  localparam logic [5:0] REG_LOG_CFG = 6'h13;   // LOG_* bits
  localparam int LOG_ON_A = 0;                  // line A logged (else read as 0); with neither line on the log writes nothing
  localparam int LOG_ON_B = 1;
  localparam int LOG_A_IS_CAN = 2;              // line A's place takes the CAN decoder's level (single-ended or differential)
                                                //   instead of converter A's front end
  localparam logic [5:0] REG_LOG_POST = 6'h14;  // n: entries the log keeps after the trigger = n * 2^LOG_POST_STEP_SH
  localparam int LOG_POST_STEP_SH = 2;
  localparam logic [7:0] RST_LOG_POST = 8'd8;   // 32 entries: an error or overload frame after a frame's end and the next
                                                // SOF (some 16 level changes a line)
  // Level log (4th block RAM, 1024 entries, a ring). Entry = {line A, line B, DT}: the levels after a change of either
  // line (the front ends' levels, after hysteresis, glitch filter and inversion), and DT, the clocks since the entry
  // before. A run longer than LOG_DT_MAX clocks writes an entry with the same levels (a saturation entry), so the chain
  // of times stays exact. A restart writes entry 0 with the levels then and DT 0 (the only entry with DT 0); a
  // change on the restart's own clock is the next entry (DT 1). A REG_LOG_CFG write's restart: entry 0 has the lines as
  // logged before the write, the next clock's entry (DT 1) has them as the write set them (when that changes a level:
  // a line turned on that is high, or off that was high). Times: the newest entry is at ST3 LOG_T; each entry before
  // it is its successor's time minus the successor's DT. After the
  // trigger the log writes n entries more (REG_LOG_POST), or fewer: a saturation entry (the bus quiet for LOG_DT_MAX
  // clocks) ends it there; then it holds. An entry's time is LOG_LAG_CLKS after the clock that sampled the first code of
  // the new level (the timestamp after that clock edge), plus the glitch filter's count (REG_GLITCH); line A as the CAN
  // decoder's level comes LOG_CAN_LAG_CLKS later (and the differential level CAN_DIFF_LAT_CLKS more).
  localparam int LOG_LAG_CLKS = 7;              // the front end 5 (adc_in's input register, 4 stages), the log 2
  localparam int LOG_CAN_LAG_CLKS = 1;          // the decoder's input register
  localparam int LOG_DT_W = 14;
  localparam int LOG_DT_MAX = (1 << LOG_DT_W) - 1;  // 16383 clocks, 131 us: 6 equal bits at 50 kbit/s fit (15000)
  localparam int LOG_LINE_A = 15, LOG_LINE_B = 14;  // entry bits
  typedef enum logic [1:0] { LS_RUN = 2'd0, LS_POST = 2'd1, LS_HELD = 2'd2, LS_OFF = 2'd3 } log_state_e;

  localparam logic [5:0] REG_WIN_CFG = 6'h15;   // WIN_* bits
  localparam int WIN_WRAP = 0;                  // keep the newest windows of the frame (the last ones before its end or
                                                //   its error); else the first ones
  localparam int WIN_ON = 1;
  localparam logic [5:0] REG_WIN_POST = 6'h16;  // bits WIN_SW-1:0: samples a window keeps after the clock its edge is
                                                //   seen, 0 .. WIN_LD - 1 (from WIN_LD on the window ends past the edge)
  localparam logic [5:0] REG_WIN_FIRST = 6'h17; // the first edge number that gets a window (edge 0: the frame's SOF edge)
  localparam logic [7:0] RST_WIN_POST = 8'd40;  // 40 of 61 samples after the edge is seen: the edge is seen ~8 clocks
                                                // after the converters show it (front end, glitch filter 3, registers),
                                                // so ~12 samples of the level before the edge and ~48 after (rise, ringing)
  // Edge windows (their own block RAM, WIN_SLOTS slots of 2^WIN_SW words: WIN_LD sample words, then WIN_INFO_W info
  // words). 16 windows of 61 samples (488 ns) cover a dominant edge with its ringing at 500 kbit/s (a bit is 250
  // clocks), the SOF edge, the ACK slot's two edges and a dozen more of one frame; 8 x 125 or 32 x 29 are a rebuild
  // (WIN_SW; the block is 1024 words either way).
  // The CAN decoder's line (its input level) is followed from each frame's first edge: edge 0 is a recessive-to-
  // dominant edge while the decoder is between frames (where can_rx hard-syncs: idle, waiting, intermission); the
  // frame's edges are numbered from there (to 255, then round). A window is a ring of sample pairs {converter A,
  // converter B} written every clock; an edge whose number is REG_WIN_FIRST or more ends it: it runs REG_WIN_POST
  // samples more, writes its info words, and the next slot starts. An edge is taken only once the window holds
  // samples of its own all round (so a window is WIN_LD consecutive clocks); edges that come while a window finishes
  // are counted but get none. Each frame starts at slot 0 (filling as a ring between frames, for its edge 0); the slot
  // moves on only when a window is complete; the first WIN_SLOTS windows are kept, or with WIN_WRAP the slots go round
  // and the newest are kept. The windows stop at the frame's end and run again DEEP_PARK_CLKS later. At the trigger
  // they hold (a window being written is cut). The held frame's windows are: slots 0 .. slot - 1 (ST3 WIN slot); with
  // FULL, every slot (without WIN_WRAP) or every slot but slot (with WIN_WRAP: oldest at slot + 1). A restart clears the
  // slot and FULL: a capture held before the windows run again (inside the frame the restart came in) has none. A
  // recessive-to-dominant glitch between frames starts a frame of its own: the edge numbers start again from 0 in a
  // later slot.
  localparam int WIN_SW = 6;
  localparam int WIN_SLOTS = 1 << (MEM_AW - WIN_SW);   // 16
  localparam int WIN_INFO_W = 3;                // info words after a window's samples
  localparam int WIN_LD = (1 << WIN_SW) - WIN_INFO_W;  // 61 samples a window
  localparam int WIN_I_THI = 0;                 // info word: the timestamp of the clock the edge was seen, high half
  localparam int WIN_I_TLO = 1;                 // ... low half
  localparam int WIN_I_EDGE = 2;                // {edge number[7:0], 00, seam[5:0]}: seam = the place of the oldest sample
  localparam int WIN_EDGE_NUM = 8;              // the edge number's place in WIN_I_EDGE
  // The edge's time (WIN_I_THI/TLO) is WIN_EDGE_LAG_CLKS after the clock that sampled the first code of the decoder
  // line's new level, plus the glitch filter's count (and CAN_DIFF_LAT_CLKS for the differential level).
  localparam int WIN_EDGE_LAG_CLKS = 7;         // the front end 5, the decoder's input register 1, the edge's register 1
  // Samples in time: sample k of a window (k = 0 the oldest, from the seam) was stored WIN_LD - 1 - post - k clocks
  // before the edge's time, post = REG_WIN_POST; its codes are the converters' from WIN_CODE_LAG_CLKS before that
  // (bus_pkg ST_I_WTS: the plain waveform's lag).
  localparam int WIN_CODE_LAG_CLKS = 2;
  localparam int DEEP_PARK_CLKS = 32;           // the windows wait this long after a frame's end before they run again for
                                                // the next frame (the time a trigger at the frame's end may take: the
                                                // match's CAN_M_LAT, the registered trigger, and a record's write,
                                                // REC_WORDS_MAX clocks, behind another; the intermission is 375 clocks
                                                // or more at 1 Mbit/s, slot 0's ring needs at most WIN_LD of them)

  typedef struct packed {
    logic        diff_on, diff_h_b;
    logic [3:0]  diff_gl;
    logic [7:0]  dth_hi, dth_lo;
    logic [1:0]  log_on;                        // {A, B}: as lvl_log's lines
    logic        log_a_can;
    logic [7:0]  log_post;
    logic        win_wrap, win_on;
    logic [WIN_SW-1:0] win_post;
    logic [7:0]  win_first;
  } ccfg_t;
endpackage
`default_nettype wire
