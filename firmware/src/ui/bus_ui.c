/*
 * OpenScope 2C53T - the Bus instrument's page, painted (display task). The screen is bus_screen.c; the values come
 * from their owners (dsp/bus_setup.h, drivers/fpga_bus.h, the CAN catalog dsp/can_catalog.h).
 *
 * CAN, the IDs: the decoder in one line, the match trigger in the next (the baseline's state instead while one is in
 * use: drivers/bus_data.h), then the catalog, one ID a row in the order the IDs came: frames, the period now
 * (can_cat_period_recent) and the spread of every gap (jitter), the newest data with the bits that have moved lit
 * (comparing: those beyond the baseline, a new ID lit, a rate change or a stop in the warning colour, the baseline's
 * IDs that have not come after the live ones); an ID with errors in the warning colour; the trigger's ID marked.
 * The signals: the database's (dsp/can_dbc.h) decode of each ID's newest data, a message's row and then its signals,
 * a value lit when its bits moved. Both lists page with LEFT / RIGHT. Other buses: the decoder, the counts and the
 * newest record.
 */
#include "bus_screen.h"
#include "model.h"
#include "theme.h"
#include "lcd.h"
#include "font.h"
#include "status_bar.h"      /* SB_H */
#include "bus_setup.h"
#include "fpga_bus.h"
#include "scope_frontend.h"  /* the range and position Bus holds each probe on */
#include "can_catalog.h"
#include "can_bits.h"
#include "uart_bits.h"
#include "lin_frame.h"
#include "spi_bits.h"
#include "i2c_bits.h"
#include "bus_units.h"
#include "can_edge.h"         /* the edges view: one edge measured */
#include "bus_trig_screen.h"
#include "softkey.h"         /* SOFTKEY_BAR_Y: the page ends above the bar */
#include "scope_cal.h"       /* volts of a code */
#include "scope_measure.h"
#include "scope_vpos.h"
#include "units.h"           /* ADC_REC_OFFSET */
#include "bus_data.h"        /* the baseline the IDs are compared with, the database their signals come from */

#include <stdio.h>
#include <string.h>

#define BUS_ROW_H             14u      /* font_small (12 px) and a 2 px gap */
#define BUS_TOP_Y      (SB_H + 2u)
#define BUS_ROWS       ((SOFTKEY_BAR_Y - BUS_TOP_Y) / BUS_ROW_H)     /* above the softkey bar */
#define BUS_LABEL_X            4u
#define BUS_VALUE_X           76u

/* the catalog's columns (font_small: hex digits ~7 px) */
#define COL_ID_X               4u      /* "18DAF110x" */
#define COL_FRAMES_L          70u      /* the frame count's cell starts here (the ID's ends: "18DAF110x") */
#define COL_TITLE_FRAMES_L    50u      /* ... the title "frames" is wider than the counts, "ID" narrower */
#define COL_FRAMES_R         102u      /* right edges */
#define COL_PERIOD_R         138u
#define COL_JITTER_R         166u
#define COL_DATA_X           172u      /* 8 bytes, COL_BYTE_W apart (two digits and a gap): the last ends by 316 */
#define COL_BYTE_W            18u
#define CAT_HEAD_ROWS          3u      /* decoder, trigger, column titles */
#define CAT_FOOT_ROWS          1u      /* counts (the keys: the softkey bar) */
#define CAT_LIST_ROWS        (BUS_ROWS - CAT_HEAD_ROWS - CAT_FOOT_ROWS)

#define CYCLES_PER_US   (FPGA_BUS_CLK_HZ / 1000000u)
#define NS_PER_S        1000000000ull
#define US_PER_MS       1000u
#define MS_SHOW_DECIMALS_BELOW  100000u   /* periods under 100 ms with 2 decimals, longer ones whole */

/* the signals' columns: the message's row (its ID, its name), then a row per signal (its name indented, its value) */
#define SIG_MSG_NAME_X        74u      /* after the ID's "18DAF110x" */
#define SIG_NAME_X            14u
#define SIG_VALUE_X          170u      /* names of up to CAN_DBC_NAME_MAX letters are cut here */

_Static_assert(COL_DATA_X + FPGA_BUS_CAN_DATA_MAX * COL_BYTE_W <= LCD_WIDTH + 2u, "the data columns fit");

static const char *family_name(bus_proto_t p)
{
    switch (p) {
    case BUS_PROTO_CAN:   return "CAN";
    case BUS_PROTO_UART:  return "UART";
    case BUS_PROTO_UART2: return "two UARTs";
    case BUS_PROTO_KLINE: return "K-line";
    case BUS_PROTO_SPI:   return "SPI";
    case BUS_PROTO_I2C:   return "I2C";
    case BUS_PROTO_LIN:   return "LIN";
    default:              return "?";
    }
}

/* the jitter's cell holds 4 characters: 2 decimals under 10 ms, 1 under 100 ms, whole above ("9.98", "10.4", "123") */
#define JIT_TWO_DECIMALS_BELOW_US   10000u
#define JIT_ONE_DECIMAL_BELOW_US   100000u
#define US_PER_HUNDREDTH_MS            10u
#define US_PER_TENTH_MS               100u
#define TENTHS_PER_UNIT                10u
static void jit_text(uint32_t cycles, char *out, size_t n)
{
    const uint32_t us = cycles / CYCLES_PER_US;
    if (us < JIT_TWO_DECIMALS_BELOW_US)
        snprintf(out, n, "%lu.%02lu", (unsigned long)(us / US_PER_MS), (unsigned long)((us % US_PER_MS) / US_PER_HUNDREDTH_MS));
    else if (us < JIT_ONE_DECIMAL_BELOW_US) {
        const uint32_t tenths = (us + US_PER_TENTH_MS / 2u) / US_PER_TENTH_MS;   /* rounded to 0.1 ms */
        snprintf(out, n, "%lu.%lu", (unsigned long)(tenths / TENTHS_PER_UNIT), (unsigned long)(tenths % TENTHS_PER_UNIT));
    } else snprintf(out, n, "%lu", (unsigned long)((us + US_PER_MS / 2u) / US_PER_MS));
}

/* cycles as milliseconds: "12.34" under MS_SHOW_DECIMALS_BELOW us, else whole */
static void ms_text(uint32_t cycles, char *out, size_t n)
{
    const uint32_t us = cycles / CYCLES_PER_US;
    if (us < MS_SHOW_DECIMALS_BELOW) snprintf(out, n, "%lu.%02lu", (unsigned long)(us / US_PER_MS),
                                              (unsigned long)((us % US_PER_MS) / 10u));
    else                             snprintf(out, n, "%lu", (unsigned long)(us / US_PER_MS));
}

#define KL_PAY_HIGH_SH   8u       /* REC_KL_WAKE's payload word: {high time or address, low time} (bus_pkg) */
#define KL_PAY_BYTE_MASK 0xFFu

/* wake ticks (2^KL_TICK_SH core clocks, 1.049 ms) in whole milliseconds, rounded: the tick is the resolution */
static unsigned long kl_ms(uint32_t ticks)
{
    return (unsigned long)(((ticks << FPGA_BUS_KL_TICK_SH) / CYCLES_PER_US + US_PER_MS / 2u) / US_PER_MS);
}

/* A K-line wake-up record in words: the fast init's two times, the 5-baud init's address and bit time, or a plain
 * wake-up low (20 ms or more that is neither) with the high time before it. */
static void kl_wake_text(const bus_rec_t *r, char *out, size_t n)
{
    const uint16_t p = r->npay ? r->pay[0] : 0u;
    const uint32_t hi = (p >> KL_PAY_HIGH_SH) & KL_PAY_BYTE_MASK, lo = p & KL_PAY_BYTE_MASK;
    const unsigned long a = kl_ms(lo), b = kl_ms(hi);
    if ((r->flags >> FPGA_BUS_F_KL_5BAUD) & 1u) {
        snprintf(out, n, "5-baud init: address %02lX, bits %lu ms%s", (unsigned long)hi, a,
                 ((r->flags >> FPGA_BUS_F_KL_ADDR_FE) & 1u) ? ", stop bit low" : "");
        return;
    }
    if ((r->flags >> FPGA_BUS_F_KL_FAST) & 1u) snprintf(out, n, "fast init: low %lu ms, high %lu ms", a, b);
    else                                       snprintf(out, n, "wake-up: low %lu ms (high %lu ms before it)", a, b);
}

/* The newest record in words (not CAN: the CAN page shows the catalog): a UART byte, a K-line wake-up, else the raw
 * words. */
static void record_text(const bus_rec_t *r, char *out, size_t n)
{
    int k;
    can_frame_t f;
    if (can_frame_from_rec(r, &f)) {
        char key[12];
        can_key_text(f.key, key, sizeof key);
        k = snprintf(out, n, "CAN %s [%u]%s", key, f.dlc, f.rtr ? " RTR" : "");
        for (unsigned i = 0; i < f.ndata && k > 0 && (size_t)k < n; i++)
            k += snprintf(out + k, n - (size_t)k, f.last_unsure && i + 1u == f.ndata ? " %02X?" : " %02X", f.data[i]);
        return;
    }
    if ((r->type == FPGA_BUS_REC_UART_A || r->type == FPGA_BUS_REC_UART_B) && r->npay >= 1u) {
        snprintf(out, n, "UART %c %02X flags %02X", r->type == FPGA_BUS_REC_UART_A ? 'A' : 'B', r->pay[0] & 0xFFu, r->flags);
        return;
    }
    if (r->type == FPGA_BUS_REC_KL_WAKE) { kl_wake_text(r, out, n); return; }
    k = snprintf(out, n, "type %u flags %02X", r->type, r->flags);
    for (unsigned i = 0; i < r->npay && k > 0 && (size_t)k < n; i++) k += snprintf(out + k, n - (size_t)k, " %04X", r->pay[i]);
}

static uint16_t row_y(unsigned i) { return (uint16_t)(BUS_TOP_Y + i * BUS_ROW_H); }

/* Text into row i from x to x + w, over what was there (font_draw_string_box: nothing blanked first, so a row that
 * changes at every repaint does not flash); the row's margin left of x and its gap under the font in bg. */
static void row_box_al(unsigned i, uint16_t x, uint16_t w, const char *text, uint16_t fg, uint16_t bg, uint8_t align)
{
    const uint16_t y = row_y(i);
    font_draw_string_box(x, y, w, text, fg, bg, &font_small, align);
    lcd_fill_rect(x, (uint16_t)(y + font_small.height), w, (uint16_t)(BUS_ROW_H - font_small.height), bg);
}

static void row_box(unsigned i, uint16_t x, uint16_t w, const char *text, uint16_t fg, uint16_t bg)
{
    row_box_al(i, x, w, text, fg, bg, FONT_ALIGN_LEFT);
}

static void row_text(unsigned i, const char *text, uint16_t fg, uint16_t bg)
{
    lcd_fill_rect(0, row_y(i), BUS_LABEL_X, BUS_ROW_H, bg);
    row_box(i, BUS_LABEL_X, LCD_WIDTH - BUS_LABEL_X, text, fg, bg);
}

static void row(unsigned i, const char *label, const char *value, const theme_t *th)
{
    lcd_fill_rect(0, row_y(i), BUS_LABEL_X, BUS_ROW_H, th->background);
    row_box(i, BUS_LABEL_X, BUS_VALUE_X - BUS_LABEL_X, label, th->text_secondary, th->background);
    row_box(i, BUS_VALUE_X, LCD_WIDTH - BUS_VALUE_X, value, th->text_primary, th->background);
}

static void line(unsigned i, const char *text, uint16_t fg, const theme_t *th)
{
    row_text(i, text, fg, th->background);
}

static uint32_t errs_of(const can_cat_entry_t *e)
{
    uint32_t n = 0;
    for (unsigned k = 0; k < CAN_ERR_KINDS; k++) n += e->err[k];
    return n;
}

