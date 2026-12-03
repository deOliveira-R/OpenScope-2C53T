/*
 * Host tests for roll mode (parity C11): src/ui/scope_roll.c.
 *
 *  - the step table is stock's (ARR 0x080465A4, 10 kHz tick, 25 points/div),
 *  - the FIFO behaves like stock's 301-point FIFO (newest right, count
 *    saturating at 301, the oldest dropped),
 *  - the timebase ladder continues past the last FPGA code into roll and back,
 *  - one 25 px grid division holds 25 points, so the stock label holds,
 *  - a roll point's volts carry g = (m - 28)/150 on every unit, i.e. NOT
 *    stock V1.1.2's /192 with the m >= 221 gate (ADDENDUM_B S16), and agree
 *    with the Y-T rule (zero = 100 + pos with the cal page).
 *
 * Build/run: make test-scope-roll
 */

#include <stdio.h>
#include <string.h>
#include <math.h>
#include "scope_roll.h"
#include "scope_roll_meas.h"
#include "scope_cal.h"
#include "scope_measure.h"
#include "roll_live.h"

static int run, passed;

/* Test values are record codes; the typed API takes rec_code_t. */
#define RC(x) ((rec_code_t){ (uint8_t)(x) })
/* One instant per point (a core without the extremes): lo = hi. */
static void roll_push(scope_roll_fifo_t *f, uint8_t ch1, uint8_t ch2)
{
    scope_roll_fifo_push(f, scope_roll_span(RC(ch1), RC(ch1)), scope_roll_span(RC(ch2), RC(ch2)), false);
}
/* One point of each step's extremes (CAP_RPEAK). */
static void roll_push_span(scope_roll_fifo_t *f, uint8_t lo1, uint8_t hi1, uint8_t lo2, uint8_t hi2)
{
    scope_roll_fifo_push(f, scope_roll_span(RC(lo1), RC(hi1)), scope_roll_span(RC(lo2), RC(hi2)), true);
}
/* The lows of a point (what one instant per point was). */
static bool get_lo(const scope_roll_fifo_t *f, uint8_t ch, uint16_t age, uint8_t *out)
{
    scope_roll_span_t p;
    if (!scope_roll_fifo_get(f, ch, age, &p)) return false;
    *out = p.lo.v;
    return p.lo.v == p.hi.v;               /* an instant: both ends the same */
}
#define CHECK(name, cond) do { run++; if (cond) { passed++; printf("  %-62s[PASS]\n", name); } \
                               else { printf("  %-62s[FAIL]\n", name); } } while (0)

static void test_table(void)
{
    static const uint16_t arr[9] = { 19, 39, 79, 199, 399, 799, 1999, 3999, 7999 };
    static const uint32_t ms[9]  = { 2, 4, 8, 20, 40, 80, 200, 400, 800 };
    static const char *lbl[9] = { "50ms", "100ms", "200ms", "500ms", "1s", "2s", "5s", "10s", "20s" };
    int ok_arr = 1, ok_ms = 1, ok_lbl = 1, ok_div = 1, ok_code = 1;
    for (uint8_t i = 0; i < 9; i++) {
        char b[12];
        ok_arr &= scope_roll_arr(i) == arr[i];
        ok_ms  &= scope_roll_period_ms(i).ms == ms[i];
        scope_roll_label(i, b, sizeof b);
        ok_lbl &= strcmp(b, lbl[i]) == 0;
        ok_div &= fabsf(scope_roll_seconds_per_div(i) - (float)ms[i] * 0.025f) < 1e-6f;
        ok_code &= scope_roll_stock_code(i) == 0x14 + i;
    }
    CHECK("ARR table = stock 0x080465A4", ok_arr);
    CHECK("period = (ARR+1)/10 kHz = 2..800 ms", ok_ms);
    CHECK("labels 50ms..20s (25 points per division)", ok_lbl);
    CHECK("seconds/div = 25 x period", ok_div);
    CHECK("reg-0x01 byte = stock ms[0x2D] 0x14..0x1C", ok_code);
    char b[12];
    scope_roll_label(9, b, sizeof b);
    CHECK("out of range: ARR 0, period 0, label --",
          scope_roll_arr(9) == 0 && scope_roll_period_ms(9).ms == 0 && strcmp(b, "--") == 0);
}

static void test_fifo(void)
{
    static scope_roll_fifo_t f;
    static uint8_t cols[2][SCOPE_ROLL_POINTS], hcols[2][SCOPE_ROLL_POINTS];
    memset(&f, 0x5A, sizeof f);
    f.seq = 0;
    scope_roll_fifo_reset(&f);
    uint8_t v = 0;
    CHECK("reset: empty, get refuses", f.count == 0 && !get_lo(&f, 0, 0, &v));

    for (int i = 0; i < 10; i++)
        roll_push(&f, (uint8_t)i, (uint8_t)(200 + i));
    uint8_t a = 0, b2 = 0, c = 0;
    bool g1 = get_lo(&f, 0, 0, &a);
    bool g2 = get_lo(&f, 1, 9, &b2);
    CHECK("10 points: count 10", f.count == 10 && f.total == 10);
    CHECK("age 0 = newest (right edge), age 9 = oldest", g1 && a == 9 && g2 && b2 == 200);
    CHECK("age >= count refused", !get_lo(&f, 0, 10, &c));

    for (int i = 10; i < 1000; i++)
        roll_push(&f, (uint8_t)(i & 0xFF), (uint8_t)((i * 3) & 0xFF));
    CHECK("count saturates at 301 (stock cmp #300; bhi)", f.count == SCOPE_ROLL_POINTS && f.total == 1000);
    int ok = 1;
    for (uint16_t age = 0; age < SCOPE_ROLL_POINTS; age++) {
        int i = 999 - age;
        ok &= get_lo(&f, 0, age, &a) && a == (uint8_t)(i & 0xFF);
        ok &= get_lo(&f, 1, age, &b2) && b2 == (uint8_t)((i * 3) & 0xFF);
    }
    CHECK("full FIFO holds exactly the newest 301, in order, both channels", ok);
    CHECK("the 302nd-newest point is gone", !get_lo(&f, 0, 301, &a));
    CHECK("bad channel refused", !get_lo(&f, 2, 0, &a));
    CHECK("seq even after pushes (no writer in flight)", (f.seq & 1u) == 0);

    uint16_t n = 0;
    uint32_t total = 0;
    bool s = scope_roll_fifo_columns(&f, cols, hcols, &n, &total, NULL);
    ok = s && n == SCOPE_ROLL_POINTS && total == 1000;
    for (uint16_t x = 0; x < SCOPE_ROLL_POINTS; x++) {
        uint8_t y0 = 1, y1 = 1;
        get_lo(&f, 0, scope_roll_age_at_column(x, SCOPE_ROLL_POINTS), &y0);
        get_lo(&f, 1, scope_roll_age_at_column(x, SCOPE_ROLL_POINTS), &y1);
        ok &= cols[0][x] == y0 && cols[1][x] == y1;
    }
    CHECK("columns = the point of each column's age, both channels", ok);
    f.seq |= 1u;                       /* a writer stuck mid-push */
    CHECK("columns refuse a torn source", !scope_roll_fifo_columns(&f, cols, hcols, &n, &total, NULL));
    f.seq++;

    CHECK("record code = raw - 28, clamped (Y-T read domain)",
          scope_roll_record_code((adc_raw_t){ 128 }).v == 100 && scope_roll_record_code((adc_raw_t){ 10 }).v == 0 &&
          scope_roll_record_code((adc_raw_t){ 255 }).v == REC_CODE_MAX);
}

