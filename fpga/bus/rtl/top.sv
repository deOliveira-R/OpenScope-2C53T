// OpenScope bus analyser core for the FNIRSI 2C53T (GW1N-UV2 QN48): the design the firmware loads in Bus mode
// instead of the capture core. The protocol is in bus_cmd.sv and bus_pkg.sv.
//
//   clkgen ── clk ── adc_in ──── codes ──┬─ bus_front A/B ── levels ──┬─ uart A, uart B, K-line, SPI, I2C, CAN
//                                         │                            └──────── records ── rec_wr ── FIFO (BSRAM)
//                                         └─ wave_cap (trigger: decoder events) ── waveform (BSRAM)
//                 bus_sync ══ crossing ══ bus_cmd ── spi_slave ── MCU                  (read side of both: SCLK)
`default_nettype none
module top #(
  parameter logic [7:0] TAG = 8'hB3,                   // B3: a CAN record says when its last whole byte may hold error-flag
                                                       // bits (B2: its whole data bytes; B1: the CAN match trigger and
                                                       // the waveform's time)
  parameter int FIFO_BLOCKS = 1,                       // 1: 1024 words, 2: 2048 words
  parameter logic [7:0] INC = 8'hFF                    // a 0 at EN_x builds without that decoder (a smaller design)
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
  localparam int TSW = bus_pkg::TS_W;
  localparam int PM = bus_pkg::REC_PAY_MAX;
  wire clk, lock, rst; wire [7:0] nlost;
  clkgen u_clk (.clk25(clk25), .clk(clk), .lock(lock), .rst(rst), .nlost(nlost));

  // ---------------- 125 MHz side
  bus_pkg::cfg_t cfg;
  wire reg_wr; wire [5:0] reg_addr; wire [7:0] reg_data;
  bus_regs u_regs (.clk(clk), .wr(reg_wr), .addr(reg_addr), .data(reg_data), .cfg(cfg));

  wire [7:0] cha_q, chb_q;
  adc_in u_adc (.clk(clk), .cha_clk(cha_clk), .chb_clk(chb_clk), .cha_d(cha_d), .chb_d(chb_d), .cha_q(cha_q), .chb_q(chb_q));
  wire la, lb;
  bus_front u_fa (.clk(clk), .code(cha_q), .th_hi(cfg.th_hi_a), .th_lo(cfg.th_lo_a), .glitch(cfg.gl_a), .inv(cfg.inv[0]), .lvl(la));
  bus_front u_fb (.clk(clk), .code(chb_q), .th_hi(cfg.th_hi_b), .th_lo(cfg.th_lo_b), .glitch(cfg.gl_b), .inv(cfg.inv[1]), .lvl(lb));

  // Timestamp: 125 MHz cycles, two halves; the high half takes the low half's carry one clock late (registered), so
  // the high half read one clock after the low half belongs to the same instant (rec_wr, can_rx's SOF latch).
  localparam int TSH = TSW / 2;
  logic [TSH-1:0] ts_lo = '0, ts_hi = '0;
  logic           ts_cy = 1'b0;
  always_ff @(posedge clk) begin ts_lo <= ts_lo + 1'b1; ts_cy <= (ts_lo == '1); ts_hi <= ts_hi + ts_cy; end
  wire [TSW-1:0] ts = {ts_hi, ts_lo};
  wire sen, kl_tick;
  ts_tick #(.W(16)) u_sen (.clk(clk), .ts(ts[15:0]), .sh({1'b0, cfg.sen_sh}), .tick(sen));
  logic kl_b = 1'b0, kl_tick_r = 1'b0;                  // K-line wake tick: timestamp bit KL_TICK_SH falling
  always_ff @(posedge clk) begin kl_b <= ts[bus_pkg::KL_TICK_SH - 1]; kl_tick_r <= kl_b && !ts[bus_pkg::KL_TICK_SH - 1]; end
  assign kl_tick = kl_tick_r;
  logic [7:0] en = 8'd0;                                // decoder enables, registered (off rst's fan-out)
  always_ff @(posedge clk) en <= rst ? 8'd0 : (cfg.en & INC);

  // ---- decoders
  wire ua_ev, ua_fe, ua_pe, ua_bk; wire [7:0] ua_d;
  // decoder inputs: the levels after each decoder's choice of converter, registered (off the decoders' own paths)
  logic ua_rx = 1'b1, can_in = 1'b1, spi_sck = 1'b1, spi_sdi = 1'b1, i2c_scl = 1'b1, i2c_sda = 1'b1;
  wire  sck_b = cfg.spi_cfg[bus_pkg::SPI_CFG_SCK_B];
  always_ff @(posedge clk) begin
    ua_rx   <= cfg.ua_cfg[bus_pkg::UART_CFG_CH_B] ? lb : la;    // UART A listens on A, or on B for a K-line there
    can_in  <= cfg.can_b ? lb : la;
    spi_sck <= sck_b ? lb : la;            spi_sdi <= sck_b ? la : lb;
    i2c_scl <= cfg.i2c_scl_b ? lb : la;    i2c_sda <= cfg.i2c_scl_b ? la : lb;
  end
  uart_rx #(.BW(16)) u_ua (.clk(clk), .en_in(en[bus_pkg::EN_UA]), .sen_in(sen), .rx(ua_rx), .bit_t(cfg.ua_bit),
    .par_en(cfg.ua_cfg[bus_pkg::UART_CFG_PAR]), .par_odd(cfg.ua_cfg[bus_pkg::UART_CFG_ODD]), .at_edge(cfg.ua_cfg[bus_pkg::UART_CFG_AT_EDGE]), .d7(cfg.ua_cfg[bus_pkg::UART_CFG_DATA7]),
    .ev(ua_ev), .data(ua_d), .ferr(ua_fe), .perr(ua_pe), .brk(ua_bk));
  wire ub_ev, ub_fe, ub_pe, ub_bk; wire [7:0] ub_d;
  uart_rx #(.BW(16)) u_ub (.clk(clk), .en_in(en[bus_pkg::EN_UB]), .sen_in(sen), .rx(lb), .bit_t(cfg.ub_bit),
    .par_en(cfg.ub_cfg[bus_pkg::UART_CFG_PAR]), .par_odd(cfg.ub_cfg[bus_pkg::UART_CFG_ODD]), .at_edge(cfg.ub_cfg[bus_pkg::UART_CFG_AT_EDGE]), .d7(cfg.ub_cfg[bus_pkg::UART_CFG_DATA7]),
    .ev(ub_ev), .data(ub_d), .ferr(ub_fe), .perr(ub_pe), .brk(ub_bk));
  wire kw_ev, kw_fast, kw_five, kw_fe; wire [bus_pkg::KL_T_W-1:0] kw_lo, kw_hi;
  kline_wake u_kw (.clk(clk), .en_in(en[bus_pkg::EN_KL]), .sen_in(sen), .rx(ua_rx), .wt(kl_tick),
    .ev(kw_ev), .t_low(kw_lo), .t_high(kw_hi), .fast(kw_fast), .five(kw_five), .fe(kw_fe));
  wire sp_ev, sp_end, sp_first, sp_part; wire [7:0] sp_d; wire [3:0] sp_n;
  spi_dec u_spid (.clk(clk), .en_in(en[bus_pkg::EN_SPI]), .sen_in(sen), .sck(spi_sck), .sdi(spi_sdi),
    .cpol(cfg.spi_cfg[bus_pkg::SPI_CFG_CPOL]), .cpha(cfg.spi_cfg[bus_pkg::SPI_CFG_CPHA]),
    .lsb_first(cfg.spi_cfg[bus_pkg::SPI_CFG_LSB]), .gap(cfg.ub_bit),
    .ev(sp_ev), .ev_end(sp_end), .data(sp_d), .nbits(sp_n), .first(sp_first), .part(sp_part));
  wire ic_ev, ic_stop, ic_ack, ic_st, ic_rs, ic_ad; wire [7:0] ic_d;
  i2c_dec u_i2c (.clk(clk), .en_in(en[bus_pkg::EN_I2C]), .sen_in(sen), .scl(i2c_scl), .sda(i2c_sda),
    .ev(ic_ev), .ev_stop(ic_stop), .data(ic_d), .ack(ic_ack), .f_start(ic_st), .f_rstart(ic_rs),
    .f_addr(ic_ad));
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

  // ---- records. Source 0 has the highest priority.
  localparam int NS = 6;
  localparam int S_CAN = 0, S_SPI = 1, S_I2C = 2, S_UA = 3, S_UB = 4, S_KW = 5;
  logic [NS-1:0] r_ev; logic [NS*4-1:0] r_typ, r_len; logic [NS*7-1:0] r_fl;
  logic [NS*PM*16-1:0] r_pay;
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
  always_comb begin
    r_ev = '0; r_typ = '0; r_len = '0; r_fl = '0; r_pay = '0;
    r_ev[S_CAN] = cn_mev; r_typ[4*S_CAN +: 4] = bus_pkg::REC_CAN; r_len[4*S_CAN +: 4] = bus_pkg::LEN_CAN_BASE + can_dw;
    r_fl[7*S_CAN + bus_pkg::F_CAN_STUFF] = cn_fs; r_fl[7*S_CAN + bus_pkg::F_CAN_CRC] = cn_fc;
    r_fl[7*S_CAN + bus_pkg::F_CAN_FORM] = cn_ff;  r_fl[7*S_CAN + bus_pkg::F_CAN_ACK] = cn_fa;
    r_fl[7*S_CAN + bus_pkg::F_CAN_MATCH] = cn_match;
    // words 3-5 here; the timestamp and the data words come from the CAN record memory (rec_wr RAM_SRC)
    r_pay[16*PM*S_CAN +: 48] = {can_w2, cn_id[15:0], cn_ide, cn_rtr, 1'b0, cn_id[28:16]};
    r_ev[S_SPI] = sp_ev; r_typ[4*S_SPI +: 4] = sp_end ? bus_pkg::REC_SPI_END : bus_pkg::REC_SPI_WORD;
    r_len[4*S_SPI +: 4] = sp_end ? bus_pkg::LEN_SPI_END : bus_pkg::LEN_SPI_WORD;
    r_fl[7*S_SPI + bus_pkg::F_SPI_FIRST] = sp_first; r_fl[7*S_SPI + bus_pkg::F_SPI_PART] = sp_part;
    r_pay[16*PM*S_SPI +: 16] = {sp_n, 4'd0, sp_d};
    r_ev[S_I2C] = ic_ev; r_typ[4*S_I2C +: 4] = ic_stop ? bus_pkg::REC_I2C_STOP : bus_pkg::REC_I2C_BYTE;
    r_len[4*S_I2C +: 4] = ic_stop ? bus_pkg::LEN_I2C_STOP : bus_pkg::LEN_I2C_BYTE;
    r_fl[7*S_I2C + bus_pkg::F_I2C_START] = ic_st; r_fl[7*S_I2C + bus_pkg::F_I2C_RSTART] = ic_rs;
    r_fl[7*S_I2C + bus_pkg::F_I2C_ADDR] = ic_ad;
    r_pay[16*PM*S_I2C +: 16] = {7'd0, ic_ack, ic_d};
    r_ev[S_UA] = ua_ev; r_typ[4*S_UA +: 4] = bus_pkg::REC_UART_A; r_len[4*S_UA +: 4] = bus_pkg::LEN_UART;
    r_fl[7*S_UA + bus_pkg::F_UART_FERR] = ua_fe; r_fl[7*S_UA + bus_pkg::F_UART_PERR] = ua_pe; r_fl[7*S_UA + bus_pkg::F_UART_BRK] = ua_bk;
    r_pay[16*PM*S_UA +: 16] = {8'd0, ua_d};
    r_ev[S_UB] = ub_ev; r_typ[4*S_UB +: 4] = bus_pkg::REC_UART_B; r_len[4*S_UB +: 4] = bus_pkg::LEN_UART;
    r_fl[7*S_UB + bus_pkg::F_UART_FERR] = ub_fe; r_fl[7*S_UB + bus_pkg::F_UART_PERR] = ub_pe; r_fl[7*S_UB + bus_pkg::F_UART_BRK] = ub_bk;
    r_pay[16*PM*S_UB +: 16] = {8'd0, ub_d};
    r_ev[S_KW] = kw_ev; r_typ[4*S_KW +: 4] = bus_pkg::REC_KL_WAKE; r_len[4*S_KW +: 4] = bus_pkg::LEN_KL_WAKE;
    r_fl[7*S_KW + bus_pkg::F_KL_FAST] = kw_fast; r_fl[7*S_KW + bus_pkg::F_KL_5BAUD] = kw_five;
    r_fl[7*S_KW + bus_pkg::F_KL_ADDR_FE] = kw_fe;
    r_pay[16*PM*S_KW +: 16] = {kw_hi, kw_lo};
  end
  wire fwe, rec_ev; wire [FAW-1:0] fwa; wire [15:0] fwd; wire [FAW:0] fwp, rp_c;
  rec_wr #(.N_SRC(NS), .AW(FAW), .RAM_SRC(S_CAN), .RAM_PAY_FIRST(bus_pkg::REC_HDR_W + 3)) u_wr (.clk(clk), .ev(r_ev),
    .typ(r_typ), .len(r_len), .flags(r_fl), .pay(r_pay), .ts_now(ts), .rp(rp_c), .ram_ra(cn_ra), .ram_rd(cn_rd), .we(fwe), .wa(fwa), .wd(fwd), .wp(fwp), .rec_ev(rec_ev));

  // ---- waveform
  wire wtick, wwe, wforced, force_ev, rearm_ev; wire [bus_pkg::WAVE_AW-1:0] wwp; bus_pkg::wave_state_e wst;
  wire wtick_t;
  ts_tick #(.W(16)) u_wdiv (.clk(clk), .ts(ts[15:0]), .sh({1'b0, cfg.wave_sh}), .tick(wtick_t));
  assign wtick = wtick_t && en[bus_pkg::EN_WAVE];
  wire any_err = cn_err || (ua_ev && (ua_fe || ua_pe)) || (ub_ev && (ub_fe || ub_pe))
                 || (sp_ev && sp_part);
  wire [bus_pkg::WTRIG_W-1:0] hits = {cn_mev && cn_match, rec_ev, any_err, cn_err, cn_sof};   // WTRIG_CAN_MATCH .. WTRIG_CAN_SOF
  logic hit = 1'b0;                                     // registered: the mask and the OR off the decoders' paths
  always_ff @(posedge clk) hit <= |(hits & cfg.wave_trig);
  logic wtrig = 1'b0;                                   // an event since the last stored sample
  always_ff @(posedge clk)
    if (wst != bus_pkg::WS_ARMED) wtrig <= 1'b0; else if (wwe) wtrig <= hit; else if (hit) wtrig <= 1'b1;
  // restart on the waveform's own settings only (bus_pkg, REG_WAVE_SH): one clock after the write, or after EN_WAVE turns on
  logic wave_on_d = 1'b0, wave_new = 1'b0;
  always_ff @(posedge clk) begin
    wave_on_d <= en[bus_pkg::EN_WAVE];
    wave_new  <= (reg_wr && (reg_addr == bus_pkg::REG_WAVE_TRIG || reg_addr == bus_pkg::REG_WAVE_SH || reg_addr == bus_pkg::REG_WAVE_PRE))
                 || (en[bus_pkg::EN_WAVE] && !wave_on_d);
  end
  wave_cap u_wave (.clk(clk), .tick(wtick), .fire(wtrig), .restart(rearm_ev || wave_new || rst), .force_ev(force_ev), .pre(cfg.wave_pre),
                   .we(wwe), .wp(wwp), .st(wst), .forced(wforced));
  // the newest sample's time (bus_pkg ST_I_WTS): still once held. Taken whole in one clock: the high half the low half
  // goes with is ts_hi + ts_cy (ts_hi takes the carry one clock late, so {ts_hi, ts_lo} is 65536 low as ts_lo wraps)
  logic [TSW-1:0] wts = '0;
  wire  [TSH-1:0] ts_hi_now = ts_hi + ts_cy;
  always_ff @(posedge clk) if (wwe) wts <= {ts_hi_now, ts_lo};

  // ---------------- SCLK side
  wire [2:0] bit_i; wire [3:0] byte_i, tx_byte_i; wire [7:0] rx_byte, tx_byte;
  wire [FAW:0] rp, snap_wp, snap_used; wire [15:0] fifo_rd, wave_rd; wire [bus_pkg::WAVE_AW-1:0] wave_ra, snap_wwp;
  wire [5:0] wr_addr; wire [7:0] wr_data; wire wr_tog, wforce_tog, wave_pair, snap_wforced; wire [TSW-1:0] snap_wts;
  bus_pkg::wave_state_e snap_wst;
  spi_slave u_spi (.sclk(spi_sclk), .cs_n(spi_cs_n), .mosi(spi_mosi), .miso(spi_miso),
                   .bit_i(bit_i), .byte_i(byte_i), .rx_byte(rx_byte), .tx_byte_i(tx_byte_i), .tx_byte(tx_byte));
  bus_cmd #(.TAG(TAG), .FAW(FAW)) u_cmd (.sclk(spi_sclk), .cs_n(spi_cs_n), .bit_i(bit_i), .byte_i(byte_i),
    .rx_byte(rx_byte), .tx_byte_i(tx_byte_i), .tx_byte(tx_byte), .rp(rp), .fifo_rd(fifo_rd), .wave_ra(wave_ra),
    .wave_rd(wave_rd), .wr_addr(wr_addr), .wr_data(wr_data), .wr_tog(wr_tog), .wforce_tog(wforce_tog),
    .wave_pair(wave_pair), .lock(lock), .nlost(nlost), .snap_wp(snap_wp), .snap_used(snap_used),
    .snap_wwp(snap_wwp), .snap_wst(snap_wst), .snap_wforced(snap_wforced), .snap_wts(snap_wts));
  bus_sync #(.FAW(FAW)) u_sync (.clk(clk), .cs_n(spi_cs_n), .wr_addr(wr_addr), .wr_data(wr_data), .wr_tog(wr_tog),
    .wforce_tog(wforce_tog), .wave_pair(wave_pair), .rp(rp), .reg_wr(reg_wr), .reg_addr(reg_addr),
    .reg_data(reg_data), .force_ev(force_ev), .rearm_ev(rearm_ev), .rp_c(rp_c), .ready_n(ready_n), .wp(fwp),
    .wwp(wwp), .wst(wst), .wforced(wforced), .wts(wts), .snap_wp(snap_wp), .snap_used(snap_used),
    .snap_wwp(snap_wwp), .snap_wst(snap_wst), .snap_wforced(snap_wforced), .snap_wts(snap_wts));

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
  // CAN record memory: SOF timestamp and data words, written by can_rx, read by rec_wr (both at 125 MHz)
  SDPB can_ram (.DO(cn_rd), .DI(cn_wd), .BLKSELA(3'b000), .BLKSELB(3'b000),
                .ADA({6'd0, cn_wa, 4'b0011}), .ADB({6'd0, cn_ra, 4'b0000}),
                .CLKA(clk), .CLKB(clk), .CEA(cn_we), .CEB(1'b1), .OCE(1'b1), .RESETA(1'b0), .RESETB(1'b0));
  defparam can_ram.READ_MODE = 1'b0; defparam can_ram.BIT_WIDTH_0 = 16; defparam can_ram.BIT_WIDTH_1 = 16;
  defparam can_ram.BLK_SEL_0 = 3'b000; defparam can_ram.BLK_SEL_1 = 3'b000; defparam can_ram.RESET_MODE = "SYNC";
  // converter A in the high byte: op 13 sends each pair's high byte first, A then B (bus_pkg OP_WAVE_RD)
  SDPB wave (.DO(wave_rd), .DI({cha_q, chb_q}), .BLKSELA(3'b000), .BLKSELB(3'b000),
             .ADA({wwp, 4'b0011}), .ADB({wave_ra, 4'b0000}),
             .CLKA(clk), .CLKB(spi_sclk), .CEA(wwe), .CEB(1'b1), .OCE(1'b1), .RESETA(1'b0), .RESETB(1'b0));
  defparam wave.READ_MODE = 1'b0; defparam wave.BIT_WIDTH_0 = 16; defparam wave.BIT_WIDTH_1 = 16;
  defparam wave.BLK_SEL_0 = 3'b000; defparam wave.BLK_SEL_1 = 3'b000; defparam wave.RESET_MODE = "SYNC";
endmodule
`default_nettype wire
