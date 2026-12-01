/* The CAN core's deep capture, read back (dsp/can_deep.c): from the contract (fpga/bus/rtl/can_pkg.sv). */
#include <stdio.h>
#include <string.h>
#include "can_deep.h"
#include "can_edge.h"
#include "bus_ident.h"
#include "can_deep_fixture.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("  FAIL (line %d): %s\n", __LINE__, #c); fails++; } } while (0)

static void test_status(void)
{
    /* state: wave held, log held (LS_HELD), windows held, log wrapped; WP 0x0123; LOG_T 0x89ABCDEF; FULL, slot 5 */
    uint8_t r[FPGA_CAN_ST3_LEN] = { FPGA_CAN_OP_DEEP_STATUS };
    r[FPGA_CAN_ST3_I_STATE] = (uint8_t)((1u << FPGA_CAN_ST3_STATE_WHELD) | (FPGA_CAN_LS_HELD << FPGA_CAN_ST3_STATE_LOG) |
                                        (1u << FPGA_CAN_ST3_STATE_WINHELD) | (1u << FPGA_CAN_ST3_STATE_LOGWRAP));
    r[FPGA_CAN_ST3_I_LOG_WP] = 0x01; r[FPGA_CAN_ST3_I_LOG_WP + 1] = 0x23;
    r[FPGA_CAN_ST3_I_LOG_T] = 0x89; r[FPGA_CAN_ST3_I_LOG_T + 1] = 0xAB; r[FPGA_CAN_ST3_I_LOG_T + 2] = 0xCD; r[FPGA_CAN_ST3_I_LOG_T + 3] = 0xEF;
    r[FPGA_CAN_ST3_I_WIN] = (uint8_t)((1u << FPGA_CAN_ST3_WIN_FULL) | 5u);
    can_deep_status_t s = can_deep_status_parse(r);
    CHECK(s.wave_held && !s.wave_forced && s.log_state == FPGA_CAN_LS_HELD && s.win_held && s.log_wrapped);
    CHECK(s.log_wp == 0x123u && s.log_t == 0x89ABCDEFu && s.win_full && s.win_slot == 5u);
    CHECK(can_deep_all_held(&s, true, true));
    s.log_state = FPGA_CAN_LS_POST;
    CHECK(!can_deep_all_held(&s, true, true) && can_deep_all_held(&s, false, true));   /* a log that is off waits for nothing */
    s.win_held = false;
    CHECK(!can_deep_all_held(&s, false, true) && can_deep_all_held(&s, false, false));
    s.wave_held = false;
    CHECK(!can_deep_all_held(&s, false, false));
    /* the log's span: wrapped = all 1024 from WP (oldest first), else 0 .. WP - 1 */
    s.log_wrapped = true;
    can_log_span_t sp = can_deep_log_span(&s);
    CHECK(sp.first == 0x123u && sp.n == CAN_DEEP_MEM_WORDS);
    s.log_wrapped = false;
    sp = can_deep_log_span(&s);
    CHECK(sp.first == 0u && sp.n == 0x123u);
}

static void test_log(void)
{
    /* entry 0 (a restart: DT 0), then changes 250 and 500 clocks later, then a saturation entry (same levels) */
    const uint16_t w[4] = {
        (uint16_t)((1u << FPGA_CAN_LOG_LINE_A) | (1u << FPGA_CAN_LOG_LINE_B) | 0u),
        (uint16_t)((0u << FPGA_CAN_LOG_LINE_A) | (1u << FPGA_CAN_LOG_LINE_B) | 250u),
        (uint16_t)((1u << FPGA_CAN_LOG_LINE_A) | (0u << FPGA_CAN_LOG_LINE_B) | 500u),
        (uint16_t)((1u << FPGA_CAN_LOG_LINE_A) | (0u << FPGA_CAN_LOG_LINE_B) | FPGA_CAN_LOG_DT_MAX),
    };
    can_log_entry_t e[4];
    can_deep_log_entries(w, 4, 100000u, e);
    CHECK(e[3].t == 100000u && e[2].t == 100000u - FPGA_CAN_LOG_DT_MAX);
    CHECK(e[1].t == e[2].t - 500u && e[0].t == e[1].t - 250u);
    CHECK(e[0].a && e[0].b && !e[1].a && e[1].b && e[2].a && !e[2].b && e[3].a && !e[3].b);
    /* times wrap with the 32-bit timestamp */
    can_deep_log_entries(w, 4, 10u, e);
    CHECK(e[0].t == (uint32_t)(10u - FPGA_CAN_LOG_DT_MAX - 750u));
}