static void test_tb_step(void)
{
    uint8_t tb = 0x13, step = 5;
    bool roll = false;
    bool ch = scope_roll_tb_step(&tb, &roll, &step, +1, 21, true);
    CHECK("Y-T 0x13 slower -> 0x14, still Y-T", !ch && tb == 0x14 && !roll);
    ch = scope_roll_tb_step(&tb, &roll, &step, +1, 21, true);
    CHECK("Y-T 0x14 slower -> roll step 0 (stock 0x14, 50ms)", ch && roll && step == 0 && tb == 0x14);
    for (int i = 0; i < 8; i++)
        scope_roll_tb_step(&tb, &roll, &step, +1, 21, true);
    CHECK("eight more -> step 8 (20 s/div)", roll && step == 8);
    ch = scope_roll_tb_step(&tb, &roll, &step, +1, 21, true);
    CHECK("slowest holds, reports no change", !ch && roll && step == 8);
    ch = scope_roll_tb_step(&tb, &roll, &step, -1, 21, true);
    CHECK("faster in roll -> step 7", ch && step == 7);
    step = 0;
    ch = scope_roll_tb_step(&tb, &roll, &step, -1, 21, true);
    CHECK("faster from step 0 -> Y-T at 0x14", ch && !roll && tb == 0x14);
    tb = 0;
    ch = scope_roll_tb_step(&tb, &roll, &step, -1, 21, true);
    CHECK("fastest Y-T holds at 0", !ch && tb == 0 && !roll);
    CHECK("NULL / dir 0 refused", !scope_roll_tb_step(NULL, &roll, &step, 1, 21, true) &&
                                  !scope_roll_tb_step(&tb, &roll, &step, 0, 21, true));
    /* a view that does not take the roll source: the last code holds */
    tb = 0x14; roll = false; step = 3;
    ch = scope_roll_tb_step(&tb, &roll, &step, +1, 21, false);
    CHECK("roll not offered: slower from the last code holds there, no roll", !ch && tb == 0x14 && !roll && step == 3);
    tb = 0x13;
    ch = scope_roll_tb_step(&tb, &roll, &step, +1, 21, false);
    CHECK("roll not offered: below the last code the ladder steps as before", !ch && tb == 0x14 && !roll);
}


static void test_geometry(void)
{
    CHECK("newest point at the right edge", scope_roll_age_at_column(300, 301) == 0);
    CHECK("one 25 px division (C5 grid) back = 25 points (stock label holds)",
          scope_roll_age_at_column(300 - 25, 301) == 25 &&
          scope_roll_age_at_column(300 - 50, 301) == 50);
    int mono = 1;
    for (uint16_t x = 1; x < 301; x++)
        mono &= scope_roll_age_at_column(x, 301) <= scope_roll_age_at_column(x - 1, 301);
    CHECK("age grows right to left (stock scrolls R-to-L)", mono);
    CHECK("left edge = age 300 (all 301 on the glass)", scope_roll_age_at_column(0, 301) == 300);
    CHECK("off-trace column refused", scope_roll_age_at_column(301, 301) == 0xFFFF);

    static scope_roll_fifo_t f;
    static uint8_t cols[2][SCOPE_ROLL_POINTS], hcols[2][SCOPE_ROLL_POINTS];
    uint16_t n = 0;
    scope_roll_fifo_reset(&f);
    for (int i = 0; i < 100; i++) roll_push(&f, 1, 2);
    (void)scope_roll_fifo_columns(&f, cols, hcols, &n, NULL, NULL);
    CHECK("shown = count while filling", n == 100);
    for (int i = 0; i < 400; i++) roll_push(&f, 1, 2);
    (void)scope_roll_fifo_columns(&f, cols, hcols, &n, NULL, NULL);
    CHECK("shown capped at 301 when full", n == 301);

    scope_roll_fifo_reset(&f);
    for (int i = 0; i < 50; i++) roll_push(&f, (uint8_t)(60 + i), 0);
    (void)scope_roll_fifo_columns(&f, cols, hcols, &n, NULL, NULL);
    uint8_t lo = 0, hi = 0;
    bool fit = scope_roll_fit_codes(&cols[0][SCOPE_ROLL_POINTS - n], &hcols[0][SCOPE_ROLL_POINTS - n], n, &lo, &hi);
    CHECK("fit: min..max of the points shown", fit && lo == 60 && hi == 109);
    const uint8_t flat[5] = { 100, 100, 100, 100, 100 };
    fit = scope_roll_fit_codes(flat, flat, 5, &lo, &hi);
    CHECK("fit: a flat input is spread over 16 counts about it", fit && hi - lo == 16 && lo <= 100 && hi >= 100);
    CHECK("fit: no points refused", !scope_roll_fit_codes(flat, flat, 0, &lo, &hi));
}

/* The amplitude correction. Range 7, nominal 80 mV/count (stock 0x0804BFB8);
 * the unit's g = (m - 28)/150 enters through scope_cal. */
static void test_volts(void)
{
    const uint8_t zero = scope_measure_zero_for(1, -10).v;    /* 100 + pos = 90 */
    CHECK("zero code with the cal page = 100 + pos", zero == 90);
    int ok150 = 1, not192 = 1;
    const uint8_t ms[] = { 183, 186, 220, 221, 230 };            /* both sides of stock's gate */
    for (unsigned i = 0; i < sizeof ms; i++) {
        const float g = ((float)ms[i] - 28.0f) / 150.0f;
        scope_cal_set_stock_gain(1, g);
        const float vpc = scope_cal_volts_per_count(1, 7);
        const float v = scope_roll_point_volts(RC(zero + 10), RC(zero), (volts_per_count_t){ vpc }).v;
        const float want = 10.0f * 0.080f * 150.0f / ((float)ms[i] - 28.0f);
        const float v192 = 10.0f * 0.080f * 192.0f / ((float)ms[i] - 28.0f);
        ok150 &= fabsf(v - want) < 1e-5f;
        not192 &= fabsf(v - v192) > 1e-3f;
        /* Y-T: (code - zero) x the same volts_per_count, by construction. */
        ok150 &= fabsf(v - ((float)(zero + 10) - (float)zero) * vpc) < 1e-6f;
    }
    CHECK("roll volts = counts x k_r x 150/(m-28), m 183..230", ok150);
    CHECK("no /192, and no m >= 221 gate (V1.1.2 regression)", not192);
    scope_cal_set_stock_gain(1, 0.0f);
    CHECK("negative counts give negative volts",
          scope_roll_point_volts(RC(80), RC(90), (volts_per_count_t){ 0.01f }).v < 0.0f);
    CHECK("uncalibrated (vpc 0) -> 0, caller prints counts",
          scope_roll_point_volts(RC(200), RC(90), (volts_per_count_t){ 0.0f }).v == 0.0f);
}


