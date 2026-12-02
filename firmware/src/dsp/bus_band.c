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
