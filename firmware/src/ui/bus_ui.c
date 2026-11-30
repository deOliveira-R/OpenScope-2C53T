/*
 * OpenScope 2C53T - the Bus instrument's page, painted (display task). The screen is bus_screen.c; the values come
 * from their owners (dsp/bus_setup.h, drivers/fpga_bus.h, the CAN catalog dsp/can_catalog.h).
 *
 * CAN: the decoder in one line, the match trigger in the next, then the catalog, one ID a row in the order the IDs
 * came: frames, mean period and its spread (jitter), the newest data with the bits that have moved lit; an ID with
 * errors in the warning colour; the trigger's ID marked. Other buses: the decoder, the counts and the newest record.
 */
#include "bus_screen.h"
#include "model.h"
#include "theme.h"
#include "lcd.h"
#include "font.h"
#include "status_bar.h"      /* SB_H */
#include "bus_setup.h"
#include "fpga_bus.h"
#include "can_catalog.h"

#include <stdio.h>

#define BUS_ROW_H             14u      /* font_small (12 px) and a 2 px gap */
#define BUS_TOP_Y      (SB_H + 2u)
#define BUS_ROWS       ((LCD_HEIGHT - 2u * SB_H - 4u) / BUS_ROW_H)
#define BUS_LABEL_X            4u
#define BUS_VALUE_X           76u

/* the catalog's columns (font_small: hex digits ~7 px) */
#define COL_ID_X               4u      /* "18DAF110x" */
#define COL_FRAMES_R         102u      /* right edges */
#define COL_PERIOD_R         138u
#define COL_JITTER_R         166u
#define COL_DATA_X           172u      /* 8 bytes, COL_BYTE_W apart (two digits and a gap): the last ends by 316 */
#define COL_BYTE_W            18u
#define CAT_HEAD_ROWS          3u      /* decoder, trigger, column titles */
#define CAT_FOOT_ROWS          2u      /* counts, keys */
#define CAT_LIST_ROWS        (BUS_ROWS - CAT_HEAD_ROWS - CAT_FOOT_ROWS)

#define CYCLES_PER_US   (FPGA_BUS_CLK_HZ / 1000000u)
#define US_PER_MS       1000u
#define MS_SHOW_DECIMALS_BELOW  100000u   /* periods under 100 ms with 2 decimals, longer ones whole */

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
    default:              return "?";
    }
}

/* cycles as milliseconds: "12.34" under MS_SHOW_DECIMALS_BELOW us, else whole */
static void ms_text(uint32_t cycles, char *out, size_t n)
{
    const uint32_t us = cycles / CYCLES_PER_US;
    if (us < MS_SHOW_DECIMALS_BELOW) snprintf(out, n, "%lu.%02lu", (unsigned long)(us / US_PER_MS),
                                              (unsigned long)((us % US_PER_MS) / 10u));
    else                             snprintf(out, n, "%lu", (unsigned long)(us / US_PER_MS));
}

/* The newest record in words (not CAN: the CAN page shows the catalog): a UART byte, else the raw words. */
static void record_text(const bus_rec_t *r, char *out, size_t n)
{
    int k;
    can_frame_t f;
    if (can_frame_from_rec(r, &f)) {
        char key[12];
        can_key_text(f.key, key, sizeof key);
        k = snprintf(out, n, "CAN %s [%u]%s", key, f.dlc, f.rtr ? " RTR" : "");
        for (unsigned i = 0; i < f.ndata && k > 0 && (size_t)k < n; i++) k += snprintf(out + k, n - (size_t)k, " %02X", f.data[i]);
        return;
    }
    if ((r->type == FPGA_BUS_REC_UART_A || r->type == FPGA_BUS_REC_UART_B) && r->npay >= 1u) {
        snprintf(out, n, "UART %c %02X flags %02X", r->type == FPGA_BUS_REC_UART_A ? 'A' : 'B', r->pay[0] & 0xFFu, r->flags);
        return;
    }
    k = snprintf(out, n, "type %u flags %02X", r->type, r->flags);
    for (unsigned i = 0; i < r->npay && k > 0 && (size_t)k < n; i++) k += snprintf(out + k, n - (size_t)k, " %04X", r->pay[i]);
}