static void test_windows(void)
{
    can_deep_status_t s;
    memset(&s, 0, sizeof s);
    s.win_slot = 3;
    CHECK(can_deep_win_count(&s, false) == 3u && can_deep_win_count(&s, true) == 3u);
    CHECK(can_deep_win_slot(&s, false, 2) == 2u && can_deep_win_slot(&s, true, 2) == 2u);
    s.win_full = true;
    CHECK(can_deep_win_count(&s, false) == FPGA_CAN_WIN_SLOTS);
    CHECK(can_deep_win_count(&s, true) == FPGA_CAN_WIN_SLOTS - 1u);   /* every slot but the one being written */
    CHECK(can_deep_win_slot(&s, true, 0) == 4u);                       /* oldest after slot */
    CHECK(can_deep_win_slot(&s, true, FPGA_CAN_WIN_SLOTS - 2u) == 2u);
    /* one slot: samples as a ring from the seam, then the info words */
    uint16_t w[CAN_DEEP_WIN_WORDS];
    const unsigned seam = 17;
    for (unsigned k = 0; k < FPGA_CAN_WIN_LD; k++)          /* sample k (oldest = 0) at place (seam + k) % LD */
        w[(seam + k) % FPGA_CAN_WIN_LD] = (uint16_t)(((100u + k) << 8) | (200u - k));
    w[FPGA_CAN_WIN_LD + FPGA_CAN_WIN_I_THI] = 0x1234;
    w[FPGA_CAN_WIN_LD + FPGA_CAN_WIN_I_TLO] = 0x5678;
    w[FPGA_CAN_WIN_LD + FPGA_CAN_WIN_I_EDGE] = (uint16_t)((7u << FPGA_CAN_WIN_EDGE_NUM) | seam);
    can_win_t win;
    can_deep_win_parse(w, 9, &win);
    CHECK(win.slot == 9u && win.edge == 7u && win.t_edge == 0x12345678u);
    int ok = 1;
    for (unsigned k = 0; k < FPGA_CAN_WIN_LD; k++) ok &= win.code[0][k] == 100u + k && win.code[1][k] == 200u - k;
    CHECK(ok);
    /* the newest sample is post clocks after the edge's; the oldest WIN_LD - 1 before the newest */
    CHECK(can_deep_win_sample_t(&win, FPGA_CAN_RST_WIN_POST, FPGA_CAN_WIN_LD - 1u) == 0x12345678u + FPGA_CAN_RST_WIN_POST);
    CHECK(can_deep_win_sample_t(&win, FPGA_CAN_RST_WIN_POST, 0) == 0x12345678u + FPGA_CAN_RST_WIN_POST - (FPGA_CAN_WIN_LD - 1u));
}

static void test_diff(void)
{
    CHECK(can_deep_dcode(185, 185) == FPGA_CAN_DIFF_MID);
    CHECK(can_deep_dcode(201, 150) == FPGA_CAN_DIFF_MID + 25u);         /* (51) / 2 rounded down */
    CHECK(can_deep_dcode(150, 201) == FPGA_CAN_DIFF_MID - 26u);         /* (-51) / 2 rounded down */
    CHECK(can_deep_dcode(255, 0) == 255u && can_deep_dcode(0, 255) == 0u);
    /* unit #2: CAN-L on A (rec 185, dom 151), CAN-H on B (rec 185, dom 199): the difference falls when dominant */
    can_diff_levels_t lv = { 185, 151, 185, 199, true };
    uint8_t lo = 0, hi = 0;
    CHECK(can_deep_diff_thresholds(&lv, &lo, &hi));
    CHECK(lo < hi && hi < FPGA_CAN_DIFF_MID && lo > can_deep_dcode(151, 199));
    /* both recessive levels down 24 codes (a node without power): the same difference levels, the same thresholds */
    can_diff_levels_t lv2 = { 161, 151, 161, 195, true };
    uint8_t lo2 = 0, hi2 = 0;
    CHECK(can_deep_diff_thresholds(&lv2, &lo2, &hi2));
    CHECK(can_deep_dcode(161, 161) > hi && can_deep_dcode(151, 195) < lo);   /* the healthy thresholds still decode it */
    /* two levels too close to tell apart */
    can_diff_levels_t flat = { 185, 183, 185, 186, true };
    CHECK(!can_deep_diff_thresholds(&flat, &lo, &hi));
}