/* ── FIFO order, roll trigger, measurements ─────────────────────────── */

static void fill(scope_roll_fifo_t *f, unsigned n, uint8_t (*gen)(unsigned i))
{
    scope_roll_fifo_reset(f);
    for (unsigned i = 0; i < n; i++)
        roll_push(f, gen(i), (uint8_t)(255u - gen(i)));
}
static uint8_t g_ramp(unsigned i) { return (uint8_t)(i & 0xFF); }

/* The columns are the points oldest first, whatever the ring's head. */
static void test_column_order(void)
{
    static scope_roll_fifo_t f;
    static uint8_t cols[2][SCOPE_ROLL_POINTS], hcols[2][SCOPE_ROLL_POINTS];
    uint16_t n = 0;
    /* wrapped: 400 pushes into 301 slots, so head != 0 */
    fill(&f, 400, g_ramp);
    (void)scope_roll_fifo_columns(&f, cols, hcols, &n, NULL, NULL);
    int ok = (n == 301);
    for (unsigned i = 0; i < 301; i++) {
        ok &= cols[0][i] == g_ramp(99 + i);            /* oldest = push #99 */
        ok &= cols[1][i] == (uint8_t)(255u - g_ramp(99 + i));
    }
    CHECK("columns (wrapped): oldest first, both channels", ok);
    fill(&f, 40, g_ramp);
    memset(cols, 0xEE, sizeof cols);
    (void)scope_roll_fifo_columns(&f, cols, hcols, &n, NULL, NULL);
    ok = (n == 40);
    for (unsigned i = 0; i < 40; i++) ok &= cols[0][301 - 40 + i] == i;
    for (unsigned x = 0; x < 301 - 40; x++) ok &= cols[0][x] == 0xEE;
    CHECK("columns (not full): at the right, the left ones untouched", ok);
    fill(&f, 301, g_ramp);
    (void)scope_roll_fifo_columns(&f, cols, hcols, &n, NULL, NULL);
    ok = (n == 301);
    for (unsigned i = 0; i < 301; i++) ok &= cols[0][i] == g_ramp(i);
    CHECK("columns (exactly full, head 0): in push order", ok);
}

/* Square-ish: low (60) with a single step to high (200) at push index `edge`. */
static unsigned g_edge;
static uint8_t g_step(unsigned i) { return i < g_edge ? 60 : 200; }
static uint8_t g_fall(unsigned i) { return i < g_edge ? 200 : 60; }

static void test_trig(void)
{
    static scope_roll_fifo_t f;
    /* The pair (oldest-first) 149/150 is the crossing when the step lands at
     * oldest-first index 150: push `edge` = 150 + 100 once 401 are pushed
     * (oldest = 100). */
    g_edge = 250;
    fill(&f, 401, g_step);
    CHECK("rising step at the centre: rising hits",
          scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_RISING));
    CHECK("... either edge hits", scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_BOTH));
    CHECK("... falling does not", !scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_FALLING));
    CHECK("... CH2 is the inverse: falling hits there",
          scope_roll_trig_hit(&f, 1, 0, RC(128), SCOPE_ROLL_EDGE_FALLING) &&
          !scope_roll_trig_hit(&f, 1, 0, RC(128), SCOPE_ROLL_EDGE_RISING));
    CHECK("level above the high rail: no crossing", !scope_roll_trig_hit(&f, 0, 0, RC(220), SCOPE_ROLL_EDGE_RISING));
    CHECK("level at the low rail (a <= level < b): hits", scope_roll_trig_hit(&f, 0, 0, RC(60), SCOPE_ROLL_EDGE_RISING));
    CHECK("level at the high rail (b > level fails): no hit", !scope_roll_trig_hit(&f, 0, 0, RC(200), SCOPE_ROLL_EDGE_RISING));
    /* one push later the step is at index 149: not the checked pair */
    roll_push(&f, 200, 60);
    CHECK("one point later the crossing has moved off the pair", !scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_BOTH));
    CHECK("... the column shift follows it (+/-1)",
          scope_roll_trig_hit(&f, 0, -1, RC(128), SCOPE_ROLL_EDGE_RISING) &&
          !scope_roll_trig_hit(&f, 0, +1, RC(128), SCOPE_ROLL_EDGE_RISING));
    CHECK("shift outside the FIFO is refused",
          !scope_roll_trig_hit(&f, 0, -200, RC(128), SCOPE_ROLL_EDGE_BOTH) &&
          !scope_roll_trig_hit(&f, 0, 200, RC(128), SCOPE_ROLL_EDGE_BOTH));

    g_edge = 250;
    fill(&f, 401, g_fall);
    CHECK("falling step: falling and either hit, rising does not",
          scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_FALLING) &&
          scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_BOTH) &&
          !scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_RISING));
    CHECK("falling level 61..200: hit", scope_roll_trig_hit(&f, 0, 0, RC(61), SCOPE_ROLL_EDGE_FALLING) &&
                                        scope_roll_trig_hit(&f, 0, 0, RC(200), SCOPE_ROLL_EDGE_FALLING));
    CHECK("falling level 60 (b < level fails): no hit", !scope_roll_trig_hit(&f, 0, 0, RC(60), SCOPE_ROLL_EDGE_FALLING));

    /* armed only on a FULL FIFO */
    g_edge = 150;
    fill(&f, 300, g_step);
    CHECK("300 points (not full): never armed", !scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_BOTH));
    CHECK("NULL / bad channel refused",
          !scope_roll_trig_hit(NULL, 0, 0, RC(128), 2) && !scope_roll_trig_hit(&f, 2, 0, RC(128), 2));

    /* The step (hit -> decide -> FIFO), stock 0x0803EC2E..0x08040000. */
    g_edge = 250;
    fill(&f, 401, g_step);
    CHECK("step AUTO: no action, FIFO untouched",
          scope_roll_trig_step(&f, 0, 0, 0, RC(128), SCOPE_ROLL_EDGE_RISING) == SCOPE_ROLL_TRIG_NONE &&
          f.count == SCOPE_ROLL_POINTS);
    CHECK("step SINGLE: stop, the full FIFO is the frozen frame",
          scope_roll_trig_step(&f, 2, 0, 0, RC(128), SCOPE_ROLL_EDGE_RISING) == SCOPE_ROLL_TRIG_STOP &&
          f.count == SCOPE_ROLL_POINTS && f.total == 401);
    CHECK("step NORMAL: hit empties the window (ms[0xDB6] = 0), total keeps counting",
          scope_roll_trig_step(&f, 1, 0, 0, RC(128), SCOPE_ROLL_EDGE_RISING) == SCOPE_ROLL_TRIG_HIT &&
          f.count == 0 && f.head == 0 && f.total == 401 && (f.seq & 1u) == 0);
    {
        /* Refill with a crossing at the checked pair every point (alternating
         * 60/200 makes every neighbour pair a crossing): disarmed until full. */
        bool early = false;
        for (unsigned i = 0; i < 300u; i++) {
            roll_push(&f, (i & 1u) ? 200 : 60, 128);
            if (scope_roll_trig_step(&f, 1, 0, 0, RC(128), SCOPE_ROLL_EDGE_BOTH) != SCOPE_ROLL_TRIG_NONE)
                early = true;
        }
        CHECK("NORMAL after a hit: no check for the next 300 points", !early && f.count == 300);
        roll_push(&f, 200, 128);
        CHECK("... re-armed on the 301st (window full again)",
              scope_roll_trig_step(&f, 1, 0, 0, RC(128), SCOPE_ROLL_EDGE_BOTH) == SCOPE_ROLL_TRIG_HIT &&
              f.count == 0);
        roll_push(&f, 7, 9);
        uint8_t v = 0;
        CHECK("... and the restarted window reads newest-first from slot 0",
              f.count == 1 && get_lo(&f, 0, 0, &v) && v == 7);
    }
    CHECK("step NULL refused", scope_roll_trig_step(NULL, 1, 0, 0, RC(128), 2) == SCOPE_ROLL_TRIG_NONE);

    CHECK("mode AUTO never acts", scope_roll_trig_decide(0, true) == SCOPE_ROLL_TRIG_NONE);
    CHECK("NORMAL hit: window restarts, rolling continues", scope_roll_trig_decide(1, true) == SCOPE_ROLL_TRIG_HIT);
    CHECK("SINGLE hit stops", scope_roll_trig_decide(2, true) == SCOPE_ROLL_TRIG_STOP);
    CHECK("no hit does nothing in any mode",
          scope_roll_trig_decide(1, false) == SCOPE_ROLL_TRIG_NONE &&
          scope_roll_trig_decide(2, false) == SCOPE_ROLL_TRIG_NONE);
}