/* A catalog row in its columns, each a box painted over what was there (no blanking: the rows change at every
 * repaint while IDs come). ID | frames | ms | +- | data bytes, the moved ones lit. */
static void cat_cells(unsigned i, uint16_t frames_l, const char *id, const char *frames, const char *per,
                      const char *jit, uint16_t id_fg, uint16_t fg, uint16_t fg2, uint16_t bg)
{
    lcd_fill_rect(0, row_y(i), COL_ID_X, BUS_ROW_H, bg);
    row_box_al(i, COL_ID_X, (uint16_t)(frames_l - COL_ID_X), id, id_fg, bg, FONT_ALIGN_LEFT);
    row_box_al(i, frames_l, (uint16_t)(COL_FRAMES_R - frames_l), frames, fg, bg, FONT_ALIGN_RIGHT);
    row_box_al(i, COL_FRAMES_R, COL_PERIOD_R - COL_FRAMES_R, per, fg, bg, FONT_ALIGN_RIGHT);
    row_box_al(i, COL_PERIOD_R, COL_JITTER_R - COL_PERIOD_R, jit, fg2, bg, FONT_ALIGN_RIGHT);
    row_box_al(i, COL_JITTER_R, COL_DATA_X - COL_JITTER_R, "", fg, bg, FONT_ALIGN_LEFT);
}

/* The baseline as the lists show it: comparing, the baseline (NULL otherwise) and the bus time now. */
typedef struct {
    bus_base_state_t st;
    const can_base_t *b;
    int64_t now;
} base_look_t;

static void base_look(base_look_t *v)
{
    bus_data_base_state(&v->st);
    v->b = v->st.mode == BUS_BASE_COMPARE ? bus_data_base() : NULL;
    if (!fpga_bus_now(&v->now)) v->now = v->st.since;
}

/* The bits of an ID to light: comparing, those that moved beyond the baseline; otherwise those that have moved at all
 * (learning: the noisy bits being learned). */
static void lit_bits(const can_cat_entry_t *e, const base_look_t *bl, can_base_cmp_t *cmp, uint8_t lit[FPGA_BUS_CAN_DATA_MAX])
{
    memset(cmp, 0, sizeof *cmp);
    if (bl->b) { can_base_compare(bl->b, e, bl->now, cmp); memcpy(lit, cmp->moved, FPGA_BUS_CAN_DATA_MAX); }
    else       memcpy(lit, e->changed, FPGA_BUS_CAN_DATA_MAX);
}

static void cat_row(unsigned i, const can_cat_entry_t *e, bool selected, const base_look_t *bl, const theme_t *th)
{
    const uint16_t bg = selected ? th->menu_selected_bg : th->background;
    char id[16], fr[16], per[16] = "", jit[16] = "", t[8];
    can_base_cmp_t cmp;
    uint8_t lit[FPGA_BUS_CAN_DATA_MAX];
    lit_bits(e, bl, &cmp, lit);
    can_key_text(e->key, id, sizeof id);
    snprintf(fr, sizeof fr, "%lu", (unsigned long)e->frames);
    if (e->periods) { ms_text(can_cat_period_recent(e), per, sizeof per); jit_text(can_cat_jitter(e), jit, sizeof jit); }
    if (cmp.flags & CAN_BASE_STOPPED) snprintf(jit, sizeof jit, "stop");
    /* the ID: errors in the warning colour, a new one lit; the period: a rate change or a stop in the warning colour */
    const uint16_t id_fg = errs_of(e) ? th->warning : (cmp.flags & CAN_BASE_NEW) ? th->highlight : th->text_primary;
    const bool timing = (cmp.flags & (CAN_BASE_RATE | CAN_BASE_STOPPED)) != 0u;
    lcd_fill_rect(0, row_y(i), COL_ID_X, BUS_ROW_H, bg);
    row_box_al(i, COL_ID_X, (uint16_t)(COL_FRAMES_L - COL_ID_X), id, id_fg, bg, FONT_ALIGN_LEFT);
    row_box_al(i, COL_FRAMES_L, (uint16_t)(COL_FRAMES_R - COL_FRAMES_L), fr,
               (cmp.flags & CAN_BASE_DLC) ? th->warning : th->text_primary, bg, FONT_ALIGN_RIGHT);
    row_box_al(i, COL_FRAMES_R, COL_PERIOD_R - COL_FRAMES_R, per, timing ? th->warning : th->text_primary, bg, FONT_ALIGN_RIGHT);
    row_box_al(i, COL_PERIOD_R, COL_JITTER_R - COL_PERIOD_R, jit, timing ? th->warning : th->text_secondary, bg, FONT_ALIGN_RIGHT);
    row_box_al(i, COL_JITTER_R, COL_DATA_X - COL_JITTER_R, "", th->text_primary, bg, FONT_ALIGN_LEFT);
    if (!e->has_data) {
        row_box_al(i, COL_DATA_X, LCD_WIDTH - COL_DATA_X, e->rtr ? "remote" : "-", th->text_secondary, bg, FONT_ALIGN_LEFT);
        return;
    }
    for (unsigned b = 0; b < FPGA_BUS_CAN_DATA_MAX; b++) {   /* every byte's cell, the ones past the data blank */
        if (b < e->ndata) snprintf(t, sizeof t, "%02X", e->data[b]); else t[0] = '\0';
        row_box_al(i, (uint16_t)(COL_DATA_X + b * COL_BYTE_W), COL_BYTE_W, t,
                   b < e->ndata && lit[b] ? th->highlight : th->text_primary, bg, FONT_ALIGN_LEFT);
    }
    const uint16_t end = (uint16_t)(COL_DATA_X + FPGA_BUS_CAN_DATA_MAX * COL_BYTE_W);
    if (end < LCD_WIDTH) row_box_al(i, end, LCD_WIDTH - end, "", th->text_primary, bg, FONT_ALIGN_LEFT);
}

/* A baseline ID the live bus has not sent since comparing began: its baseline period and data, dimmed, "gone". */
static void gone_row(unsigned i, const can_base_entry_t *be, const theme_t *th)
{
    char id[16], per[16] = "", t[8];
    can_key_text(be->key, id, sizeof id);
    if (be->periods) ms_text(be->period, per, sizeof per);
    cat_cells(i, COL_FRAMES_L, id, "gone", per, "", th->warning, th->warning, th->text_secondary, th->background);
    for (unsigned b = 0; b < FPGA_BUS_CAN_DATA_MAX; b++) {
        if (be->has_data && b < be->ndata) snprintf(t, sizeof t, "%02X", be->data[b]); else t[0] = '\0';
        row_box_al(i, (uint16_t)(COL_DATA_X + b * COL_BYTE_W), COL_BYTE_W, t, th->text_secondary, th->background, FONT_ALIGN_LEFT);
    }
    const uint16_t end = (uint16_t)(COL_DATA_X + FPGA_BUS_CAN_DATA_MAX * COL_BYTE_W);
    if (end < LCD_WIDTH) row_box_al(i, end, LCD_WIDTH - end, "", th->text_primary, th->background, FONT_ALIGN_LEFT);
}

/* Where a list (the IDs, the signals) starts on the screen: the display task's, moved a page for each one the keys
 * asked for since the last paint (bus_screen_list_pages), and onto the trigger's row when the trigger changed, by
 * whatever set it (UP / DOWN, the trigger's page, the shell); kept inside the list. A list painted after the other
 * starts at its top. */
typedef struct { uint32_t top; int32_t pages; uint32_t trig; uint8_t view; } list_pos_t;
static list_pos_t list_pos = { 0u, 0, 0u, BUS_VIEW_COUNT };

#define TRIG_OFF_KEY  UINT32_MAX     /* the trigger's identity while it is off: no key has it */

static uint32_t list_place(uint8_t view, uint32_t total, int sel, uint32_t trig, unsigned rows)
{
    list_pos_t *const p = &list_pos;
    const int32_t pages = bus_screen_list_pages();
    int64_t top = p->view == view ? (int64_t)p->top + (int64_t)(pages - p->pages) * (int64_t)rows : 0;
    if (p->view == view && trig != p->trig && sel >= 0 && (sel < top || sel >= top + (int64_t)rows)) top = sel;
    const int64_t last = total > rows ? (int64_t)(total - rows) : 0;
    if (top > last) top = last;
    if (top < 0) top = 0;
    *p = (list_pos_t){ (uint32_t)top, pages, trig, view };
    return (uint32_t)top;
}

static uint32_t trig_key(const bus_setup_t *s) { return s->match ? s->mid : TRIG_OFF_KEY; }

/* the catalog's rows, then, comparing, the baseline's IDs that have not come (an ID that came and then stopped keeps
 * its own row, its period lit): one list, LEFT / RIGHT a page, the trigger's ID brought into view when it steps */
static void catalog_rows(unsigned first_row, const bus_setup_t *s, const can_cat_head_t *h, const base_look_t *bl,
                         const theme_t *th, uint32_t *total_out, uint32_t *top_out)
{
    static uint16_t gone[CAN_CATALOG_IDS];   /* display task only: off its stack */
    uint32_t ng = 0;
    if (bl->b) {
        const can_base_src_t src = bus_data_catalog_src();
        const uint32_t n = can_base_gone(bl->b, &src, bl->st.since, bl->now, gone, CAN_CATALOG_IDS);
        for (uint32_t g = 0; g < n && g < CAN_CATALOG_IDS; g++)
            if (fpga_bus_catalog_find(bl->b->e[gone[g]].key) < 0) gone[ng++] = gone[g];
    }
    const uint32_t total = h->n + ng;
    const int sel = s->match ? fpga_bus_catalog_find(s->mid) : -1;
    const uint32_t top = list_place(BUS_VIEW_IDS, total, sel, trig_key(s), CAT_LIST_ROWS);
    for (unsigned r = 0; r < CAT_LIST_ROWS; r++) {
        const uint32_t i = top + r;
        can_cat_entry_t e;
        if (i < h->n && fpga_bus_catalog_entry(i, &e)) cat_row(first_row + r, &e, (int)i == sel, bl, th);
        else if (i >= h->n && i - h->n < ng)       gone_row(first_row + r, &bl->b->e[gone[i - h->n]], th);
        else row_text(first_row + r, "", th->text_primary, th->background);
    }
    *total_out = total;
    *top_out = top;
}

/* The line under the decoder's while a baseline is in use: learning, for how long; comparing, what differs. False:
 * the baseline is off (the trigger's line stays). */
static bool base_line(const base_look_t *bl, char *v, size_t n, uint16_t *fg, const theme_t *th)
{
    if (bl->st.mode == BUS_BASE_LEARN) {
        snprintf(v, n, "Learning %lu s: leave the bus alone; Base again to compare", (unsigned long)(bl->st.mode_ms / BUS_MS_PER_S));
        *fg = th->highlight;
        return true;
    }
    if (bl->st.mode != BUS_BASE_COMPARE) return false;
    if (!bl->b) { snprintf(v, n, "Compare: no baseline in memory"); *fg = th->warning; return true; }
    const can_base_src_t src = bus_data_catalog_src();
    can_base_sum_t sum;
    can_base_summary(bl->b, &src, bl->st.since, bl->now, &sum);
    snprintf(v, n, "vs %lu IDs%s: new %lu  gone %lu  rate %lu  len %lu  bits %lu", (unsigned long)bl->b->h.n,
             bl->st.saved ? "" : " (NOT saved)", (unsigned long)sum.new_ids, (unsigned long)sum.gone,
             (unsigned long)sum.rate, (unsigned long)sum.dlc, (unsigned long)sum.moved);
    *fg = sum.new_ids || sum.gone || sum.rate || sum.dlc || sum.moved ? th->highlight : th->text_secondary;
    return true;
}

