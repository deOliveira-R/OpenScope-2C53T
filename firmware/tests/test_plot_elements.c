/*
 * The trace element (src/ui/plot_elements.c), the very functions the Y-T
 * and roll columns are drawn with, and through which `fpga scope livecheck`
 * checks them (plot_trace_px).
 *
 * [1] one sample per column (the lowest and highest code the same) is drawn
 *     exactly as before spans: every field, every painted pixel, every
 *     answer of the pixel rule, against the former plot_trace_col kept here.
 * [2] a span: painted pixels == the pixel rule, row by row, for spans on and
 *     off the plot, at the rails, joined or not.
 * [3] a span is drawn whole, top end to bottom end; disjoint neighbours are
 *     joined from the nearer end, overlapping ones add nothing.
 * [4] each end has its own tip: off the plot (orange), at the converter's
 *     limit (red), the span between them in the trace's colour.
 * [5] roll points from the FIFO (scope_roll.c) through its columns to the
 *     drawing: the bench's CAN bus (idle with a dominant dip in every step)
 *     is a solid band in every column; drawn from one code per point it is
 *     not, so this fails if the drawing used one instant per point.
 * [6] the rails over the lows and over the highs.
 *
 * Build/run: make test-plot-elements
 */
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include "plot_elements.h"
#include "scope_roll.h"

/* The full plot's rows (scope_ui_parts.h: SCOPE_TOP 18, SCOPE_BOT 224). */
#define TOP   18
#define BOT   224
#define BG    0x0000u

static int fails = 0;
#define CHECK(cond, ...) do { if (cond) { printf("  PASS: "); } else { printf("  FAIL: "); fails++; } \
                              printf(__VA_ARGS__); printf("\n"); } while (0)

static theme_t th;
static uint16_t col_px[BOT - TOP];
static const canvas_strip_t strip = { col_px, TOP, BOT };

/* The former element: one sample, joined to the previous column's row. */
typedef struct {
    int16_t y, from, lo, hi, tip_lo, tip_hi;
    uint16_t color, tip;
    bool off_plot;
} old_col_t;

static void old_trace_col(old_col_t *t, const yt_vmap_t *map, int landed, bool joined, int16_t prev,
                          int seen_end, bool at_rail, uint16_t color)
{
    const int seen_bot = (map->y_bot < seen_end) ? map->y_bot : seen_end;
    const bool off = landed < map->y_top || landed >= seen_bot;
    const int16_t y = yt_vmap_clip(map, landed);
    t->y = y;
    t->from = joined ? prev : -1;
    t->lo = y;
    t->hi = (int16_t)(y + SCOPE_TRACE_ROWS - 1);
    if (joined) {
        if (prev < t->lo) t->lo = prev;
        if (prev > t->hi) t->hi = prev;
    }
    t->tip_lo = y;
    if (landed >= seen_bot) {
        t->tip_lo = (int16_t)(seen_bot - SCOPE_TRACE_ROWS);
        if (t->lo > t->tip_lo) t->lo = t->tip_lo;
    }
    t->tip_hi = (int16_t)(t->tip_lo + SCOPE_TRACE_ROWS - 1);
    t->color = color;
    t->tip = at_rail ? th.clip_converter : off ? th.clip_screen : color;
    t->off_plot = off && !at_rail;
}

static void old_paint(const old_col_t *t)
{
    strip_span(&strip, t->lo, t->hi, t->color);
    if (t->tip != t->color) strip_span(&strip, t->tip_lo, t->tip_hi, t->tip);
}

static bool old_px(const old_col_t *t, int y, uint16_t *c)
{
    if (y >= t->tip_lo && y <= t->tip_hi) { *c = t->tip; return true; }
    if (y >= t->lo && y <= t->hi) { *c = t->color; return true; }
    return false;
}

static void clear(void) { for (unsigned i = 0; i < BOT - TOP; i++) col_px[i] = BG; }