/* 50 ms/div step 0 = 2 ms per point = 500 pts/s. A 25 Hz square: 20 points per
 * period, 10 high / 10 low. */
static uint8_t g_sq(unsigned i) { return (i % 20u) < 10u ? 150 : 90; }

static void test_measure(void)
{
    static scope_roll_fifo_t f;
    static uint8_t cols[2][SCOPE_ROLL_POINTS], hcols[2][SCOPE_ROLL_POINTS];
    uint16_t n = 0;
    scope_params_t p;
    scope_measure_t raw;
    fill(&f, 450, g_sq);                    /* wrapped */
    (void)scope_roll_fifo_columns(&f, cols, hcols, &n, NULL, NULL);
    const uint8_t *const newest250 = &cols[0][SCOPE_ROLL_POINTS - 250];
    const uint8_t *const newest250h = &hcols[0][SCOPE_ROLL_POINTS - 250];
    CHECK("measure ok on the columns", scope_roll_measure(newest250, newest250h, 250, 0, (volts_per_count_t){ 0.0f }, (rec_code_t){ 100 }, &p, &raw));
    CHECK("Freq = rate / period = 500/20 = 25 Hz",
          p.v[SCOPE_PRM_FREQ].unit == SCOPE_PRM_UNIT_HZ && fabsf(p.v[SCOPE_PRM_FREQ].value - 25.0f) < 0.3f);
    CHECK("Peri = 40 ms (seconds, from the point rate)",
          p.v[SCOPE_PRM_PERI].unit == SCOPE_PRM_UNIT_SECONDS && fabsf(p.v[SCOPE_PRM_PERI].value - 0.040f) < 0.001f);
    CHECK("Duty+ ~ 50 %",
          p.v[SCOPE_PRM_DUTY_POS].unit == SCOPE_PRM_UNIT_PERCENT && fabsf(p.v[SCOPE_PRM_DUTY_POS].value - 50.0f) < 6.0f);
    CHECK("Wid+ = 10 points = 20 ms",
          p.v[SCOPE_PRM_WID_POS].unit == SCOPE_PRM_UNIT_SECONDS && fabsf(p.v[SCOPE_PRM_WID_POS].value - 0.020f) < 0.0015f);
    CHECK("uncalibrated: Vp-p in counts = 60", p.v[SCOPE_PRM_VPP].unit == SCOPE_PRM_UNIT_COUNTS &&
          fabsf(p.v[SCOPE_PRM_VPP].value - 60.0f) < 1.0f);

    /* the time base follows the step: step 3 = 20 ms/point, same samples -> 1/10 000 th... */
    scope_roll_measure(newest250, newest250h, 250, 3, (volts_per_count_t){ 0.0f }, (rec_code_t){ 100 }, &p, NULL);
    CHECK("step 3 (20 ms/point): 20 points = 400 ms, Freq 2.5 Hz",
          fabsf(p.v[SCOPE_PRM_FREQ].value - 2.5f) < 0.03f);
    CHECK("bad step refused, params zeroed",
          !scope_roll_measure(newest250, newest250h, 250, 9, (volts_per_count_t){ 0.0f }, (rec_code_t){ 100 }, &p, NULL) && p.v[SCOPE_PRM_FREQ].unit == SCOPE_PRM_UNIT_NONE);

    /* per-channel zero and scale: the same code reads a different volts on
     * channels whose zero (position) and gain differ, by the Y-T rule. */
    const uint8_t z1 = scope_measure_zero_for(1, -29).v;   /* 71 */
    const uint8_t z2 = scope_measure_zero_for(1, 0).v;   /* 100 */
    CHECK("zero follows the position per channel (71 vs 100)", z1 == 71 && z2 == 100);
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < 100; i++) roll_push(&f, 71, 71);
    (void)scope_roll_fifo_columns(&f, cols, hcols, &n, NULL, NULL);
    const uint8_t *const c1 = &cols[0][SCOPE_ROLL_POINTS - 100], *const c2 = &cols[1][SCOPE_ROLL_POINTS - 100];
    const uint8_t *const h1 = &hcols[0][SCOPE_ROLL_POINTS - 100], *const h2 = &hcols[1][SCOPE_ROLL_POINTS - 100];
    scope_params_t a, b;
    scope_roll_measure(c1, h1, 100, 0, (volts_per_count_t){ 0.0197f }, (rec_code_t){ z1 }, &a, NULL);
    scope_roll_measure(c2, h2, 100, 0, (volts_per_count_t){ 0.0197f }, (rec_code_t){ z2 }, &b, NULL);
    CHECK("CH1 at its own zero reads 0 V (Avg)", a.v[SCOPE_PRM_AVG].unit == SCOPE_PRM_UNIT_VOLTS &&
          fabsf(a.v[SCOPE_PRM_AVG].value) < 1e-6f);
    CHECK("CH2 with ITS zero 100 reads -0.571 V at code 71 (the bench symptom)",
          fabsf(b.v[SCOPE_PRM_AVG].value + 29.0f * 0.0197f) < 1e-4f);
    CHECK("... and 0 V once CH2's zero is its real code",
          (scope_roll_measure(c2, h2, 100, 0, (volts_per_count_t){ 0.0197f }, (rec_code_t){ 71 }, &b, NULL), fabsf(b.v[SCOPE_PRM_AVG].value) < 1e-6f));
}

