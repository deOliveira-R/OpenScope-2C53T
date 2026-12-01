/* One CAN edge measured from an edge window: see can_edge.h. */
#include "can_edge.h"
#include "fpga_bus_regs.h"     /* FPGA_BUS_CLK_HZ */

#define PS_PER_S  1000000000000LL
#define PCT       100

static void series(const can_win_t *win, unsigned wire, int16_t out[FPGA_CAN_WIN_LD])
{
    for (unsigned k = 0; k < FPGA_CAN_WIN_LD; k++)
        out[k] = wire == CAN_EDGE_DIFF ? (int16_t)can_deep_dcode(win->code[0][k], win->code[1][k])
                                       : (int16_t)win->code[wire][k];
}

/* a crossing of level lv_q (x Q) going the swing's way between samples k - 1 and k, interpolated; -1: none */
static int32_t cross_at(const int16_t *x, unsigned k, int32_t lv_q, bool rising)
{
    const int32_t a = x[k - 1u] * CAN_EDGE_Q, b = x[k] * CAN_EDGE_Q;
    const bool crossed = rising ? (a < lv_q && b >= lv_q) : (a > lv_q && b <= lv_q);
    return crossed ? (int32_t)(k - 1u) * CAN_EDGE_Q + (int32_t)((int64_t)(lv_q - a) * CAN_EDGE_Q / (b - a)) : -1;
}

/* the first crossing at or after sample pair (from - 1, from), or (backward) the last one before sample to */
static int32_t cross_first(const int16_t *x, unsigned from, int32_t lv_q, bool rising)
{
    for (unsigned k = from < 1u ? 1u : from; k < FPGA_CAN_WIN_LD; k++) {
        const int32_t t = cross_at(x, k, lv_q, rising);
        if (t >= 0) return t;
    }
    return -1;
}

static int32_t cross_last(const int16_t *x, unsigned to, int32_t lv_q, bool rising)
{
    for (unsigned k = to; k >= 1u; k--) {
        const int32_t t = cross_at(x, k, lv_q, rising);
        if (t >= 0) return t;
    }
    return -1;
}

static void measure_wire(const int16_t *x, can_edge_wire_t *m)
{
    int32_t pre = 0, post = 0;
    for (unsigned k = 0; k < CAN_EDGE_PRE_N; k++) pre += x[k];
    for (unsigned k = FPGA_CAN_WIN_LD - CAN_EDGE_POST_N; k < FPGA_CAN_WIN_LD; k++) post += x[k];
    m->pre_q = pre * CAN_EDGE_Q / (int32_t)CAN_EDGE_PRE_N;
    m->post_q = post * CAN_EDGE_Q / (int32_t)CAN_EDGE_POST_N;
    const int32_t swing = m->post_q - m->pre_q;
    m->ok = (swing < 0 ? -swing : swing) >= CAN_EDGE_MIN_SWING * CAN_EDGE_Q;
    m->t10 = m->t50 = m->t90 = m->settle = -1;
    m->over_q = 0;
    if (!m->ok) return;
    const bool rising = swing > 0;
    /* the 50 % crossing first; then outwards from it: the 10 % crossing just before it and the 90 % just after (a
     * wire that first dips the other way, or noise near its level before, does not move them) */
    m->t50 = cross_first(x, 1u, m->pre_q + swing * CAN_EDGE_MID_PCT / PCT, rising);
    if (m->t50 < 0) { m->ok = false; return; }
    const unsigned k50 = (unsigned)(m->t50 / CAN_EDGE_Q);
    m->t10 = cross_last(x, k50 + 1u < FPGA_CAN_WIN_LD ? k50 + 1u : k50, m->pre_q + swing * CAN_EDGE_LO_PCT / PCT, rising);
    m->t90 = cross_first(x, k50 + 1u, m->pre_q + swing * CAN_EDGE_HI_PCT / PCT, rising);
    /* overshoot: the farthest past post, the swing's way, after the 50 % crossing */
    int32_t over = 0;
    for (unsigned k = k50; k < FPGA_CAN_WIN_LD; k++) {
        const int32_t d = (x[k] * CAN_EDGE_Q - m->post_q) * (rising ? 1 : -1);
        if (d > over) over = d;
    }
    m->over_q = over;
    /* settled: the last sample outside the band, the one after it */
    const int32_t band = (swing < 0 ? -swing : swing) * CAN_EDGE_SETTLE_PCT / PCT;
    int32_t last_out = -1;
    for (unsigned k = k50; k < FPGA_CAN_WIN_LD; k++) {
        const int32_t d = x[k] * CAN_EDGE_Q - m->post_q;
        if (d > band || d < -band) last_out = (int32_t)k;
    }
    m->settle = last_out + 1 < (int32_t)FPGA_CAN_WIN_LD ? (last_out + 1) * CAN_EDGE_Q : -1;
}

/* a wire's times moved onto converter A's clock (can_edge.h) */
static void shift(can_edge_wire_t *m, int32_t lag_q)
{
    int32_t *const t[] = { &m->t10, &m->t50, &m->t90, &m->settle };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++)
        if (*t[i] >= 0) *t[i] += lag_q;
}

void can_edge_measure(const can_win_t *win, can_edge_t *out)
{
    static const int32_t lag_q[CAN_EDGE_WIRES] = { 0, CAN_EDGE_B_LAG_Q, CAN_EDGE_B_LAG_Q / 2 };   /* A, B, the difference */
    int16_t x[FPGA_CAN_WIN_LD];
    for (unsigned w = 0; w < CAN_EDGE_WIRES; w++) {
        series(win, w, x);
        measure_wire(x, &out->w[w]);
        shift(&out->w[w], lag_q[w]);
    }
}

int32_t can_edge_q_ps(int32_t q)
{
    return (int32_t)((int64_t)q * PS_PER_S / FPGA_BUS_CLK_HZ / CAN_EDGE_Q);
}

int32_t can_edge_transition_ps(const can_edge_wire_t *w)
{
    return (w->ok && w->t10 >= 0 && w->t90 >= 0) ? can_edge_q_ps(w->t90 - w->t10) : 0;
}

int32_t can_edge_skew_ps(const can_edge_wire_t *a, const can_edge_wire_t *b)
{
    return (a->ok && b->ok && a->t50 >= 0 && b->t50 >= 0) ? can_edge_q_ps(b->t50 - a->t50) : 0;
}
