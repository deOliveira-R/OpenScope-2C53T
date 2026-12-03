/*
 * interleave — the single-channel 250 MS/s record from the two converters.
 *
 * With channel mask 1 (PC2 H, PC1 H) both converters sample CH1. Converter B
 * (op05) samples about half a converter period after A (op04): bench
 * 2026-11-10 on unit #2, 0.45 of a 125 MS/s sample. So
 *
 *     merged[2k] = A[k],  merged[2k + 1] = B[k]
 *
 * is one record at twice the rate. Stock does the same for mask != 3 and
 * timebase <= 3, with even = A and odd = B for every mask (decoded at
 * 0x08025970-0x080259D4).
 *
 * The merged record keeps the n samples of the record it came from: the merge
 * takes A[lo..lo + n/2) and B[lo..lo + n/2), half of each converter's record,
 * the window [T - n/4, T + n/4) about the record's trigger index T (where
 * rec_geom_search_centre looks when it has none), clamped inside the record with room for the skew
 * FIR (interleave_window_lo). The crossing at A[T] lands at merged index
 * 2 * (T - lo), which the merge writes into the record's geometry
 * (dsp/rec_geom.h), and so does the place of its trigger position (a
 * forced record's window is centred there). With the crossing in the middle
 * (T = 512 of 1024) the window is 256..767 and the crossing stays at 512. The cost is the time span: 4.1 us at
 * 250 MS/s instead of 8.2 us.
 *
 * CONVERTER B CORRECTION (parity ilplus), applied to B before the merge, in
 * this order:
 *
 * 1. Level map, B into A's units. Either the line B' = (B - offset) / gain
 *    (il.gain / il.offset, a v1 user-cal record), or — when knots are set
 *    — the piecewise-linear inverse through the self-cal's levels (`fpga
 *    interleave cal`): knot i says "B reads knot_b[i] where A reads
 *    knot_a[i]". Unit #2's B is not a line of A (the linear fit left -1.02 /
 *    +0.09 / +0.94 count odd-even residuals at three of five levels, bench
 *    2026-11-11), so the line leaves a level-dependent odd-even step that the
 *    knots remove. End segments extrapolate; results round and clamp 0..255.
 *
 * 2. Timing skew. B samples 0.451 of a converter period after A, not 0.5
 *    (bench B4 on unit #2: 0.450; stock on the same unit: 0.451, runs
 *    2026-11-11). Uncorrected, that is the image spur at fs/2 - f, about
 *    w * delta / 2: -38 dBc at 10 MHz, stock's -37.9. In the merged record
 *    odd sample n is x(n + delta) with delta = 2 * (tau - 0.5) merged
 *    samples. The correction replaces it with a 17-tap time-varying FIR over
 *    its MERGED neighbourhood — B samples at j + delta, A samples at j, j =
 *    -8..8 — designed by least squares to reproduce x(n) for every input up
 *    to 0.8 pi of the merged rate, i.e. 100 MHz (standard two-channel TIADC
 *    skew compensation, Johansson & Lowenborg 2002; scripts/
 *    gen_interleave_skew.py derives it). Because it uses both converters at
 *    the full 250 MS/s rate it is valid above 62.5 MHz, where a fractional
 *    delay on B's own 125 MS/s samples would alias. The front end's
 *    bandwidth (50 MHz) sits well inside the design band; above 100 MHz the
 *    correction degrades and above 125 MHz the merged record aliases anyway.
 *    The taps for the unit's delta come from a Farrow table in flash
 *    (interleave_skew_taps.h, generic, nothing unit specific), are
 *    renormalised to unit DC gain so a level stays where step 1 put it, and
 *    delta = 0 is exactly the identity.
 *
 *    No record-edge case: the taps of B[k] read B[k-4..k+4] and A[k-3..k+4]
 *    (IL_SKEW_REACH either side), and the window is clamped so that they
 *    stay inside the record (256..767 of 1024 reads 252..771).
 *
 * The identity (no knots, gain 1, offset 0, skew 0) leaves B untouched. All
 * numbers are the unit's own, set at run time, never compiled in.
 */
#ifndef INTERLEAVE_H
#define INTERLEAVE_H

#include <stdint.h>
#include <stdbool.h>

#include "../util/units.h"   /* ppm_period_t */
#include "rec_geom.h"            /* rec_geom_t */

/* The merged record the skew estimate (interleave_cal.c, `fpga interleave
 * skew measure`) analyses: today's core's record length. The merge itself
 * takes its length from the record's geometry. */
#define INTERLEAVE_N        1024u