/* ── Points that are each step's extremes (core D8, CAP_RPEAK) ──────── */

/* The op 03 reply (dsp/roll_live.h): 9 bytes from a core with the extremes,
 * the empty interval, and 5 bytes from one without. */
static void test_live_parse(void)
{
    CHECK("frame lengths: 5 bytes without the extremes, 9 with",
          ROLL_LIVE_LEN == 5u && ROLL_LIVE_LEN_EXTREMES == 9u);
    const uint8_t d8[ROLL_LIVE_LEN_EXTREMES] = { 0x80, 0x00, 0x91, 0x00, 0x77, 0x40, 0xC0, 0x30, 0xB0 };
    roll_live_t p = roll_live_parse(d8, true);
    CHECK("D8: bytes 5..8 are min A, max A, min B, max B",
          p.sampled && p.lo[0] == 0x40 && p.hi[0] == 0xC0 && p.lo[1] == 0x30 && p.hi[1] == 0xB0);
    const uint8_t flat[ROLL_LIVE_LEN_EXTREMES] = { 0x80, 0x00, 0x91, 0x00, 0x77, 0x91, 0x91, 0x77, 0x77 };
    p = roll_live_parse(flat, true);
    CHECK("D8: a still input, min = max, is a point", p.sampled && p.lo[0] == 0x91 && p.hi[1] == 0x77);
    const uint8_t empty[ROLL_LIVE_LEN_EXTREMES] = { 0x80, 0x00, 0x91, 0x00, 0x77,
        FPGA_CORE_LIVE_EMPTY_MIN, FPGA_CORE_LIVE_EMPTY_MAX, FPGA_CORE_LIVE_EMPTY_MIN, FPGA_CORE_LIVE_EMPTY_MAX };
    CHECK("D8: an interval in a reset (FF, 00: min > max) is no point", !roll_live_parse(empty, true).sampled);
    uint8_t one[ROLL_LIVE_LEN_EXTREMES];
    memcpy(one, d8, sizeof one);
    one[FPGA_CORE_LIVE_I_MIN_B] = 0xC1;                 /* min B > max B */
    CHECK("D8: min > max on either converter is no point", !roll_live_parse(one, true).sampled);
    const uint8_t d7[ROLL_LIVE_LEN] = { 0x80, 0x00, 0x91, 0x00, 0x77 };
    p = roll_live_parse(d7, false);
    CHECK("D7 (no CAP_RPEAK): bytes 2 and 4, one instant, lo = hi",
          p.sampled && p.lo[0] == 0x91 && p.hi[0] == 0x91 && p.lo[1] == 0x77 && p.hi[1] == 0x77);
    CHECK("D7: read only to byte 4 (nothing past it is looked at)",
          roll_live_parse((const uint8_t[ROLL_LIVE_LEN]){ 0x80, 0, 0x10, 0, 0x20 }, false).hi[1] == 0x20);
    /* What a frame is to the reader (roll_live_take). */
    roll_live_t q;
    bool stepped = false;
    CHECK("D8, pacing just (re)started: the first frame only opens a step",
          roll_live_take(d8, true, false, &stepped, &q) == ROLL_LIVE_OPENS && stepped);
    CHECK("... the next is a point", roll_live_take(d8, true, false, &stepped, &q) == ROLL_LIVE_POINT &&
          q.lo[0] == 0x40 && q.hi[1] == 0xB0 && stepped);
    CHECK("... an empty interval is no point, and the step after it is whole",
          roll_live_take(empty, true, false, &stepped, &q) == ROLL_LIVE_EMPTY && stepped &&
          roll_live_take(d8, true, false, &stepped, &q) == ROLL_LIVE_POINT);
    CHECK("... a refused frame is no point, and the frame after it only opens a step",
          roll_live_take(d8, true, true, &stepped, &q) == ROLL_LIVE_REFUSED && !stepped &&
          roll_live_take(d8, true, false, &stepped, &q) == ROLL_LIVE_OPENS &&
          roll_live_take(d8, true, false, &stepped, &q) == ROLL_LIVE_POINT);
    stepped = false;
    CHECK("D7: an instant is a point from the first frame on, refused frames aside",
          roll_live_take(d7, false, false, &stepped, &q) == ROLL_LIVE_POINT && q.lo[1] == 0x77 &&
          roll_live_take(d7, false, true, &stepped, &q) == ROLL_LIVE_REFUSED &&
          roll_live_take(d7, false, false, &stepped, &q) == ROLL_LIVE_POINT);
    CHECK("the record codes keep lo <= hi (a clamp is monotonic)",
          scope_roll_record_code((adc_raw_t){ 5 }).v <= scope_roll_record_code((adc_raw_t){ 30 }).v &&
          scope_roll_record_code((adc_raw_t){ 250 }).v <= scope_roll_record_code((adc_raw_t){ 255 }).v);
}

