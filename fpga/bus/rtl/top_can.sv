// OpenScope CAN core for the FNIRSI 2C53T (GW1N-UV2 QN48): the bus analyser core's CAN family. Built from the bus
// core's modules with the CAN decoder alone (rtl/files_can.f, build.sh FAMILY=can; this file stands for top.sv there,
// so each family's netlist holds only its own logic), plus a differential front end for the decoder, a deep capture of
// one frame (level log, edge windows, beside the plain waveform), and the reads and status of it. The CAN record's
// memory is in registers: the fourth block RAM holds the windows. The contract is can_pkg.sv (and bus_pkg.sv for what
// the two cores share); the commands are can_cmd.sv.
//
//   clkgen ── clk ── adc_in ── codes ──┬─ bus_front A/B ── levels ─┬─ can_rx ── can_match ── rec_wr ── FIFO (BSRAM)
//                                       ├─ difference ── bus_front ┘    └─ level log (BSRAM)
//                                       ├─ wave_cap ── waveform (BSRAM)
//                                       └─ edge windows (BSRAM)
//                 bus_sync, can_sync ══ crossing ══ can_cmd ── spi_slave ── MCU          (read side of all: SCLK)
`default_nettype none
module top #(
  parameter int FIFO_BLOCKS = 1                        // 1: 1024 words, 2: 2048 words (a block from the windows: no room)
) (
  input  wire        clk25,        // pin 16
  output wire        cha_clk,      // pin 47
  input  wire [7:0]  cha_d,        // pins 39..46
  output wire        chb_clk,      // pin 17
  input  wire [7:0]  chb_d,        // pins 27, 24..18
  output wire        spi_miso,     // pin 28 -> PB4
  input  wire        spi_sclk,     // pin 29 <- PB3
  input  wire        spi_cs_n,     // pin 34 <- PB6
  input  wire        spi_mosi,     // pin 35 <- PB5
  output wire        ready_n,      // pin 38 -> PC0: low while the FIFO holds words
  input  wire        ctl30         // pin 30: not used
);
  localparam int FAW = (FIFO_BLOCKS == 2) ? 11 : 10;
  localparam logic [7:0] INC = 8'((1 << bus_pkg::EN_CAN) | (1 << bus_pkg::EN_WAVE));   // the enables this core has
  localparam int TSW = bus_pkg::TS_W;
  localparam int PM = bus_pkg::REC_PAY_MAX;
  wire clk, lock, rst; wire [7:0] nlost;
  clkgen u_clk (.clk25(clk25), .clk(clk), .lock(lock), .rst(rst), .nlost(nlost));

  // ---------------- 125 MHz side
  bus_pkg::cfg_t cfg;
  can_pkg::ccfg_t ccfg;
  // a register write's strobe from bus_sync, taken a clock later through a register: its decode in four places (the
  // registers, can_match's staging and commit, the restart) then starts from a flip-flop, off the strobe's own gate.
  // The address and value need no copy: bus_sync holds them still from before the strobe until the next write.
  wire reg_wr_s; wire [5:0] reg_addr; wire [7:0] reg_data;
  logic reg_wr = 1'b0;
  always_ff @(posedge clk) reg_wr <= reg_wr_s;
  bus_regs u_regs (.clk(clk), .wr(reg_wr), .addr(reg_addr), .data(reg_data), .cfg(cfg));
  can_regs u_cregs (.clk(clk), .wr(reg_wr), .addr(reg_addr), .data(reg_data), .ccfg(ccfg));

  wire [7:0] cha_q, chb_q;
  adc_in u_adc (.clk(clk), .cha_clk(cha_clk), .chb_clk(chb_clk), .cha_d(cha_d), .chb_d(chb_d), .cha_q(cha_q), .chb_q(chb_q));
  wire la, lb, ld;
  bus_front u_fa (.clk(clk), .code(cha_q), .th_hi(cfg.th_hi_a), .th_lo(cfg.th_lo_a), .glitch(cfg.gl_a), .inv(cfg.inv[0]), .lvl(la));
  bus_front u_fb (.clk(clk), .code(chb_q), .th_hi(cfg.th_hi_b), .th_lo(cfg.th_lo_b), .glitch(cfg.gl_b), .inv(cfg.inv[1]), .lvl(lb));
  // the differential front end (can_pkg REG_DIFF_CFG): the difference of the two converters in offset binary,
  // registered, then a threshold front end of its own (CAN-H on A: a high code is dominant, logic 0 after the inversion)
  wire  [8:0] dsub = {1'b0, cha_q} - {1'b0, chb_q};    // A - B, 9 bits two's complement
  logic [7:0] dcode = can_pkg::DIFF_MID;
  always_ff @(posedge clk) dcode <= dsub[8:1] ^ can_pkg::DIFF_MID;   // DIFF_MID + (A - B) / 2: the sign bit flipped
  bus_front u_fd (.clk(clk), .code(dcode), .th_hi(ccfg.dth_hi), .th_lo(ccfg.dth_lo), .glitch(ccfg.diff_gl), .inv(!ccfg.diff_h_b), .lvl(ld));

  // Timestamp: 125 MHz cycles, two halves; the high half takes the low half's carry one clock late (registered), so
  // the high half read one clock after the low half belongs to the same instant (rec_wr, can_rx's SOF latch).
  localparam int TSH = TSW / 2;
  logic [TSH-1:0] ts_lo = '0, ts_hi = '0;
  logic           ts_cy = 1'b0;
  always_ff @(posedge clk) begin ts_lo <= ts_lo + 1'b1; ts_cy <= (ts_lo == '1); ts_hi <= ts_hi + ts_cy; end
  wire [TSW-1:0] ts = {ts_hi, ts_lo};
  // the time of this clock whole (the waveform's, the log's, the windows'): the high half the low half goes with is
  // ts_hi + ts_cy (ts_hi takes the carry one clock late, so {ts_hi, ts_lo} is 65536 low as ts_lo wraps)
  wire [TSH-1:0] ts_hi_now = ts_hi + ts_cy;
  wire [TSW-1:0] ts_now = {ts_hi_now, ts_lo};
  wire sen;
  ts_tick #(.W(16)) u_sen (.clk(clk), .ts(ts[15:0]), .sh({1'b0, cfg.sen_sh}), .tick(sen));
  logic [7:0] en = 8'd0;                                // decoder enables, registered (off rst's fan-out)
  always_ff @(posedge clk) en <= rst ? 8'd0 : (cfg.en & INC);

  // ---- the CAN decoder and its match. Its input: the differential level, or one converter's (registered)
  logic can_in = 1'b1;
  always_ff @(posedge clk) can_in <= ccfg.diff_on ? ld : cfg.can_b ? lb : la;
  wire cn_sof, cn_ev, cn_err, cn_ide, cn_rtr, cn_fs, cn_fc, cn_ff, cn_fa, cn_lu;
  wire [28:0] cn_id; wire [3:0] cn_dlc, cn_nb, cn_nw; bus_pkg::can_field_e cn_field;
  wire cn_we; wire [3:0] cn_wa, cn_ra; wire [15:0] cn_wd, cn_rd;
  wire cn_dtake, cn_dbit, cn_dend; wire [5:0] cn_didx; wire cn_mev, cn_match;
  can_rx u_can (.clk(clk), .en_in(en[bus_pkg::EN_CAN]), .sen_in(sen), .rx(can_in), .ts(ts),
    .brp(cfg.ua_bit[bus_pkg::CAN_T_BRP +: bus_pkg::CAN_T_BRP_W]), .tseg1(cfg.ua_bit[bus_pkg::CAN_T_TSEG1 +: 4]),
    .tseg2(cfg.ua_bit[bus_pkg::CAN_T_TSEG2 +: 3]), .sjw(cfg.ua_bit[bus_pkg::CAN_T_SJW +: 2]),
    .ev_sof(cn_sof), .ev(cn_ev), .ev_err(cn_err), .id(cn_id), .ide(cn_ide), .rtr(cn_rtr), .dlc(cn_dlc),
    .nbytes(cn_nb), .nwhole(cn_nw), .f_stuff(cn_fs), .f_crc(cn_fc), .f_form(cn_ff), .f_ack(cn_fa),
    .field(cn_field), .last_unsure(cn_lu), .d_take(cn_dtake), .d_bit(cn_dbit), .d_byte_end(cn_dend), .d_idx(cn_didx), .ram_we(cn_we), .ram_wa(cn_wa), .ram_wd(cn_wd));
  // the CAN match (bus_pkg REG_CAN_M_*): the CAN record goes out with it, CAN_M_LAT clocks after the frame's end
  can_match u_cm (.clk(clk), .wr(reg_wr), .addr(reg_addr), .data(reg_data), .en_can(en[bus_pkg::EN_CAN]),
    .sof(cn_sof), .d_take(cn_dtake), .d_bit(cn_dbit), .d_byte_end(cn_dend), .d_idx(cn_didx), .ev(cn_ev), .id(cn_id), .ide(cn_ide),
    .rtr(cn_rtr), .flags({cn_fa, cn_ff, cn_fc, cn_fs}), .match_ev(cn_mev), .match(cn_match));
  // between frames (for the windows' edge 0): from a frame's SOF to its end the decoder is in one; the end of every
  // frame, broken ones too, is can_rx's ev, and a decoder turned off is in none
  logic cn_out = 1'b1;
  always_ff @(posedge clk) cn_out <= !en[bus_pkg::EN_CAN] || cn_ev || (cn_out && !cn_sof);

  // ---- records: the CAN record alone
  wire [3:0] can_dw = (cn_nb + 4'd1) >> 1;             // data words: two bytes each
  logic [15:0] can_w2;                                  // CAN record word 2 (bus_pkg CAN_W2_*)
  always_comb begin
    can_w2 = '0;
    can_w2[bus_pkg::CAN_W2_NWHOLE +: bus_pkg::CAN_W2_NWHOLE_W] = cn_nw;
    can_w2[bus_pkg::CAN_W2_FIELD +: bus_pkg::CAN_FIELD_W] = cn_field;
    can_w2[bus_pkg::CAN_W2_HAS_NWHOLE] = 1'b1;
    can_w2[bus_pkg::CAN_W2_LAST_UNSURE] = cn_lu;
    can_w2[bus_pkg::CAN_W2_DLC +: 4] = cn_dlc;
  end
  logic [6:0] r_fl;
  logic [PM*16-1:0] r_pay;
  always_comb begin
    r_fl = '0; r_pay = '0;
    r_fl[bus_pkg::F_CAN_STUFF] = cn_fs; r_fl[bus_pkg::F_CAN_CRC] = cn_fc; r_fl[bus_pkg::F_CAN_FORM] = cn_ff;
    r_fl[bus_pkg::F_CAN_ACK] = cn_fa; r_fl[bus_pkg::F_CAN_MATCH] = cn_match;
    // words 3-5 here; the timestamp and the data words come from the CAN record memory (rec_wr RAM_SRC)
    r_pay[0 +: 48] = {can_w2, cn_id[15:0], cn_ide, cn_rtr, 1'b0, cn_id[28:16]};
  end
  wire fwe, rec_ev; wire [FAW-1:0] fwa; wire [15:0] fwd; wire [FAW:0] fwp, rp_c; wire [3:0] cn_ridx;
  localparam int CAN_PAY_FIRST = bus_pkg::REC_HDR_W + 3;   // a CAN record's first data word (after ID high, ID low, word 2)
  rec_wr #(.N_SRC(1), .AW(FAW), .RAM_SRC(0), .RAM_PAY_FIRST(CAN_PAY_FIRST)) u_wr (.clk(clk), .ev(cn_mev),
    .typ(bus_pkg::REC_CAN), .len(bus_pkg::LEN_CAN_BASE + can_dw), .flags(r_fl), .pay(r_pay), .ts_now(ts), .rp(rp_c),
    .ram_ra(cn_ra), .ram_rd(cn_rd), .ram_idx(cn_ridx), .we(fwe), .wa(fwa), .wd(fwd), .wp(fwp), .rec_ev(rec_ev));
  // the CAN record memory in registers (2 timestamp + 4 data words), read as a block RAM would be: the word rec_wr
  // addressed a clock before, through a mux on its record word index then (a register; the address is arithmetic)
  localparam int CRW = bus_pkg::CAN_RAM_DATA + bus_pkg::CAN_DATA_MAX / 2;
  logic [15:0] can_r [0:CRW-1];
  logic [15:0] can_q;
  initial for (int i = 0; i < CRW; i++) can_r[i] = 16'd0;
  // the record word that reads memory word i (rec_wr: words 1-2 the timestamp, RAM_PAY_FIRST on the data)
  function automatic logic [3:0] word_of(input int i);
    word_of = (i < bus_pkg::CAN_RAM_DATA) ? 4'(i - bus_pkg::CAN_RAM_TS + 1) : 4'(i - bus_pkg::CAN_RAM_DATA + CAN_PAY_FIRST);
  endfunction
  always_ff @(posedge clk) for (int i = 0; i < CRW; i++) if (cn_we && cn_wa == 4'(i)) can_r[i] <= cn_wd;
  always_comb begin
    can_q = 16'd0;
    for (int i = 0; i < CRW; i++) if (cn_ridx == word_of(i)) can_q = can_r[i];
  end
  assign cn_rd = can_q;

  // ---- waveform
  wire wtick, wwe, wforced, force_ev, rearm_ev; wire [bus_pkg::WAVE_AW-1:0] wwp; bus_pkg::wave_state_e wst;
  wire wtick_t;
  ts_tick #(.W(16)) u_wdiv (.clk(clk), .ts(ts[15:0]), .sh({1'b0, cfg.wave_sh}), .tick(wtick_t));
  assign wtick = wtick_t && en[bus_pkg::EN_WAVE];
  wire [bus_pkg::WTRIG_W-1:0] hits = {cn_mev && cn_match, rec_ev, cn_err, cn_err, cn_sof};   // WTRIG_CAN_MATCH .. WTRIG_CAN_SOF
                                                        // (WTRIG_ERR: the CAN decoder's errors, the only errors here)
  logic hit = 1'b0;                                     // registered: the mask and the OR off the decoder's paths
  always_ff @(posedge clk) hit <= |(hits & cfg.wave_trig);
  logic wtrig = 1'b0;                                   // an event since the last stored sample
  always_ff @(posedge clk)
    if (wst != bus_pkg::WS_ARMED) wtrig <= 1'b0; else if (wwe) wtrig <= hit; else if (hit) wtrig <= 1'b1;
  // restart (can_pkg, the capture): the waveform's settings, the log's and windows' registers, a clock after their
  // write (their addresses decoded a clock ahead: the address is still for many clocks before the write's strobe,
  // bus_sync, so the strobe joins a registered flag, off can_match's decode of the same write); EN_WAVE turning on
  logic wave_on_d = 1'b0, wave_new = 1'b0, restart_reg = 1'b0;
  always_ff @(posedge clk) begin
    restart_reg <= reg_addr == bus_pkg::REG_WAVE_TRIG || reg_addr == bus_pkg::REG_WAVE_SH
                   || reg_addr == bus_pkg::REG_WAVE_PRE
                   || (reg_addr >= can_pkg::REG_LOG_CFG && reg_addr <= can_pkg::REG_WIN_FIRST);
    wave_on_d <= en[bus_pkg::EN_WAVE];
    wave_new  <= (reg_wr && restart_reg) || (en[bus_pkg::EN_WAVE] && !wave_on_d);
  end
  wire deep_arm;                                       // op 18
  wire wrestart = rearm_ev || wave_new || rst || deep_arm;
  wave_cap u_wave (.clk(clk), .tick(wtick), .fire(wtrig), .restart(wrestart), .force_ev(force_ev), .pre(cfg.wave_pre),
                   .we(wwe), .wp(wwp), .st(wst), .forced(wforced));
  // the newest sample's time (bus_pkg ST_I_WTS): still once held, taken whole in one clock (ts_now)
  logic [TSW-1:0] wts = '0;
  always_ff @(posedge clk) if (wwe) wts <= ts_now;

  // ---- the deep capture: the level log and the edge windows, held by the waveform's trigger as the waveform takes it
  // (armed), or at once when op 14 has held the waveform; restarted with it (can_pkg, the capture)
  logic deep_fire = 1'b0, deep_force = 1'b0, wforced_d = 1'b0;
  always_ff @(posedge clk) begin
    deep_fire <= hit && (wst == bus_pkg::WS_ARMED);    // the waveform takes this event (at its next tick)
    wforced_d <= wforced; deep_force <= wforced && !wforced_d;
  end
  wire [15:0] log_rd, win_rd; wire arm_tog;
  wire [bus_pkg::WAVE_AW-1:0] wave_ra;                 // every SCLK-side memory's read address (can_cmd)
  can_pkg::log_state_e lg_st, sn_log_st; wire lg_wrap, sn_log_wrap, wn_held, sn_win_held;
  wire [can_pkg::MEM_AW-1:0] lg_wp; wire [TSW-1:0] lg_t;
  wire [can_pkg::MEM_AW-can_pkg::WIN_SW-1:0] wn_slot; wire wn_full;
  wire lg_we, wn_we; wire [can_pkg::MEM_AW-1:0] lg_wa, wn_wa; wire [15:0] lg_wd, wn_wd;
  lvl_log u_log (.clk(clk), .lv({ccfg.log_a_can ? can_in : la, lb}), .on(ccfg.log_on & {2{en[bus_pkg::EN_WAVE]}}),
    .restart(wrestart), .fire(deep_fire), .hold(deep_force),
    .post_n(can_pkg::MEM_AW'({ccfg.log_post, {can_pkg::LOG_POST_STEP_SH{1'b0}}})), .ts(ts_now),
    .we(lg_we), .wa(lg_wa), .wd(lg_wd), .st(lg_st), .t_last(lg_t), .wp(lg_wp), .wrapped(lg_wrap));
  edge_win u_win (.clk(clk), .code({cha_q, chb_q}), .lvl(can_in), .outside(cn_out), .fend(cn_ev),
    .on(ccfg.win_on && en[bus_pkg::EN_WAVE]), .wrap(ccfg.win_wrap), .post(ccfg.win_post),
    .first(ccfg.win_first), .restart(wrestart), .hold(deep_fire || deep_force), .ts(ts_now),
    .we(wn_we), .wa(wn_wa), .wd(wn_wd), .held(wn_held), .slot(wn_slot), .full(wn_full));

  // ---------------- SCLK side
  wire [2:0] bit_i; wire [3:0] byte_i, tx_byte_i; wire [7:0] rx_byte, tx_byte;
  wire [FAW:0] rp, snap_wp, snap_used; wire [15:0] fifo_rd, wave_rd; wire [bus_pkg::WAVE_AW-1:0] snap_wwp;
  wire [5:0] wr_addr; wire [7:0] wr_data; wire wr_tog, wforce_tog, wave_pair, snap_wforced; wire [TSW-1:0] snap_wts;
  bus_pkg::wave_state_e snap_wst;
  spi_slave u_spi (.sclk(spi_sclk), .cs_n(spi_cs_n), .mosi(spi_mosi), .miso(spi_miso),
                   .bit_i(bit_i), .byte_i(byte_i), .rx_byte(rx_byte), .tx_byte_i(tx_byte_i), .tx_byte(tx_byte));
  // (E0's waveform time is read as it stands, as E3's bytes: still once held, when it is read; can_pkg)
  can_cmd #(.FAW(FAW)) u_cmd (.sclk(spi_sclk), .cs_n(spi_cs_n), .bit_i(bit_i), .byte_i(byte_i),
    .rx_byte(rx_byte), .tx_byte_i(tx_byte_i), .tx_byte(tx_byte), .rp(rp), .fifo_rd(fifo_rd), .wave_ra(wave_ra),
    .wave_rd(wave_rd), .wr_addr(wr_addr), .wr_data(wr_data), .wr_tog(wr_tog), .wforce_tog(wforce_tog),
    .wave_pair(wave_pair), .lock(lock), .nlost(nlost), .snap_wp(snap_wp), .snap_used(snap_used),
    .snap_wwp(snap_wwp), .snap_wst(snap_wst), .snap_wforced(snap_wforced), .wts(wts),
    .log_rd(log_rd), .win_rd(win_rd), .arm_tog(arm_tog), .snap_log_st(sn_log_st), .snap_log_wrap(sn_log_wrap),
    .snap_win_held(sn_win_held), .log_wp(lg_wp), .log_t(lg_t), .win_slot(wn_slot), .win_full(wn_full));
  bus_sync #(.FAW(FAW)) u_sync (.clk(clk), .cs_n(spi_cs_n), .wr_addr(wr_addr), .wr_data(wr_data), .wr_tog(wr_tog),
    .wforce_tog(wforce_tog), .wave_pair(wave_pair), .rp(rp), .reg_wr(reg_wr_s), .reg_addr(reg_addr),
    .reg_data(reg_data), .force_ev(force_ev), .rearm_ev(rearm_ev), .rp_c(rp_c), .ready_n(ready_n), .wp(fwp),
    .wwp(wwp), .wst(wst), .wforced(wforced), .wts(wts), .snap_wp(snap_wp), .snap_used(snap_used),
    .snap_wwp(snap_wwp), .snap_wst(snap_wst), .snap_wforced(snap_wforced), .snap_wts(snap_wts));
  can_sync u_csync (.clk(clk), .cs_n(spi_cs_n), .arm_tog(arm_tog), .arm_ev(deep_arm), .log_st(lg_st), .log_wrap(lg_wrap),
    .win_held(wn_held), .snap_log_st(sn_log_st), .snap_log_wrap(sn_log_wrap), .snap_win_held(sn_win_held));

  // ---------------- memories: 1024 x 16 per block, written at 125 MHz, read on SCLK
  wire [15:0] fdo0, fdo1;
  logic       rsel = 1'b0;                              // FIFO block of the word on fdo (one SCLK edge after rp)
  SDPB fifo0 (.DO(fdo0), .DI(fwd), .BLKSELA(3'b000), .BLKSELB(3'b000),
              .ADA({fwa[9:0], 4'b0011}), .ADB({rp[9:0], 4'b0000}),
              .CLKA(clk), .CLKB(spi_sclk), .CEA(fwe && (FIFO_BLOCKS == 1 || !fwa[FAW-1])), .CEB(1'b1), .OCE(1'b1),
              .RESETA(1'b0), .RESETB(1'b0));
  defparam fifo0.READ_MODE = 1'b0; defparam fifo0.BIT_WIDTH_0 = 16; defparam fifo0.BIT_WIDTH_1 = 16;
  defparam fifo0.BLK_SEL_0 = 3'b000; defparam fifo0.BLK_SEL_1 = 3'b000; defparam fifo0.RESET_MODE = "SYNC";
  generate if (FIFO_BLOCKS == 2) begin : g_fifo2
    SDPB fifo1 (.DO(fdo1), .DI(fwd), .BLKSELA(3'b000), .BLKSELB(3'b000),
                .ADA({fwa[9:0], 4'b0011}), .ADB({rp[9:0], 4'b0000}),
                .CLKA(clk), .CLKB(spi_sclk), .CEA(fwe && fwa[FAW-1]), .CEB(1'b1), .OCE(1'b1),
                .RESETA(1'b0), .RESETB(1'b0));
    defparam fifo1.READ_MODE = 1'b0; defparam fifo1.BIT_WIDTH_0 = 16; defparam fifo1.BIT_WIDTH_1 = 16;
    defparam fifo1.BLK_SEL_0 = 3'b000; defparam fifo1.BLK_SEL_1 = 3'b000; defparam fifo1.RESET_MODE = "SYNC";
    always_ff @(posedge spi_sclk) rsel <= rp[FAW-1];
  end else begin : g_fifo1
    assign fdo1 = 16'd0;
  end endgenerate
  assign fifo_rd = rsel ? fdo1 : fdo0;
  // converter A in the high byte: op 13 sends each pair's high byte first, A then B (bus_pkg OP_WAVE_RD)
  SDPB wave (.DO(wave_rd), .DI({cha_q, chb_q}), .BLKSELA(3'b000), .BLKSELB(3'b000),
             .ADA({wwp, 4'b0011}), .ADB({wave_ra, 4'b0000}),
             .CLKA(clk), .CLKB(spi_sclk), .CEA(wwe), .CEB(1'b1), .OCE(1'b1), .RESETA(1'b0), .RESETB(1'b0));
  defparam wave.READ_MODE = 1'b0; defparam wave.BIT_WIDTH_0 = 16; defparam wave.BIT_WIDTH_1 = 16;
  defparam wave.BLK_SEL_0 = 3'b000; defparam wave.BLK_SEL_1 = 3'b000; defparam wave.RESET_MODE = "SYNC";
  // the level log and the edge windows: written at 125 MHz, read on SCLK at the addressed reads' address
  SDPB elog (.DO(log_rd), .DI(lg_wd), .BLKSELA(3'b000), .BLKSELB(3'b000),
             .ADA({lg_wa, 4'b0011}), .ADB({wave_ra, 4'b0000}),
             .CLKA(clk), .CLKB(spi_sclk), .CEA(lg_we), .CEB(1'b1), .OCE(1'b1), .RESETA(1'b0), .RESETB(1'b0));
  defparam elog.READ_MODE = 1'b0; defparam elog.BIT_WIDTH_0 = 16; defparam elog.BIT_WIDTH_1 = 16;
  defparam elog.BLK_SEL_0 = 3'b000; defparam elog.BLK_SEL_1 = 3'b000; defparam elog.RESET_MODE = "SYNC";
  SDPB wins (.DO(win_rd), .DI(wn_wd), .BLKSELA(3'b000), .BLKSELB(3'b000),
             .ADA({wn_wa, 4'b0011}), .ADB({wave_ra, 4'b0000}),
             .CLKA(clk), .CLKB(spi_sclk), .CEA(wn_we), .CEB(1'b1), .OCE(1'b1), .RESETA(1'b0), .RESETB(1'b0));
  defparam wins.READ_MODE = 1'b0; defparam wins.BIT_WIDTH_0 = 16; defparam wins.BIT_WIDTH_1 = 16;
  defparam wins.BLK_SEL_0 = 3'b000; defparam wins.BLK_SEL_1 = 3'b000; defparam wins.RESET_MODE = "SYNC";
endmodule
`default_nettype wire