static uint16_t row_y(unsigned i) { return (uint16_t)(BUS_TOP_Y + i * BUS_ROW_H); }

static void row_clear(unsigned i, uint16_t bg)
{
    lcd_fill_rect(0, row_y(i), LCD_WIDTH, BUS_ROW_H, bg);
}

static void row(unsigned i, const char *label, const char *value, const theme_t *th)
{
    row_clear(i, th->background);
    font_draw_string(BUS_LABEL_X, row_y(i), label, th->text_secondary, th->background, &font_small);
    font_draw_string(BUS_VALUE_X, row_y(i), value, th->text_primary, th->background, &font_small);
}

static void line(unsigned i, const char *text, uint16_t fg, const theme_t *th)
{
    row_clear(i, th->background);
    font_draw_string(BUS_LABEL_X, row_y(i), text, fg, th->background, &font_small);
}

static uint32_t errs_of(const can_cat_entry_t *e)
{
    uint32_t n = 0;
    for (unsigned k = 0; k < CAN_ERR_KINDS; k++) n += e->err[k];
    return n;
}

static void cat_row(unsigned i, const can_cat_entry_t *e, bool selected, const theme_t *th)
{
    const uint16_t bg = selected ? th->menu_selected_bg : th->background;
    const uint16_t y = row_y(i);
    char t[16];
    row_clear(i, bg);
    can_key_text(e->key, t, sizeof t);
    font_draw_string(COL_ID_X, y, t, errs_of(e) ? th->warning : th->text_primary, bg, &font_small);
    snprintf(t, sizeof t, "%lu", (unsigned long)e->frames);
    font_draw_string_right(COL_FRAMES_R, y, t, th->text_primary, bg, &font_small);
    if (e->periods) {
        ms_text(can_cat_period(e), t, sizeof t);
        font_draw_string_right(COL_PERIOD_R, y, t, th->text_primary, bg, &font_small);
        ms_text(can_cat_jitter(e), t, sizeof t);
        font_draw_string_right(COL_JITTER_R, y, t, th->text_secondary, bg, &font_small);
    }
    if (!e->has_data) {
        font_draw_string(COL_DATA_X, y, e->rtr ? "remote" : "-", th->text_secondary, bg, &font_small);
        return;
    }
    for (unsigned b = 0; b < e->ndata; b++) {
        snprintf(t, sizeof t, "%02X", e->data[b]);
        font_draw_string((uint16_t)(COL_DATA_X + b * COL_BYTE_W), y, t,
                         e->changed[b] ? th->highlight : th->text_primary, bg, &font_small);
    }
}

/* the catalog's rows: the trigger's ID kept in view */
static void catalog_rows(unsigned first_row, const bus_setup_t *s, const can_cat_head_t *h, const theme_t *th)
{
    const int sel = s->match ? fpga_bus_catalog_find(s->mid) : -1;
    uint32_t top = 0;
    if (sel >= (int)CAT_LIST_ROWS) top = (uint32_t)sel - CAT_LIST_ROWS + 1u;
    for (unsigned r = 0; r < CAT_LIST_ROWS; r++) {
        const uint32_t i = top + r;
        can_cat_entry_t e;
        if (i < h->n && fpga_bus_catalog_entry(i, &e)) cat_row(first_row + r, &e, (int)i == sel, th);
        else row_clear(first_row + r, th->background);
    }
}