static void test_fifo_spans(void)
{
    static scope_roll_fifo_t f;
    static uint8_t lo[2][SCOPE_ROLL_POINTS], hi[2][SCOPE_ROLL_POINTS];
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < 400u; i++)
        roll_push_span(&f, (uint8_t)i, (uint8_t)(i + 50u), (uint8_t)(255u - i), (uint8_t)(255u - i / 2u));
    scope_roll_span_t a, b;
    CHECK("spans: newest point's ends on both channels",
          scope_roll_fifo_get(&f, 0, 0, &a) && a.lo.v == (uint8_t)399u && a.hi.v == (uint8_t)449u &&
          scope_roll_fifo_get(&f, 1, 0, &b) && b.lo.v == (uint8_t)(255u - 399u) && b.hi.v == (uint8_t)(255u - 199u));
    uint16_t n = 0;
    bool ext = false;
    bool whole = scope_roll_fifo_columns(&f, lo, hi, &n, NULL, &ext);
    int ok = whole && n == SCOPE_ROLL_POINTS && ext;
    for (unsigned x = 0; x < SCOPE_ROLL_POINTS; x++) {
        const unsigned i = 99u + x;                          /* oldest shown = push #99 */
        ok &= lo[0][x] == (uint8_t)i && hi[0][x] == (uint8_t)(i + 50u);
        ok &= lo[1][x] == (uint8_t)(255u - i) && hi[1][x] == (uint8_t)(255u - i / 2u);
    }
    CHECK("spans: columns carry each point's low and high, oldest first, and the kind", ok);
    roll_push(&f, 7, 9);
    CHECK("an instant after extremes starts the FIFO over (one kind of point)",
          f.count == 1u && !f.extremes && scope_roll_fifo_get(&f, 0, 0, &a) && a.lo.v == 7 && a.hi.v == 7);
    roll_push_span(&f, 1, 2, 3, 4);
    CHECK("... and extremes after instants too", f.count == 1u && f.extremes);
    (void)scope_roll_fifo_columns(&f, lo, hi, &n, NULL, &ext);
    CHECK("... the window says which", n == 1u && ext);

    /* The fit takes the lows and the highs. */
    const uint8_t lows[3] = { 90, 60, 95 }, highs[3] = { 100, 180, 99 };
    uint8_t flo = 0, fhi = 0;
    CHECK("fit: the lowest low to the highest high",
          scope_roll_fit_codes(lows, highs, 3, &flo, &fhi) && flo == 60 && fhi == 180);
}

/* The roll trigger on extremes: a crossing inside one step. */
static void test_trig_spans(void)
{
    static scope_roll_fifo_t f;
    /* idle at 180, one dip to 60 that comes and goes inside the step of
     * oldest-first point 150; the instants (the idle the reader saw at each
     * op 03) never leave 180. */
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < SCOPE_ROLL_POINTS; i++) {
        const bool dip = (i == 150u);
        roll_push_span(&f, dip ? 60 : 180, 180, dip ? 60 : 180, 180);
    }
    CHECK("dip inside step 150: falling hits on the pair 149/150",
          scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_FALLING));
    CHECK("... rising does not (149 never went low first)",
          !scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_RISING));
    CHECK("... rising hits on the next pair (150 low, then 151 back high)",
          scope_roll_trig_hit(&f, 0, +1, RC(128), SCOPE_ROLL_EDGE_RISING));
    /* A rise in the middle of step 150: 149 low, 150 spans low to high. */
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < SCOPE_ROLL_POINTS; i++)
        roll_push_span(&f, i < 151u ? 60 : 180, i < 150u ? 60 : 180, 0, 0);
    CHECK("a rise inside step 150 (60..180): rising hits on 149/150 (the newer one's high)",
          scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_RISING) &&
          !scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_FALLING));
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < SCOPE_ROLL_POINTS; i++)
        roll_push_span(&f, i < 150u ? 180 : 60, i < 151u ? 180 : 60, 0, 0);
    CHECK("a fall inside step 150 (60..180): falling hits on 149/150 (the newer one's low)",
          scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_FALLING) &&
          !scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_RISING));
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < SCOPE_ROLL_POINTS; i++) roll_push(&f, 180, 180);
    CHECK("the same signal as instants: nothing to trigger on (the dip was missed)",
          !scope_roll_trig_hit(&f, 0, 0, RC(128), SCOPE_ROLL_EDGE_BOTH));
    /* lo = hi gives stock's rule exactly: every pair of levels a, b against
     * every level, both directions, on instants and on degenerate spans. */
    int same = 1;
    static scope_roll_fifo_t g;
    const uint8_t lv[] = { 0, 59, 60, 61, 128, 199, 200, 201, 255 };
    const uint8_t vals[] = { 0, 60, 128, 200, 255 };
    for (unsigned ia = 0; ia < sizeof vals; ia++)
        for (unsigned ib = 0; ib < sizeof vals; ib++) {
            scope_roll_fifo_reset(&g);
            for (unsigned i = 0; i < SCOPE_ROLL_POINTS; i++) {
                const uint8_t v = (i <= SCOPE_ROLL_TRIG_IDX) ? vals[ia] : vals[ib];
                roll_push_span(&g, v, v, v, v);
            }
            for (unsigned k = 0; k < sizeof lv; k++) {
                const uint8_t a = vals[ia], b = vals[ib], l = lv[k];
                same &= scope_roll_trig_hit(&g, 0, 0, RC(l), SCOPE_ROLL_EDGE_RISING) == (a <= l && b > l);
                same &= scope_roll_trig_hit(&g, 0, 0, RC(l), SCOPE_ROLL_EDGE_FALLING) == (a >= l && b < l);
            }
        }
    CHECK("lo = hi: stock's rule exactly (a <= level < b rising, a >= level > b falling)", same);
}

/* Measurements on extremes (scope_roll_meas.h). The bench's CAN bus: idle
 * 180, dominant dips to 60 in every step, so every point spans 60..180. */
