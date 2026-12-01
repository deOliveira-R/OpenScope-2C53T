/* The CAN core's deep capture, read back: see can_deep.h. */
#include "can_deep.h"
#include "bus_level.h"

#define ST3_STATE_LOG_MASK  ((1u << (FPGA_CAN_ST3_STATE_WFORCED - FPGA_CAN_ST3_STATE_LOG)) - 1u)   /* the log state's bits:
                                                                    from FPGA_CAN_ST3_STATE_LOG up to wave forced's */
#define ST3_LOG_T_BYTES     (FPGA_CAN_ST3_I_WIN - FPGA_CAN_ST3_I_LOG_T)   /* the timestamp: up to the windows' byte */
#define ST3_WIN_SLOT_MASK   ((uint8_t)(FPGA_CAN_WIN_SLOTS - 1u))
#define WIN_SAMPLE_A_SH     8u      /* a sample word: {converter A, converter B} */
#define BYTE_MASK           0xFFu

can_deep_status_t can_deep_status_parse(const uint8_t *r)
{
    can_deep_status_t s;
    const uint8_t st = r[FPGA_CAN_ST3_I_STATE];
    s.wave_held   = ((st >> FPGA_CAN_ST3_STATE_WHELD) & 1u) != 0u;
    s.wave_forced = ((st >> FPGA_CAN_ST3_STATE_WFORCED) & 1u) != 0u;
    s.log_state   = (uint8_t)((st >> FPGA_CAN_ST3_STATE_LOG) & ST3_STATE_LOG_MASK);
    s.win_held    = ((st >> FPGA_CAN_ST3_STATE_WINHELD) & 1u) != 0u;
    s.log_wrapped = ((st >> FPGA_CAN_ST3_STATE_LOGWRAP) & 1u) != 0u;
    s.log_wp = (uint16_t)((((uint16_t)r[FPGA_CAN_ST3_I_LOG_WP] << 8) | r[FPGA_CAN_ST3_I_LOG_WP + 1u]) & (CAN_DEEP_MEM_WORDS - 1u));
    s.log_t = 0u;
    for (unsigned i = 0; i < ST3_LOG_T_BYTES; i++) s.log_t = (s.log_t << 8) | r[FPGA_CAN_ST3_I_LOG_T + i];
    s.win_full = ((r[FPGA_CAN_ST3_I_WIN] >> FPGA_CAN_ST3_WIN_FULL) & 1u) != 0u;
    s.win_slot = r[FPGA_CAN_ST3_I_WIN] & ST3_WIN_SLOT_MASK;
    return s;
}

bool can_deep_all_held(const can_deep_status_t *s, bool log_on, bool win_on)
{
    return s->wave_held && (!log_on || s->log_state == FPGA_CAN_LS_HELD) && (!win_on || s->win_held);
}

can_log_span_t can_deep_log_span(const can_deep_status_t *s)
{
    can_log_span_t sp;
    if (s->log_wrapped) { sp.first = s->log_wp; sp.n = (uint16_t)CAN_DEEP_MEM_WORDS; }
    else                { sp.first = 0u;        sp.n = s->log_wp; }
    return sp;
}

void can_deep_log_entries(const uint16_t *words, uint16_t n, uint32_t newest_t, can_log_entry_t *out)
{
    uint32_t t = newest_t;
    for (int i = (int)n - 1; i >= 0; i--) {
        out[i].t = t;
        out[i].a = ((words[i] >> FPGA_CAN_LOG_LINE_A) & 1u) != 0u;
        out[i].b = ((words[i] >> FPGA_CAN_LOG_LINE_B) & 1u) != 0u;
        t -= words[i] & CAN_DEEP_DT_MASK;            /* the entry before is this one's DT earlier */
    }
}

uint8_t can_deep_win_count(const can_deep_status_t *s, bool wrap)
{
    if (!s->win_full) return s->win_slot;
    return wrap ? (uint8_t)(FPGA_CAN_WIN_SLOTS - 1u) : (uint8_t)FPGA_CAN_WIN_SLOTS;
}

uint8_t can_deep_win_slot(const can_deep_status_t *s, bool wrap, uint8_t i)
{
    if (s->win_full && wrap) return (uint8_t)((s->win_slot + 1u + i) & ST3_WIN_SLOT_MASK);   /* oldest after slot */
    return i;
}

void can_deep_win_parse(const uint16_t *words, uint8_t slot, can_win_t *out)
{
    out->slot = slot;
    out->t_edge = ((uint32_t)words[FPGA_CAN_WIN_LD + FPGA_CAN_WIN_I_THI] << 16) | words[FPGA_CAN_WIN_LD + FPGA_CAN_WIN_I_TLO];
    const uint16_t e = words[FPGA_CAN_WIN_LD + FPGA_CAN_WIN_I_EDGE];
    out->edge = (uint8_t)(e >> FPGA_CAN_WIN_EDGE_NUM);
    const unsigned seam = e & CAN_DEEP_SEAM_MASK;
    for (unsigned k = 0; k < FPGA_CAN_WIN_LD; k++) {
        const uint16_t w = words[(seam + k) % FPGA_CAN_WIN_LD];
        out->code[0][k] = (uint8_t)(w >> WIN_SAMPLE_A_SH);
        out->code[1][k] = (uint8_t)(w & BYTE_MASK);
    }
}

uint32_t can_deep_win_sample_t(const can_win_t *w, uint8_t post, uint8_t k)
{
    return w->t_edge - (uint32_t)(FPGA_CAN_WIN_LD - 1u - post - k);
}

uint8_t can_deep_dcode(uint8_t a, uint8_t b)
{
    const int d = (int)a - (int)b;
    const int half = d >= 0 ? d / 2 : -((-d + 1) / 2);   /* rounded down, as the core's arithmetic shift */
    return (uint8_t)((int)FPGA_CAN_DIFF_MID + half);
}

bool can_deep_diff_thresholds(const can_diff_levels_t *lv, uint8_t *dth_lo, uint8_t *dth_hi)
{
    const uint8_t rec = can_deep_dcode(lv->rec_a, lv->rec_b), dom = can_deep_dcode(lv->dom_a, lv->dom_b);
    const unsigned swing = rec > dom ? (unsigned)(rec - dom) : (unsigned)(dom - rec);
    if (swing < BUS_LEVEL_MIN_SWING) return false;
    bus_level_thresholds(rec, dom, dth_lo, dth_hi);
    return true;
}
