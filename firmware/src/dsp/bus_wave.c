/*
 * OpenScope 2C53T - a held waveform of the bus core: see bus_wave.h.
 */
#include "bus_wave.h"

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
