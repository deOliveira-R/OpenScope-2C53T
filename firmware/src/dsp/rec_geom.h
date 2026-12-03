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
 *
 * A peak-detect record (core D9, op 0B; REC_ACQ_PEAK) is the same n words
 * read the same way, but a point is two of them: point i is word 2i, the
 * lowest code of every converter sample since the point before, and word
 * 2i + 1, the highest (fpga/core/rtl/core_pkg.sv, ACQ_PEAK). The kind comes
 * from the record's own header (trig_hdr_pair, dsp/trig_edge_reg.h), never
 * from what the firmware asked for. Every index the geometry holds (n, trig,
 * n - tpos) counts WORDS in either kind, so a peak record's crossing is the
 * min word of its crossing point; the helpers below turn words into points.
 * One point of a peak record spans one sample period of its timebase code:
 * the same time as one sample of a normal record at that code.
 *
 * Pure, no RTOS or hardware: host tested through its consumers
 * (tests/test_trig_edge.c, test_interleave.c, test_mask_pf.c, test_stream.c).
 */
#ifndef REC_GEOM_H
#define REC_GEOM_H

#include <stdbool.h>
#include <stdint.h>
#include "../util/units.h"     /* rec_clipped_spans */

/* The trigger index of a record that has no crossing in it. */
#define REC_TRIG_NONE  0xFFFFu
/* The rate code of "no record published yet". */
#define REC_RATE_NONE  0xFFu

/* What one point of a record is: the acquisition mode it was taken in. Not
 * the trigger kind (triggered / forced, trig_acq_t, dsp/trig_policy.h). */
typedef enum {
    REC_ACQ_NORMAL = 0,     /* one sample per point */
    REC_ACQ_PEAK   = 1      /* (min, max) pairs of words, one pair per point */
} rec_acq_t;

/* A peak record's point: its words, the lowest code first (core_pkg.sv:
 * {B min, A min} at an even address, then {B max, A max}). */
#define REC_PEAK_WORDS_PER_POINT  2u
#define REC_PEAK_MIN_WORD         0u     /* offset of the lowest code in a point */
#define REC_PEAK_MAX_WORD         1u     /* offset of the highest */

/* When a point's span is "thin": narrower than 1/REC_SPAN_THIN_DIV of the
 * swing of the window it is measured in. 8 is item 1 proposal E.3's rule: a
 * midpoint is then within 1/16 of the swing of every sample of its point, so
 * the half-way crossings found on the midpoints are the signal's own, and a
 * point's midpoint stands for its average to the same 1/16. The measurements
 * of roll and of peak records use it (ui/scope_roll_meas.h). */
#define REC_SPAN_THIN_DIV         8u

