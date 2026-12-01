/*
 * OpenScope 2C53T - one CAN edge measured from the CAN core's edge window (can_deep.h can_win_t)
 *
 * A window holds both converters at every clock (8 ns) around one edge of the frame. Per wire (and for the difference,
 * can_deep_dcode): the level before and after the edge, where it crosses 10 / 50 / 90 % of the way (to 1/256 sample, by
 * linear interpolation between the samples around each crossing; 50 % first, 10 % the last crossing before it, 90 %
 * the first after it), the overshoot past the level after, and when the
 * ringing settles within CAN_EDGE_SETTLE_PCT of the swing. Pure, host tested (tests/test_can_edge.c).
 *
 * Times are on converter A's clock: the converters are clocked in antiphase (fpga/bus rtl/adc_in.sv), and converter
 * B's sample k is taken CAN_EDGE_B_LAG_Q after A's sample k, so B's crossings are moved that much later; the
 * difference's sample k pairs A at k with B half a clock later, its crossings are taken at the middle of the two.
 */
#ifndef CAN_EDGE_H
#define CAN_EDGE_H

#include <stdbool.h>
#include <stdint.h>
#include "can_deep.h"

#define CAN_EDGE_Q            256   /* crossing times: 1/256 sample */
#define CAN_EDGE_PRE_N        8u    /* samples averaged for the level before: the window's first (the edge is seen ~8
                                       clocks after it shows, ~12 samples in at the reset's 40 after: can_pkg.sv) */
#define CAN_EDGE_POST_N       16u   /* ... for the level after: its last (the ringing settled) */
#define CAN_EDGE_MIN_SWING    6     /* codes: less is no edge on this wire (idle noise is +/- 2) */
#define CAN_EDGE_LO_PCT       10
#define CAN_EDGE_MID_PCT      50
#define CAN_EDGE_HI_PCT       90
#define CAN_EDGE_SETTLE_PCT   10    /* settled: within this much of the swing from the level after, for good */

/* Converter B samples half a clock (4 ns) after converter A at the same sample index: measured on unit #2
 * (2026-12-01) with CH1 alone routed to both converters (one CAN-L wire on A and B): B's 50 % crossings came 0.47
 * (rising) and 0.55 (falling) samples before A's, 64 edges each. */
#define CAN_EDGE_B_LAG_Q      (CAN_EDGE_Q / 2)
#define CAN_EDGE_WIRES        3u    /* converter A, converter B, the difference */
#define CAN_EDGE_DIFF         2u

typedef struct {
    bool    ok;                     /* a swing of CAN_EDGE_MIN_SWING codes or more */
    int32_t pre_q, post_q;          /* the levels before and after, codes x CAN_EDGE_Q */
    int32_t t10, t50, t90;          /* crossings, samples x CAN_EDGE_Q from the window's first sample (-1: none) */
    int32_t over_q;                 /* the overshoot past post, codes x CAN_EDGE_Q (0: none) */
    int32_t settle;                 /* the first sample after which it stays settled, x CAN_EDGE_Q (-1: never) */
} can_edge_wire_t;

typedef struct {
    can_edge_wire_t w[CAN_EDGE_WIRES];   /* [0] A, [1] B, [2] the difference (A - B) / 2 */
} can_edge_t;

void can_edge_measure(const can_win_t *win, can_edge_t *out);

/* Rise / fall time (10 to 90 %), and t50(b) - t50(a), in picoseconds (1 sample = one core clock); 0 when not known. */
int32_t can_edge_transition_ps(const can_edge_wire_t *w);
int32_t can_edge_skew_ps(const can_edge_wire_t *a, const can_edge_wire_t *b);
int32_t can_edge_q_ps(int32_t q);

#endif
