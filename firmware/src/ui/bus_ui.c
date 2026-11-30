/*
 * OpenScope 2C53T - the Bus instrument's status page, painted (display task). The screen is bus_screen.c; the values
 * come from their owners (dsp/bus_setup.h, drivers/fpga_bus.h).
 */
#include "bus_screen.h"
#include "model.h"
#include "theme.h"
#include "lcd.h"
#include "font.h"
#include "status_bar.h"      /* SB_H */
#include "bus_setup.h"
#include "fpga_bus.h"

#include <stdio.h>

#define BUS_ROW_H             16u
#define BUS_LABEL_X            8u
#define BUS_VALUE_X           76u
#define BUS_TOP_Y      (SB_H + 8u)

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

/* The newest record in words: CAN as ID, length and data (and its error marks), a UART byte, else the raw words. */
static void record_text(const bus_rec_t *r, char *out, size_t n)
{
    int k;
    if (r->type == FPGA_BUS_REC_CAN && r->npay >= 3u) {
        const bool ide = (r->pay[0] >> 15) & 1u, rtr = (r->pay[0] >> 14) & 1u;
        const uint32_t id = ((uint32_t)(r->pay[0] & 0x1FFFu) << 16) | r->pay[1];
        const unsigned dlc = r->pay[2] >> 12, nd = rtr ? 0u : (dlc > FPGA_BUS_CAN_DATA_MAX ? FPGA_BUS_CAN_DATA_MAX : dlc);
        k = ide ? snprintf(out, n, "CAN %08lX [%u]%s", (unsigned long)id, dlc, rtr ? " RTR" : "")
                : snprintf(out, n, "CAN %03lX [%u]%s", (unsigned long)id, dlc, rtr ? " RTR" : "");
        /* two bytes a word, the earlier high; an odd last byte is its word's low byte (can_rx.sv) */
        for (unsigned i = 0; i < nd && 3u + i / 2u < r->npay && k > 0 && (size_t)k < n; i++) {
            const uint16_t w = r->pay[3u + i / 2u];
            const bool low = (i & 1u) || i + 1u == nd;
            k += snprintf(out + k, n - (size_t)k, " %02X", low ? (w & 0xFFu) : (w >> 8));
        }
        static const char *const err[] = { " stuff", " crc", " form", " ack" };   /* F_CAN_STUFF .. F_CAN_ACK */
        for (unsigned b = 0; b < sizeof err / sizeof err[0] && k > 0 && (size_t)k < n; b++)
            if (r->flags & (1u << b)) k += snprintf(out + k, n - (size_t)k, "%s", err[b]);
        return;
    }
    if ((r->type == FPGA_BUS_REC_UART_A || r->type == FPGA_BUS_REC_UART_B) && r->npay >= 1u) {
        snprintf(out, n, "UART %c %02X flags %02X", r->type == FPGA_BUS_REC_UART_A ? 'A' : 'B', r->pay[0] & 0xFFu, r->flags);
        return;
    }
    k = snprintf(out, n, "type %u flags %02X", r->type, r->flags);
    for (unsigned i = 0; i < r->npay && k > 0 && (size_t)k < n; i++) k += snprintf(out + k, n - (size_t)k, " %04X", r->pay[i]);
}

static void row(unsigned i, const char *label, const char *value, const theme_t *th)
{
    const uint16_t y = (uint16_t)(BUS_TOP_Y + i * BUS_ROW_H);
    lcd_fill_rect(0, y, LCD_WIDTH, BUS_ROW_H, th->background);
    font_draw_string(BUS_LABEL_X, y, label, th->text_secondary, th->background, &font_small);
    font_draw_string(BUS_VALUE_X, y, value, th->text_primary, th->background, &font_small);
}

void bus_ui_draw(bool full)
{
    const theme_t *th = theme_get();
    if (full) lcd_fill_rect(0, SB_H, LCD_WIDTH, LCD_HEIGHT - 2u * SB_H, th->background);
    const bus_setup_t s = bus_setup;           /* one look per paint (the executor writes it) */
    fpga_bus_stats_t st;
    fpga_bus_stats(&st);
    char a[24], b[24], v[64];
    unsigned i = 0;

    prop_format(P(BUS_CH1), s.line[0], a, sizeof a);
    prop_format(P(BUS_CH2), s.line[1], b, sizeof b);
    snprintf(v, sizeof v, "CH1 %s   CH2 %s", a, b);
    row(i++, "Probes", v, th);
    snprintf(v, sizeof v, "%lu bit/s", (unsigned long)s.rate);
    row(i++, "Rate", v, th);

    bus_cfg_t c;
    const char *why = "";
    if (!fpga_bus_active())          snprintf(v, sizeof v, "-");
    else if (!s.run)                 snprintf(v, sizeof v, "stopped (bus.run off)");
    else if (!bus_setup_cfg(&s, &c, &why)) snprintf(v, sizeof v, "off: %s", why);
    else snprintf(v, sizeof v, "%s on CH%u%s%s", family_name(c.proto), c.ch + 1u, c.inv ? " (inverted)" : "",
                  st.running ? "" : " (not running)");
    row(i++, "Decoder", v, th);

    if (fpga_bus_active()) snprintf(v, sizeof v, "bus core %02X, FIFO %u words%s", st.tag, st.depth,
                                    fpga_bus_attached() ? "" : ", no ring");
    else                   snprintf(v, sizeof v, "not loaded");
    row(i++, "Core", v, th);

    snprintf(v, sizeof v, "%lu, lost by the core %lu", (unsigned long)st.records, (unsigned long)st.lost);
    row(i++, "Records", v, th);
    /* Records the ring had no room for: nothing reads the ring yet but `bus read` (the catalog will). */
    snprintf(v, sizeof v, "unread, ring full %lu; resyncs %lu", (unsigned long)st.ring_overflow,
             (unsigned long)st.desyncs);
    row(i++, "Dropped", v, th);

    bus_rec_t r;
    uint32_t seq = 0;
    if (fpga_bus_last(&r, &seq)) record_text(&r, v, sizeof v);
    else                         snprintf(v, sizeof v, "-");
    row(i++, "Last", v, th);

    snprintf(v, sizeof v, "CH1 %u..%u   CH2 %u..%u", s.th_lo[0], s.th_hi[0], s.th_lo[1], s.th_hi[1]);
    row(i++, "Levels", v, th);

    i++;
    row(i, "", "MENU: Home   shell: set bus.*, bus level", th);
}

