/* Trigger edge in the FPGA: register 0x07 of OpenScope's capture core, and
 * the record header of ops 04/05.
 *
 * The core (fpga_bitstream_core.h) reads the register as
 *   bits 1:0  00 either edge, 10 rising only, 11 falling only
 *   bits 7:4  hysteresis in codes: the signal must first be that far on the
 *             other side of the level
 * and then hands over only records of the edge the UI asks for. Before, it
 * fired on both and the MCU's edge filter threw the wrong-way records away:
 * more than half of them, and the badge flickered between Trig'd and Wait.
 * The firmware once filtered records by their edge itself, for the factory
 * design; that filter had to guess the record's start from the samples and
 * threw good records away (unit #2: 84 of 84 of a decaying pulse). Gone.
 *
 * Pure functions, host tested (tests/test_trig_edge_reg.c). */
#ifndef TRIG_EDGE_REG_H
#define TRIG_EDGE_REG_H

#include <stdbool.h>
#include <stdint.h>
#include "fpga_core_regs.h"   /* generated from the capture core's package */

#define TRIG_EDGE_REG_HYST   8u      /* codes; unit #2: 0 wrong-way records at 8, 5 % at 4 */

/* Did this firmware put the design into the FPGA itself, and did it start?
 *   sent_by_us  this boot's firmware sent the upload (a design that was
 *               already running and stayed is unknown)
 *   done        the FPGA reported DONE after that upload
 * Only then is the design asked who it is (core_ident.h). */
static inline bool trig_edge_reg_loaded_by_us(bool sent_by_us, bool done)
{
    return sent_by_us && done;
}

/* The value register 0x07 must hold for the edge the UI asks for. */
static inline uint8_t trig_edge_reg_code(bool falling)
{
    return (uint8_t)((TRIG_EDGE_REG_HYST << FPGA_CORE_EDGE_HYS_SHIFT) |
                     (falling ? FPGA_CORE_EDGE_FALLING : FPGA_CORE_EDGE_RISING));
}

/* Where a held record's oldest sample is: reply bytes 1-2 of op 04 / op 05,
 *   byte 1 = 0 K 00 F V s9 s8,  byte 2 = s7..s0
 * V = 1 only when the frame reads a held record; the pointer s is then that
 * record's write pointer (a trigger, if any, is at (s + n - P) mod n: n the
 * core's record length, FPGA_CORE_DEPTH, and P its trigger position,
 * dsp/acq_tpos.h).
 * F: see trig_hdr_forced; K: see trig_hdr_peak (from core D9 on the mask
 * leaves bit 6 out, so a peak record gives its seam too: what it holds is
 * decided by trig_hdr_pair, never here). Returns 0..1023, or -1 when no
 * record is held. */
static inline int trig_seam_from_hdr(uint8_t b1, uint8_t b2)
{
    if ((b1 & FPGA_CORE_SEAM_B1_MASK) != FPGA_CORE_SEAM_VALID) return -1;         /* V set, nothing else above the pointer */
    return (int)(((unsigned)(b1 & FPGA_CORE_SEAM_HI_MASK) << 8) | (unsigned)b2);
}

/* The record with that seam was held on request (op 09), not by a trigger:
 * it has no crossing at seam + T. Meaningful only when trig_seam_from_hdr()
 * gave a seam and the core has CAP_FORCE. */
static inline bool trig_hdr_forced(uint8_t b1)
{
    return (b1 & FPGA_CORE_SEAM_FORCED) != 0u;
}

/* The record with that seam is a peak-detect record (core D9, op 0B):
 * (min, max) word pairs, not samples (dsp/rec_geom.h). Meaningful only when
 * trig_seam_from_hdr() gave a seam. */
static inline bool trig_hdr_peak(uint8_t b1)
{
    return (b1 & FPGA_CORE_SEAM_PEAK) != 0u;
}

/* What a pair of reads (op 04, op 05) holds, from their two headers. */
typedef enum {
    TRIG_PAIR_NONE = 0,     /* no held record: the ring as it is (never shown as a record) */
    TRIG_PAIR_HELD,         /* a held record: seam, forced and peak below */
    TRIG_PAIR_REFUSED,      /* a held record whose headers contradict each other or the core's
                             * rules: neither kind can be trusted, it is dropped */
} trig_pair_t;

typedef struct {
    trig_pair_t what;
    int16_t     seam;       /* 0..n-1 when HELD */
    bool        forced;     /* held by op 09, not by a trigger */
    bool        peak;       /* (min, max) word pairs */
} trig_pair_info_t;

/* The pair's kind, from the headers of op 04 (a1, a2) and op 05 (b1, b2).
 * The op 05 header of a pair always carries the seam (fpga/core/rtl/cmd.sv):
 * it alone says whether the pair is a held record. The op 04 header may say
 * "no seam" (the record was held only after that frame began); when it does
 * give one, the two describe the same frozen record and must agree on the
 * seam, on F and on K. A peak record's seam is even (its min words are at
 * even addresses): an odd one is refused rather than read with its pairs
 * split. */
static inline trig_pair_info_t trig_hdr_pair(uint8_t a1, uint8_t a2, uint8_t b1, uint8_t b2)
{
    trig_pair_info_t r = { TRIG_PAIR_NONE, -1, false, false };
    const int sb = trig_seam_from_hdr(b1, b2);
    if (sb < 0) return r;
    r.what = TRIG_PAIR_HELD;
    r.seam = (int16_t)sb;
    r.forced = trig_hdr_forced(b1);
    r.peak = trig_hdr_peak(b1);
    const int sa = trig_seam_from_hdr(a1, a2);
    if (sa >= 0 && (sa != sb || trig_hdr_forced(a1) != r.forced || trig_hdr_peak(a1) != r.peak))
        r.what = TRIG_PAIR_REFUSED;
    if (r.peak && (sb % 2) != 0)
        r.what = TRIG_PAIR_REFUSED;
    return r;
}

#endif /* TRIG_EDGE_REG_H */
