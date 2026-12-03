/*
 * The trigger position P: where the trigger crossing sits in the record.
 *
 * Our capture core (D7 on, CAP_TPOS) stores P samples from the crossing on,
 * the crossing included, and DEPTH - P before it (op 0A, fpga/core/rtl/cmd.sv);
 * in the time-ordered record the crossing is at index DEPTH - P
 * (rec_geom_held, dsp/rec_geom.h). Until op 0A, and always on a core without
 * it (a stored D6), P is the package's reset value, DEPTH / 2.
 *
 * P follows the trigger's place on the screen (property trig.x, columns
 * 0..300): the record is laid out like the screen, so a trigger drawn near
 * the right edge has most of the record before it and the record is held
 * soon after the event; trig.x 150 gives DEPTH / 2 exactly, the record every
 * core gave before D7. No setting of its own.
 *
 * Some users of a record need a number of samples on either side of the
 * crossing (the 301-column window, the 250 MS/s merge, the mask test, the
 * CAN readout); each names its span where it is defined, and the acquisition
 * task passes the spans of the users active now (acq_tpos_need_t). P is kept
 * inside what they need, so a record is never captured that one of them
 * would have to refuse.
 *
 * The acquisition task writes op 0A when the P wanted here differs from the
 * one in force (drivers/fpga_acq.c). Each write restarts the capture, so the
 * column it follows is the one trig.x has rested at (acq_tpos_rest_*), not
 * every step of a held key.
 *
 * Pure, host tested (tests/test_acq_tpos.c).
 */
#ifndef ACQ_TPOS_H
#define ACQ_TPOS_H

#include <stdbool.h>
#include <stdint.h>
#include "fpga_core_regs.h"

/* The record P is counted in. CORE: the core's memory depth. */
#define ACQ_TPOS_DEPTH   FPGA_CORE_DEPTH
/* P before any op 0A, and the only P of a core without CAP_TPOS. CORE. */
#define ACQ_TPOS_RESET   FPGA_CORE_RST_TPOS

/* What the core does with a request (core_pkg.sv, tpos_clamp): a value
 * outside TPOS_MIN..TPOS_MAX becomes the nearer end, compared on all 16 bits
 * of the request, never wrapped. E0 reads back this value, so the firmware's
 * copy of P is always the clamped one. */
uint16_t acq_tpos_clamp(uint16_t req);

/* Samples a user of the record needs before the crossing (indices below it)
 * and from the crossing on (the crossing included: the same count as P). */
typedef struct {
    uint16_t before;
    uint16_t after;
} acq_tpos_need_t;

/* Widen *need to cover another user's span (the larger of each side). */
void acq_tpos_need_add(acq_tpos_need_t *need, uint16_t before, uint16_t after);

/* The record laid out like the screen: column col of 0..col_max (clamped)
 * has round(DEPTH * col / col_max) samples before it, so P = DEPTH minus
 * that, before any limit. */
uint32_t acq_tpos_of_col(int col, int col_max);

/* The P to ask for: acq_tpos_of_col, then kept inside what the users need
 * (at least need->after; at most DEPTH - need->before, which wins should the
 * two ever cross: the task asserts at build time that they do not), then
 * clamped as the core clamps. */
uint16_t acq_tpos_want(int col, int col_max, const acq_tpos_need_t *need);

/* The column P follows: trig.x once it has stopped changing for rest_ms
 * (dsp/acq_timing.h, ACQ_TPOS_REST_MS). Until then the column it rested at
 * before. The first column seen counts as rested. */
typedef struct {
    int16_t  seen;        /* the column last seen */
    int16_t  rested;      /* the column P follows */
    uint32_t since_ms;    /* when seen last changed */
    bool     primed;
} acq_tpos_rest_t;

int16_t acq_tpos_rest_step(acq_tpos_rest_t *r, int16_t col, uint32_t now_ms, uint32_t rest_ms);

#endif /* ACQ_TPOS_H */