/* The trigger's line: its ID, how many matched, its errors */
static void trigger_line(const bus_setup_t *s, char *v, size_t n)
{
    char key[12], m[12];
    if (!s->match) { snprintf(v, n, "Trigger off   (UP/DOWN: step it through the IDs)"); return; }
    can_key_text(s->mid, key, sizeof key);
    prop_format(P(BUS_MERR), s->merr, m, sizeof m);
    const int sel = fpga_bus_catalog_find(s->mid);
    can_cat_entry_t e;
    if (sel >= 0 && fpga_bus_catalog_entry((uint32_t)sel, &e))
        snprintf(v, n, "Trigger %s %s: %lu of %lu matched; errors %lu/%lu/%lu/%lu", key, m,
                 (unsigned long)e.matched, (unsigned long)e.frames, (unsigned long)e.err[FPGA_BUS_F_CAN_STUFF],
                 (unsigned long)e.err[FPGA_BUS_F_CAN_CRC], (unsigned long)e.err[FPGA_BUS_F_CAN_FORM],
                 (unsigned long)e.err[FPGA_BUS_F_CAN_ACK]);
    else
        snprintf(v, n, "Trigger %s %s: not seen yet", key, m);
}

/* The second line: the baseline's while one is in use, else the trigger's */
static void second_line(unsigned i, const bus_setup_t *s, const base_look_t *bl, const theme_t *th)
{
    char v[112];
    uint16_t fg;
    if (!base_line(bl, v, sizeof v, &fg, th)) { trigger_line(s, v, sizeof v); fg = s->match ? th->trigger : th->text_secondary; }
    line(i, v, fg, th);
}

static void can_page(const bus_setup_t *s, const fpga_bus_stats_t *st, const char *decoder, const theme_t *th)
{
    char v[112];                               /* the decoder's text (64) and the counts */
    can_cat_head_t h;
    const bool have = fpga_bus_catalog_head(&h);
    base_look_t bl;
    base_look(&bl);
    unsigned i = 0;
    snprintf(v, sizeof v, "%s   IDs %lu   frames %lu", decoder, have ? (unsigned long)h.n : 0ul,
             have ? (unsigned long)h.frames : 0ul);   /* the catalog's own count: the rows add up to it */
    line(i++, v, th->text_primary, th);
    second_line(i++, s, &bl, th);

    cat_cells(i, COL_TITLE_FRAMES_L, "ID", "frames", "ms", "+-", th->text_secondary, th->text_secondary, th->text_secondary, th->background);
    row_box_al(i, COL_DATA_X, LCD_WIDTH - COL_DATA_X, bl.b ? "data (beyond baseline: lit)" : "data (moved: lit)",
               th->text_secondary, th->background, FONT_ALIGN_LEFT);
    i++;

    uint32_t total = 0, top = 0;
    if (have) catalog_rows(i, s, &h, &bl, th, &total, &top);
    else for (unsigned r = 0; r < CAT_LIST_ROWS; r++) row_text(i + r, "", th->text_primary, th->background);
    i += CAT_LIST_ROWS;

    char rows[32] = "";
    if (total > CAT_LIST_ROWS)                 /* where the page is, when the list is longer than it */
        snprintf(rows, sizeof rows, "   %lu-%lu/%lu", (unsigned long)(top + 1u),
                 (unsigned long)(top + CAT_LIST_ROWS < total ? top + CAT_LIST_ROWS : total), (unsigned long)total);
    snprintf(v, sizeof v, "no ID (broken) %lu   full %lu   lost %lu   resyncs %lu%s",
             have ? (unsigned long)h.malformed : 0ul, have ? (unsigned long)h.full : 0ul,
             (unsigned long)st->lost, (unsigned long)st->desyncs, rows);
    line(i, v, th->text_secondary, th);
}

/* ── the signals (bus.view signals): the database's decode of each ID's newest data ───────────────────────────────── */

/* One row of the signals list: a message's (its ID and name) or a signal's (its name and value, lit when its bits moved:
 * beyond the baseline while comparing, at all otherwise). k: the signal's index, SIG_ROW_MSG for the message's row. */
#define SIG_ROW_MSG  0xFFFFu
typedef struct { const can_dbc_t *db; const base_look_t *bl; unsigned row, first, skip, n, total; int sel_row; } sig_walk_t;

static void sig_row_paint(sig_walk_t *w, const can_cat_entry_t *e, const can_dbc_msg_t *m, uint32_t k, bool selected,
                          const theme_t *th)
{
    const unsigned i = w->first + w->row;
    const uint16_t bg = selected ? th->menu_selected_bg : th->background;
    char a[CAN_DBC_NAME_MAX + 1], v[CAN_DBC_TEXT_MAX];
    lcd_fill_rect(0, row_y(i), BUS_LABEL_X, BUS_ROW_H, bg);
    if (k == SIG_ROW_MSG) {
        char key[12];
        can_key_text(e->key, key, sizeof key);
        if (!can_dbc_str(w->db, m->name, a, sizeof a)) a[0] = '\0';
        row_box(i, BUS_LABEL_X, SIG_MSG_NAME_X - BUS_LABEL_X, key, th->text_secondary, bg);
        row_box(i, SIG_MSG_NAME_X, LCD_WIDTH - SIG_MSG_NAME_X, a, th->text_secondary, bg);
        return;
    }
    can_dbc_sig_t sg;
    uint64_t raw;
    can_base_cmp_t cmp;
    uint8_t lit[FPGA_BUS_CAN_DATA_MAX], mask[CAN_DBC_DATA_MAX];
    bool moved = false;
    if (!can_dbc_sig(w->db, m, k, &sg) || !can_dbc_str(w->db, sg.name, a, sizeof a)) a[0] = '\0';
    if (!can_dbc_raw(&sg, e->data, e->ndata, &raw) || !can_dbc_value_text(w->db, &sg, raw, v, sizeof v)) snprintf(v, sizeof v, "-");
    lit_bits(e, w->bl, &cmp, lit);
    if (can_dbc_mask(&sg, mask)) for (unsigned b = 0; b < CAN_DBC_DATA_MAX; b++) moved = moved || (mask[b] & lit[b]);
    row_box(i, BUS_LABEL_X, SIG_NAME_X - BUS_LABEL_X, "", th->text_primary, bg);
    row_box(i, SIG_NAME_X, SIG_VALUE_X - SIG_NAME_X, a, th->text_primary, bg);
    row_box(i, SIG_VALUE_X, LCD_WIDTH - SIG_VALUE_X, v, moved ? th->highlight : th->text_primary, bg);
}

/* Every row the list has, in the catalog's order: painted when inside the window (after skip rows, n of them); the
 * trigger's message's row noted (sel_row). */
static void sig_walk(sig_walk_t *w, uint32_t sel_key, bool sel_on, bool paint, const theme_t *th)
{
    can_cat_entry_t e;
    unsigned at = 0;
    for (uint32_t ci = 0; fpga_bus_catalog_entry(ci, &e); ci++) {
        can_dbc_msg_t m;
        if (!e.has_data || !can_dbc_find(w->db, e.key, &m)) continue;
        const bool sel = sel_on && e.key == sel_key;
        if (sel) w->sel_row = (int)at;
        for (uint32_t k = SIG_ROW_MSG; ; k = (k == SIG_ROW_MSG) ? 0u : k + 1u) {
            if (k != SIG_ROW_MSG && k >= m.n_sigs) break;
            if (k != SIG_ROW_MSG) {
                can_dbc_sig_t sg;
                if (!can_dbc_sig(w->db, &m, k, &sg) || !can_dbc_active(w->db, &m, &sg, e.data, e.ndata)) continue;
            }
            if (paint && at >= w->skip && w->row < w->n) { sig_row_paint(w, &e, &m, k, sel && k == SIG_ROW_MSG, th); w->row++; }
            at++;
        }
    }
    w->total = at;
}

static void signals_page(const bus_setup_t *s, const char *decoder, const theme_t *th)
{
    char v[112], name[BLOB_NAME_LEN + 1];
    can_dbc_t db;
    const char *why = "";
    const bool have = bus_data_dbc(&db, name, &why);
    base_look_t bl;
    base_look(&bl);
    unsigned i = 0;
    if (have) snprintf(v, sizeof v, "%s   database '%s'", decoder, name);
    else      snprintf(v, sizeof v, "%s   no database: %s", decoder, why);
    line(i++, v, have ? th->text_primary : th->warning, th);
    second_line(i++, s, &bl, th);
    const unsigned rows = BUS_ROWS - i;
    sig_walk_t w = { &db, &bl, 0u, i, 0u, rows, 0u, -1 };
    if (have) {
        sig_walk(&w, s->mid, s->match, false, th);          /* the rows there are, and the trigger's message row */
        w.skip = list_place(BUS_VIEW_SIGNALS, w.total, w.sel_row, trig_key(s), rows);
        sig_walk(&w, s->mid, s->match, true, th);
    } else {
        line(i + w.row++, "A DBC file goes to the unit with scripts/dbc_put.py CAR.dbc", th->text_secondary, th);
    }
    for (; w.row < rows; w.row++) row_text(i + w.row, "", th->text_primary, th->background);
}

/* A probe's line went past the range Bus holds it on (bus_setup offscale): the warning, for every page; false: none */
static bool offscale_text(const bus_setup_t *s, char *v, size_t n)
{
    if (!s->offscale) return false;
    snprintf(v, n, "CH%u off-scale: line kind or x1/x10 wrong?", (s->offscale & 1u) ? 1u : 2u);
    return true;
}

static void status_page(const bus_setup_t *s, const fpga_bus_stats_t *st, const char *decoder, const theme_t *th)
{
    char a[24], b[24], v[64];
    unsigned i = 0;
    prop_format(P(BUS_CH1), s->line[0], a, sizeof a);
    prop_format(P(BUS_CH2), s->line[1], b, sizeof b);
    snprintf(v, sizeof v, "CH1 %s   CH2 %s", a, b);
    row(i++, "Probes", v, th);
    row(i++, "Decoder", decoder, th);
    if (fpga_bus_active()) snprintf(v, sizeof v, "bus core %02X, FIFO %u words%s", st->tag, st->depth,
                                    fpga_bus_attached() ? "" : ", no ring");
    else                   snprintf(v, sizeof v, "not loaded");
    row(i++, "Core", v, th);
    snprintf(v, sizeof v, "%lu, lost by the core %lu, resyncs %lu", (unsigned long)st->records,
             (unsigned long)st->lost, (unsigned long)st->desyncs);
    row(i++, "Records", v, th);
    bus_rec_t r;
    uint32_t seq = 0;
    if (fpga_bus_last(&r, &seq)) record_text(&r, v, sizeof v);
    else                         snprintf(v, sizeof v, "-");
    row(i++, "Last", v, th);
    snprintf(v, sizeof v, "CH1 %u..%u   CH2 %u..%u", s->th_lo[0], s->th_hi[0], s->th_lo[1], s->th_hi[1]);
    row(i++, "Levels", v, th);
    if (offscale_text(s, v, sizeof v)) line(i, v, th->warning, th);
    else                               line(i, "", th->text_primary, th);
    i++;
    row(i, "", "AUTO: levels   MENU: Home   shell: set bus.*", th);
}

/* ── the trace view (CAN) ─────────────────────────────────────────────────────────────────────────────────────────
 * A status line; both probes' lines (each scaled to its own codes in view); the chosen frame's fields on a band, where
 * the line agrees with the bits rebuilt from its record (from the first bit it disagrees with: marked, and not drawn
 * as known); the physical layer in two lines; the frames in the waveform, the chosen one lit. */
