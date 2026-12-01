/* One CAN edge measured from an edge window (dsp/can_edge.c). */
#include <stdio.h>
#include <string.h>
#include "can_edge.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("  FAIL (line %d): %s\n", __LINE__, #c); fails++; } } while (0)

/* unit #2, CAN core C1, 500 kbit/s: a frame's SOF edge (edge 0, post 40), CAN-L on A, CAN-H on B, as `bus deep raw`
 * printed it */
static const uint8_t unit_a[FPGA_CAN_WIN_LD] = { 185, 183, 187, 185, 184, 183, 181, 177, 165, 161, 151, 148, 143, 147, 146, 155, 157, 162, 154, 157, 155, 154, 148, 153, 149, 151, 151, 153, 152, 153, 153, 153, 152, 151, 152, 151, 152, 151, 153, 151, 153, 151, 153, 152, 152, 151, 152, 151, 152, 152, 153, 151, 153, 152, 152, 152, 152, 151, 152, 151, 152 };
static const uint8_t unit_b[FPGA_CAN_WIN_LD] = { 184, 185, 188, 183, 185, 182, 187, 184, 181, 173, 172, 169, 173, 175, 183, 188, 194, 198, 201, 197, 196, 196, 194, 194, 196, 199, 198, 200, 201, 201, 200, 201, 200, 200, 200, 200, 200, 201, 201, 202, 202, 202, 200, 200, 200, 201, 200, 201, 201, 201, 200, 201, 201, 201, 200, 201, 200, 200, 201, 201, 201 };

static void test_ramp(void)
{
    can_win_t w;
    memset(&w, 0, sizeof w);
    for (unsigned k = 0; k < FPGA_CAN_WIN_LD; k++) {     /* A: 100 until 10, a straight ramp to 200 at 20; B flat */
        w.code[0][k] = (uint8_t)(k <= 10u ? 100u : k >= 20u ? 200u : 100u + (k - 10u) * 10u);
        w.code[1][k] = 150u;
    }
    can_edge_t e;
    can_edge_measure(&w, &e);
    CHECK(e.w[0].ok && !e.w[1].ok);
    CHECK(e.w[0].pre_q == 100 * CAN_EDGE_Q && e.w[0].post_q == 200 * CAN_EDGE_Q);
    CHECK(e.w[0].t10 == 11 * CAN_EDGE_Q && e.w[0].t50 == 15 * CAN_EDGE_Q && e.w[0].t90 == 19 * CAN_EDGE_Q);
    CHECK(can_edge_transition_ps(&e.w[0]) == 64000);      /* 8 samples of 8 ns */
    CHECK(e.w[0].over_q == 0 && e.w[0].settle == 19 * CAN_EDGE_Q);   /* 190 is within 10 % of 200: settled from 19 */
    CHECK(can_edge_transition_ps(&e.w[1]) == 0 && can_edge_skew_ps(&e.w[0], &e.w[1]) == 0);
    CHECK(e.w[CAN_EDGE_DIFF].ok);                          /* (A - B) / 2 swings 50 codes */
    /* falling, with an overshoot of 10 codes past the level after */
    for (unsigned k = 0; k < FPGA_CAN_WIN_LD; k++) w.code[0][k] = (uint8_t)(k < 10u ? 200u : k == 10u ? 140u : 150u);
    can_edge_measure(&w, &e);
    CHECK(e.w[0].ok && e.w[0].t50 > 9 * CAN_EDGE_Q && e.w[0].t50 < 10 * CAN_EDGE_Q);
    CHECK(e.w[0].over_q == 10 * CAN_EDGE_Q);
}

/* One edge reaching both converters at once: B samples half a clock after A (can_edge.h), so its codes are the ramp
 * half a sample further on; on A's clock both cross together: no skew. */
static void test_converter_lag(void)
{
    can_win_t w;
    memset(&w, 0, sizeof w);
    for (unsigned k = 0; k < FPGA_CAN_WIN_LD; k++) {     /* 100 until 10, up 10 codes a sample to 200 at 20 */
        w.code[0][k] = (uint8_t)(k <= 10u ? 100u : k >= 20u ? 200u : 100u + (k - 10u) * 10u);
        w.code[1][k] = (uint8_t)(k < 10u ? 100u : k >= 20u ? 200u : 105u + (k - 10u) * 10u);   /* at k + 1/2 */
    }
    can_edge_t e;
    can_edge_measure(&w, &e);
    CHECK(e.w[0].ok && e.w[1].ok);
    CHECK(e.w[0].t50 == 15 * CAN_EDGE_Q && e.w[1].t50 == 15 * CAN_EDGE_Q);
    CHECK(can_edge_skew_ps(&e.w[0], &e.w[1]) == 0);
}

static void test_unit_sof(void)
{
    can_win_t w;
    memset(&w, 0, sizeof w);
    memcpy(w.code[0], unit_a, sizeof unit_a);
    memcpy(w.code[1], unit_b, sizeof unit_b);
    can_edge_t e;
    can_edge_measure(&w, &e);
    /* CAN-L falls ~31 codes, CAN-H rises ~16, the difference falls (CAN-H on B) */
    CHECK(e.w[0].ok && e.w[0].post_q < e.w[0].pre_q && e.w[1].ok && e.w[1].post_q > e.w[1].pre_q);
    CHECK(e.w[CAN_EDGE_DIFF].ok && e.w[CAN_EDGE_DIFF].post_q < e.w[CAN_EDGE_DIFF].pre_q);
    /* CAN-L crosses its middle between samples 7 and 9; CAN-H rises later (it first dips): ~60 ns of skew */
    CHECK(e.w[0].t50 > 7 * CAN_EDGE_Q && e.w[0].t50 < 9 * CAN_EDGE_Q);
    const int32_t skew = can_edge_skew_ps(&e.w[0], &e.w[1]);
    CHECK(skew > 40000 && skew < 90000);
    CHECK(can_edge_transition_ps(&e.w[0]) > 0 && can_edge_transition_ps(&e.w[0]) < 60000);
    CHECK(e.w[0].over_q > 5 * CAN_EDGE_Q);                /* CAN-L's undershoot to 143 under ~152 */
    /* CAN-H dips ~15 codes before it rises: its rise is measured from the 50 % crossing outwards, not from the noise
     * at its level before (samples 14 .. 18: ~3 samples) */
    CHECK(can_edge_transition_ps(&e.w[1]) > 8000 && can_edge_transition_ps(&e.w[1]) < 40000);
    printf("  unit SOF: L fall %ld ps, H rise %ld ps, skew %ld ps, L over %ld/256\n",
           (long)can_edge_transition_ps(&e.w[0]), (long)can_edge_transition_ps(&e.w[1]), (long)skew, (long)e.w[0].over_q);
}

int main(void)
{
    test_ramp();
    test_converter_lag();
    test_unit_sof();
    if (fails) { printf("test_can_edge: %d failed\n", fails); return 1; }
    printf("test_can_edge: all passed\n");
    return 0;
}
