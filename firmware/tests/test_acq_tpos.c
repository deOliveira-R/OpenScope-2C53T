/*
 * Host test for src/dsp/acq_tpos.c: the trigger position P (item 1 step s1).
 *
 *   [1] the core's clamp (fpga/core/rtl/core_pkg.sv tpos_clamp; tb.sv's vectors);
 *   [2] trig.x to P: the record laid out like the screen, 150 -> DEPTH / 2;
 *   [3] the users' spans keep P inside what they need;
 *   [4] trig.x at rest: a held arrow key moves P once;
 *   [5] every trig.x, the spans composed as the acquisition task composes them
 *       (drivers/fpga_acq.c, fpga_acq_tpos_want), the record built as the core
 *       holds it (crossing at DEPTH - P), merged at 250 MS/s or not, with and
 *       without a mask and the CAN readout: the anchor is exact, the window puts
 *       the trigger on trig.x at every zoom, the mask never refuses a record
 *       for its span (taught from it, then passing it), the stream's trig_idx
 *       is the crossing. Prints the trig.x -> P table.
 *
 * Build/run:  make -C firmware test-acq-tpos
 */
#include <stdio.h>
#include <string.h>
#include "acq_tpos.h"
#include "acq_timing.h"      /* ACQ_TPOS_REST_MS */
#include "rec_geom.h"
#include "interleave.h"
#include "trig_edge.h"
#include "mask_pf.h"
#include "scope_geom.h"
#include "can_scope.h"
#include "stream_frame.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d  ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

#define N        ACQ_TPOS_DEPTH
#define COL_MAX  SCOPE_GEOM_TRIG_COL_MAX
#define LOW      60u          /* the record's two levels: never a rail (the mask refuses to teach from one) */
#define HIGH     200u
#define LEVEL    130u         /* the trigger level between them, record units */

/* [4] The arrow keys (ui/key_model.h): the first repeat KEY_REPEAT_INITIAL
 * (500 ms) after the press is confirmed, then one every KEY_REPEAT_INTERVAL
 * (150 ms); trig.x moves KA_TRIGCOL_STEP columns a step (model_table.h, 16). */
#define KEY_FIRST_REPEAT_MS  500u
#define KEY_REPEAT_MS        150u
#define TRIG_X_STEP          16

/* The spans the acquisition task asks for (fpga_acq_tpos_want). */
typedef struct {
    bool merged;          /* 250 MS/s merge on */
    int  mask_pre;        /* a mask taught with this pre, -1 = none */
    bool can;             /* the CAN readout on screen */
} users_t;

static acq_tpos_need_t users_need(const users_t *u, int col, const mask_pf_t *m)
{
    acq_tpos_need_t need = { 0u, 0u };
    int32_t before, after;
    scope_geom_span(1u, col, &before, &after);
    acq_tpos_need_add(&need, (uint16_t)before, (uint16_t)(after + 1));
    if (u->merged) acq_tpos_need_add(&need, IL_TPOS_NEED, IL_TPOS_NEED);
    uint16_t mb, ma;
    mask_pf_need(u->mask_pre >= 0 ? m : NULL, &mb, &ma);
    acq_tpos_need_add(&need, mb, ma);
    if (u->can) acq_tpos_need_add(&need, 0u, CAN_SCOPE_AFTER_SAMPLES);
    return need;
}

static uint8_t ENVBUF[MASK_PF_BUF_BYTES];

/* One trig.x under one set of users: P, the record as the core holds it, and
 * every user's view of it. Returns P. */