static void test_measure_spans(void)
{
    static scope_roll_fifo_t f;
    static uint8_t lo[2][SCOPE_ROLL_POINTS], hi[2][SCOPE_ROLL_POINTS];
    uint16_t n = 0;
    scope_params_t p;
    scope_measure_t raw;
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < SCOPE_ROLL_POINTS; i++) roll_push_span(&f, 60, 180, 100, 100);
    (void)scope_roll_fifo_columns(&f, lo, hi, &n, NULL, NULL);
    CHECK("band: measured", scope_roll_measure(lo[0], hi[0], n, 0, (volts_per_count_t){ 0.0f }, RC(100), &p, &raw));
    CHECK("band: Vmax / Vmin are the highest high and the lowest low",
          p.v[SCOPE_PRM_VMAX].unit == SCOPE_PRM_UNIT_COUNTS && p.v[SCOPE_PRM_VMAX].value == 180.0f &&
          p.v[SCOPE_PRM_VMIN].value == 60.0f);
    CHECK("band: Vp-p = 120, Amp = top - base = 120",
          p.v[SCOPE_PRM_VPP].value == 120.0f && p.v[SCOPE_PRM_AMP].unit == SCOPE_PRM_UNIT_COUNTS &&
          p.v[SCOPE_PRM_AMP].value == 120.0f);
    int refused = 1;
    const unsigned mid_only[] = { SCOPE_PRM_FREQ, SCOPE_PRM_PERI, SCOPE_PRM_DUTY_POS, SCOPE_PRM_DUTY_NEG,
                                  SCOPE_PRM_WID_POS, SCOPE_PRM_WID_NEG, SCOPE_PRM_VRMS, SCOPE_PRM_AVG };
    for (unsigned k = 0; k < sizeof mid_only / sizeof mid_only[0]; k++)
        refused &= p.v[mid_only[k]].unit == SCOPE_PRM_UNIT_NONE;
    CHECK("band (wider than 1/8 of Vp-p): Freq, Peri, Duty, Wid, Vrms, Avg are --", refused);
    CHECK("CH2 still (100..100): thin, Avg measured (uncalibrated: code 100)",
          scope_roll_measure(lo[1], hi[1], n, 0, (volts_per_count_t){ 0.0f }, RC(100), &p, NULL) &&
          p.v[SCOPE_PRM_AVG].unit == SCOPE_PRM_UNIT_COUNTS && p.v[SCOPE_PRM_AVG].value == 100.0f);

    /* A glitch one point wide: the extremes show it untrimmed. */
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < SCOPE_ROLL_POINTS; i++) roll_push_span(&f, 100, i == 77u ? 220 : 100, 0, 0);
    (void)scope_roll_fifo_columns(&f, lo, hi, &n, NULL, NULL);
    scope_roll_measure(lo[0], hi[0], n, 0, (volts_per_count_t){ 0.0f }, RC(100), &p, NULL);
    CHECK("a one-point glitch: Vmax 220 (not trimmed away), Vp-p 120",
          p.v[SCOPE_PRM_VMAX].value == 220.0f && p.v[SCOPE_PRM_VPP].value == 120.0f);
    CHECK("... the rest of the envelope is thin: Avg is measured (on the midpoints)",
          p.v[SCOPE_PRM_AVG].unit == SCOPE_PRM_UNIT_COUNTS && fabsf(p.v[SCOPE_PRM_AVG].value - 100.2f) < 0.1f);

    /* A slow square drawn as extremes with a little noise in each step: thin,
     * so the time cells are measured on the midpoints as on instants. */
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < 450u; i++) {
        const uint8_t v = g_sq(i);
        roll_push_span(&f, (uint8_t)(v - 2u), (uint8_t)(v + 2u), 0, 0);
    }
    (void)scope_roll_fifo_columns(&f, lo, hi, &n, NULL, NULL);
    scope_roll_measure(&lo[0][SCOPE_ROLL_POINTS - 250], &hi[0][SCOPE_ROLL_POINTS - 250], 250, 0,
                       (volts_per_count_t){ 0.0f }, RC(100), &p, NULL);
    CHECK("thin square (spans 4 of 68): Freq 25 Hz on the midpoints",
          p.v[SCOPE_PRM_FREQ].unit == SCOPE_PRM_UNIT_HZ && fabsf(p.v[SCOPE_PRM_FREQ].value - 25.0f) < 0.3f);
    CHECK("... Vmax / Vmin from the extremes: 152 / 88, Vp-p 64",
          p.v[SCOPE_PRM_VMAX].value == 152.0f && p.v[SCOPE_PRM_VMIN].value == 88.0f &&
          p.v[SCOPE_PRM_VPP].value == 64.0f);
    CHECK("... Amp = top - base of the extremes = 64", p.v[SCOPE_PRM_AMP].value == 64.0f);

    /* The thin rule's edge: spans of exactly 1/8 of Vp-p are wide, just under
     * are thin. Vp-p 80 (40..120): span 10 is wide (10 x 8 = 80, not < 80). */
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < 100u; i++) {
        const uint8_t base = (i & 1u) ? 40u : 110u;
        roll_push_span(&f, base, (uint8_t)(base + 10u), 0, 0);
    }
    (void)scope_roll_fifo_columns(&f, lo, hi, &n, NULL, NULL);
    scope_roll_measure(&lo[0][SCOPE_ROLL_POINTS - n], &hi[0][SCOPE_ROLL_POINTS - n], n, 0,
                       (volts_per_count_t){ 0.0f }, RC(100), &p, NULL);
    CHECK("spans of 1/8 of Vp-p: wide, Avg --", p.v[SCOPE_PRM_AVG].unit == SCOPE_PRM_UNIT_NONE);
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < 100u; i++) {
        const uint8_t base = (i & 1u) ? 40u : 111u;
        roll_push_span(&f, base, (uint8_t)(base + 9u), 0, 0);
    }
    (void)scope_roll_fifo_columns(&f, lo, hi, &n, NULL, NULL);
    scope_roll_measure(&lo[0][SCOPE_ROLL_POINTS - n], &hi[0][SCOPE_ROLL_POINTS - n], n, 0,
                       (volts_per_count_t){ 0.0f }, RC(100), &p, NULL);
    CHECK("spans just under 1/8 (9 of 80): thin, Avg measured",
          p.v[SCOPE_PRM_AVG].unit == SCOPE_PRM_UNIT_COUNTS);
    /* A quiet input: spans of converter noise (< SCOPE_MEASURE_MIN_PP) are
     * thin however small Vp-p is, so a DC level keeps its Avg. */
    scope_roll_fifo_reset(&f);
    for (unsigned i = 0; i < 100u; i++) roll_push_span(&f, (uint8_t)(98u + (i % 2u)), (uint8_t)(102u + (i % 2u)), 0, 0);
    (void)scope_roll_fifo_columns(&f, lo, hi, &n, NULL, NULL);
    scope_roll_measure(&lo[0][SCOPE_ROLL_POINTS - n], &hi[0][SCOPE_ROLL_POINTS - n], n, 0,
                       (volts_per_count_t){ 0.0f }, RC(100), &p, NULL);
    CHECK("noise-wide spans (4..5 counts of a 5-count Vp-p): thin, Avg 100.5",
          p.v[SCOPE_PRM_AVG].unit == SCOPE_PRM_UNIT_COUNTS && fabsf(p.v[SCOPE_PRM_AVG].value - 100.5f) < 0.01f);
    CHECK("more than SCOPE_ROLL_POINTS refused",
          !scope_roll_measure(lo[0], hi[0], SCOPE_ROLL_POINTS + 1u, 0, (volts_per_count_t){ 0.0f }, RC(100), &p, NULL));
}

/* A peak-detect record measured as an envelope (scope_env_analyse,
 * scope_env_params; item 1 s3): 512 points of (min, max) words, read with a
 * stride of 2 straight from the record. Vmax / Vmin / Vp-p from the extremes,
 * untrimmed (a one-point glitch shows); the cells measured on the midpoints
 * only while the envelope is thin; a point with no sample left out. */
