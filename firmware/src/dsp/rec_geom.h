/*
 * The geometry of a published record: what each record says about itself.
 *
 * The acquisition task (drivers/fpga_acq.c) stages one of these with every
 * record and publishes it with the samples, inside the commit's generation
 * window, exactly as it publishes the record's other flags. Every consumer
 * (the display's anchor and window, the mask test, the stream, the
 * interleave merge) reads the record's length and its trigger index here,
 * so none of them assumes "1024 samples, crossing at 512". The core gives
 * n = 1024 (dsp/acq_timing.h, ACQ_REC_SAMPLES) and holds a record P samples
 * after its crossing (the trigger position, dsp/acq_tpos.h): in time order
 * the crossing is at n - P (rec_geom_held, the one place that says so; 512
 * while P is the core's reset value, and always on a core without op 0A).
 * Item 1 step s3 adds peak records, which only change what is published here.
 *
 * Pure, no RTOS or hardware: host tested through its consumers
 * (tests/test_trig_edge.c, test_interleave.c, test_mask_pf.c, test_stream.c).
 */
#ifndef REC_GEOM_H
#define REC_GEOM_H

#include <stdbool.h>
#include <stdint.h>

/* The trigger index of a record that has no crossing in it. */
#define REC_TRIG_NONE  0xFFFFu
/* The rate code of "no record published yet". */
#define REC_RATE_NONE  0xFFu

/* What one point of a record is: the acquisition mode it was taken in. Not
 * the trigger kind (triggered / forced, trig_acq_t, dsp/trig_policy.h). */
typedef enum {
    REC_ACQ_NORMAL = 0,     /* one sample per point */
    REC_ACQ_PEAK   = 1      /* (min, max) pairs; item 1 step s3 sets it, nothing does yet */
} rec_acq_t;

typedef struct {
    uint16_t n;          /* samples per channel in the record */
    uint16_t trig;       /* index of the trigger crossing, REC_TRIG_NONE when there is none: a
                          * forced record (Auto's picture without a trigger), a record left in
                          * ring order (`fpga unrotate off`), or nothing published yet */
    uint16_t tpos;       /* the trigger position P the record was laid out with: n - tpos samples
                          * before the place of the crossing, whether a crossing is there or not
                          * (a forced record has none). 0 = no such place: a record left in ring
                          * order, or nothing published yet (0 is never a P: the core's least is
                          * FPGA_CORE_TPOS_MIN) */
    uint8_t  acq;        /* rec_acq_t */
    uint8_t  rate_idx;   /* the reg 0x01 code it was captured at; REC_RATE_NONE before the first */
} rec_geom_t;

/* The record has a trigger crossing, and trig is its index. */
static inline bool rec_geom_has_trig(const rec_geom_t *g)
{
    return g->trig < g->n;
}

/* Where to look for a crossing in the record: at its trigger index; when it
 * names none, where its trigger position would have put one (a forced record
 * holds no crossing, but its samples are laid out like a triggered one's at
 * the same P, so the screen shows the same, newest, part of it); else its
 * middle (a record in ring order, or one with no trigger position). */
static inline uint16_t rec_geom_search_centre(const rec_geom_t *g)
{
    if (rec_geom_has_trig(g)) return g->trig;
    if (g->tpos != 0u && g->tpos <= g->n) return (uint16_t)(g->n - g->tpos);
    return (uint16_t)(g->n / 2u);
}

/* The geometry of a held record as the acquisition task stages it: n
 * samples, captured with trigger position tpos (P), so the crossing is at
 * n - tpos counted from the record's start once it is in time order; it is
 * named when the record was put in time order and a trigger, not a request
 * (op 09, forced), held it. */
static inline rec_geom_t rec_geom_held(uint16_t n, uint16_t tpos, bool time_ordered, bool forced,
                                       uint8_t rate_idx)
{
    const uint16_t place = (uint16_t)(n - tpos);
    const rec_geom_t g = {
        .n = n,
        .trig = (time_ordered && !forced) ? place : (uint16_t)REC_TRIG_NONE,
        .tpos = time_ordered ? tpos : 0u,
        .acq = (uint8_t)REC_ACQ_NORMAL,
        .rate_idx = rate_idx,
    };
    return g;
}

#endif /* REC_GEOM_H */