static uint16_t sweep_one(const users_t *u, int col)
{
    mask_pf_t m;
    mask_pf_init(&m, ENVBUF);
    if (u->mask_pre >= 0) (void)mask_pf_teach_begin(&m, 0x01, (int16_t)u->mask_pre, 1);
    const acq_tpos_need_t need = users_need(u, col, &m);
    const uint16_t p = acq_tpos_want(col, COL_MAX, &need);
    CHECK(p >= FPGA_CORE_TPOS_MIN && p <= FPGA_CORE_TPOS_MAX && p >= need.after && N - p >= need.before,
          "col %d: P %u outside the core's range or the spans %u / %u", col, p, need.before, need.after);

    /* the record: a rising step at the crossing, DEPTH - P samples before it */
    static uint8_t a[N], b[N];
    const uint16_t T = (uint16_t)(N - p);
    for (uint32_t i = 0; i < N; i++) a[i] = b[i] = (uint8_t)(i < T ? LOW : HIGH);
    rec_geom_t g = rec_geom_held(N, p, true, false, 0x02u);
    CHECK(g.trig == T, "col %d: the crossing at %u, want %u", col, g.trig, T);
    if (u->merged) interleave_merge(a, b, &g, NULL);
    CHECK(rec_geom_has_trig(&g), "col %d P %u: the merged record lost its crossing", col, p);
    if (!rec_geom_has_trig(&g)) return p;

    /* the anchor: the known index, no search */
    bool exact = false;
    const int an = trig_edge_anchor_of(a, &g, (rec_code_t){ LEVEL }, 1, &exact);
    CHECK(exact && (an == g.trig || an == g.trig - 1), "col %d P %u: anchor %d, trigger index %u", col, p, an, g.trig);
    if (an < 1) return p;

    /* the window: the trigger on trig.x at every zoom the timebases use */
    static const uint8_t Ls[] = { 1u, 2u, 4u, 5u, 10u, 20u };
    const int32_t back = scope_geom_back_q8(a[an - 1], a[an], LEVEL);
    for (unsigned k = 0; k < sizeof Ls; k++) {
        scope_window_t w;
        const int landed = scope_geom_fit(&w, Ls[k], an, back, col, 0, g.n);
        CHECK(landed == col, "col %d P %u L %u: the trigger landed on column %d", col, p, Ls[k], landed);
    }

    /* the mask: taught from this record, then passing it; never "span off record" */
    if (u->mask_pre >= 0) {
        mask_pf_frame_t f;
        memset(&f, 0, sizeof f);
        f.rec[0] = a;
        f.triggered = true;
        f.time_ordered = true;
        mask_pf_frame_locate(&f, a, &g, (rec_code_t){ LEVEL }, 1);
        mask_pf_result_t r = mask_pf_frame(&m, &f);
        CHECK(r.reason == MASK_PF_R_OK && m.state == MASK_PF_READY,
              "col %d P %u pre %d: teaching refused (%s)", col, p, u->mask_pre, mask_pf_reason_str(r.reason));
        r = mask_pf_frame(&m, &f);
        CHECK(r.verdict == MASK_PF_V_PASS, "col %d P %u pre %d: test %s", col, p, u->mask_pre,
              mask_pf_reason_str(r.reason));
    }

    /* the stream names the crossing */
    sf_record_t s;
    memset(&s, 0, sizeof s);
    sf_record_geom(&s, &g);
    CHECK(s.n == g.n && s.trig_idx == g.trig, "col %d P %u: stream trig_idx %u", col, p, s.trig_idx);
    return p;
}

/* The trig.x range over which P follows the screen, and the P at each end. */
static void table_row(const char *name, const users_t *u)
{
    int follow_lo = -1, follow_hi = -1;
    uint16_t p_lo = 0, p_hi = 0;
    for (int col = 0; col <= COL_MAX; col++) {
        const uint16_t p = sweep_one(u, col);
        const uint32_t free_p = acq_tpos_of_col(col, COL_MAX);
        if (p == free_p) { if (follow_lo < 0) follow_lo = col; follow_hi = col; }
        if (col == 0) p_lo = p;
        if (col == COL_MAX) p_hi = p;
    }
    printf("  %-28s trig.x 0 -> P %4u, 300 -> P %4u; P = 1024 - round(1024 trig.x / 300) for trig.x %d..%d\n",
           name, p_lo, p_hi, follow_lo, follow_hi);
}