static void test_peak_envelope(void)
{
    enum { NP = SCOPE_ENV_POINTS_MAX, NW = 2 * NP };
    static uint8_t rec[NW], mid[SCOPE_ENV_POINTS_MAX];
    scope_measure_t m;
    scope_params_t p;
    uint16_t nm;
    bool thin;
    scope_prm_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.sample_rate.hz = 1.0e5f;
    ctx.zero_count = RC(100);
    ctx.record_whole = true;
    CHECK("a peak record's points fit the envelope's scratch", NP == 512u);

    /* thin: a slow square (64 points a period), each point 2 counts wide */
    for (unsigned i = 0; i < NP; i++) {
        const uint8_t v = ((i / 32u) & 1u) ? 160u : 60u;
        rec[2u * i + REC_PEAK_MIN_WORD] = v;
        rec[2u * i + REC_PEAK_MAX_WORD] = (uint8_t)(v + 2u);
    }
    CHECK("thin: analysed", scope_env_analyse(rec + REC_PEAK_MIN_WORD, rec + REC_PEAK_MAX_WORD,
                                              (uint8_t)REC_PEAK_WORDS_PER_POINT, NP, mid, &nm, &m, &thin));
    CHECK("thin: thin, every point a midpoint", thin && nm == NP && mid[0] == 61u && mid[32] == 161u);
    scope_env_params(&m, thin, &ctx, &p);
    CHECK("thin: Vmax 162, Vmin 60 (counts), Duty+ 50 %, Avg measured",
          p.v[SCOPE_PRM_VMAX].unit == SCOPE_PRM_UNIT_COUNTS && fabsf(p.v[SCOPE_PRM_VMAX].value - 162.0f) < 0.01f &&
          fabsf(p.v[SCOPE_PRM_VMIN].value - 60.0f) < 0.01f &&
          p.v[SCOPE_PRM_DUTY_POS].unit == SCOPE_PRM_UNIT_PERCENT && fabsf(p.v[SCOPE_PRM_DUTY_POS].value - 50.0f) < 1.0f &&
          p.v[SCOPE_PRM_AVG].unit == SCOPE_PRM_UNIT_COUNTS);
    /* a one-point glitch inside a point: Vmax shows it (untrimmed) */
    rec[2u * 100u + REC_PEAK_MAX_WORD] = 220u;
    (void)scope_env_analyse(rec + REC_PEAK_MIN_WORD, rec + REC_PEAK_MAX_WORD, (uint8_t)REC_PEAK_WORDS_PER_POINT, NP,
                            mid, &nm, &m, &thin);
    scope_env_params(&m, thin, &ctx, &p);
    CHECK("a glitch in one point's max: Vmax 220, still thin", thin && m.max == 220u &&
          fabsf(p.v[SCOPE_PRM_VMAX].value - 220.0f) < 0.01f && fabsf(p.v[SCOPE_PRM_VPP].value - 160.0f) < 0.01f);
    /* the mutation a test must catch: the max ignored (read the min word twice) */
    (void)scope_env_analyse(rec + REC_PEAK_MIN_WORD, rec + REC_PEAK_MIN_WORD, (uint8_t)REC_PEAK_WORDS_PER_POINT, NP,
                            mid, &nm, &m, &thin);
    CHECK("the max ignored loses the glitch", m.max != 220u);
    /* ... and the pairs read as samples (stride 1 over the words) */
    (void)scope_env_analyse(rec, rec, 1u, NP, mid, &nm, &m, &thin);
    CHECK("the pairs read as samples are another record", !(m.max == 220u && m.min == 60u && nm == NP && mid[32] == 161u));
    rec[2u * 100u + REC_PEAK_MAX_WORD] = 162u;

    /* thick: a signal much faster than a point, every point 40..200 */
    for (unsigned i = 0; i < NP; i++) {
        rec[2u * i + REC_PEAK_MIN_WORD] = 40u;
        rec[2u * i + REC_PEAK_MAX_WORD] = 200u;
    }
    (void)scope_env_analyse(rec + REC_PEAK_MIN_WORD, rec + REC_PEAK_MAX_WORD, (uint8_t)REC_PEAK_WORDS_PER_POINT, NP,
                            mid, &nm, &m, &thin);
    ctx.freq_hz = 1234.0f;                        /* whatever the estimate said: not shown */
    scope_env_params(&m, thin, &ctx, &p);
    CHECK("thick: not thin; Vp-p 160 exact, Amp from the extremes",
          !thin && fabsf(p.v[SCOPE_PRM_VPP].value - 160.0f) < 0.01f && p.v[SCOPE_PRM_AMP].unit == SCOPE_PRM_UNIT_COUNTS);
    int refused = 0;
    static const uint8_t mid_only[] = { SCOPE_PRM_FREQ, SCOPE_PRM_PERI, SCOPE_PRM_DUTY_POS, SCOPE_PRM_DUTY_NEG,
                                        SCOPE_PRM_WID_POS, SCOPE_PRM_WID_NEG, SCOPE_PRM_VRMS, SCOPE_PRM_AVG };
    for (unsigned k = 0; k < sizeof mid_only; k++) refused += p.v[mid_only[k]].unit == SCOPE_PRM_UNIT_NONE;
    CHECK("thick: Freq, Peri, Duty, Wid, Vrms, Avg read --", refused == (int)sizeof mid_only);
    ctx.freq_hz = 0.0f;

    /* empty points (no sample: min > max) lead the record: no data */
    for (unsigned i = 0; i < NP; i++) {
        rec[2u * i + REC_PEAK_MIN_WORD] = 99u;
        rec[2u * i + REC_PEAK_MAX_WORD] = 101u;
    }
    rec[0] = 227u; rec[1] = 0u; rec[2] = 227u; rec[3] = 0u;
    (void)scope_env_analyse(rec + REC_PEAK_MIN_WORD, rec + REC_PEAK_MAX_WORD, (uint8_t)REC_PEAK_WORDS_PER_POINT, NP,
                            mid, &nm, &m, &thin);
    CHECK("empty points left out: Vmin 99, Vmax 101, two fewer midpoints",
          m.min == 99u && m.max == 101u && nm == NP - 2u && thin);
    CHECK("more points than the scratch refused",
          !scope_env_analyse(rec, rec + 1, 2u, (uint16_t)(SCOPE_ENV_POINTS_MAX + 1u), mid, &nm, &m, &thin));
    CHECK("the thin rule's number is rec_geom.h's, proposal E.3's 8", REC_SPAN_THIN_DIV == 8u &&
          rec_span_thin(100, 109, 80, SCOPE_MEASURE_MIN_PP) && !rec_span_thin(100, 110, 80, SCOPE_MEASURE_MIN_PP));
}

int main(void)
{
    printf("scope_roll (parity C11)\n");
    test_table();
    test_fifo();
    test_tb_step();
    test_geometry();
    test_volts();
    test_column_order();
    test_trig();
    test_measure();
    test_live_parse();
    test_fifo_spans();
    test_trig_spans();
    test_measure_spans();
    test_peak_envelope();
    printf("%d/%d passed\n", passed, run);
    return passed == run ? 0 : 1;
}
