/* One roll point from our capture core's op 03 (fpga/core/rtl/cmd.sv).
 *
 * Reply: byte 0 = 80, byte 2 = converter A now, byte 4 = converter B now.
 * From core D8 on (CAP_RPEAK) bytes 5..8 are the lowest and the highest
 * sample of A and of B over every sample since the op 03 before
 * (fpga/core/rtl/live_peak.sv): each op 03 ends one interval and starts the
 * next, however many bytes it reads. An interval that lay wholly in a reset
 * (PLL not locked) has no sample and reads min > max (FF, 00).
 *
 * Converter A is CH1, B is CH2. Codes are raw here; the roll reader turns
 * them into record codes (scope_roll_record_code). Pure, host tested
 * (tests/test_scope_roll.c). */
#ifndef ROLL_LIVE_H
#define ROLL_LIVE_H

#include <stdbool.h>
#include <stdint.h>
#include "fpga_core_regs.h"

/* Frame lengths: a core without the extremes is read to byte 4, one with
 * them to byte 8, the last byte of op 03. */
#define ROLL_LIVE_LEN          (FPGA_CORE_LIVE_BYTE_B + 1u)
#define ROLL_LIVE_LEN_EXTREMES (FPGA_CORE_LIVE_I_MAX_B + 1u)

typedef struct {
    bool    sampled;   /* the interval held a sample: the point exists */
    uint8_t lo[2];     /* [0] converter A (CH1), [1] B (CH2); raw codes, lo <= hi */
    uint8_t hi[2];
} roll_live_t;

/* The point in reply r (ROLL_LIVE_LEN_EXTREMES bytes when extremes, else
 * ROLL_LIVE_LEN). extremes: the core has CAP_RPEAK. Without it the point is
 * the one sample of each converter, lo = hi. With it, an interval without a
 * sample on either converter (min > max) is no point at all: a reset stops
 * both converters' counts together, and there is nothing to draw for it. */
static inline roll_live_t roll_live_parse(const uint8_t *r, bool extremes)
{
    roll_live_t p;
    if (!extremes) {
        p.lo[0] = p.hi[0] = r[FPGA_CORE_LIVE_BYTE_A];
        p.lo[1] = p.hi[1] = r[FPGA_CORE_LIVE_BYTE_B];
        p.sampled = true;
        return p;
    }
    p.lo[0] = r[FPGA_CORE_LIVE_I_MIN_A];
    p.hi[0] = r[FPGA_CORE_LIVE_I_MAX_A];
    p.lo[1] = r[FPGA_CORE_LIVE_I_MIN_B];
    p.hi[1] = r[FPGA_CORE_LIVE_I_MAX_B];
    p.sampled = p.lo[0] <= p.hi[0] && p.lo[1] <= p.hi[1];
    return p;
}

/* What one op 03 frame is to the roll reader. A drawn point stands for one
 * roll step: the op 03 before it was sent one period earlier. */
typedef enum {
    ROLL_LIVE_REFUSED = 0,  /* the transfer failed: no point */
    ROLL_LIVE_OPENS,        /* it ended an interval of unknown length: no point, it opens the next step */
    ROLL_LIVE_EMPTY,        /* its step held no sample (a reset): no point */
    ROLL_LIVE_POINT,        /* a point: *p */
} roll_live_kind_t;

/* Take frame r (as roll_live_parse reads it). refused: the transfer failed.
 * *stepped: on entry, the op 03 before this one opened this one's step one
 * period earlier (the caller clears it whenever the pacing restarts: roll
 * entered or its step changed, a core loaded, STOP); on return, whether the
 * next frame's step is one period, which a refused frame leaves unknown.
 * Extremes of an interval that is not one step are not a point; one instant
 * is a point whenever it was read. */
static inline roll_live_kind_t roll_live_take(const uint8_t *r, bool extremes, bool refused,
                                              bool *stepped, roll_live_t *p)
{
    const bool was = *stepped;
    *stepped = !refused;
    if (refused) return ROLL_LIVE_REFUSED;
    if (extremes && !was) return ROLL_LIVE_OPENS;
    *p = roll_live_parse(r, extremes);
    return p->sampled ? ROLL_LIVE_POINT : ROLL_LIVE_EMPTY;
}

#endif /* ROLL_LIVE_H */