#define TR_X0             8u          /* room for the probes' numbers */
#define TR_W              (LCD_WIDTH - 2u * TR_X0)
#define TR_HEAD_Y         BUS_TOP_Y
#define TR_TOP            (TR_HEAD_Y + BUS_ROW_H)
#define TR_CH_H           33u         /* each probe's line; with the band they end on a row */
#define TR_CH_GAP         3u
#define TR_BAND_Y         (TR_TOP + 2u * TR_CH_H + TR_CH_GAP + 1u)
#define TR_BAND_H         13u
#define TR_NOTCH_H        3u          /* a stuff bit: a notch in the band's top */
#define TR_PHYS_ROW       ((TR_BAND_Y + TR_BAND_H - BUS_TOP_Y + BUS_ROW_H - 1u) / BUS_ROW_H)   /* two rows */
#define TR_LIST_ROW       (TR_PHYS_ROW + 2u)
#define TR_LIST_ROWS      (BUS_ROWS - TR_LIST_ROW)
#define TR_MARGIN_BITS    3           /* bits of line shown either side of the chosen frame */
#define TR_CODE_PAD       2           /* codes above and below a line's own span */
#define TR_CODE_SPAN_MIN  12          /* a quiet line: at least this many codes high (its noise stays small) */
#define TR_DOT_STEP       4u          /* the threshold's dotted line: a dot every this many columns */
#define TR_ERR_MARK_W     2u          /* the error bit's line through the traces */
#define TR_STATE_PAD      4u          /* the run state's place at the right of the status line */
#define TR_STATE_GAP      6u
#define MV_PER_V          1000
#define PS_PER_NS         1000ull
#define PS_PER_US         1000000ull
#define PS_PER_S          1000000000000ull
#define BIT_PER_KBIT      1000u
#define PPM               1000000
#define PPM_PER_PCT       10000
#define PPM_PER_PERMILLE  1000
#define NS_PER_US         1000u

_Static_assert(TR_LIST_ROWS >= 3u, "the frame list has room for three frames");

static uint32_t col_k(uint32_t k0, uint32_t span, uint32_t col) { return k0 + (uint32_t)((uint64_t)col * span / TR_W); }

/* sample position (1/BUS_BAND_Q) -> column; clamped to the trace */
static int32_t x_of(int32_t q, uint32_t k0, uint32_t span)
{
    const int64_t c = ((int64_t)q - (int64_t)k0 * BUS_BAND_Q) * TR_W / ((int64_t)span * BUS_BAND_Q);
    return c < 0 ? 0 : (c > (int64_t)TR_W ? (int32_t)TR_W : (int32_t)c);
}

/* The converter drawn on top: CAN-H's (dominant up, as the bus is drawn in its standard), else CH1's; CAN-L below. */
static unsigned top_converter(const bus_setup_t *s)
{
    const bus_wire_t w0 = bus_setup_wire(s, 0), w1 = bus_setup_wire(s, 1);
    if (w0 == BUS_WIRE_CANH) return 0u;
    if (w1 == BUS_WIRE_CANH || w0 == BUS_WIRE_CANL) return 1u;
    return 0u;
}

/* A line's name at the left of its band: H / L when its CAN wire is known, else its probe's number. */
static const char *line_tag(const bus_setup_t *s, unsigned c)
{
    const bus_wire_t w = bus_setup_wire(s, c);
    return w == BUS_WIRE_CANH ? "H" : w == BUS_WIRE_CANL ? "L" : (c ? "2" : "1");
}

static void trace_lines(const bus_wave_t *w, const bus_setup_t *s, uint32_t k0, uint32_t span, const theme_t *th)
{
    const unsigned top_c = top_converter(s);
    int lo[2], hi[2];
    for (unsigned c = 0; c < 2u; c++) {
        lo[c] = 255; hi[c] = 0;
        for (uint32_t k = k0; k < k0 + span; k++) {
            if (w->code[c][k] < lo[c]) lo[c] = w->code[c][k];
            if (w->code[c][k] > hi[c]) hi[c] = w->code[c][k];
        }
        lo[c] -= TR_CODE_PAD; hi[c] += TR_CODE_PAD;
        if (hi[c] - lo[c] < TR_CODE_SPAN_MIN) { const int m = (hi[c] + lo[c]) / 2; lo[c] = m - TR_CODE_SPAN_MIN / 2; hi[c] = lo[c] + TR_CODE_SPAN_MIN; }
    }
    const unsigned dc = w->dec_ch;
    const int thr = (w->th_lo[dc] + w->th_hi[dc] + 1) / 2;
    for (uint32_t col = 0; col < TR_W; col++) {
        const uint32_t ka = col_k(k0, span, col);
        uint32_t kb = col_k(k0, span, col + 1u);
        if (kb <= ka) kb = ka + 1u;
        const uint32_t kp = ka > k0 ? ka - 1u : ka;               /* the previous sample: the line joined up */
        lcd_fill_rect((uint16_t)(TR_X0 + col), TR_TOP, 1, (uint16_t)(TR_BAND_Y - TR_TOP), th->background);   /* gaps too */
        for (unsigned c = 0; c < 2u; c++) {
            const uint16_t top = (uint16_t)(TR_TOP + (c == top_c ? 0u : TR_CH_H + TR_CH_GAP));
            const uint16_t x = (uint16_t)(TR_X0 + col);
            int mn = 255, mx = 0;
            for (uint32_t k = kp; k < kb && k < BUS_WAVE_N; k++) {
                if (w->code[c][k] < mn) mn = w->code[c][k];
                if (w->code[c][k] > mx) mx = w->code[c][k];
            }
            const int span_c = hi[c] - lo[c];
            const uint16_t y_mx = (uint16_t)(top + (hi[c] - mx) * (int)(TR_CH_H - 1u) / span_c);
            const uint16_t y_mn = (uint16_t)(top + (hi[c] - mn) * (int)(TR_CH_H - 1u) / span_c);
            if (c == dc && col % TR_DOT_STEP == 0u && thr > lo[c] && thr < hi[c])
                lcd_fill_rect(x, (uint16_t)(top + (hi[c] - thr) * (int)(TR_CH_H - 1u) / span_c), 1, 1, th->grid);
            lcd_fill_rect(x, y_mx, 1, (uint16_t)(y_mn - y_mx + 1u), c ? th->ch2 : th->ch1);
        }
    }
    for (unsigned c = 0; c < 2u; c++)                     /* each band named in its probe's colour */
        font_draw_string_box(0, (uint16_t)(TR_TOP + (c == top_c ? 0u : TR_CH_H + TR_CH_GAP)), TR_X0, line_tag(s, c),
                             c ? th->ch2 : th->ch1, th->background, &font_small, FONT_ALIGN_LEFT);
}

/* a field's colour by its tone (bus_band.h) */
static uint16_t band_tone(uint8_t tone, const theme_t *th)
{
    switch (tone) {
    case BUS_TONE_START:    return th->text_secondary;
    case BUS_TONE_ID:       return th->highlight;
    case BUS_TONE_CTRL:     return th->trigger;
    case BUS_TONE_DATA:     return th->ch1;
    case BUS_TONE_DATA_ALT: return th->ch2;
    case BUS_TONE_CHECK:    return th->text_secondary;
    default:                return th->grid_center;    /* the unit's end */
    }
}

/* band columns [a, b) in colour c */
static void band_fill(int32_t a, int32_t b, uint16_t c)
{
    if (b > a) lcd_fill_rect((uint16_t)(TR_X0 + a), TR_BAND_Y, (uint16_t)(b - a), TR_BAND_H, c);
}

/* a label centred on [xa, xb) in colour bg, its rows below the text filled too */
static void band_label(int32_t xa, int32_t xb, const char *t, uint16_t fg, uint16_t bg, uint8_t align)
{
    font_draw_string_box((uint16_t)(TR_X0 + xa), TR_BAND_Y, (uint16_t)(xb - xa), t, fg, bg, &font_small, align);
    lcd_fill_rect((uint16_t)(TR_X0 + xa), (uint16_t)(TR_BAND_Y + font_small.height), (uint16_t)(xb - xa),
                  (uint16_t)(TR_BAND_H - font_small.height), bg);
}

/* the unit's error: a line through the traces at its place, its name on the band */
static void err_mark(const bus_band_t *bd, uint32_t k0, uint32_t span, const theme_t *th)
{
    if (bd->err_at < (int32_t)k0 * BUS_BAND_Q) return;          /* left of the view */
    const int32_t x = x_of(bd->err_at, k0, span);
    if (x >= (int32_t)TR_W) return;
    const uint16_t mw = (uint16_t)(x + (int32_t)TR_ERR_MARK_W <= (int32_t)TR_W ? TR_ERR_MARK_W : TR_W - (uint32_t)x);
    lcd_fill_rect((uint16_t)(TR_X0 + x), TR_TOP, mw, (uint16_t)(TR_BAND_Y - TR_TOP), th->warning);
    const char *t = bd->err_name ? bd->err_name : "error";
    const uint16_t tw = (uint16_t)(font_string_width(t, &font_small) + 2u);
    const uint16_t xl = (uint16_t)(TR_X0 + x + tw <= TR_X0 + TR_W ? TR_X0 + x : TR_X0 + TR_W - tw);
    font_draw_string_box(xl, TR_BAND_Y, tw, t, th->background, th->warning, &font_small, FONT_ALIGN_CENTER);
}

static void band_paint(const bus_band_t *bd, uint32_t k0, uint32_t span, const theme_t *th)
{
    /* painted left to right over what was there (nothing blanked first: the band does not flash at each waveform) */
    int32_t done = 0;                                         /* columns painted so far */
    for (uint8_t i = 0; i < bd->n; i++) {
        const bus_run_t *r = &bd->run[i];
        const int32_t xa = x_of(r->a, k0, span), xb = x_of(r->b, k0, span);
        if (xb <= xa || xa < done) continue;
        const uint16_t bg = band_tone(r->tone, th);
        band_fill(done, xa, th->background);
        /* with its label, or its last word when the whole does not fit ("ID 21" -> "21") */
        const char *sp = strrchr(r->label, ' ');
        const char *lab = r->label[0] && font_string_width(r->label, &font_small) + 2u <= (uint32_t)(xb - xa) ? r->label :
                          sp && font_string_width(sp + 1, &font_small) + 2u <= (uint32_t)(xb - xa) ? sp + 1 : NULL;
        if (lab) band_label(xa, xb - 1, lab, th->background, bg, FONT_ALIGN_CENTER);
        else     band_fill(xa, xb - 1, bg);
        band_fill(xb - 1, xb, th->background);                /* a column between two runs */
        done = xb;
    }
    if (bd->over) {                                           /* a label over several runs */
        const int32_t xa = x_of(bd->over_a, k0, span), xb = x_of(bd->over_b, k0, span);
        const uint16_t tw = font_string_width(bd->over_label, &font_small);
        const uint16_t c = band_tone(bd->over_tone, th);
        if (tw + 2u <= (uint32_t)(xb - xa)) {
            const uint16_t xc = (uint16_t)(TR_X0 + (xa + xb) / 2);
            lcd_fill_rect((uint16_t)(xc - tw / 2u - 1u), TR_BAND_Y, (uint16_t)(tw + 2u), TR_BAND_H, c);
            font_draw_string_center(xc, TR_BAND_Y, bd->over_label, th->background, c, &font_small);
        }
    }
    for (uint8_t s = 0; s < bd->notches; s++) {               /* notches (CAN: stuff bits) */
        const int32_t x = x_of(bd->notch[s], k0, span);
        if (x < (int32_t)TR_W) lcd_fill_rect((uint16_t)(TR_X0 + x), TR_BAND_Y, 1, TR_NOTCH_H, th->background);
    }
    if (bd->differs) {                                        /* from here the line is not what the record says */
        const int32_t xa = x_of(bd->differs_a, k0, span), xb = x_of(bd->end, k0, span);
        if (xb > xa && xa >= done) {
            band_fill(done, xa, th->background);
            band_label(xa, xb, "line differs", th->background, th->warning, FONT_ALIGN_LEFT);
            done = xb;
        }
        lcd_fill_rect((uint16_t)(TR_X0 + xa), TR_TOP, 1, (uint16_t)(TR_BAND_Y - TR_TOP), th->warning);
    }
    band_fill(done, (int32_t)TR_W, th->background);
    if (bd->err) err_mark(bd, k0, span, th);
}