#define IL_KNOTS_MAX           5u     /* the self-cal's five DAC levels */
#define IL_KNOT_SCALE        100      /* knots in 1/100 record unit */
#define IL_KNOT_MAX_C      25500      /* 255.00 */
#define IL_SKEW_TAPS_N        17u     /* = IL_SKEW_TAPS (interleave_skew_taps.h) */
/* Converter samples either side of B[k] the skew FIR reads: its 17 merged
 * taps span 8 merged samples each way, 4 of each converter. */
#define IL_SKEW_REACH         ((IL_SKEW_TAPS_N - 1u) / 4u)
#define IL_SKEW_PPM_MAX   150000      /* |tau - 0.5| <= 0.15 period: the Farrow fit range */
/* The samples the merge needs on either side of the crossing (acq_tpos_need_t,
 * dsp/acq_tpos.h). The window's start is clamped to IL_SKEW_REACH..n/2 -
 * IL_SKEW_REACH, so a crossing closer than that to either end of the record
 * falls outside it (the merged record names none); and the merged record has
 * 2 (T - lo) samples before its crossing, lo = IL_SKEW_REACH there, which is
 * at least the converter record's T once T >= 2 IL_SKEW_REACH (the same holds
 * after it). So with this many on each side the merged record has at least
 * min(the converter record's count, n/2) samples on each side of its
 * crossing: a span of up to n/2 samples that another user asks for holds in
 * either record. */
#define IL_TPOS_NEED          (2u * IL_SKEW_REACH)

typedef struct {
    float gain;     /* B / A slope; 1.0 = no correction (used without knots) */
    float offset;   /* B - gain * A at A = 0, record units */
    /* Piecewise map: n_knots >= 2 overrides gain/offset. Strictly ascending
     * in both, 1/100 record unit. */
    uint8_t n_knots;
    int16_t knot_a[IL_KNOTS_MAX];
    int16_t knot_b[IL_KNOTS_MAX];
    /* B's deviation from half a converter period, ppm of a period
     * (unit #2: 0.451 -> -49000). 0 = no skew correction. A ppm_period_t,
     * never a gain x 1e6 (gain_e6_t): the two were both called "ppm". */
    ppm_period_t skew;
    float   skew_taps[IL_SKEW_TAPS_N];   /* from interleave_skew_set() */
} interleave_corr_t;

/* No correction at all. */
void interleave_corr_identity(interleave_corr_t *c);

/* Knots a unit may carry: 2..IL_KNOTS_MAX, each in 0..IL_KNOT_MAX_C, both
 * coordinates strictly ascending, every segment slope dB/dA in 0.5..2 (the
 * linear fit's gain window). */
bool interleave_knots_valid(uint8_t n, const int16_t *a, const int16_t *b);

/* Set (n >= 2) or clear (n = 0) the piecewise map. Refuses invalid knots and
 * leaves the map as it was. */
bool interleave_corr_set_knots(interleave_corr_t *c, uint8_t n,
                               const int16_t *a, const int16_t *b);

/* Set the skew correction (|skew.ppm| <= IL_SKEW_PPM_MAX; 0 = off) and compute
 * its taps. Refuses out of range and leaves the correction as it was. */
bool interleave_skew_set(interleave_corr_t *c, ppm_period_t skew);

/* Level map of one B value into A's units, unrounded. */
float interleave_map_b(float b, const interleave_corr_t *c);

/* Correct one converter-B sample (level map only, rounded, clamped). */
uint8_t interleave_correct_b(uint8_t b, const interleave_corr_t *c);

/* The first converter sample the merge of a record with geometry g takes:
 * the n/2-sample window centred on the trigger index (rec_geom_search_centre),
 * clamped to [IL_SKEW_REACH, n/2 - IL_SKEW_REACH]. n/4 for a record with the
 * crossing in the middle, or with no place for one: 256 of 1024. */
uint16_t interleave_window_lo(const rec_geom_t *g);

/* Merge in place: `a` holds converter A's g->n samples on entry and the
 * g->n-sample merged record on return. With a correction, the window
 * b[lo..lo + n/2) is rewritten in place with corrected B (the rest of `b`
 * keeps its raw values); without one (`c` NULL or identity) `b` is only
 * read. g->trig becomes the merged record's trigger index, 2 * (T - lo), or
 * REC_TRIG_NONE when the record had none or it fell outside the window;
 * g->tpos follows the place it names the same way (0 when it falls outside). */
void interleave_merge(uint8_t *a, uint8_t *b, rec_geom_t *g, const interleave_corr_t *c);

#endif