typedef struct {
    uint16_t n;          /* samples per channel in the record */
    uint16_t trig;       /* index of the trigger crossing, REC_TRIG_NONE when there is none: a
                          * forced record (Auto's picture without a trigger), a record left in
                          * ring order (`fpga unrotate off`), or nothing published yet */
    uint16_t tpos;       /* the words stored from the crossing on (rec_geom_tpos_words of the
                          * trigger position P the record was laid out with): n - tpos words
                          * before the place of the crossing, whether a crossing is there or not
                          * (a forced record has none). 0 = no such place: a record left in ring
                          * order, or nothing published yet (0 is never one: the core's least is
                          * FPGA_CORE_TPOS_MIN samples or points) */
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

/* The words a capture stores from the crossing on, the crossing's own
 * included, for trigger position p (the register, op 0A): p samples in a
 * normal record; in a peak record min(p, tpos_max_peak) points of two words
 * (the core's tpos_words, core_pkg.sv; tpos_max_peak is its TPOS_MAX_PEAK,
 * passed in so this file needs no core header). */
static inline uint16_t rec_geom_tpos_words(uint16_t p, bool peak, uint16_t tpos_max_peak)
{
    if (!peak) return p;
    return (uint16_t)((p > tpos_max_peak ? tpos_max_peak : p) * REC_PEAK_WORDS_PER_POINT);
}

/* The geometry of a held record as the acquisition task stages it: n
 * words, tpos_words of them stored from the crossing on
 * (rec_geom_tpos_words), so the crossing is at n - tpos_words counted from
 * the record's start once it is in time order; it is named when the record
 * was put in time order and a trigger, not a request (op 09, forced), held
 * it. peak: the record's header says it holds (min, max) points. */
static inline rec_geom_t rec_geom_held(uint16_t n, uint16_t tpos_words, bool time_ordered, bool forced,
                                       bool peak, uint8_t rate_idx)
{
    const uint16_t place = (uint16_t)(n - tpos_words);
    const rec_geom_t g = {
        .n = n,
        .trig = (time_ordered && !forced) ? place : (uint16_t)REC_TRIG_NONE,
        .tpos = time_ordered ? tpos_words : 0u,
        .acq = (uint8_t)(peak ? REC_ACQ_PEAK : REC_ACQ_NORMAL),
        .rate_idx = rate_idx,
    };
    return g;
}

/* ── Points ──────────────────────────────────────────────────────────────
 * What every consumer reads of a record, in either kind: a series of
 * points, each a span lo..hi of record codes. A normal record's point is one
 * sample (lo = hi); a peak record's is its two words. */

static inline bool rec_geom_is_peak(const rec_geom_t *g)
{
    return g->acq == (uint8_t)REC_ACQ_PEAK;
}

/* Words per point: 1, or REC_PEAK_WORDS_PER_POINT. */
static inline uint16_t rec_geom_stride(const rec_geom_t *g)
{
    return rec_geom_is_peak(g) ? (uint16_t)REC_PEAK_WORDS_PER_POINT : 1u;
}

/* Points in the record: n, or n / 2 in a peak record. */
static inline uint16_t rec_geom_points(const rec_geom_t *g)
{
    return (uint16_t)(g->n / rec_geom_stride(g));
}

/* The word of point i's lowest and highest code (the same word in a normal
 * record). */
static inline uint16_t rec_geom_lo_word(const rec_geom_t *g, uint16_t i)
{
    return rec_geom_is_peak(g) ? (uint16_t)(i * REC_PEAK_WORDS_PER_POINT + REC_PEAK_MIN_WORD) : i;
}

static inline uint16_t rec_geom_hi_word(const rec_geom_t *g, uint16_t i)
{
    return rec_geom_is_peak(g) ? (uint16_t)(i * REC_PEAK_WORDS_PER_POINT + REC_PEAK_MAX_WORD) : i;
}

/* The point a word belongs to. */
static inline uint16_t rec_geom_point_of(const rec_geom_t *g, uint16_t word)
{
    return (uint16_t)(word / rec_geom_stride(g));
}

/* The point of the trigger crossing: in a peak record captured with
 * trigger position P (the register) it is point POINTS - min(P, TPOS_MAX_PEAK)
 * (fpga/core/rtl/cmd.sv: its min word is at seam + n - 2P). REC_TRIG_NONE
 * when the record names no crossing. */
static inline uint16_t rec_geom_trig_point(const rec_geom_t *g)
{
    return rec_geom_has_trig(g) ? rec_geom_point_of(g, g->trig) : (uint16_t)REC_TRIG_NONE;
}

/* A point with no converter sample in it (only right after the converter
 * clocks change from 50 MS/s: the core's min > max, FF and 00 before the
 * firmware's offset): no data. Every consumer leaves it out. */
static inline bool rec_span_empty(uint8_t lo, uint8_t hi)
{
    return lo > hi;
}

/* The middle of a point's span: the value a thin point stands for. */
static inline uint8_t rec_span_mid(uint8_t lo, uint8_t hi)
{
    return (uint8_t)(((uint16_t)lo + hi) / 2u);
}

/* Is a point of span lo..hi thin in a window of swing vpp? Thin when it is
 * narrower than 1/REC_SPAN_THIN_DIV of vpp, or than noise_pp (a span under
 * the converter's noise is no signal: scope_measure.h SCOPE_MEASURE_MIN_PP). */
static inline bool rec_span_thin(uint8_t lo, uint8_t hi, uint8_t vpp, uint8_t noise_pp)
{
    const uint8_t span = (uint8_t)(hi - lo);
    return span < noise_pp || (uint16_t)span * REC_SPAN_THIN_DIV < vpp;
}

/* The record rec of geometry g is clipped (units.h, rec_clipped): a run of
 * points whose lowest codes sit on the low rail or whose highest sit on the
 * high one. The one rule for the info bar's badge and the stream's
 * clip_mask, in either kind of record. */
static inline int rec_geom_clipped(const volatile uint8_t *rec, const rec_geom_t *g)
{
    const bool pk = rec_geom_is_peak(g);
    return rec_clipped_spans(rec, rec_geom_points(g), rec_geom_stride(g), pk ? REC_PEAK_MIN_WORD : 0u,
                             pk ? REC_PEAK_MAX_WORD : 0u);
}

#endif /* REC_GEOM_H */
