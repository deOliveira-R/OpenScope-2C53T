/*
 * The acquisition mode: what op 0B asks of the capture core (core D9,
 * CAP_PEAK): normal records, or peak-detect records whose every point is the
 * lowest and the highest converter sample of one sample period
 * (dsp/rec_geom.h). Pure, host tested (tests/test_acq_tpos.c [6]).
 *
 * The setting (tb.acq, normal or peak; model_table.h) is the user's wish.
 * Peak is asked of the core only while
 *   - every view on screen draws the record against time (view_table.h,
 *     view_desc_t.peak: Y-T), and roll is off (roll draws its own lowest and
 *     highest sample of each step: op 03, dsp/roll_live.h);
 *   - no user that needs samples is on: the CAN readout, the self-calibration
 *     and the interleave calibration read the record's samples, and X-Y and
 *     the spectrum views are excluded by the view rule (the minimum of X and
 *     the minimum of Y are not one instant; a transform of (min, max) pairs
 *     is not a spectrum).
 * Each of those users still refuses a peak record by its geometry, should
 * one ever reach it (one captured before the switch is the published record
 * until the next one).
 *
 * What the core does with the bit depends on the timebase: two memory writes
 * per point need a divider of at least PEAK_MIN_DIV core clock cycles, and
 * not the 50 MS/s code (core_pkg.sv, tb_room). Elsewhere it keeps the bit
 * and stores normal records whose header says so. The firmware takes every
 * record's kind from its header (trig_hdr_pair); it predicts it only to
 * count the trigger position in the unit the next capture will use
 * (acq_mode_peak_next, dsp/acq_tpos.h).
 */
#ifndef ACQ_MODE_H
#define ACQ_MODE_H

#include <stdbool.h>
#include <stdint.h>
#include "fpga_core_regs.h"

/* The values of tb.acq, in the property's order (lbl_tb_acq). */
typedef enum { ACQ_MODE_NORMAL = 0, ACQ_MODE_PEAK, ACQ_MODE_COUNT } acq_mode_t;

/* What decides op 0B. */
typedef struct {
    bool setting_peak;      /* tb.acq is peak */
    bool view_takes_peak;   /* every view on screen draws the record against time, roll off */
    bool needs_samples;     /* a user of the record's samples is on (CAN readout, self-cal, interleave cal) */
} acq_mode_in_t;

/* The value op 0B should hold: FPGA_CORE_ACQ_PEAK or 0. */
static inline uint8_t acq_mode_reg(const acq_mode_in_t *in)
{
    return (in->setting_peak && in->view_takes_peak && !in->needs_samples) ? (uint8_t)FPGA_CORE_ACQ_PEAK : 0u;
}

/* Does the core store peak records at timebase code `code` (core_pkg.sv,
 * tb_room)? Codes above the table act as its last (the roll codes). */
static inline bool acq_mode_peak_fits(uint8_t code)
{
    static const uint32_t div[FPGA_CORE_TB_CODES] = FPGA_CORE_TB_DIVIDERS;
    const uint8_t c = (code < FPGA_CORE_TB_CODES) ? code : (uint8_t)(FPGA_CORE_TB_CODES - 1u);
    return div[c] >= FPGA_CORE_PEAK_MIN_DIV && code != FPGA_CORE_TB_50MS;
}

/* Will the next capture be a peak record: op 0B holds ACQ_PEAK (reg) and
 * the timebase code leaves room for one. */
static inline bool acq_mode_peak_next(uint8_t reg, uint8_t code)
{
    return (reg & FPGA_CORE_ACQ_PEAK) != 0u && acq_mode_peak_fits(code);
}

#endif /* ACQ_MODE_H */