int main(void)
{
    /* [1] the core's clamp, at all 16 bits of the request */
    {
        static const uint16_t in[]  = { 0u, 1u, 2u, 100u, 512u, 1000u, 1023u, 1024u, 1030u, 0x8200u, 0xFFFFu };
        static const uint16_t out[] = { 2u, 2u, 2u, 100u, 512u, 1000u, 1023u, 1023u, 1023u, 1023u,   1023u };
        for (unsigned i = 0; i < sizeof in / sizeof in[0]; i++)
            CHECK(acq_tpos_clamp(in[i]) == out[i], "clamp %u -> %u, want %u", in[i], acq_tpos_clamp(in[i]), out[i]);
        CHECK(ACQ_TPOS_RESET == N / 2u && acq_tpos_clamp(ACQ_TPOS_RESET) == ACQ_TPOS_RESET, "the reset P");
    }

    /* [2] trig.x to P */
    {
        CHECK(acq_tpos_of_col(150, COL_MAX) == N / 2u, "trig.x 150 gives %u", acq_tpos_of_col(150, COL_MAX));
        CHECK(acq_tpos_of_col(0, COL_MAX) == N && acq_tpos_of_col(COL_MAX, COL_MAX) == 0u, "the ends");
        CHECK(acq_tpos_of_col(-5, COL_MAX) == N && acq_tpos_of_col(COL_MAX + 9, COL_MAX) == 0u, "clamped columns");
        CHECK(acq_tpos_of_col(75, COL_MAX) == 768u && acq_tpos_of_col(225, COL_MAX) == 256u, "the quarters");
        CHECK(acq_tpos_of_col(290, COL_MAX) == 34u, "trig.x 290: %u", acq_tpos_of_col(290, COL_MAX));
        uint32_t prev = N + 1u;
        for (int col = 0; col <= COL_MAX; col++) {
            const uint32_t p = acq_tpos_of_col(col, COL_MAX);
            CHECK(p < prev, "not falling at %d", col);
            prev = p;
        }
        const acq_tpos_need_t none = { 0u, 0u };
        CHECK(acq_tpos_want(150, COL_MAX, &none) == 512u, "nothing needed: 512");
        CHECK(acq_tpos_want(0, COL_MAX, &none) == FPGA_CORE_TPOS_MAX, "trig.x 0: the core's largest");
        CHECK(acq_tpos_want(COL_MAX, COL_MAX, &none) == FPGA_CORE_TPOS_MIN, "trig.x 300: the core's least");
    }

    /* [3] the spans */
    {
        acq_tpos_need_t n = { 0u, 0u };
        acq_tpos_need_add(&n, 10u, 0u);
        acq_tpos_need_add(&n, 5u, 300u);
        acq_tpos_need_add(&n, 177u, 176u);
        CHECK(n.before == 177u && n.after == 300u, "need %u / %u", n.before, n.after);
        CHECK(acq_tpos_want(150, COL_MAX, &n) == 512u, "inside: unchanged");
        CHECK(acq_tpos_want(COL_MAX, COL_MAX, &n) == 300u, "after the crossing: at least 300");
        CHECK(acq_tpos_want(0, COL_MAX, &n) == N - 177u, "before it: at least 177");
        const acq_tpos_need_t cross = { 600u, 600u };
        CHECK(acq_tpos_want(150, COL_MAX, &cross) == N - 600u, "spans that cross: the one before wins");
        /* the mask's spans (s0b: with 160 before, records below T 177 or above 848 were refused) */
        mask_pf_t m;
        mask_pf_init(&m, ENVBUF);
        uint16_t b, a;
        mask_pf_need(&m, &b, &a);
        CHECK(b == 0u && a == 0u, "no mask: nothing needed");
        CHECK(mask_pf_teach_begin(&m, 0x01, 160, 4), "teach");
        mask_pf_need(&m, &b, &a);
        CHECK(b == 177u && a == 176u, "mask pre 160: %u before, %u from the crossing", b, a);
        CHECK(b <= MASK_PF_NEED_MAX_BEFORE && a <= MASK_PF_NEED_MAX_AFTER, "within the mask's largest");
    }

    /* [4] trig.x at rest */
    {
        acq_tpos_rest_t r;
        memset(&r, 0, sizeof r);
        CHECK(acq_tpos_rest_step(&r, 150, 1000u, ACQ_TPOS_REST_MS) == 150, "the first column counts as rested");
        CHECK(acq_tpos_rest_step(&r, 166, 1010u, ACQ_TPOS_REST_MS) == 150, "a step: not yet");
        CHECK(acq_tpos_rest_step(&r, 166, 1010u + ACQ_TPOS_REST_MS - 1u, ACQ_TPOS_REST_MS) == 150, "not yet");
        CHECK(acq_tpos_rest_step(&r, 166, 1010u + ACQ_TPOS_REST_MS, ACQ_TPOS_REST_MS) == 166, "rested");
        /* an arrow held for 2 s from column 150, the task looking every 20 ms:
         * the column P follows changes once, after the key is let go */
        memset(&r, 0, sizeof r);
        (void)acq_tpos_rest_step(&r, 150, 0u, ACQ_TPOS_REST_MS);
        int col = 150, changes = 0, last = 150;
        const uint32_t press = 100u, release = press + 2000u;
        uint32_t next_step = press;
        for (uint32_t t = 20u; t <= release + 2u * ACQ_TPOS_REST_MS; t += ACQ_WAIT_SLICE_MS) {
            while (next_step <= t && next_step <= release) {
                col += TRIG_X_STEP;
                next_step += (next_step == press) ? KEY_FIRST_REPEAT_MS : KEY_REPEAT_MS;
            }
            const int got = acq_tpos_rest_step(&r, (int16_t)col, t, ACQ_TPOS_REST_MS);
            if (got != last) { changes++; last = got; }
            if (t < release) CHECK(got == 150, "held key at %u ms: P follows column %d", t, got);
        }
        CHECK(changes == 1 && last == col, "a held key: %d changes, ends on %d (key at %d)", changes, last, col);
        /* the tick counter wrapping */
        memset(&r, 0, sizeof r);
        (void)acq_tpos_rest_step(&r, 100, 0xFFFFFF00u, ACQ_TPOS_REST_MS);
        (void)acq_tpos_rest_step(&r, 120, 0xFFFFFF10u, ACQ_TPOS_REST_MS);
        CHECK(acq_tpos_rest_step(&r, 120, 0xFFFFFF10u + ACQ_TPOS_REST_MS, ACQ_TPOS_REST_MS) == 120, "across the wrap");
    }

    /* [5] every trig.x, every set of users */
    printf("trig.x -> P (the record laid out like the screen, kept inside the users' spans):\n");
    {
        const users_t plain = { false, -1, false }, merged = { true, -1, false }, can = { false, -1, true };
        table_row("plain", &plain);
        table_row("250 MS/s merge", &merged);
        table_row("CAN readout", &can);
        static const int pres[] = { 8, 50, 150, 160, 250, 312 };
        for (unsigned i = 0; i < sizeof pres / sizeof pres[0]; i++) {
            char name[40];
            users_t u = { false, pres[i], false };
            snprintf(name, sizeof name, "mask pre %d", pres[i]);
            table_row(name, &u);
            u.merged = true;
            snprintf(name, sizeof name, "mask pre %d, merged", pres[i]);
            table_row(name, &u);
            u.merged = false; u.can = true;
            snprintf(name, sizeof name, "mask pre %d, CAN", pres[i]);
            table_row(name, &u);
        }
    }

    printf("test_acq_tpos: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