/* volts of a code (x BUS_PHYS_CODE_Q) on probe c: the scope's calibration for the range Bus holds it on, 0 V where
 * the position in force puts it (the bus core gives raw converter codes: the record's plus ADC_REC_OFFSET); false:
 * no volts */
static bool volts_mv(unsigned c, int32_t code_q, int32_t *mv)
{
    const uint8_t range = scope_frontend_range((uint8_t)(c + 1u));
    const float vpc = scope_cal_volts_per_count((uint8_t)(c + 1u), range);
    if (vpc <= 0.0f) return false;
    const int zero = scope_measure_zero_for(scope_vpos_active(), scope_frontend_pos((uint8_t)(c + 1u))).v + ADC_REC_OFFSET;
    *mv = (int32_t)(((float)code_q / BUS_PHYS_CODE_Q - (float)zero) * vpc * MV_PER_V);
    return true;
}

static int mv_text(char *t, size_t n, int32_t mv)
{
    return snprintf(t, n, "%s%ld.%02ld", mv < 0 ? "-" : "", (long)((mv < 0 ? -mv : mv) / MV_PER_V),
                    (long)(((mv < 0 ? -mv : mv) % MV_PER_V) / 10));
}

/* time of q (1/CAN_BITS_Q sample) as "u.nnn" microseconds into t; its rate in bit/s */
static uint32_t bit_text(const bus_wave_t *w, int32_t q, char *t, size_t n)
{
    const uint64_t ps = (uint64_t)q * ((uint64_t)NS_PER_S * PS_PER_NS << w->sh) / CAN_BITS_Q / FPGA_BUS_CLK_HZ;
    snprintf(t, n, "%lu.%03lu", (unsigned long)(ps / PS_PER_US), (unsigned long)((ps / PS_PER_NS) % NS_PER_US));
    return ps ? (uint32_t)(PS_PER_S / ps) : 0u;
}

/* bare_break: the unit is a break alone (a UART's, a K-line's wake-up low): it has no bits to measure, which is not
 * a rate set wrong */
static void phys_lines(const bus_wave_t *w, const uint8_t *lv, const bus_setup_t *s, const bus_phys_t *ph,
                       bool bare_break, const theme_t *th)
{
    char v[96], a[12], b[12];
    int k = snprintf(v, sizeof v, w->proto == BUS_PROTO_CAN ? "rec/dom " : "high/low ");
    int32_t dom_mv[2] = { 0, 0 };
    bool have[2] = { false, false };
    const unsigned top_c = top_converter(s);
    for (unsigned i = 0; i < 2u; i++) {                   /* in the trace's order: CAN-H first */
        const unsigned c = i ? 1u - top_c : top_c;
        int32_t rmv, dmv;
        if (!ph->ok[c] || s->line[c] == BUS_LINE_OFF) continue;
        const char *tag = line_tag(s, c);
        if (volts_mv(c, ph->rec_q[c], &rmv) && volts_mv(c, ph->dom_q[c], &dmv)) {
            mv_text(a, sizeof a, rmv); mv_text(b, sizeof b, dmv);
            k += snprintf(v + k, sizeof v - (size_t)k, tag[0] > '9' ? "%s(CH%u) %s/%s  " : "%.0sCH%u %s/%s  ", tag, c + 1u, a, b);
            dom_mv[c] = dmv; have[c] = true;
        } else {
            k += snprintf(v + k, sizeof v - (size_t)k, "CH%u %ld/%ld codes  ", c + 1u,
                          (long)(ph->rec_q[c] / BUS_PHYS_CODE_Q), (long)(ph->dom_q[c] / BUS_PHYS_CODE_Q));
        }
        if (k >= (int)sizeof v) break;
    }
    const int lc = bus_setup_wire(s, 0) == BUS_WIRE_CANL ? 0 : (bus_setup_wire(s, 1) == BUS_WIRE_CANL ? 1 : -1);
    const int hc = bus_setup_wire(s, 0) == BUS_WIRE_CANH ? 0 : (bus_setup_wire(s, 1) == BUS_WIRE_CANH ? 1 : -1);
    if (lc >= 0 && hc >= 0 && have[lc] && have[hc] && k < (int)sizeof v) {      /* the differential when dominant */
        mv_text(a, sizeof a, dom_mv[hc] - dom_mv[lc]);
        snprintf(v + k, sizeof v - (size_t)k, "diff %s V", a);
    } else if (k < (int)sizeof v && (have[0] || have[1])) {
        snprintf(v + k, sizeof v - (size_t)k, "V");                                /* the pairs' unit */
    }
    const bool fits = ph->ok[ph->line];
    if (!fits) snprintf(v, sizeof v, bare_break ? "a break: no byte here to measure levels or bit time on"
                                                : "line does not fit the frame: bus.rate? AUTO?");
    bool warn = !fits && !bare_break;
    const bool x0 = bus_setup_wire_conflict(s, 0), x1 = bus_setup_wire_conflict(s, 1);
    if (x0 && x1) {                                       /* both set the other way round */
        snprintf(v, sizeof v, "probes swapped? swap them, or set both to can");
        warn = true;
    } else if (offscale_text(s, v, sizeof v)) {           /* a line past the range Bus chose for its kind */
        warn = true;
    } else if (x0 || x1) {                                /* one probe set to one wire and found on the other */
        const unsigned c = x0 ? 0u : 1u;
        snprintf(v, sizeof v, "CH%u set %s, found on %s: wrong wire?", c + 1u,
                 s->line[c] == BUS_LINE_CANL ? "CAN-L" : "CAN-H", s->found[c] == BUS_WIRE_CANH ? "CAN-H" : "CAN-L");
        warn = true;
    }
    line(TR_PHYS_ROW, v, warn ? th->warning : th->text_primary, th);

    const uint32_t ns_per_sample = (uint32_t)(((uint64_t)NS_PER_S << w->sh) / FPGA_BUS_CLK_HZ);
    k = 0;
    char t[16];
    if (ph->bit_q > 0) {                       /* the frame's own bit time, against bus.rate */
        const uint32_t rate = bit_text(w, ph->bit_q, t, sizeof t);
        const int64_t ppm = w->rate ? ((int64_t)rate - (int64_t)w->rate) * PPM / (int64_t)w->rate : 0;
        const int64_t a = ppm < 0 ? -ppm : ppm;
        k += snprintf(v, sizeof v, "%s %s us (%s%ld.%ld%%)   ", w->proto == BUS_PROTO_SPI ? "clock" : "bit", t,
                      ppm < 0 ? "-" : "+", (long)(a / PPM_PER_PCT),
                      (long)((a / PPM_PER_PERMILLE) % 10));
    } else if (bare_break) {                   /* nothing to compare a rate with */
        row_text(TR_PHYS_ROW + 1u, "", th->text_primary, th->background);
        return;
    } else {                                   /* the line's own, from its shortest pulses: what a wrong rate shows */
        const int32_t q = bus_wave_bit_estimate(lv);
        const uint32_t rate = q > 0 ? bit_text(w, q * CAN_BITS_Q / BUS_WAVE_BIT_Q, t, sizeof t) : 0u;
        if (rate) snprintf(v, sizeof v, "the line's bits ~%s us = ~%lu kbit/s; bus.rate %lu", t,
                           (unsigned long)((rate + BIT_PER_KBIT / 2u) / BIT_PER_KBIT), (unsigned long)w->rate);
        else      snprintf(v, sizeof v, "no bit time to measure");
        line(TR_PHYS_ROW + 1u, v, th->warning, th);
        return;
    }
    const uint8_t es = ph->edge_samples[BUS_PHYS_EDGE_IN] > ph->edge_samples[BUS_PHYS_EDGE_OUT] ?
                       ph->edge_samples[BUS_PHYS_EDGE_IN] : ph->edge_samples[BUS_PHYS_EDGE_OUT];
    if (ph->edges[BUS_PHYS_EDGE_IN] + ph->edges[BUS_PHYS_EDGE_OUT] == 0u) snprintf(v + k, sizeof v - (size_t)k, "edges: none");
    else if (es <= 1u) snprintf(v + k, sizeof v - (size_t)k, "edges < %lu ns (a sample)", (unsigned long)ns_per_sample);
    else snprintf(v + k, sizeof v - (size_t)k, "edges ~%lu ns", (unsigned long)(es * ns_per_sample));
    line(TR_PHYS_ROW + 1u, v, th->text_primary, th);
}

#define KHZ_HZ  1000u
#define I2C_FM_HZ   400000u           /* UM10204: fast mode up to 400 kbit/s, fast mode plus up to 1 Mbit/s */
#define I2C_SM_HZ   100000u

/* I2C's second strip line: the clock's rate and both lines' rise times (30-70 %, UM10204's t_r) against the limit of
 * the mode bus.rate puts the bus in; one no longer than a sample is shown as at most that (the waveform's rate bounds it) */
static void i2c_rise_line(const bus_wave_t *w, const i2c_phys_t *ip, const theme_t *th)
{
    const uint32_t limit = w->rate <= I2C_SM_HZ ? I2C_TR_MAX_SM_NS : w->rate <= I2C_FM_HZ ? I2C_TR_MAX_FM_NS : I2C_TR_MAX_FMP_NS;
    const int32_t sample_ns = i2c_q_ns(w, BUS_BAND_Q);
    char v[96];
    int k = 0;
    if (ip->phys.bit_q > 0) {
        const int32_t per_ns = i2c_q_ns(w, ip->phys.bit_q);
        if (per_ns > 0) k = snprintf(v, sizeof v, "%lu kHz  ", (unsigned long)(NS_PER_S / (uint32_t)per_ns / KHZ_HZ));
    }
    bool slow = false;
    const char *name[2] = { "SCL", "SDA" };
    const unsigned conv[2] = { i2c_scl_converter(w), i2c_sda_converter(w) };
    k += snprintf(v + k, sizeof v - (size_t)k, "rise");
    for (unsigned i = 0; i < 2u && k < (int)sizeof v; i++) {
        const unsigned c = conv[i];
        if (!ip->rises[c]) continue;
        const int32_t ns = i2c_q_ns(w, ip->rise_q[c]);
        if (ns > sample_ns) { k += snprintf(v + k, sizeof v - (size_t)k, " %s %ld ", name[i], (long)ns); slow |= ns > (int32_t)limit; }
        else                k += snprintf(v + k, sizeof v - (size_t)k, " %s <%ld ", name[i], (long)sample_ns);
    }
    if (k < (int)sizeof v) snprintf(v + k, sizeof v - (size_t)k, " max %lu ns", (unsigned long)limit);   /* one row: "100 kHz  rise SCL 1640  SDA <1024  max 1000 ns" */
    line(TR_PHYS_ROW + 1u, v, slow ? th->warning : th->text_primary, th);
}

/* the unit to place: the trigger's (the last that starts before the trigger's sample), moved by LEFT/RIGHT */
static int chosen_unit(const bus_wave_t *w, const bus_units_t *us)
{
    const int at = bus_wave_trigger_unit(w, us);
    if (at < 0) return -1;
    int c = at + bus_screen_sel_delta();
    if (c < 0) c = 0;
    if (c >= (int)us->n) c = (int)us->n - 1;
    return c;
}

#define UNIT_TEXT_ASCII_LO  0x20    /* bytes shown as letters: printable ASCII */
#define UNIT_TEXT_ASCII_HI  0x7E