static void can_page(const bus_setup_t *s, const fpga_bus_stats_t *st, const char *decoder, const theme_t *th)
{
    char v[112], key[12];                      /* the decoder's text (64) and the counts */
    can_cat_head_t h;
    const bool have = fpga_bus_catalog_head(&h);
    unsigned i = 0;
    snprintf(v, sizeof v, "%s   IDs %lu   frames %lu", decoder, have ? (unsigned long)h.n : 0ul,
             have ? (unsigned long)h.frames : 0ul);   /* the catalog's own count: the rows add up to it */
    line(i++, v, th->text_primary, th);

    if (!s->match) {
        snprintf(v, sizeof v, "Trigger off   (UP/DOWN: step it through the IDs)");
    } else {
        can_key_text(s->mid, key, sizeof key);
        char m[12];
        prop_format(P(BUS_MERR), s->merr, m, sizeof m);
        const int sel = fpga_bus_catalog_find(s->mid);
        can_cat_entry_t e;
        if (sel >= 0 && fpga_bus_catalog_entry((uint32_t)sel, &e))
            snprintf(v, sizeof v, "Trigger %s %s: %lu of %lu matched; errors %lu/%lu/%lu/%lu", key, m,
                     (unsigned long)e.matched, (unsigned long)e.frames, (unsigned long)e.err[FPGA_BUS_F_CAN_STUFF],
                     (unsigned long)e.err[FPGA_BUS_F_CAN_CRC], (unsigned long)e.err[FPGA_BUS_F_CAN_FORM],
                     (unsigned long)e.err[FPGA_BUS_F_CAN_ACK]);
        else
            snprintf(v, sizeof v, "Trigger %s %s: not seen yet", key, m);
    }
    line(i++, v, s->match ? th->trigger : th->text_secondary, th);

    row_clear(i, th->background);
    const uint16_t y = row_y(i++);
    font_draw_string(COL_ID_X, y, "ID", th->text_secondary, th->background, &font_small);
    font_draw_string_right(COL_FRAMES_R, y, "frames", th->text_secondary, th->background, &font_small);
    font_draw_string_right(COL_PERIOD_R, y, "ms", th->text_secondary, th->background, &font_small);
    font_draw_string_right(COL_JITTER_R, y, "+-", th->text_secondary, th->background, &font_small);
    font_draw_string(COL_DATA_X, y, "data (moved: lit)", th->text_secondary, th->background, &font_small);

    if (have) catalog_rows(i, s, &h, th);
    else for (unsigned r = 0; r < CAT_LIST_ROWS; r++) row_clear(i + r, th->background);
    i += CAT_LIST_ROWS;

    snprintf(v, sizeof v, "no ID (broken) %lu   full %lu   lost %lu   resyncs %lu",
             have ? (unsigned long)h.malformed : 0ul, have ? (unsigned long)h.full : 0ul,
             (unsigned long)st->lost, (unsigned long)st->desyncs);
    line(i++, v, th->text_secondary, th);
    snprintf(v, sizeof v, "UP/DN: ID   TRIGGER: on/off   OK: mark (%u)   MENU: Home", fpga_bus_marks());
    line(i, v, th->text_secondary, th);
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
    i++;
    row(i, "", "MENU: Home   shell: set bus.*, bus level", th);
}

void bus_ui_draw(bool full)
{
    const theme_t *th = theme_get();
    if (full) lcd_fill_rect(0, SB_H, LCD_WIDTH, LCD_HEIGHT - 2u * SB_H, th->background);
    const bus_setup_t s = bus_setup;           /* one look per paint (the executor writes it) */
    fpga_bus_stats_t st;
    fpga_bus_stats(&st);
    char a[24], d[64];

    bus_cfg_t c;
    const char *why = "";
    const bool cfg = bus_setup_cfg(&s, &c, &why);
    if (!fpga_bus_active())  snprintf(d, sizeof d, "bus core not loaded");
    else if (!s.run)         snprintf(d, sizeof d, "stopped (bus.run off)");
    else if (!cfg)           snprintf(d, sizeof d, "off: %s", why);
    else {
        prop_format(c.ch ? P(BUS_CH2) : P(BUS_CH1), s.line[c.ch], a, sizeof a);
        snprintf(d, sizeof d, "%s %lu bit/s on CH%u (%s)%s", family_name(c.proto), (unsigned long)s.rate, c.ch + 1u, a,
                 st.running ? "" : " not running");
    }
    if (cfg && c.proto == BUS_PROTO_CAN) can_page(&s, &st, d, th);
    else                                  status_page(&s, &st, d, th);
}
