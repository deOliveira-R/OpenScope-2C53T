/*
 * The trigger position P (acq_tpos.h).
 */
#include "acq_tpos.h"

uint16_t acq_tpos_clamp(uint16_t req)
{
    if (req > FPGA_CORE_TPOS_MAX) return (uint16_t)FPGA_CORE_TPOS_MAX;
    if (req < FPGA_CORE_TPOS_MIN) return (uint16_t)FPGA_CORE_TPOS_MIN;
    return req;
}

void acq_tpos_need_add(acq_tpos_need_t *need, uint16_t before, uint16_t after)
{
    if (before > need->before) need->before = before;
    if (after > need->after) need->after = after;
}

uint32_t acq_tpos_of_col(int col, int col_max)
{
    if (col_max <= 0) return ACQ_TPOS_RESET;
    if (col < 0) col = 0;
    if (col > col_max) col = col_max;
    const uint32_t pre = ((uint32_t)ACQ_TPOS_DEPTH * (uint32_t)col + (uint32_t)col_max / 2u) / (uint32_t)col_max;
    return ACQ_TPOS_DEPTH - pre;
}

uint16_t acq_tpos_want(int col, int col_max, const acq_tpos_need_t *need)
{
    uint32_t p = acq_tpos_of_col(col, col_max);
    if (p < need->after) p = need->after;
    if (p > ACQ_TPOS_DEPTH - need->before) p = ACQ_TPOS_DEPTH - need->before;
    return acq_tpos_clamp((uint16_t)p);
}

int16_t acq_tpos_rest_step(acq_tpos_rest_t *r, int16_t col, uint32_t now_ms, uint32_t rest_ms)
{
    if (!r->primed) {
        r->seen = r->rested = col;
        r->since_ms = now_ms;
        r->primed = true;
        return col;
    }
    if (col != r->seen) {
        r->seen = col;
        r->since_ms = now_ms;
    } else if (col != r->rested && now_ms - r->since_ms >= rest_ms) {   /* modular ticks */
        r->rested = col;
    }
    return r->rested;
}
