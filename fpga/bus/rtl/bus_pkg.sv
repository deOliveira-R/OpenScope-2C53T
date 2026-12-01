// OpenScope bus analyser core for the FNIRSI 2C53T: the constants and types every module shares.
// This file is the one place where the protocol's numbers live (same rule as the capture core's core_pkg).
// The bus core is a separate design the firmware loads in Bus mode instead of the capture core. Its inputs are the
// two 8-bit converters only: each goes through a threshold front end (hysteresis + glitch filter) to a logic level,
// and the decoders below turn the levels into records in a FIFO the MCU reads over SPI.
`default_nettype none
package bus_pkg;
  // ---- opcodes (first byte of a frame)
  localparam logic [7:0] OP_REG_WR   = 8'h10;   // 10 aa vv  write register aa (REG_*) with vv
  localparam logic [7:0] OP_FIFO_RD  = 8'h11;   // 11        bytes 1-2 = words in the FIFO (snapshot), then words, high byte first
  localparam logic [7:0] OP_FIFO_DROP= 8'h12;   // 12        discard every word in the FIFO (snapshot)
  localparam logic [7:0] OP_WAVE_RD  = 8'h13;   // 13        bytes 1-2 = seam, then 1024 pairs: converter A, converter B
  localparam logic [7:0] OP_WAVE_FORCE = 8'h14; // 14        hold a waveform without a trigger (as the capture core's op 09)
  // E0..EF exist only in OpenScope's cores. Never send them to another design.
  localparam logic [7:0] OP_STATUS   = 8'hE0;   // E0        status block
  localparam logic [7:0] OP_IDENT    = 8'hE2;   // E2        which core is this, and what can it do
  localparam logic [7:0] REPLY_FIRST = 8'h80;   // byte 0 of every reply; bit 7 of byte 1 is always 0
  localparam logic [7:0] DBG_HEAD    = 8'hB5;
  localparam logic [7:0] DBG_TAIL    = 8'h5B;

  // ---- reply byte positions
  localparam int RD_I_HI = 1;                   // ops 11 / 13: count or seam, high byte
  localparam int RD_I_LO = 2;                   //              ... low byte
  localparam int RD_FIRST = 3;                  // first data byte
  localparam logic [7:0] SEAM_VALID  = 8'h04;   // op 13 byte 1 bit 2: the seam is valid (held waveform)
  localparam logic [7:0] SEAM_FORCED = 8'h08;   // op 13 byte 1 bit 3: held by op 14, not by a trigger
  localparam int ST_I_HEAD = 3;                 // op E0 reply bytes
  localparam int ST_I_TAG = 4;
  localparam int ST_I_STATE = 5;                // lock, 0, 0, 0, wave forced, 0, wave state
  localparam int ST_I_USED_HI = 6;
  localparam int ST_I_USED_LO = 7;
  localparam int ST_I_NLOST = 8;                // times the PLL lost lock (records dropped are in the REC_LOST records)
  localparam int ST_I_TAIL = 9;
  localparam int ST_I_WTS = 10;                 // bytes 10-13 (high first): the timestamp of the waveform's newest
                                                // sample (the clock it was stored), still while a capture is held:
                                                // sample k after the seam was stored at WTS - (1023 - k) * 2^REG_WAVE_SH
  localparam int ST_WTS_BYTES = 4;

  // ---- identity (op E2): bytes 2..8
  localparam logic [7:0] ID_MAGIC0 = 8'h4F;     // 'O'
  localparam logic [7:0] ID_MAGIC1 = 8'h42;     // 'B': the bus core (the capture core answers 'S')
  localparam logic [7:0] PROTO_VER = 8'h01;
  localparam int ID_I_MAGIC0 = 2;
  localparam int ID_I_MAGIC1 = 3;
  localparam int ID_I_PROTO = 4;
  localparam int ID_I_TAG = 5;
  localparam int ID_I_CAPS = 6;
  localparam int ID_I_DEPTH = 7;                // log2 of the FIFO depth in 16-bit words
  localparam int ID_I_CHECK = 8;                // XOR of bytes 2..7
  localparam logic [7:0] CAP_UART  = 8'h01;
  localparam logic [7:0] CAP_KLINE = 8'h02;
  localparam logic [7:0] CAP_SPI   = 8'h04;
  localparam logic [7:0] CAP_I2C   = 8'h08;
  localparam logic [7:0] CAP_CAN   = 8'h10;
  localparam logic [7:0] CAP_WAVE  = 8'h20;
  localparam logic [7:0] CAP_CAN_MATCH = 8'h40;   // the CAN match trigger (REG_CAN_M_*) and the waveform's time (E0)
  localparam logic [7:0] CAP_WAVE_PRE_NWHOLE = 8'h80;   // B2: the trigger position (REG_WAVE_PRE), CAN whole bytes (CAN_W2_NWHOLE)
  // (the last spare bit, so one for both of B2's additions; a CAN record also says itself that it has the count)
  localparam logic [7:0] CAPS = CAP_UART | CAP_KLINE | CAP_SPI | CAP_I2C | CAP_CAN | CAP_WAVE | CAP_CAN_MATCH | CAP_WAVE_PRE_NWHOLE;

  // ---- clock and geometry
  localparam int CLK_HZ = 125000000;            // 25 MHz reference x 5, as the capture core
  localparam int LOCK_OK_CYCLES = 255;          // clkgen: PLL locked this long before anything runs
  localparam int TS_W = 32;                     // timestamp: 125 MHz cycles, wraps after 34 s (the MCU extends it)
  localparam int WAVE_AW = 10;                  // waveform: 1024 sample pairs
  localparam int WAVE_PRE_STEP_SH = 2;          // REG_WAVE_PRE counts samples before the trigger in steps of 2^this (4)
  localparam logic [7:0] RST_WAVE_PRE = 8'd128; // REG_WAVE_PRE's reset: 512 samples before the trigger, 512 from it on
  // at the reset PRE (and in every build before B2): the last of the samples before the trigger, and of those after it
  localparam int WAVE_PRE_LAST = 32'(RST_WAVE_PRE) * (1 << WAVE_PRE_STEP_SH) - 1;   // reset PRE: 512 before the trigger
  localparam int WAVE_POST_LAST = (1 << WAVE_AW) - 32'(RST_WAVE_PRE) * (1 << WAVE_PRE_STEP_SH) - 2;   // ... 512 from it on
  localparam int KL_T_W = 8;                    // K-line wake-up times: wake ticks, saturating
  // K-line wake-up timing: the tick is the timestamp's bit KL_TICK_SH falling: 2^17 / 125 MHz = 1.049 ms (the
  // patterns are absolute times, so the tick does not follow the sample tick). Windows in those ticks; a measured
  // time counts the ticks inside it: the time in ticks rounded down or up.
  localparam int KL_TICK_SH = 17;
  localparam int KL_WMIN = 19;                  // 20 ms: a shorter low is a data bit, not a wake-up (10400 baud: < 1 ms)
  localparam int KL_FI_L_MIN = 22, KL_FI_L_MAX = 25;   // ISO 14230-2 fast init: TiniL = 25 +/- 1 ms (24..26 ms -> 22.9..24.8, + 1 tick)
  localparam int KL_FI_H_MIN = 22, KL_FI_H_MAX = 25;   // ... then high for Twup - TiniL = 25 +/- 1 ms
  localparam int KL_FB_MIN = 180, KL_FB_MAX = 201;     // ISO 9141-2 5-baud address: 200 ms bits +/- 5 % (181.2..200.3 ticks)
  localparam int REC_WORDS_MAX = 10;            // longest record (CAN with 8 data bytes)
  localparam int REC_PAY_MAX = REC_WORDS_MAX - 3;   // words after header and timestamp
  localparam int LOST_RESUME_SH = 1;            // records being lost: resume (REC_LOST first) below FIFO depth >> this used (half)
  localparam int FIT_LAG = 5;                   // words the FIFO's free-space flag can lag the writes by (rec_wr pipeline)

  // ---- registers (op 10 aa vv). All live on the 125 MHz side only. The decoders' timers (bit time, idle gap, CAN tq)
  // count down until their top bit sets, so a register holds the period in sample ticks minus TIMER_OFS.
  localparam int TIMER_OFS = 2;
  localparam logic [5:0] REG_EN        = 6'h00; // decoder enables (EN_*)
  // Switching decoders (the firmware's contract): REG_EN = 0 (EN_WAVE may stay set), then the new decoder's registers,
  // then REG_EN. The registers are shared between decoders that never run together (see below) and are written a byte
  // at a time, so none may change under a running decoder; nor may the thresholds, REG_FE_INV or the converter choices.
  // A decoder turned on while its bus is busy takes nothing until the bus shows a boundary that is its own:
  //   UART: the line high for a whole frame (start, 8 or 7 data bits, parity, stop bit); then the next start edge. With
  //         UART_CFG_AT_EDGE: the next falling edge at once (a stream with no gap; it may be a data bit's edge).
  //   CAN: CAN_IDLE_BITS recessive bits (ISO 11898-1 bus integration); then the next SOF.
  //   SPI: SCK still for the gap (REG_UB_BIT); then the next frame.
  //   I2C: a START; a transaction already running when the decoder came on gives nothing, its STOP included.
  //   K-line wake: a falling edge; a low already running when the detector came on is not measured.
  // A decoder turned off gives nothing more: what it had not finished is dropped; what it had finished goes out.
  localparam logic [5:0] REG_FE_INV    = 6'h01; // bit 0: invert A, bit 1: invert B (after the threshold)
  localparam logic [5:0] REG_TH_HI_A   = 6'h02; // level goes 1 at a code >= this
  localparam logic [5:0] REG_TH_LO_A   = 6'h03; // level goes 0 at a code <  this
  localparam logic [5:0] REG_TH_HI_B   = 6'h04;
  localparam logic [5:0] REG_TH_LO_B   = 6'h05;
  localparam logic [5:0] REG_GLITCH    = 6'h06; // bits 3:0 A, 7:4 B: a new level must hold this many more clocks
  localparam logic [5:0] REG_SEN_SH    = 6'h07; // bits 3:0: decoders step once per 2^n clocks (sample tick; 0 = every clock)
  // One bus at a time (UART A and UART B together are the exception): registers of decoders that never run together
  // are shared. UART A's bit time is also the K-line's (the K-line bytes are UART A's records); UART B's bit time is
  // also SPI's idle gap (SPI needs both converters, so UART B cannot run beside it); CAN's bit timing is packed into
  // UART A's register (CAN_T_* fields).
  localparam logic [5:0] REG_UA_BIT_LO = 6'h09; // UART A (and K-line): bit time in sample ticks - TIMER_OFS
  localparam logic [5:0] REG_UA_BIT_HI = 6'h0A;
  localparam logic [5:0] REG_UA_CFG    = 6'h0B; // UART_CFG_* bits, plus UART_CFG_CH_B
  localparam logic [5:0] REG_UB_BIT_LO = 6'h0C; // UART B: bit time - TIMER_OFS; SPI: idle time that ends a frame - TIMER_OFS
  localparam logic [5:0] REG_UB_BIT_HI = 6'h0D;
  localparam logic [5:0] REG_UB_CFG    = 6'h0E;
  localparam logic [5:0] REG_SPI_CFG   = 6'h1C; // SPI_CFG_* bits
  localparam logic [5:0] REG_I2C_CFG   = 6'h1F; // bit 0: SCL on B (SDA on A); else SCL on A
  localparam logic [5:0] REG_CAN_CFG   = 6'h20; // bit 0: CAN on B
  localparam logic [5:0] REG_WAVE_TRIG = 6'h25; // WTRIG_* mask: which decoder events trigger the waveform
  localparam logic [5:0] REG_WAVE_SH   = 6'h26; // bits 3:0: one waveform sample per 2^n clocks (125 MS/s .. 3.8 kS/s)
  localparam logic [5:0] REG_WAVE_PRE  = 6'h24; // n: samples kept before the trigger, PRE = n * 2^WAVE_PRE_STEP_SH
  // The trigger position (REG_WAVE_PRE, CAP_WAVE_PRE_NWHOLE): a held capture is PRE = 4n samples before the trigger
  // sample and 1024 - PRE from it on (the trigger sample and the 1023 - PRE after it); n = 0..255, PRE = 0..1020. Read
  // out from the seam (op 13), the trigger sample is pair number PRE (0-based): n = 0 puts it first. Reset: n = 128,
  // PRE 512, as every build before B2. A trigger is taken once the ring holds PRE samples newer than the restart
  // (events before are ignored; n = 0: 1024); op 14 holds once all 1024 are newer than the restart, whatever PRE (n = 0:
  // 2048: the counts wrap at the ring's size, wave_cap.sv). E0's time (ST_I_WTS)
  // is still the newest sample's, so the trigger sample's time is WTS - (1023 - PRE) * 2^REG_WAVE_SH.
  // The waveform capture restarts (a held capture nobody has read is dropped) on its own settings only: a write to
  // REG_WAVE_TRIG, REG_WAVE_SH or REG_WAVE_PRE, EN_WAVE turning on (the ring then holds nothing from before the gap),
  // and an op 13 read of a held capture. Other register writes, REG_EN with EN_WAVE staying set among them, leave it alone.

  localparam int EN_UA = 0, EN_UB = 1, EN_KL = 2 /* K-line wake-up detector, on UART A's converter */, EN_SPI = 3, EN_I2C = 4, EN_CAN = 5, EN_WAVE = 6;
  localparam int UART_CFG_PAR = 0;              // a parity bit follows the data
  localparam int UART_CFG_ODD = 1;              // ... odd parity (else even)
  localparam int UART_CFG_CH_B = 2;             // UART A only: listen on converter B (K-line on B; UART B then off)
  localparam int UART_CFG_DATA7 = 4;            // 7 data bits (else 8)
  localparam int UART_CFG_AT_EDGE = 3;          // turned on, start at the next falling edge instead of after a frame
                                                // of idle: the one way into a stream with no byte-long gap; its bytes
                                                // can be misframed until a gap comes or the data realigns (a gapless
                                                // repeating pattern can stay misframed with no framing error)
  localparam int SPI_CFG_SCK_B = 0;             // SCK on B, data on A (else SCK on A)
  localparam int SPI_CFG_CPOL = 1;
  localparam int SPI_CFG_CPHA = 2;
  localparam int SPI_CFG_LSB = 3;               // least significant bit first
  // CAN bit timing in REG_UA_BIT (16 bits): tq = (brp + TIMER_OFS) sample ticks; SEG1 = tseg1 + 1 tq (PROP+PHASE1);
  // SEG2 = tseg2 + 1 tq; SJW = sjw + 1 tq. 500 kbit/s at a sample tick of 1 clock: brp 8, 25 tq per bit.
  localparam int CAN_T_BRP = 0, CAN_T_BRP_W = 7, CAN_T_TSEG1 = 7, CAN_T_TSEG2 = 11, CAN_T_SJW = 14;
  localparam int WTRIG_CAN_SOF = 0, WTRIG_CAN_ERR = 1, WTRIG_ERR = 2, WTRIG_REC = 3;
  localparam int WTRIG_CAN_MATCH = 4;           // a CAN frame the match registers take, at its end (can_match.sv)
  localparam int WTRIG_W = 5;
  // CAN match (can_match.sv): which frames set F_CAN_MATCH and fire WTRIG_CAN_MATCH. A frame matches when
  //   ({RTR, IDE, id} ^ M_ID) & M_IDM == 0           (the ID word: id[28:0] as the record's, IDE bit 29, RTR bit 30)
  //   every data bit whose M_DM bit is 1 came, and equals M_D's   (byte 0 = REG_CAN_M_D; a masked byte the frame
  //                                                   does not carry, or did not finish, does not match)
  //   and its errors: M_ERR kinds = 0 takes any (a malformed frame too), else one of those flags must be set;
  //   M_ERR_CLEAN takes only frames with no error flag (with kinds as well: nothing).
  // Reset: every mask 0, M_ERR 0: every frame matches. The registers are a staging copy: a write to REG_CAN_M_ERR
  // (the firmware writes it last) commits them all, and they take effect at the next SOF (at once while CAN is off),
  // so the match can change while the bus runs (stepping through IDs) without a frame seeing half of it. A write to
  // any other REG_CAN_M_* before that SOF drops the commit: the filter being written replaces it (a second step
  // before the first took effect), and nothing takes effect until its own REG_CAN_M_ERR.
  localparam logic [5:0] REG_CAN_M_ERR = 6'h27; // bits 3:0: error kinds (F_CAN_STUFF .. F_CAN_ACK), bit 4: CLEAN; commits
  localparam logic [5:0] REG_CAN_M_ID  = 6'h28; // 4 bytes, low byte first (0x28 = bits 7:0 .. 0x2B = bits 30:24)
  localparam logic [5:0] REG_CAN_M_IDM = 6'h2C; // 4 bytes, the ID word's mask
  localparam logic [5:0] REG_CAN_M_D   = 6'h30; // 8 bytes: data byte 0 .. 7
  localparam logic [5:0] REG_CAN_M_DM  = 6'h38; // 8 bytes: their masks
  localparam int CAN_MW_W = 31;                 // the ID word's width
  localparam int CAN_MW_IDE = 29, CAN_MW_RTR = 30;
  localparam int CAN_M_ERR_KINDS = 4, CAN_M_ERR_CLEAN = 4;
  localparam int CAN_M_LAT = 2;                 // the match comes this many clocks after can_rx's frame end (registered)

  // reset values
  localparam logic [7:0] RST_TH_HI = 8'hA0;     // mid-scale +/- a margin
  localparam logic [7:0] RST_TH_LO = 8'h60;
  localparam logic [15:0] RST_UART_BIT = 16'(1085 - TIMER_OFS);   // 115200 baud at 125 MHz: 1085 cycles
  localparam logic [3:0]  RST_WAVE_SH = 4'd5;         // 3.9 MS/s

  typedef struct packed {
    logic [7:0]  en;
    logic [1:0]  inv;
    logic [7:0]  th_hi_a, th_lo_a, th_hi_b, th_lo_b;
    logic [3:0]  gl_a, gl_b;
    logic [3:0]  sen_sh;
    logic [15:0] ua_bit;  logic [4:0] ua_cfg;
    logic [15:0] ub_bit;  logic [4:0] ub_cfg;   // bit 2 (CH_B) unused
    logic [3:0]  spi_cfg;
    logic        i2c_scl_b;
    logic        can_b;
    logic [WTRIG_W-1:0] wave_trig; logic [3:0] wave_sh; logic [7:0] wave_pre;
  } cfg_t;

  // ---- records in the FIFO: 16-bit words. Word 0 = {type, number of words, flags}, words 1-2 = timestamp
  // (low, high), then the payload. CAN: the SOF edge; every other record: when the writer took it (see rec_wr.sv).
  localparam logic [3:0] REC_UART_A = 4'h1;     // payload: {00, data}; UART A, also the K-line bytes
  localparam logic [3:0] REC_UART_B = 4'h2;
  localparam logic [3:0] REC_KL_WAKE = 4'h4;    // payload: {high time, low time} (wake ticks); with F_KL_5BAUD:
                                                //   {address byte, start bit time} (kline_wake.sv reads the byte)
  localparam logic [3:0] REC_SPI_WORD = 4'h5;   // payload: {bits received, 0000, data}
  localparam logic [3:0] REC_SPI_END = 4'h6;    // no payload: the idle gap ended a frame
  localparam logic [3:0] REC_I2C_BYTE = 4'h7;   // payload: {0000000, ack, data}
  localparam logic [3:0] REC_I2C_STOP = 4'h8;
  localparam logic [3:0] REC_CAN = 4'h9;        // payload: {IDE, RTR, 0, id[28:16]}, id[15:0], word 2 (CAN_W2_*),
                                                //   then data words, earlier byte high (can_rx.sv)
  // CAN record word 2: {DLC, 0, LAST_UNSURE, 1, field, whole bytes}. The record carries the data words its DLC names
  // as received (min(DLC, 8) bytes, none for a remote frame), whole or broken: a frame that broke inside its DLC has
  // the DLC bits taken before the break, right-aligned (0 when it broke before them), and its RTR and IDE as taken
  // (0 before their bits). CAN_W2_NWHOLE says how many of those bytes came whole: min(DLC, 8) (0 for a remote frame)
  // when the frame got past its data, else the bytes complete before the bit it broke at (a byte the error flag's
  // dominant bits completed counts, as the line carried it). Those bytes are the record's first NWHOLE, with an odd
  // NWHOLE's last byte the low byte of its word; the words after them hold bytes of an earlier frame.
  // CAN_W2_FIELD: the field of the bit the frame broke at (a stuff error: the field of the next bit the frame would
  // have taken, as the bit before it moved on), CF_EOF for a frame that ended (an overload or a CRC error included).
  // CAN_W2_LAST_UNSURE: a stuff error came fewer than CAN_FLAG_REACH bits on the line (stuff bits included) after the
  // last whole byte's last bit, and NWHOLE > 0: the error flag may have started inside that byte, so its last bits may be
  // the flag's dominant bits, not the sender's (only that byte can be: no more of the flag comes before the error's bit).
  // CAN_W2_HAS_NWHOLE is 1 in every record that carries the count (bus core B2 on); a record with it 0 has 0 there and
  // only the DLC to go by. All of word 2 is the record format CAP_WAVE_PRE_NWHOLE names: B2 sets it all but
  // LAST_UNSURE (0 there), B3 on all of it.
  localparam int CAN_W2_NWHOLE = 0;             // bits 3:0: data bytes received whole (0..CAN_DATA_MAX)
  localparam int CAN_W2_NWHOLE_W = 4;
  localparam int CAN_W2_FIELD = 4;              // bits 8:4: the field the frame ended in (can_field_e; CF_EOF when complete)
  localparam int CAN_W2_HAS_NWHOLE = 9;         // bit 9: 1, the record carries CAN_W2_NWHOLE
  localparam int CAN_W2_LAST_UNSURE = 10;       // bit 10: the last whole byte may hold error-flag bits (B3 on)
  localparam int CAN_W2_DLC = 12;               // bits 15:12: the DLC as received
  localparam logic [3:0] REC_LOST = 4'hF;       // payload: records dropped since the last one of these
  localparam int REC_HDR_W = 3;                 // header + timestamp
  localparam logic [3:0] LEN_UART = 4'd4, LEN_KL_WAKE = 4'd4, LEN_SPI_WORD = 4'd4, LEN_SPI_END = 4'd3,
                         LEN_I2C_BYTE = 4'd4, LEN_I2C_STOP = 4'd3, LEN_CAN_BASE = 4'd6, LEN_LOST = 4'd4;
  localparam int F_OVR = 7;                     // every record: the source had another one while this waited
  localparam int F_UART_FERR = 0, F_UART_PERR = 1, F_UART_BRK = 2;
  localparam int F_KL_FAST = 0, F_KL_5BAUD = 1, F_KL_ADDR_FE = 2;   // ADDR_FE: the address byte's stop bit was low
  localparam int F_SPI_FIRST = 0, F_SPI_PART = 1;
  localparam int F_I2C_START = 0, F_I2C_RSTART = 1, F_I2C_ADDR = 2;
  localparam int F_CAN_STUFF = 0, F_CAN_CRC = 1, F_CAN_FORM = 2, F_CAN_ACK = 3;
  localparam int F_CAN_MATCH = 4;               // the frame matched the CAN match registers

  // ---- UART
  localparam int UART_DATA_BITS = 8;

  // ---- SPI / I2C
  localparam int SPI_WORD_BITS = 8;
  localparam int I2C_BITS = 9;                  // 8 data + ACK

  // ---- CAN 2.0 (ISO 11898-1), classic frames only
  localparam int CAN_ID_A_BITS = 11;
  localparam int CAN_ID_B_BITS = 18;
  localparam int CAN_DLC_BITS = 4;
  localparam int CAN_DATA_MAX = 8;              // bytes; a DLC above 8 means 8
  localparam int CAN_CRC_BITS = 15;
  localparam logic [14:0] CAN_CRC_POLY = 15'h4599;
  localparam int CAN_STUFF_RUN = 5;             // equal bits before a stuff bit
  localparam int CAN_FLAG_REACH = CAN_STUFF_RUN; // error-flag bits that can come before a stuff error's bit (the 6th equal one)
  localparam int CAN_EOF_BITS = 7;
  localparam int CAN_IFS_BITS = 3;
  localparam int CAN_RAM_TS = 0;                // CAN record memory: SOF timestamp (low, high)
  localparam int CAN_RAM_DATA = 2;              // ... then the data words
  localparam int CAN_TQ_MIN_CLKS = 3;           // shortest time quantum the decoder takes (its bit timing is registered, two stages)
  localparam int CAN_IDLE_BITS = 11;            // recessive bits that make the bus idle (after an error, at start)
  localparam int CAN_FIELD_W = 5;               // can_field_e's width
  localparam int CAN_FIELDS = 17;               // its values (CF_WAIT .. CF_IFS)
  typedef enum logic [CAN_FIELD_W-1:0] {
    CF_WAIT = 5'd0, CF_IDLE = 5'd1, CF_ID_A = 5'd2, CF_SRR = 5'd3, CF_IDE = 5'd4, CF_ID_B = 5'd5, CF_RTR = 5'd6,
    CF_R1 = 5'd7, CF_R0 = 5'd8, CF_DLC = 5'd9, CF_DATA = 5'd10, CF_CRC = 5'd11, CF_CRC_DEL = 5'd12,
    CF_ACK = 5'd13, CF_ACK_DEL = 5'd14, CF_EOF = 5'd15, CF_IFS = 5'd16
  } can_field_e;                                // CF_WAIT: waiting for CAN_IDLE_BITS recessive bits
  typedef enum logic [1:0] { CB_SYNC = 2'd0, CB_SEG1 = 2'd1, CB_SEG2 = 2'd2 } can_bitseg_e;

  // ---- waveform capture state (as the capture core)
  typedef enum logic [1:0] { WS_PRE = 2'd0, WS_ARMED = 2'd1, WS_POST = 2'd2, WS_HELD = 2'd3 } wave_state_e;
endpackage
`default_nettype wire
