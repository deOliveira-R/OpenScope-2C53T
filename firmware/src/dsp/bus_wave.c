/*
 * OpenScope 2C53T - a held waveform of the bus core: see bus_wave.h.
 */
#include "bus_wave.h"
#include "can_deep.h"     /* can_deep_dcode: the differential front end's code */

int64_t bus_wave_time(const bus_wave_t *w, int32_t k)
{
    return w->t_last - ((int64_t)((int32_t)BUS_WAVE_N - 1 - k) << w->sh);
}

int32_t bus_wave_index(const bus_wave_t *w, int64_t ts)
{
    const int64_t back = w->t_last - ts;                 /* clocks from ts to the newest sample */
    const int64_t per = (int64_t)1 << w->sh;
    /* samples back from the newest that are at or after ts: floor(back / per), rounding towards -inf */
    const int64_t n = back >= 0 ? back / per : -((-back + per - 1) / per);
    const int64_t k = (int64_t)BUS_WAVE_N - 1 - n;
    if (k < INT32_MIN) return INT32_MIN;
    if (k > INT32_MAX) return INT32_MAX;
    return (int32_t)k;
}

int32_t bus_wave_bit_estimate(const uint8_t lv[BUS_WAVE_N])
{
    uint32_t shortest = BUS_WAVE_N, last = BUS_WAVE_N;
    for (uint32_t k = 1; k < BUS_WAVE_N; k++)               /* whole pulses only: from one change to the next */
        if (lv[k] != lv[k - 1u]) {
            if (last < BUS_WAVE_N && k - last >= BUS_WAVE_BIT_MIN_SAMPLES && k - last < shortest) shortest = k - last;
            last = k;
        }
    if (shortest >= BUS_WAVE_N) return 0;
    const uint32_t limit = shortest + shortest * BUS_WAVE_BIT_SPREAD_PCT / 100u;
    uint32_t sum = 0, n = 0;
    last = BUS_WAVE_N;
    for (uint32_t k = 1; k < BUS_WAVE_N; k++)
        if (lv[k] != lv[k - 1u]) {
            if (last < BUS_WAVE_N && k - last >= shortest && k - last <= limit) { sum += k - last; n++; }
            last = k;
        }
    return n >= BUS_WAVE_BIT_MIN_PULSES ? (int32_t)(sum * BUS_WAVE_BIT_Q / n) : 0;
}

int bus_wave_trigger_frame(const bus_wave_t *w)
{
    int trig = -1, first = -1;
    for (int i = 0; i < (int)w->nrec; i++) {
        if (w->rec[i].type != FPGA_BUS_REC_CAN) continue;
        if (first < 0) first = i;
        if (bus_wave_index(w, w->rec[i].ts_ext) <= (int32_t)w->pre) trig = i;
    }
    return trig >= 0 ? trig : first;
}

void bus_wave_levels(const bus_wave_t *w, unsigned c, uint8_t out[BUS_WAVE_N])
{
    const uint8_t lo = w->th_lo[c], hi = w->th_hi[c];
    const uint8_t inv = (uint8_t)((w->inv >> c) & 1u);
    uint8_t lv = (uint8_t)(w->code[c][0] >= (uint8_t)((lo + hi + 1u) / 2u));
    for (uint32_t k = 0; k < BUS_WAVE_N; k++) {
        const uint8_t x = w->code[c][k];
        if (x >= hi) lv = 1u;
        else if (x < lo) lv = 0u;
        out[k] = (uint8_t)(lv ^ inv);
    }
}

void bus_wave_dec_levels(const bus_wave_t *w, uint8_t out[BUS_WAVE_N])
{
    if (!w->diff) { bus_wave_levels(w, w->dec_ch, out); return; }
    /* the difference's front end (can_pkg.sv): DCODE high = dominant with CAN-H on A, low with CAN-H on B */
    const uint8_t dom_high = w->diff_h_b ? 0u : 1u;
    uint8_t above = (uint8_t)(can_deep_dcode(w->code[0][0], w->code[1][0]) >= (uint8_t)((w->dth_lo + w->dth_hi + 1u) / 2u));
    for (uint32_t k = 0; k < BUS_WAVE_N; k++) {
        const uint8_t d = can_deep_dcode(w->code[0][k], w->code[1][k]);
        if (d >= w->dth_hi) above = 1u;
        else if (d < w->dth_lo) above = 0u;
        out[k] = (uint8_t)(above ^ dom_high);        /* dominant = 0 */
    }
}
