/*
 * The geometry of a published record: what each record says about itself.
 *
 * The acquisition task (drivers/fpga_acq.c) stages one of these with every
 * record and publishes it with the samples, inside the commit's generation
 * window, exactly as it publishes the record's other flags. Every consumer
 * (the display's anchor and window, the mask test, the stream, the
 * interleave merge) reads the record's length and its trigger index here,
 * so none of them assumes "1024 samples, crossing at 512". Today's core (D6)
 * always gives n = 1024 and, on a triggered record, the crossing at 512
 * (dsp/acq_timing.h: ACQ_REC_SAMPLES, ACQ_REC_TRIG_INDEX). Item 1 moves the
 * crossing (s1: n - P, op 0A) and adds peak records (s3); both only change
 * what is published here.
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
    uint8_t  acq;        /* rec_acq_t */
    uint8_t  rate_idx;   /* the reg 0x01 code it was captured at; REC_RATE_NONE before the first */
} rec_geom_t;

/* The record has a trigger crossing, and trig is its index. */
static inline bool rec_geom_has_trig(const rec_geom_t *g)
{
    return g->trig < g->n;
}

/* Where to look for a crossing in the record: at its trigger index, or, when
 * it names none, its middle (a forced record holds no crossing to look for;
 * on today's core the middle is where a triggered one would have it). */
static inline uint16_t rec_geom_search_centre(const rec_geom_t *g)
{
    return rec_geom_has_trig(g) ? g->trig : (uint16_t)(g->n / 2u);
}

/* The geometry of a held record as the acquisition task stages it: n
 * samples; the crossing at trig_index (counted from the record's start once
 * it is in time order) when it was put in time order and a trigger, not a
 * request (op 09, forced), held it. */
static inline rec_geom_t rec_geom_held(uint16_t n, uint16_t trig_index, bool time_ordered, bool forced,
                                       uint8_t rate_idx)
{
    const rec_geom_t g = {
        .n = n,
        .trig = (time_ordered && !forced) ? trig_index : (uint16_t)REC_TRIG_NONE,
        .acq = (uint8_t)REC_ACQ_NORMAL,
        .rate_idx = rate_idx,
    };
    return g;
}

#endif /* REC_GEOM_H */