/* a unit's row text after its time: its family's words (CAN: the frame; a UART message: its bytes, then as letters) */
static void unit_text(const bus_wave_t *w, const bus_unit_t *un, char *v, size_t n)
{
    const bus_rec_t *r0 = &w->rec[un->first];
    if (r0->type == FPGA_BUS_REC_LOST) { snprintf(v, n, "%u records lost here (the core's FIFO was full)", r0->pay[0]); return; }
    if (w->proto == BUS_PROTO_SPI || w->proto == BUS_PROTO_I2C) {
        int k = 0;
        for (uint8_t i = un->first; i <= un->last && k < (int)n; i++) {
            const bus_rec_t *r = &w->rec[i];
            const uint16_t p = r->npay ? r->pay[0] : 0u;
            if (r->type == FPGA_BUS_REC_SPI_WORD) {
                const unsigned nb = (p >> SPI_REC_NBITS_SH) & SPI_REC_NBITS_MASK;
                k += nb < SPI_WORD_MAX ? snprintf(v + k, n - (size_t)k, "%s%u bits", k ? " " : "", nb)
                                       : snprintf(v + k, n - (size_t)k, "%s%02X", k ? " " : "", p & SPI_REC_DATA_MASK);
            } else if (r->type == FPGA_BUS_REC_I2C_BYTE) {
                const bool st = (r->flags >> FPGA_BUS_F_I2C_START) & 1u, rs = (r->flags >> FPGA_BUS_F_I2C_RSTART) & 1u;
                const bool ad = (r->flags >> FPGA_BUS_F_I2C_ADDR) & 1u, ack = (p >> I2C_REC_ACK_BIT) & 1u;
                const uint8_t b = (uint8_t)(p & I2C_REC_DATA_MASK);
                if (ad) k += snprintf(v + k, n - (size_t)k, "%s%s %02X%c%s", k ? " " : "", rs ? "Sr" : st ? "S" : "",
                                      b >> 1, (b & 1u) ? 'R' : 'W', ack ? "" : " N");
                else    k += snprintf(v + k, n - (size_t)k, " %02X%s", b, ack ? "" : " N");
            } else if (r->type == FPGA_BUS_REC_I2C_STOP) {
                k += snprintf(v + k, n - (size_t)k, " P");
            }
        }
        if (k == 0) snprintf(v, n, "-");
        return;
    }
    if (w->proto == BUS_PROTO_LIN) {
        lin_frame_t f;
        lin_frame_of(w, un->first, un->last, &f);
        lin_frame_text(&f, v, (unsigned)n);
        return;
    }
    if (r0->type != FPGA_BUS_REC_UART_A && r0->type != FPGA_BUS_REC_UART_B) { record_text(r0, v, n); return; }
    char asc[BUS_WAVE_RECS + 1u];
    unsigned na = 0;
    int k = snprintf(v, n, "CH%u:", uart_rec_converter(w, r0) + 1u);
    for (uint8_t i = un->first; i <= un->last && k < (int)n; i++) {
        const bus_rec_t *r = &w->rec[i];
        if (r->type != r0->type) continue;                /* the other UART's (bus_units.h) */
        const uint8_t b = (uint8_t)r->pay[0];
        if ((r->flags >> FPGA_BUS_F_UART_BRK) & 1u) { k += snprintf(v + k, n - (size_t)k, " brk"); continue; }
        k += snprintf(v + k, n - (size_t)k, " %02X%s", b, r->flags ? "!" : "");
        asc[na++] = (char)(b >= UNIT_TEXT_ASCII_LO && b <= UNIT_TEXT_ASCII_HI ? b : '.');
    }
    asc[na] = '\0';
    if (na && k < (int)n) snprintf(v + k, n - (size_t)k, "  %s", asc);
}

/* a unit's row colour: an error in the warning colour, a CAN match (under the trigger in force) in the trigger's */
static uint16_t unit_colour(const bus_wave_t *w, const bus_unit_t *un, bool fresh, const theme_t *th)
{
    if (w->rec[un->first].type == FPGA_BUS_REC_LOST) return th->warning;
    if (w->proto == BUS_PROTO_LIN) {                   /* a frame's fault: sync, PID parity, checksum, a byte's */
        lin_frame_t f;
        lin_frame_of(w, un->first, un->last, &f);
        return lin_frame_bad(&f) ? th->warning : th->text_primary;
    }
    if (w->proto == BUS_PROTO_SPI) return th->text_primary;
    if (w->proto == BUS_PROTO_I2C) {                   /* an address nobody acknowledged */
        for (uint8_t i = un->first; i <= un->last; i++) {
            const bus_rec_t *r = &w->rec[i];
            if (r->type == FPGA_BUS_REC_I2C_BYTE && ((r->flags >> FPGA_BUS_F_I2C_ADDR) & 1u) && r->npay &&
                !((r->pay[0] >> I2C_REC_ACK_BIT) & 1u)) return th->warning;
        }
        return th->text_primary;
    }
    if (w->rec[un->first].type == FPGA_BUS_REC_KL_WAKE)   /* a 5-baud address whose stop bit was low */
        return ((w->rec[un->first].flags >> FPGA_BUS_F_KL_5BAUD) & 1u) &&
               ((w->rec[un->first].flags >> FPGA_BUS_F_KL_ADDR_FE) & 1u) ? th->warning : th->text_primary;
    if (w->proto != BUS_PROTO_CAN) {                   /* a framing or parity error, a break is not one */
        for (uint8_t i = un->first; i <= un->last; i++) {
            if (w->rec[i].type != w->rec[un->first].type) continue;   /* the other UART's (bus_units.h) */
            const uint8_t fl = w->rec[i].flags;
            if (((fl >> FPGA_BUS_F_UART_BRK) & 1u) == 0u && fl & ((1u << FPGA_BUS_F_UART_FERR) | (1u << FPGA_BUS_F_UART_PERR)))
                return th->warning;
        }
        return th->text_primary;
    }
    can_frame_t f;
    const bool can = can_frame_from_rec(&w->rec[un->first], &f);
    return (can && f.errs) ? th->warning : (can && f.matched && fresh ? th->trigger : th->text_primary);
}

static void unit_list(const bus_wave_t *w, const bus_units_t *us, int chosen, bool fresh, const theme_t *th)
{
    const unsigned row0 = TR_LIST_ROW;
    const int64_t t_trig = bus_wave_time(w, (int32_t)w->pre);
    int top = 0;
    if (chosen >= (int)TR_LIST_ROWS) top = chosen - (int)TR_LIST_ROWS + 1;
    for (unsigned r = 0; r < TR_LIST_ROWS; r++) {
        const int i = top + (int)r;
        const uint16_t bg = (i == chosen) ? th->menu_selected_bg : th->background;
        if (i >= (int)us->n) { row_text(row0 + r, "", th->text_primary, bg); continue; }
        const bus_unit_t *un = &us->u[i];
        char v[80];
        const int64_t dt_ns = (w->rec[un->first].ts_ext - t_trig) * (int64_t)NS_PER_S / FPGA_BUS_CLK_HZ;
        int k = snprintf(v, sizeof v, "%+5ld.%ld us ", (long)(dt_ns / (int64_t)NS_PER_US),
                         (long)(((dt_ns < 0 ? -dt_ns : dt_ns) / 100) % 10));
        unit_text(w, un, v + k, sizeof v - (size_t)k);
        row_text(row0 + r, v, unit_colour(w, un, fresh, th), bg);
    }
}

/* The trace and edge pages' first row: the decoder and trigger at the left, cut where the run state begins at the
 * right (the waveform shown is older when it was taken under another trigger, or nothing new has come for a while). */
static void page_head(const bus_setup_t *s, const char *decoder, const fpga_bus_wave_info_t *wi, const bus_wave_t *w,
                      const theme_t *th)
{
    char v[160], key[12], m[12];                    /* the decoder's text (64), the trigger, the state */
    const bool current = w && w->trig_gen == wi->trig_gen;
    const bool waiting = !current || wi->age_ms >= FPGA_BUS_WAVE_STALE_MS;
    const char *state = !wi->on ? "no waveform" : wi->mode == BUS_CAPTURE_STOP ? "stopped" :
                        wi->mode == BUS_CAPTURE_SINGLE ? (wi->single_done && current ? "single: held" : "single: waiting") :
                        waiting ? "run: waiting" : "run";
    const bool state_ok = wi->mode == BUS_CAPTURE_RUN && !waiting;
    const bool can = bus_setup_is_can(s), match = s->match && can;   /* the match is CAN's (bus_setup_match) */
    if (match) { can_key_text(s->mid, key, sizeof key); prop_format(P(BUS_MERR), s->merr, m, sizeof m); }
    snprintf(v, sizeof v, "%s   trig %s%s%s", decoder, match ? key : can ? "any frame" :
             (s->line[0] == BUS_LINE_LIN || s->line[1] == BUS_LINE_LIN) ? "break" :
             (s->line[0] == BUS_LINE_SCK || s->line[1] == BUS_LINE_SCK) ? "any word" :
             (s->line[0] == BUS_LINE_KLINE || s->line[1] == BUS_LINE_KLINE) ? "wake-up or byte" : "any byte",
             match ? " " : "", match ? m : "");
    const uint16_t sw = (uint16_t)(font_string_width(state, &font_small) + TR_STATE_GAP + TR_STATE_PAD);
    lcd_fill_rect(0, row_y(0), BUS_LABEL_X, BUS_ROW_H, th->background);
    row_box(0, BUS_LABEL_X, (uint16_t)(LCD_WIDTH - BUS_LABEL_X - sw), v, th->text_primary, th->background);
    const uint16_t y0 = row_y(0);
    font_draw_string_box((uint16_t)(LCD_WIDTH - sw), y0, (uint16_t)(sw - TR_STATE_PAD), state,
                         state_ok ? th->success : th->warning, th->background, &font_small, FONT_ALIGN_RIGHT);
    lcd_fill_rect((uint16_t)(LCD_WIDTH - TR_STATE_PAD), y0, TR_STATE_PAD, BUS_ROW_H, th->background);
    lcd_fill_rect((uint16_t)(LCD_WIDTH - sw), (uint16_t)(y0 + font_small.height), sw,
                  (uint16_t)(BUS_ROW_H - font_small.height), th->background);
}