/* words of an addressed read's reply: data from byte FPGA_CAN_RDA_FIRST, high byte first */
static uint16_t rd_word(const uint8_t *reply, unsigned i)
{
    return (uint16_t)((reply[FPGA_CAN_RDA_FIRST + 2u * i] << 8) | reply[FPGA_CAN_RDA_FIRST + 2u * i + 1u]);
}

/* A bench run of the CAN core (tests/can_deep_fixture.h): the raw replies read back as the driver does, against the
 * bench's own truth. */
static void test_fixture(void)
{
    const bus_ident_t id = bus_ident_parse(fxd_e2);
    CHECK(id.valid && id.family == FPGA_CAN_ID_FAM_CAN && id.caps2 == FPGA_CAN_CAPS2_CAN);
    const can_deep_status_t s = can_deep_status_parse(fxd_e3);
    CHECK(can_deep_all_held(&s, true, true));
    const can_log_span_t sp = can_deep_log_span(&s);
    const unsigned nt = sizeof fxd_log_truth / sizeof fxd_log_truth[0];
    CHECK(sp.n == nt);
    static uint16_t lw[CAN_DEEP_MEM_WORDS];
    static can_log_entry_t le[CAN_DEEP_MEM_WORDS];
    for (unsigned i = 0; i < sp.n; i++) lw[i] = rd_word(fxd_log, (sp.first + i) % CAN_DEEP_MEM_WORDS);
    can_deep_log_entries(lw, sp.n, s.log_t, le);
    int ok = 1;
    for (unsigned i = 0; i < sp.n && i < nt; i++)
        ok &= le[i].t == fxd_log_truth[i].t && le[i].a == fxd_log_truth[i].a && le[i].b == fxd_log_truth[i].b;
    CHECK(ok);                                           /* every entry's time and levels, to the clock */
    const unsigned nw = sizeof fxd_wins / sizeof fxd_wins[0];
    CHECK(can_deep_win_count(&s, false) == nw);
    static uint16_t ww[CAN_DEEP_WIN_WORDS];
    ok = 1;
    int edge_ok = 1;
    for (uint8_t i = 0; i < nw; i++) {
        const uint8_t slot = can_deep_win_slot(&s, false, i);
        for (unsigned k = 0; k < CAN_DEEP_WIN_WORDS; k++) ww[k] = rd_word(fxd_win, slot * CAN_DEEP_WIN_WORDS + k);
        can_win_t w;
        can_deep_win_parse(ww, slot, &w);
        ok &= slot == fxd_wins[i].slot && w.edge == fxd_wins[i].num && w.t_edge == fxd_wins[i].t;
        /* the difference crosses its middle inside the window, before the clock the edge was seen */
        can_edge_t e;
        can_edge_measure(&w, &e);
        const can_edge_wire_t *d = &e.w[CAN_EDGE_DIFF];
        if (!d->ok || d->t50 < 0) { edge_ok = 0; continue; }
        const uint32_t t50 = can_deep_win_sample_t(&w, FXD_WIN_POST, (uint8_t)(d->t50 / CAN_EDGE_Q));
        edge_ok &= (int32_t)(w.t_edge - t50) > 0 && (int32_t)(w.t_edge - t50) <= (int32_t)FPGA_CAN_WIN_LD;
    }
    CHECK(ok);                                           /* every window's slot, edge number and edge time */
    CHECK(edge_ok);
}

int main(void)
{
    test_fixture();
    test_status();
    test_log();
    test_windows();
    test_diff();
    if (fails) { printf("test_can_deep: %d failed\n", fails); return 1; }
    printf("test_can_deep: all passed\n");
    return 0;
}
