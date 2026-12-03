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
 *    (SCOPE_ROLL_THIN_DIV): when most points are wide the signal changes
 *    faster than a point, its period and its average are not in the points,
 *    and those cells read "--" (item 1 proposal E.3). With lo = hi every
 *    point is thin and the midpoints are the samples: the numbers are those
 *    of one instant per point, as before the extremes.
 */
#ifndef SCOPE_ROLL_MEAS_H
#define SCOPE_ROLL_MEAS_H

#include "scope_roll.h"
#include "scope_measure.h"

/* The envelope is thin when more than half its points (so the median one)
 * span less than 1/SCOPE_ROLL_THIN_DIV of the window's Vp-p, or less than
 * SCOPE_MEASURE_MIN_PP counts (converter noise: under it a swing is not a
 * signal, scope_measure.h). 8 is item 1 proposal E.3's rule: a midpoint is
 * then within 1/16 of the swing of every sample of its step, so the
 * half-way crossings found on the midpoints are the signal's own, and a
 * point's midpoint stands for its step's average to the same 1/16. */
#define SCOPE_ROLL_THIN_DIV 8u

/* Measure n roll points of one channel, oldest first (the columns
 * scope_roll_fifo_columns lays out): lows[i] and highs[i] are point i's
 * extremes. `step` is the roll step (its period gives the sample rate),
 * `volts_per_count.vpc` <= 0 keeps counts, `zero` is the channel's 0 V record
 * code. Returns false, all refused, when there are fewer than 2 points, more
 * than SCOPE_ROLL_POINTS or the step is out of range. raw: the analysis the
 * cells came from (the midpoints', with the extremes in min/max, rob_*, pp*,
 * top and base). */
bool scope_roll_measure(const uint8_t *lows, const uint8_t *highs, uint16_t n,
                        uint8_t step, volts_per_count_t volts_per_count, rec_code_t zero,
                        scope_params_t *out, scope_measure_t *raw);

#endif