static void trace_page(const bus_setup_t *s, const char *decoder, const theme_t *th)
{
    fpga_bus_wave_info_t wi;
    fpga_bus_wave_info(&wi);
    bus_view_t *work;
    const bus_wave_t *w = fpga_bus_wave_hold(FPGA_BUS_WAVE_READER_DISPLAY, &work);
    page_head(s, decoder, &wi, w, th);

    if (!w || !work) {
        lcd_fill_rect(0, TR_TOP, LCD_WIDTH, (uint16_t)(SOFTKEY_BAR_Y - TR_TOP), th->background);
        font_draw_string(TR_X0, TR_TOP, wi.on ? "waiting for the first waveform" : "no waveform (decoder off)",
                         th->text_secondary, th->background, &font_small);
        char v[64];                                   /* a railed line makes no frame: why, where the line would be */
        if (offscale_text(s, v, sizeof v)) line(TR_PHYS_ROW, v, th->warning, th);
        if (w) fpga_bus_wave_release(FPGA_BUS_WAVE_READER_DISPLAY);
        return;
    }
    bus_wave_units(w, &work->units);
    const int ci = chosen_unit(w, &work->units);
    const int tu = bus_wave_trigger_unit(w, &work->units);
    bus_screen_sel_limits(tu > 0 ? (unsigned)tu : 0u, tu >= 0 ? work->units.n - 1u - (unsigned)tu : 0u);
    const bus_unit_t *un = ci >= 0 && w->rec[work->units.u[ci].first].type != FPGA_BUS_REC_LOST ? &work->units.u[ci]
                                                                                                    : NULL;   /* a loss: no fields */
    const bool wake = un && w->rec[un->first].type == FPGA_BUS_REC_KL_WAKE;
    bool bare_break = un && !wake && (w->rec[un->first].type == FPGA_BUS_REC_UART_A || w->rec[un->first].type == FPGA_BUS_REC_UART_B);
    for (uint8_t i = un ? un->first : 0u; bare_break && i <= un->last; i++)       /* every record of it a break */
        if (w->rec[i].type == w->rec[un->first].type && !((w->rec[i].flags >> FPGA_BUS_F_UART_BRK) & 1u)) bare_break = false;
    bus_band_t *const bd = &work->band;
    bus_phys_t ph;
    i2c_phys_t ip;
    bool placed = false;
    if (w->proto == BUS_PROTO_CAN) {                      /* the decoder's line: one wire, or the difference */
        bus_wave_dec_levels(w, work->lv);
        can_frame_t f;
        if (un && can_bits_on_wave(w, work->lv, &w->rec[un->first], w->rate, &f, &work->bits, &work->place)) {
            const can_err_mark_t em = can_bits_error(&f, &work->bits, &work->place, work->lv, BUS_WAVE_N,
                                                     can_bits_bit_q(w, w->rate));
            can_bits_band(&f, &work->bits, &work->place, &em, bd);
            can_phys_measure(w, &work->bits, &work->place, &ph);
            placed = bd->n > 0u || bd->differs;
        }
    } else if (w->proto == BUS_PROTO_SPI || w->proto == BUS_PROTO_I2C) {   /* a clock and a data line */
        const bool spi = w->proto == BUS_PROTO_SPI;
        bus_wave_levels(w, spi ? spi_clk_converter(w) : i2c_scl_converter(w), work->lv);
        bus_wave_levels(w, spi ? spi_data_converter(w) : i2c_sda_converter(w), work->lv2);
        if (un) {
            if (spi) {
                spi_band(w, work->lv, work->lv2, un->first, un->last, bd);
                spi_phys_measure(w, work->lv, work->lv2, un->first, un->last, &ph);
            } else {
                i2c_band(w, work->lv, work->lv2, un->first, un->last, bd);
                i2c_phys_measure(w, work->lv, work->lv2, un->first, un->last, &ip);
                ph = ip.phys;
            }
            placed = bd->n > 0u || bd->differs;
        }
    } else {                                              /* a UART message, a LIN frame: its converter's line */
        bus_wave_levels(w, un ? uart_rec_converter(w, &w->rec[un->first]) : w->dec_ch, work->lv);
        if (un && !wake) {                                /* a wake-up record has no bits of its own to place */
            if (w->proto == BUS_PROTO_LIN) lin_band(w, work->lv, un->first, un->last, bd);
            else                           uart_band(w, work->lv, un->first, un->last, bd);
            uart_phys_measure(w, work->lv, un->first, un->last, &ph);
            placed = bd->n > 0u || bd->differs;
        }
    }
    uint32_t k0 = 0, span = BUS_WAVE_N;                     /* the whole waveform, or the unit and some line */
    if (placed) {
        const int32_t margin = TR_MARGIN_BITS * bd->bit;
        int32_t a = (bd->start - margin) / BUS_BAND_Q, e = (bd->end + margin) / BUS_BAND_Q + 1;
        if (a < 0) a = 0;
        if (e > (int32_t)BUS_WAVE_N) e = (int32_t)BUS_WAVE_N;
        if (e - a >= 2) { k0 = (uint32_t)a; span = (uint32_t)(e - a); }
    }
    trace_lines(w, s, k0, span, th);
    if (placed) band_paint(bd, k0, span, th);
    else band_fill(0, (int32_t)TR_W, th->background);
    if (placed) {
        phys_lines(w, work->lv, s, &ph, bare_break, th);
        if (w->proto == BUS_PROTO_I2C) i2c_rise_line(w, &ip, th);
    } else {
        char v[64];
        /* a unit chosen in the list but not in the samples (the records reach back a window before them) */
        const int32_t k_un = un ? bus_wave_index(w, bus_unit_start(w, un)) : 0;
        if (offscale_text(s, v, sizeof v)) line(TR_PHYS_ROW, v, th->warning, th);
        else if (un && (k_un < 0 || k_un >= (int32_t)BUS_WAVE_N))
            line(TR_PHYS_ROW, k_un < 0 ? "this one is before the waveform's samples" : "this one is after the waveform's samples",
                 th->text_secondary, th);
        else if (wake) line(TR_PHYS_ROW, "a wake-up: its times are in its row (no bits to place)", th->text_secondary, th);
        else line(TR_PHYS_ROW, w->forced ? "forced: the line as it is (nothing triggered)" :
                               w->proto == BUS_PROTO_CAN ? "no CAN frame in this waveform" :
                               w->proto == BUS_PROTO_LIN ? "no LIN frame in this waveform" :
                               w->proto == BUS_PROTO_SPI ? "no SPI word in this waveform" :
                               w->proto == BUS_PROTO_I2C ? "no I2C byte in this waveform" : "no byte in this waveform",
                  th->text_secondary, th);
        row_text(TR_PHYS_ROW + 1u, "", th->text_primary, th->background);
    }
    unit_list(w, &work->units, ci, w->trig_gen == wi.trig_gen, th);
    fpga_bus_wave_release(FPGA_BUS_WAVE_READER_DISPLAY);
}

/* ── the edges view: the CAN core's edge windows of the trigger's frame (dsp/can_deep.h), one at a time ────────── */

#define ED_PANEL_H     ((TR_BAND_Y + TR_BAND_H - TR_TOP - TR_CH_GAP) / 2u)   /* CAN-H's and CAN-L's over the trace's place */
#define ED_DOT_STEP    2u           /* the 50 % crossing's dotted line: a dot every this many rows */

/* one wire's samples across the panel, joined up, auto-scaled to the window; its 50 % crossing dotted */
static void edge_panel(uint16_t top, const uint8_t *x, const can_edge_wire_t *m, uint16_t colour, const char *tag,
                       const theme_t *th)
{
    int lo = 255, hi = 0;
    for (unsigned k = 0; k < FPGA_CAN_WIN_LD; k++) { if (x[k] < lo) lo = x[k]; if (x[k] > hi) hi = x[k]; }
    lo -= TR_CODE_PAD; hi += TR_CODE_PAD;
    if (hi - lo < TR_CODE_SPAN_MIN) { const int mid = (hi + lo) / 2; lo = mid - TR_CODE_SPAN_MIN / 2; hi = lo + TR_CODE_SPAN_MIN; }
    const int span = hi - lo;
    const int32_t last_q = (int32_t)(FPGA_CAN_WIN_LD - 1u) * CAN_EDGE_Q;
    const int32_t col50 = (m->ok && m->t50 >= 0) ? (int32_t)((int64_t)m->t50 * (TR_W - 1u) / last_q) : -1;
    int y_prev = -1;
    for (uint32_t col = 0; col < TR_W; col++) {
        const uint16_t xc = (uint16_t)(TR_X0 + col);
        lcd_fill_rect(xc, top, 1, (uint16_t)ED_PANEL_H, th->background);
        /* the sample position under this column, between samples linearly */
        const int32_t q = (int32_t)((int64_t)col * last_q / (TR_W - 1u));
        const uint32_t k = (uint32_t)(q / CAN_EDGE_Q), fr = (uint32_t)(q % CAN_EDGE_Q);
        const int32_t v_q = k + 1u < FPGA_CAN_WIN_LD ? x[k] * (int32_t)(CAN_EDGE_Q - fr) + x[k + 1u] * (int32_t)fr
                                                     : x[k] * CAN_EDGE_Q;
        const int y = (int)top + (int)(((int64_t)hi * CAN_EDGE_Q - v_q) * (int)(ED_PANEL_H - 1u) / ((int64_t)span * CAN_EDGE_Q));
        if ((int32_t)col == col50)
            for (uint16_t r = 0; r < ED_PANEL_H; r += ED_DOT_STEP) lcd_fill_rect(xc, (uint16_t)(top + r), 1, 1, th->grid);
        const int ya = y_prev < 0 ? y : (y_prev < y ? y_prev : y), yb = y_prev < 0 ? y : (y_prev < y ? y : y_prev);
        lcd_fill_rect(xc, (uint16_t)ya, 1, (uint16_t)(yb - ya + 1), colour);
        y_prev = y;
    }
    font_draw_string_box(0, top, TR_X0, tag, colour, th->background, &font_small, FONT_ALIGN_LEFT);
}

/* ns with one decimal from ps */
static int ns_text(char *t, size_t n, int32_t ps)
{
    const int32_t a = ps < 0 ? -ps : ps;
    return snprintf(t, n, "%s%ld.%ld", ps < 0 ? "-" : "", (long)(a / (int32_t)PS_PER_NS), (long)((a % (int32_t)PS_PER_NS) / 100));
}

/* overshoot in mV on probe c (the calibration of the range Bus holds it on); false: no volts */
static bool over_mv(unsigned c, int32_t over_q, int32_t *mv)
{
    const uint8_t range = scope_frontend_range((uint8_t)(c + 1u));
    const float vpc = scope_cal_volts_per_count((uint8_t)(c + 1u), range);
    if (vpc <= 0.0f) return false;
    *mv = (int32_t)((float)over_q / CAN_EDGE_Q * vpc * MV_PER_V);
    return true;
}