/* The pixel rule over the strip, as yt_check_column applies it. */
static void rule(const plot_trace_col_t *t, uint16_t *out)
{
    for (int y = TOP; y < BOT; y++) {
        uint16_t c;
        out[y - TOP] = plot_trace_px(t, y, &c) ? c : BG;
    }
}

static yt_vmap_t band_map(void)
{
    yt_vmap_t m;
    yt_vmap_autofit(&m, 40, 200, TOP, BOT);
    return m;
}

static void test_one_sample(void)
{
    const yt_vmap_t m = band_map();
    unsigned cases = 0, field_diff = 0, pixel_diff = 0, rule_diff = 0;
    srand(12345);
    for (unsigned k = 0; k < 20000u; k++) {
        const int landed = TOP - 30 + rand() % (BOT - TOP + 60);
        const int16_t prev = (int16_t)(TOP + rand() % (BOT - TOP));
        const bool joined = (rand() & 1) != 0;
        const int seen_end = 150 + rand() % (BOT - 150 + 1);
        const bool rail = (rand() % 4) == 0;
        const uint16_t color = (rand() & 1) ? th.ch1 : th.warning;
        old_col_t o;
        plot_trace_col_t t;
        old_trace_col(&o, &m, landed, joined, prev, seen_end, rail, color);
        plot_trace_col(&t, &m, landed, landed, joined, prev, prev, seen_end, rail, rail, color, &th);
        cases++;
        field_diff += !(t.on && t.y == o.y && t.y2 == o.y && t.from == o.from && t.lo == o.lo && t.hi == o.hi &&
                        t.tip_lo == o.tip_lo && t.tip_hi == o.tip_hi && t.tip == o.tip &&
                        t.tip2_lo == o.tip_lo && t.tip2_hi == o.tip_hi && t.tip2 == o.tip &&
                        t.color == o.color && t.off_plot == o.off_plot);
        uint16_t a[BOT - TOP], b[BOT - TOP];
        clear(); old_paint(&o); memcpy(a, col_px, sizeof a);
        clear(); plot_trace_paint(&t, &strip); memcpy(b, col_px, sizeof b);
        pixel_diff += memcmp(a, b, sizeof a) != 0;
        for (int y = TOP; y < BOT; y++) {
            uint16_t c0 = BG, c1 = BG;
            const bool h0 = old_px(&o, y, &c0), h1 = plot_trace_px(&t, y, &c1);
            rule_diff += (h0 != h1) || (h0 && c0 != c1);
        }
    }
    CHECK(field_diff == 0, "[1] one sample: every field as the former element (%u of %u cases differ)", field_diff, cases);
    CHECK(pixel_diff == 0, "[1] one sample: the same pixels painted (%u cases differ)", pixel_diff);
    CHECK(rule_diff == 0, "[1] one sample: the same pixel rule (%u rows differ)", rule_diff);
}

static void test_paint_is_rule(void)
{
    const yt_vmap_t m = band_map();
    unsigned diff = 0, cases = 0;
    srand(777);
    for (unsigned k = 0; k < 20000u; k++) {
        int a = TOP - 30 + rand() % (BOT - TOP + 60), b = TOP - 30 + rand() % (BOT - TOP + 60);
        if (a > b) { const int s = a; a = b; b = s; }
        int16_t pt = (int16_t)(TOP + rand() % (BOT - TOP)), pb = (int16_t)(TOP + rand() % (BOT - TOP));
        if (pt > pb) { const int16_t s = pt; pt = pb; pb = s; }
        plot_trace_col_t t;
        plot_trace_col(&t, &m, a, b, (rand() & 1) != 0, pt, pb, 150 + rand() % (BOT - 150 + 1),
                       (rand() % 4) == 0, (rand() % 4) == 0, th.ch2, &th);
        uint16_t want[BOT - TOP];
        rule(&t, want);
        clear();
        plot_trace_paint(&t, &strip);
        diff += memcmp(want, col_px, sizeof want) != 0;
        cases++;
    }
    CHECK(diff == 0, "[2] spans: painted pixels == the pixel rule, row by row (%u of %u differ)", diff, cases);
}

