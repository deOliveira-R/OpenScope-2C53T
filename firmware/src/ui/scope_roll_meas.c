/* See scope_roll_meas.h. */
#include "scope_roll_meas.h"
#include <string.h>

/* Top and base of the envelope: the most common high above the half-way
 * level and the most common low at or below it, ties as scope_measure.c
 * breaks them (the top to the higher code, the base to the lower). The two
 * halves share one histogram: a high above the half-way level and a low at or
 * below it never land in the same bin. A function of its own, never inlined,
 * so its histogram is not on the stack while scope_measure_record has its
 * own. */
static __attribute__((noinline)) void env_top_base(const uint8_t *lows, const uint8_t *highs, uint8_t stride,
                                                   uint16_t n, uint8_t vmin, uint8_t vmax, uint8_t *top, uint8_t *base)
{
    uint16_t hist[256];
    memset(hist, 0, sizeof(hist));
    const uint16_t mid2 = (uint16_t)vmin + (uint16_t)vmax;
    for (uint16_t i = 0; i < n; i++) {
        const uint8_t l = lows[i * stride], h = highs[i * stride];
        if (rec_span_empty(l, h)) continue;
        if ((uint16_t)(2u * h) > mid2) hist[h]++;
        if ((uint16_t)(2u * l) <= mid2) hist[l]++;
    }
    uint16_t bt = 0, bb = 0;
    *top = vmax;
    *base = vmin;
    for (uint16_t v = vmin; v <= vmax; v++) {
        if (hist[v] == 0u) continue;
        if ((uint16_t)(2u * v) > mid2) {
            if (hist[v] >= bt) { bt = hist[v]; *top = (uint8_t)v; }
        } else {
            if (hist[v] > bb) { bb = hist[v]; *base = (uint8_t)v; }
        }
    }
}

uint8_t scope_env_mid_scratch[SCOPE_ENV_POINTS_MAX];

/* The cells measured on the midpoints, refused while the envelope is wide. */
static const uint8_t env_mid_only[] = {
    SCOPE_PRM_FREQ, SCOPE_PRM_PERI, SCOPE_PRM_DUTY_POS, SCOPE_PRM_DUTY_NEG,
    SCOPE_PRM_WID_POS, SCOPE_PRM_WID_NEG, SCOPE_PRM_VRMS, SCOPE_PRM_AVG,
};

bool scope_env_analyse(const uint8_t *lows, const uint8_t *highs, uint8_t stride, uint16_t n,
                       uint8_t *mid, uint16_t *n_mid, scope_measure_t *m, bool *thin)
{
    memset(m, 0, sizeof(*m));
    *n_mid = 0u;
    *thin = false;
    if (lows == NULL || highs == NULL || mid == NULL || n > SCOPE_ENV_POINTS_MAX)
        return false;
    /* The extremes, then the midpoints and how many points are thin; a point
     * with no sample is no data. */
    uint8_t vmin = 255u, vmax = 0u;
    for (uint16_t i = 0; i < n; i++) {
        const uint8_t l = lows[i * stride], h = highs[i * stride];
        if (rec_span_empty(l, h)) continue;
        if (l < vmin) vmin = l;
        if (h > vmax) vmax = h;
    }
    const uint8_t vpp = (uint8_t)(vmax - vmin);
    uint16_t k = 0, thin_n = 0;
    for (uint16_t i = 0; i < n; i++) {
        const uint8_t l = lows[i * stride], h = highs[i * stride];
        if (rec_span_empty(l, h)) continue;
        thin_n += rec_span_thin(l, h, vpp, (uint8_t)SCOPE_MEASURE_MIN_PP) ? 1u : 0u;
        mid[k++] = rec_span_mid(l, h);
    }
    *n_mid = k;
    if (k < 2u)
        return false;
    *thin = 2u * thin_n > k;

    scope_measure_record(mid, k, m);
    m->min = m->rob_min = vmin;
    m->max = m->rob_max = vmax;
    m->pp = m->pp_robust = vpp;
    env_top_base(lows, highs, stride, n, vmin, vmax, &m->top, &m->base);
    if (!*thin)
        m->level_valid = vpp >= SCOPE_MEASURE_MIN_PP;   /* Amp; the cells it also gates are refused */
    return m->valid;
}

void scope_env_params(const scope_measure_t *m, bool thin, const scope_prm_ctx_t *ctx, scope_params_t *out)
{
    scope_params_compute(m, ctx, out);
    if (!thin)
        for (unsigned k = 0; k < sizeof(env_mid_only); k++)
            out->v[env_mid_only[k]] = (scope_prm_t){ SCOPE_PRM_UNIT_NONE, 0.0f };
}

bool scope_roll_measure(const uint8_t *lows, const uint8_t *highs, uint16_t n,
                        uint8_t step, volts_per_count_t volts_per_count, rec_code_t zero,
                        scope_params_t *out, scope_measure_t *raw)
{
    scope_measure_t m;
    if (out != NULL)
        memset(out, 0, sizeof(*out));
    const uint32_t period_ms = scope_roll_period_ms(step).ms;
    if (lows == NULL || highs == NULL || out == NULL || period_ms == 0u || n < 2u || n > SCOPE_ROLL_POINTS)
        return false;

    uint16_t n_mid;
    bool thin;
    (void)scope_env_analyse(lows, highs, 1u, n, scope_env_mid_scratch, &n_mid, &m, &thin);
    if (raw != NULL)
        *raw = m;

    const float rate = 1000.0f / (float)period_ms;
    scope_prm_ctx_t ctx;
    ctx.sample_rate.hz = rate;
    ctx.volts_per_count = volts_per_count;
    ctx.zero_count = zero;
    ctx.record_whole = true;           /* MCU-paced points, oldest first */
    ctx.freq_hz = (m.level_valid && m.cycles_valid && m.period_valid && m.period_samples > 0.0f)
                      ? rate / m.period_samples : 0.0f;
    scope_env_params(&m, thin, &ctx, out);
    return m.valid;
}