static void edges_page(const bus_setup_t *s, const char *decoder, const theme_t *th)
{
    fpga_bus_wave_info_t wi;
    fpga_bus_wave_info(&wi);
    bus_view_t *work;
    const bus_wave_t *w = fpga_bus_wave_hold(FPGA_BUS_WAVE_READER_DISPLAY, &work);
    page_head(s, decoder, &wi, w, th);
    const bool wrap = w && ((w->win_cfg >> FPGA_CAN_WIN_WRAP) & 1u);
    const uint8_t nw = (w && w->deep) ? can_deep_win_count(&w->dst, wrap) : 0u;
    if (!w || !work || nw == 0u) {
        lcd_fill_rect(0, TR_TOP, LCD_WIDTH, (uint16_t)(SOFTKEY_BAR_Y - TR_TOP), th->background);
        font_draw_string(TR_X0, TR_TOP, !w ? "waiting for the first waveform" :
                         !w->deep ? "edges need the CAN core (this core keeps no edge windows)" : "no edge in this capture",
                         th->text_secondary, th->background, &font_small);
        if (w) fpga_bus_wave_release(FPGA_BUS_WAVE_READER_DISPLAY);
        return;
    }
    int sel = bus_screen_edge_sel();
    if (sel >= (int)nw) sel = (int)nw - 1;
    /* the first window's edge is the frame's SOF (edge 0): the others' bit is their time from it in bits */
    can_win_t *const win = &work->win;
    can_deep_win_parse(&w->win[can_deep_win_slot(&w->dst, wrap, 0) * CAN_DEEP_WIN_WORDS], 0, win);
    const uint32_t t_first = win->t_edge;
    const uint32_t bit_clks = w->rate ? FPGA_BUS_CLK_HZ / w->rate : 0u;
    const uint8_t slot = can_deep_win_slot(&w->dst, wrap, (uint8_t)sel);
    can_deep_win_parse(&w->win[slot * CAN_DEEP_WIN_WORDS], slot, win);
    can_edge_t e;
    can_edge_measure(win, &e);
    const unsigned hc = top_converter(s), lc = hc ^ 1u;
    edge_panel(TR_TOP, win->code[hc], &e.w[hc], hc ? th->ch2 : th->ch1, line_tag(s, hc), th);
    edge_panel((uint16_t)(TR_TOP + ED_PANEL_H + TR_CH_GAP), win->code[lc], &e.w[lc], lc ? th->ch2 : th->ch1,
               line_tag(s, lc), th);
    lcd_fill_rect(0, (uint16_t)(TR_TOP + ED_PANEL_H), LCD_WIDTH, TR_CH_GAP, th->background);
    /* the measurements: which edge, H's skew after L; each wire's transition, then its overshoot */
    char v[96], a[12];
    const bool into = e.w[lc].ok ? e.w[lc].post_q < e.w[lc].pre_q : (e.w[hc].ok && e.w[hc].post_q > e.w[hc].pre_q);
    const uint32_t dt = win->t_edge - t_first;
    const uint32_t bit = bit_clks ? (dt + bit_clks / 2u) / bit_clks : 0u;
    int k = snprintf(v, sizeof v, "edge %u/%u, bit %lu, %s", (unsigned)sel + 1u, (unsigned)nw, (unsigned long)bit,
                     into ? "into dominant" : "to recessive");
    const int32_t skew = can_edge_skew_ps(&e.w[lc], &e.w[hc]);
    if (skew && k < (int)sizeof v) { ns_text(a, sizeof a, skew); snprintf(v + k, sizeof v - (size_t)k, "   H after L %s ns", a); }
    line(TR_PHYS_ROW, v, th->text_primary, th);
    k = 0;
    for (unsigned i = 0; i < 2u && k < (int)sizeof v; i++) {
        const unsigned c = i ? lc : hc;
        const can_edge_wire_t *m = &e.w[c];
        if (!m->ok) continue;
        ns_text(a, sizeof a, can_edge_transition_ps(m));
        k += snprintf(v + k, sizeof v - (size_t)k, "%s%s %s %s", k ? "  " : "", line_tag(s, c),
                      m->post_q > m->pre_q ? "rise" : "fall", a);
    }
    if (k > 0 && k < (int)sizeof v) k += snprintf(v + k, sizeof v - (size_t)k, " ns");
    for (unsigned i = 0; i < 2u && k < (int)sizeof v; i++) {
        const unsigned c = i ? lc : hc;
        int32_t mv;
        if (e.w[c].ok && e.w[c].over_q > 0 && over_mv(c, e.w[c].over_q, &mv))
            k += snprintf(v + k, sizeof v - (size_t)k, "%s%s %ld", i == 0u || k == 0 ? "   over " : " ", line_tag(s, c), (long)mv);
    }
    if (k > 0 && k < (int)sizeof v && (e.w[hc].over_q > 0 || e.w[lc].over_q > 0)) snprintf(v + k, sizeof v - (size_t)k, " mV");
    if (k == 0) v[0] = '\0';
    line(TR_PHYS_ROW + 1u, v, th->text_primary, th);
    /* the windows as a list, the chosen one highlighted: each one's bit and its wires' transitions */
    int top = 0;
    if (sel >= (int)TR_LIST_ROWS) top = sel - (int)TR_LIST_ROWS + 1;
    for (unsigned r = 0; r < TR_LIST_ROWS; r++) {
        const int i = top + (int)r;
        const uint16_t bg = (i == sel) ? th->menu_selected_bg : th->background;
        if (i >= (int)nw) { row_text(TR_LIST_ROW + r, "", th->text_primary, bg); continue; }
        const uint8_t sl = can_deep_win_slot(&w->dst, wrap, (uint8_t)i);
        can_deep_win_parse(&w->win[sl * CAN_DEEP_WIN_WORDS], sl, win);
        can_edge_measure(win, &e);
        const uint32_t d2 = win->t_edge - t_first;
        k = snprintf(v, sizeof v, "%2d  bit %3lu  %+8ld ns", i + 1, (unsigned long)(bit_clks ? (d2 + bit_clks / 2u) / bit_clks : 0u),
                     (long)((int64_t)d2 * (int64_t)NS_PER_S / FPGA_BUS_CLK_HZ));
        for (unsigned j = 0; j < 2u && k < (int)sizeof v; j++) {
            const unsigned c = j ? lc : hc;
            if (!e.w[c].ok) continue;
            ns_text(a, sizeof a, can_edge_transition_ps(&e.w[c]));
            k += snprintf(v + k, sizeof v - (size_t)k, "   %s %s", line_tag(s, c), a);
        }
        row_text(TR_LIST_ROW + r, v, th->text_primary, bg);
    }
    fpga_bus_wave_release(FPGA_BUS_WAVE_READER_DISPLAY);
}

void bus_softkeys_draw(void) { softkey_bar_draw(bus_screen_bar()); }

/* ── the trigger pick page (bus_trig_screen.c) ──────────────────────────────────────────────────────────────────── */
#define TP_LABEL_W   72u                        /* "ID mask" and its value */

/* text into row i at x, the cell at index cur (if any) inverted: the cursor of an edit */
static uint16_t cells_text(unsigned i, uint16_t x, const char *t, int cur, uint16_t fg, uint16_t bg, const theme_t *th)
{
    char one[2] = { 0, 0 };
    for (int k = 0; t[k]; k++) {
        one[0] = t[k];
        const bool on = k == cur;
        const uint16_t w = font_string_width(one, &font_small);        /* the cell whole, its gaps too */
        (void)font_draw_string_box(x, row_y(i), w, one, on ? th->background : fg, on ? th->highlight : bg, &font_small,
                                   FONT_ALIGN_LEFT);
        x = (uint16_t)(x + w);
    }
    return x;
}

void bus_trig_ui_draw(bool full)
{
    const theme_t *th = theme_get();
    if (full) lcd_fill_rect(0, SB_H, LCD_WIDTH, SOFTKEY_BAR_Y - SB_H, th->background);
    const bus_setup_t s = bus_setup;
    const bus_trig_view_t v = bus_trig_view();
    char t[64], key[16];
    can_key_text(s.mid, key, sizeof key);
    const int ix = fpga_bus_catalog_find(s.mid);
    can_cat_entry_t e;
    if (ix >= 0 && fpga_bus_catalog_entry((uint32_t)ix, &e))
        snprintf(t, sizeof t, "Trigger %s: %lu of %lu frames matched", key, (unsigned long)e.matched, (unsigned long)e.frames);
    else snprintf(t, sizeof t, "Trigger %s: not seen yet", key);
    line(0, t, s.match ? th->trigger : th->text_secondary, th);
    for (uint8_t r = 0; r < BUS_TRIG_ROWS; r++) {
        const unsigned i = r + 1u;
        const bool sel = r == v.row;
        const uint16_t bg = sel ? th->menu_selected_bg : th->background;
        const int cur = sel && v.edit ? (int)v.cur : -1;
        char lab[16], val[24];
        val[0] = '\0';
        switch (r) {
        case BUS_TRIG_MATCH: snprintf(lab, sizeof lab, "Match"); snprintf(val, sizeof val, "%s", s.match ? "on" : "off"); break;
        case BUS_TRIG_ID: {
            const bool ext = (s.mid & CAN_KEY_IDE) != 0u;
            snprintf(lab, sizeof lab, "ID");
            snprintf(val, sizeof val, ext ? "%08lX%c" : "%03lX%c", (unsigned long)(s.mid & CAN_ID_EXT_MAX), ext ? 'x' : 's');
            break;
        }
        case BUS_TRIG_MASK:
            snprintf(lab, sizeof lab, "ID mask");
            if (s.mmask == CAN_KEY_MAX && cur < 0) snprintf(val, sizeof val, "all bits");
            else snprintf(val, sizeof val, "%08lX", (unsigned long)(s.mmask & CAN_ID_EXT_MAX));
            break;
        case BUS_TRIG_ERR: snprintf(lab, sizeof lab, "Errors"); prop_format(P(BUS_MERR), s.merr, val, sizeof val); break;
        default: {
            const unsigned d = r - BUS_TRIG_D0;
            snprintf(lab, sizeof lab, "Byte %u", d);
            for (unsigned b = 0; b < 8u; b++) {               /* bit 7 first: x not compared */
                const unsigned bit = 7u - b;
                const bool cmp = (s.md[d] >> (BUS_MD_MASK_SHIFT + bit)) & 1u;
                val[b] = !cmp ? 'x' : (((s.md[d] >> bit) & 1u) ? '1' : '0');
            }
            val[8] = '\0';
            break;
        }
        }
        lcd_fill_rect(0, row_y(i), BUS_LABEL_X, BUS_ROW_H, bg);
        row_box(i, BUS_LABEL_X, TP_LABEL_W, lab, th->text_secondary, bg);
        const uint16_t x0 = BUS_LABEL_X + TP_LABEL_W;
        const uint16_t x1 = cells_text(i, x0, val, cur, th->text_primary, bg, th);
        row_box(i, x1, (uint16_t)(LCD_WIDTH - x1), r >= BUS_TRIG_D0 && s.md[r - BUS_TRIG_D0] == 0u ? "  (any)" : "",
                th->text_secondary, bg);
        lcd_fill_rect(x0, (uint16_t)(row_y(i) + font_small.height), (uint16_t)(x1 - x0),
                      (uint16_t)(BUS_ROW_H - font_small.height), bg);
    }
}

void bus_ui_draw(bool full)
{
    const theme_t *th = theme_get();
    if (full) lcd_fill_rect(0, SB_H, LCD_WIDTH, SOFTKEY_BAR_Y - SB_H, th->background);
    const bus_setup_t s = bus_setup;           /* one look per paint (the executor writes it) */
    fpga_bus_stats_t st;
    fpga_bus_stats(&st);
    char a[24], d[64];

    bus_cfg_t c;
    const char *why = "";
    const bool cfg = bus_setup_cfg(&s, &c, &why);
    /* what the decoder reads: a probe, or for CAN with both wires measured the difference of them (bus_setup_cfg) */
    char on[8];
    if (cfg && c.proto == BUS_PROTO_CAN && c.diff) snprintf(on, sizeof on, "H-L");
    else                                           snprintf(on, sizeof on, "CH%u", cfg ? c.ch + 1u : 0u);
    if (!fpga_bus_active())  snprintf(d, sizeof d, "bus core not loaded");
    else if (!s.run)         snprintf(d, sizeof d, "stopped (bus.run off)");
    else if (!cfg)           snprintf(d, sizeof d, "off: %s", why);
    else {
        prop_format(c.ch ? P(BUS_CH2) : P(BUS_CH1), s.line[c.ch], a, sizeof a);
        snprintf(d, sizeof d, "%s %lu bit/s on %s (%s)%s", family_name(c.proto), (unsigned long)s.rate, on, a,
                 st.running ? "" : " not running");
    }
    const bool can = bus_setup_is_can(&s);        /* the CAN views (and their softkeys), set up or not */
    const uint8_t view = bus_setup_view_shown(&s);
    if (view == BUS_VIEW_TRACE || view == BUS_VIEW_EDGES) {
        /* the trace's status line is shared with the trigger and the run state: the decoder in short */
        const bool clocked = c.proto == BUS_PROTO_SPI || c.proto == BUS_PROTO_I2C;   /* bus.rate: the clock's */
        if (fpga_bus_active() && s.run && cfg)
            snprintf(d, sizeof d, s.rate % BIT_PER_KBIT ? (clocked ? "%s clock %lu Hz %s%s" : "%s %lu bit/s %s%s")
                                                        : (clocked ? "%s clock %lu kHz %s%s" : "%s %lu kbit/s %s%s"),
                     family_name(c.proto), (unsigned long)(s.rate % BIT_PER_KBIT ? s.rate : s.rate / BIT_PER_KBIT),
                     on, st.running ? "" : " not running");
        if (view == BUS_VIEW_EDGES) edges_page(&s, d, th);
        else                        trace_page(&s, d, th);
    }
    else if (view == BUS_VIEW_SIGNALS) signals_page(&s, d, th);
    else if (can) can_page(&s, &st, d, th);
    else          status_page(&s, &st, d, th);
}
