/*
 * OpenScope 2C53T — the 12 measurements over the roll FIFO (parity C11/C6)
 *
 * Stock's parameter set is computed from the record on screen. In roll the
 * record on screen is the FIFO: 301 points, one every scope_roll_period_ms()
 * milliseconds, so the TIME BASE of every horizontal quantity is the roll
 * point rate (1000 / period_ms points per second), not a timebase-table rate.
 *
 * Differences from the Y-T badges, each for a reason:
 *  - Freq/Peri: Y-T takes them from a spectral estimate because its records
 *    are torn and edge counting measured 5-50 % out (EXP-13/16). A roll FIFO is
 *    one coherent stream (no torn records, MCU-timed points), so the crossing
 *    period is used here: Freq = rate / period_samples, from at least two
 *    rising mid-level crossings, and refused (--) otherwise. A signal above
 *    half the point rate aliases, exactly as on stock; the slowest rolls
 *    (1.25 Hz at 800 ms) cannot see anything faster than 0.6 Hz.
 *  - The window is the points on the glass (the newest `n`), so the numbers
 *    describe what is drawn.
 *  - Vertical: zero and volts-per-count are the caller's, the same per-channel
 *    inputs as the Y-T badges (scope_measure_zero_for(), scope_cal).
 *  - A point is the lowest and the highest sample of its step (scope_roll.h;
 *    lo = hi for a core without the extremes). Vmax and Vmin are the highest
 *    high and the lowest low, Vp-p their difference: exact, untrimmed (a
 *    glitch one point wide is what the extremes are there to show; the Y-T
 *    badges trim 0.5 % of the samples off each end). Amp is top - base by
 *    the Y-T rule (the most common level in each half about the half-way
 *    level), the top taken from the highs and the base from the lows.
 *  - The rest (Freq, Peri, Duty, Wid, Vrms, Avg) is measured on the
 *    midpoints (lo + hi) / 2, and only while the envelope is thin
 *    (rec_span_thin, REC_SPAN_THIN_DIV): when most points are wide the signal changes
 *    faster than a point, its period and its average are not in the points,
 *    and those cells read "--" (item 1 proposal E.3). With lo = hi every
 *    point is thin and the midpoints are the samples: the numbers are those
 *    of one instant per point, as before the extremes.
 *
 * A peak-detect record (dsp/rec_geom.h, core D9) is the same kind of thing:
 * points that are each the lowest and the highest sample of one sample
 * period. Its cells follow the same rules through the same analysis
 * (scope_env_analyse, scope_env_params); its Freq is the Y-T one, the
 * spectral estimate, taken on the midpoints and only while the envelope is
 * thin (ui/scope_furniture.c). Points with no sample in them
 * (rec_span_empty) are no data and are left out.
 */
#ifndef SCOPE_ROLL_MEAS_H
#define SCOPE_ROLL_MEAS_H

#include "scope_roll.h"
#include "scope_measure.h"
#include "rec_geom.h"          /* REC_SPAN_THIN_DIV, rec_span_*, REC_PEAK_WORDS_PER_POINT */
#include "fpga_core_regs.h"    /* FPGA_CORE_DEPTH */

/* The envelope is thin when more than half its points (so the median one)
 * are thin (rec_span_thin: narrower than 1/REC_SPAN_THIN_DIV of the window's
 * Vp-p, or than SCOPE_MEASURE_MIN_PP counts, the converter's noise). */

/* The most points one envelope has: a peak record's (the core's record in
 * (min, max) pairs); a roll window's SCOPE_ROLL_POINTS are fewer. */
#define SCOPE_ENV_POINTS_MAX  (FPGA_CORE_DEPTH / REC_PEAK_WORDS_PER_POINT)
_Static_assert(SCOPE_ROLL_POINTS <= SCOPE_ENV_POINTS_MAX, "a roll window fits the envelope's scratch");

/* The display task's scratch for the midpoints of the envelope it measures
 * (roll points, a peak record's points), one channel at a time: in .bss,
 * not on the display task's stack. No other task may use it. */
extern uint8_t scope_env_mid_scratch[SCOPE_ENV_POINTS_MAX];

/* The analysis of an envelope of n points (n <= SCOPE_ENV_POINTS_MAX), point
 * i spanning lows[i * stride] .. highs[i * stride], oldest first: the
 * midpoints of the points that have a sample, oldest first, into mid[] (*n_mid
 * of them); scope_measure_record over them; then Vmax / Vmin / Vp-p from the
 * extremes (exact, not trimmed), Amp's top from the highs and its base from
 * the lows. *thin: the envelope is thin, so the cells measured on the
 * midpoints mean something (scope_env_params). False, all refused, when
 * fewer than 2 points have a sample. */
bool scope_env_analyse(const uint8_t *lows, const uint8_t *highs, uint8_t stride, uint16_t n,
                       uint8_t *mid, uint16_t *n_mid, scope_measure_t *m, bool *thin);

/* The 12 cells of an analysed envelope under ctx (scope_params_compute),
 * with Freq, Peri, Duty, Wid, Vrms and Avg refused ("--") unless thin. */
void scope_env_params(const scope_measure_t *m, bool thin, const scope_prm_ctx_t *ctx, scope_params_t *out);

/* Measure n roll points of one channel, oldest first (the columns
 * scope_roll_fifo_columns lays out): lows[i] and highs[i] are point i's
 * extremes. Display task only (scope_env_mid_scratch). `step` is the roll step (its period gives the sample rate),
 * `volts_per_count.vpc` <= 0 keeps counts, `zero` is the channel's 0 V record
 * code. Returns false, all refused, when there are fewer than 2 points, more
 * than SCOPE_ROLL_POINTS or the step is out of range. raw: the analysis the
 * cells came from (the midpoints', with the extremes in min/max, rob_*, pp*,
 * top and base). */
bool scope_roll_measure(const uint8_t *lows, const uint8_t *highs, uint16_t n,
                        uint8_t step, volts_per_count_t volts_per_count, rec_code_t zero,
                        scope_params_t *out, scope_measure_t *raw);

#endif
