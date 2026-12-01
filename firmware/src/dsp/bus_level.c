/* The two levels of a bus line and its thresholds: see bus_level.h. */
#include "bus_level.h"
#include <string.h>

bus_level_t bus_level_find(const uint8_t *codes, uint32_t n, uint32_t stride)
{
    uint16_t hist[256];
    memset(hist, 0, sizeof hist);
    if (stride == 0u) { bus_level_t none = { .ok = false }; return none; }
    for (uint32_t i = 0; i < n; i++) if (hist[codes[i * stride]] != UINT16_MAX) hist[codes[i * stride]]++;
    return bus_level_from_hist(hist);
}

bus_level_t bus_level_from_hist(const uint16_t hist[256])
{
    bus_level_t r = { .ok = false };
    const uint32_t rail = (uint32_t)hist[BUS_LEVEL_RAIL_LO] + hist[BUS_LEVEL_RAIL_HI];
    r.rail = rail > UINT16_MAX ? UINT16_MAX : (uint16_t)rail;
    unsigned a = 0;
    for (unsigned c = 1; c < 256u; c++) if (hist[c] > hist[a]) a = c;
    unsigned b = 256u;
    for (unsigned c = 0; c < 256u; c++) {
        const unsigned d = c > a ? c - a : a - c;
        if (d >= BUS_LEVEL_MIN_SWING && hist[c] >= BUS_LEVEL_MIN_SAMPLES && (b == 256u || hist[c] > hist[b])) b = c;
    }
    if (b == 256u) return r;
    bus_level_thresholds((uint8_t)a, (uint8_t)b, &r.th_lo, &r.th_hi);
    r.idle = (uint8_t)a; r.other = (uint8_t)b; r.ok = true;
    return r;
}

void bus_level_thresholds(uint8_t l1, uint8_t l2, uint8_t *th_lo, uint8_t *th_hi)
{
    const unsigned lo = l1 < l2 ? l1 : l2, hi = l1 < l2 ? l2 : l1, swing = hi - lo;
    unsigned h = swing / BUS_LEVEL_HYST_DIV;
    if (h < BUS_LEVEL_HYST_MIN) h = BUS_LEVEL_HYST_MIN;
    const unsigned mid2 = lo + hi;                              /* twice the middle */
    *th_lo = (uint8_t)((mid2 - h) / 2u);
    *th_hi = (uint8_t)((mid2 + h + 1u) / 2u);
}