static bool all_drawn(int from, int to, uint16_t color)
{
    for (int y = from; y <= to; y++)
        if (col_px[y - TOP] != color) return false;
    return true;
}

static void test_span_and_join(void)
{
    const yt_vmap_t m = band_map();
    plot_trace_col_t t;
    clear();
    plot_trace_col(&t, &m, 60, 150, false, 0, 0, BOT, false, false, th.ch1, &th);
    plot_trace_paint(&t, &strip);
    CHECK(t.y == 60 && t.y2 == 150 && all_drawn(60, 150 + SCOPE_TRACE_ROWS - 1, th.ch1) &&
          col_px[59 - TOP] == BG && col_px[150 + SCOPE_TRACE_ROWS - TOP] == BG,
          "[3] a span is drawn whole: rows 60..%d and nothing else", 150 + SCOPE_TRACE_ROWS - 1);
    clear();
    plot_trace_col(&t, &m, 100, 120, true, 30, 50, BOT, false, false, th.ch1, &th);
    plot_trace_paint(&t, &strip);
    CHECK(t.from == 50 && all_drawn(50, 121, th.ch1) && col_px[49 - TOP] == BG,
          "[3] the previous span above (30..50): joined from its bottom end, 50..121");
    clear();
    plot_trace_col(&t, &m, 100, 120, true, 160, 200, BOT, false, false, th.ch1, &th);
    plot_trace_paint(&t, &strip);
    CHECK(t.from == 160 && all_drawn(100, 160, th.ch1) && col_px[161 - TOP] == BG && col_px[99 - TOP] == BG,
          "[3] the previous span below (160..200): joined from its top end, 100..160");
    clear();
    plot_trace_col(&t, &m, 100, 120, true, 80, 110, BOT, false, false, th.ch1, &th);
    plot_trace_paint(&t, &strip);
    CHECK(t.from == 100 && t.lo == 100 && t.hi == 121 && col_px[99 - TOP] == BG,
          "[3] overlapping spans: nothing added to the column's own rows");
}

static void test_tips(void)
{
    const yt_vmap_t m = band_map();
    plot_trace_col_t t;
    clear();
    plot_trace_col(&t, &m, TOP - 20, 150, false, 0, 0, BOT, false, false, th.ch1, &th);
    plot_trace_paint(&t, &strip);
    CHECK(t.tip == th.clip_screen && t.tip2 == th.ch1 && t.off_plot &&
          col_px[TOP - TOP] == th.clip_screen && col_px[TOP + 1 - TOP] == th.clip_screen &&
          col_px[TOP + 2 - TOP] == th.ch1 && col_px[150 - TOP] == th.ch1,
          "[4] the top end off the plot: its tip orange, the rest the trace's colour");
    clear();
    plot_trace_col(&t, &m, 80, BOT + 10, false, 0, 0, 200, false, true, th.ch1, &th);
    plot_trace_paint(&t, &strip);
    CHECK(t.tip == th.ch1 && t.tip2 == th.clip_converter && !t.off_plot &&
          col_px[200 - SCOPE_TRACE_ROWS - TOP] == th.clip_converter && col_px[80 - TOP] == th.ch1,
          "[4] the bottom end at the converter's limit, under the strip: red on the last rows seen");
    clear();
    plot_trace_col(&t, &m, 80, BOT + 10, false, 0, 0, 200, false, false, th.ch1, &th);
    CHECK(t.tip2 == th.clip_screen && t.off_plot, "[4] the same end not at the limit: orange, off the plot");
}

/* [5] The bench's CAN bus in roll: idle 180, dominant 60, a dip in every
 * step. Drawn through the FIFO, its columns and the element. */
