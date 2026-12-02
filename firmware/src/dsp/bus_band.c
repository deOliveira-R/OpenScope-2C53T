/*
 * OpenScope 2C53T - a unit's fields for the Bus trace's band: see bus_band.h.
 */
#include "bus_band.h"
#include <string.h>

void bus_band_clear(bus_band_t *b)
{
    memset(b, 0, sizeof *b);
}

bool bus_band_run(bus_band_t *b, int32_t a, int32_t e, uint8_t tone, const char *label)
{
    if (b->n >= BUS_BAND_RUNS) return false;
    if (b->n && a < b->run[b->n - 1u].b) a = b->run[b->n - 1u].b;   /* units placed each on its own edge may meet
                                                                     within a sample: the later starts where the
                                                                     earlier ends */
    if (e <= a) return true;
    bus_run_t *const r = &b->run[b->n++];
    r->a = a; r->b = e; r->tone = tone;
    r->label[0] = '\0';
    if (label) { strncpy(r->label, label, sizeof r->label - 1u); r->label[sizeof r->label - 1u] = '\0'; }
    return true;
}

bool bus_band_notch(bus_band_t *b, int32_t at)
{
    if (b->notches >= BUS_BAND_NOTCHES) return false;
    b->notch[b->notches++] = at;
    return true;
}

void bus_phys_levels(const uint8_t *code, const uint8_t *lv, int32_t n, int32_t k0, int32_t k1, unsigned c,
                     bus_phys_t *out)
{
    int32_t sum[2] = { 0, 0 }, cnt[2] = { 0, 0 };
    if (k0 < BUS_PHYS_FLAT_SAMPLES) k0 = BUS_PHYS_FLAT_SAMPLES;
    if (k1 > n - BUS_PHYS_FLAT_SAMPLES) k1 = n - BUS_PHYS_FLAT_SAMPLES;
    for (int32_t k = k0; k < k1; k++) {
        bool flat = true;
        for (int32_t j = 1; j <= BUS_PHYS_FLAT_SAMPLES; j++)
            if (lv[k - j] != lv[k] || lv[k + j] != lv[k]) flat = false;
        if (flat) { sum[lv[k] & 1u] += code[k]; cnt[lv[k] & 1u]++; }
    }
    out->ok[c] = cnt[0] > 0 && cnt[1] > 0;
    if (out->ok[c]) {
        out->rec_q[c] = sum[1] * BUS_PHYS_CODE_Q / cnt[1];
        out->dom_q[c] = sum[0] * BUS_PHYS_CODE_Q / cnt[0];
    }
}

void bus_phys_edges(const uint8_t *code, const uint8_t *lv, int32_t n, int32_t k0, int32_t k1, unsigned c,
                    bus_phys_t *out)
{
    if (!out->ok[c]) return;
    const int32_t hi_l = out->rec_q[c], lo_l = out->dom_q[c], swing = lo_l - hi_l;
    const int32_t a = hi_l + swing * BUS_PHYS_EDGE_LO / 100, b = hi_l + swing * BUS_PHYS_EDGE_HI / 100;
    if (k0 < 1) k0 = 1;
    if (k1 > n) k1 = n;
    for (int32_t k = k0; k < k1; k++) {
        if (lv[k] == lv[k - 1]) continue;
        const unsigned kind = lv[k] == 0u ? BUS_PHYS_EDGE_IN : BUS_PHYS_EDGE_OUT;
        uint8_t between = 0;
        for (int32_t j = k - 2; j <= k + 1; j++) {
            if (j < 0 || j >= n) continue;
            const int32_t x = code[j] * BUS_PHYS_CODE_Q;
            if ((x - a) * (x - b) < 0) between++;
        }
        if (out->edges[kind] < UINT8_MAX) out->edges[kind]++;
        if (between > out->edge_samples[kind]) out->edge_samples[kind] = between;
    }
}