static void test_roll_band(void)
{
    static scope_roll_fifo_t f;
    static uint8_t lo[2][SCOPE_ROLL_POINTS], hi[2][SCOPE_ROLL_POINTS];
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < 400u; i++)
        scope_roll_fifo_push(&f, scope_roll_span((rec_code_t){ 60 }, (rec_code_t){ 180 }),
                             scope_roll_span((rec_code_t){ 70 }, (rec_code_t){ 190 }), true);
    uint16_t n = 0;
    (void)scope_roll_fifo_columns(&f, lo, hi, &n, NULL, NULL);
    const yt_vmap_t m = band_map();
    const int r_idle = yt_vmap_raw(&m, 180), r_dom = yt_vmap_raw(&m, 60);
    unsigned solid = 0, solid_instant = 0;
    int16_t pt = 0, pb = 0, it = 0;
    for (uint16_t x = (uint16_t)(SCOPE_ROLL_POINTS - n); x < SCOPE_ROLL_POINTS; x++) {
        const bool joined = x > SCOPE_ROLL_POINTS - n;
        plot_trace_col_t t;
        plot_trace_col(&t, &m, yt_vmap_raw(&m, hi[0][x]), yt_vmap_raw(&m, lo[0][x]), joined, pt, pb, BOT,
                       false, false, th.ch1, &th);
        pt = t.y; pb = t.y2;
        clear();
        plot_trace_paint(&t, &strip);
        solid += all_drawn(r_idle, r_dom, th.ch1);
        /* the same column drawn from one code per point */
        plot_trace_col(&t, &m, yt_vmap_raw(&m, lo[0][x]), yt_vmap_raw(&m, lo[0][x]), joined, it, it, BOT,
                       false, false, th.ch1, &th);
        it = t.y;
        clear();
        plot_trace_paint(&t, &strip);
        solid_instant += all_drawn(r_idle, r_dom, th.ch1);
    }
    CHECK(n == SCOPE_ROLL_POINTS && solid == n,
          "[5] CAN bus in roll: every column a solid band, rows %d..%d (%u of %u)", r_idle, r_dom, solid, n);
    CHECK(solid_instant == 0, "[5] ... one code per point draws no band (%u columns): the check can fail",
          solid_instant);
}

static void test_rails(void)
{
    uint8_t lows[PLOT_RAIL_COLS], highs[PLOT_RAIL_COLS];
    for (unsigned x = 0; x < PLOT_RAIL_COLS; x++) { lows[x] = 100; highs[x] = 150; }
    for (unsigned x = 10; x < 20; x++) lows[x] = 0;                    /* the dips reach the bottom rail */
    for (unsigned x = 30; x < 40; x++) highs[x] = REC_CODE_MAX;       /* the peaks reach the top one */
    uint8_t rl[PLOT_RAIL_BYTES], rh[PLOT_RAIL_BYTES];
    plot_rail_columns(lows, 0, PLOT_RAIL_COLS, rl);
    plot_rail_columns(highs, 0, PLOT_RAIL_COLS, rh);
    CHECK(plot_rail_at(rl, 10) && plot_rail_at(rl, 19) && !plot_rail_at(rl, 30) && !plot_rail_at(rh, 10) &&
          plot_rail_at(rh, 30) && plot_rail_at(rh, 39) && !plot_rail_at(rh, 40),
          "[6] rails: the lows' runs mark the bottom ends, the highs' the top ends");
}

int main(void)
{
    memset(&th, 0, sizeof th);
    th.ch1 = 0xFFE0u; th.ch2 = 0x07FFu; th.warning = 0xF81Fu;
    th.clip_converter = 0xF800u; th.clip_screen = 0xFD20u;
    printf("plot elements: the trace column\n");
    test_one_sample();
    test_paint_is_rule();
    test_span_and_join();
    test_tips();
    test_roll_band();
    test_rails();
    if (fails) { printf("test_plot_elements: %d FAILED\n", fails); return 1; }
    printf("test_plot_elements: all checks passed\n");
    return 0;
}
