/*
 * OpenScope 2C53T - the bus analyser from the bench shell (FEATURE_BENCHSHELL): what is not a setting.
 *
 * The Bus instrument is entered and set up through the properties like any other (`set sys.instrument bus`,
 * `set bus.ch1 canl`, `set bus.rate 500000`, `set bus.run off`; `describe bus.*`). This adds:
 *
 *   bus level 1|2      measure the line on CH1|CH2 (a capture by the bus core) and set bus.loN / bus.hiN from it
 *   bus read [N]       take up to N records from the ring and print them (the ring's one consumer for now)
 *   bus stat           the driver's counters
 */
#include "shell_bench.h"
#if FEATURE_BENCHSHELL
#include <stdlib.h>
#include <string.h>
#include "shell_parts.h"
#include "fpga_bus.h"
#include "model_shell.h"
#include "bus_setup.h"

#define BUS_READ_DEFAULT  16u                /* records `bus read` prints when not told */
#define BUS_READ_CHUNK    16u

static const char *tok(char **p)
{
    while (**p == ' ') (*p)++;
    if (!**p) return NULL;
    char *s = *p;
    while (**p && **p != ' ') (*p)++;
    if (**p) *(*p)++ = 0;
    return s;
}

static void print_rec(const bus_rec_t *r)
{
    usb_debug_printf("rec %u %02X %u %lu %lu", r->type, r->flags, r->ovr ? 1u : 0u,
                     (unsigned long)(r->ts_ext >> 32), (unsigned long)(uint32_t)r->ts_ext);
    for (unsigned i = 0; i < r->npay; i++) usb_debug_printf(" %04X", r->pay[i]);
    usb_send_str("\r\n");
}

/* The pair as bus.loN / bus.hiN, in the order that never has lo >= hi on the way (each set re-applies the decoder). */
static bool set_thresholds(unsigned ch, uint8_t lo, uint8_t hi)
{
    const uint16_t id_lo = ch ? PROP_ID_BUS_LO2 : PROP_ID_BUS_LO1, id_hi = ch ? PROP_ID_BUS_HI2 : PROP_ID_BUS_HI1;
    if (lo >= bus_setup.th_hi[ch]) return model_shell_request(id_hi, hi) && model_shell_request(id_lo, lo);
    return model_shell_request(id_lo, lo) && model_shell_request(id_hi, hi);
}

void cmd_bus(const char *args)
{
    char buf[48];
    if (strlen(args) >= sizeof buf) { usb_send_str("bus: err line too long\r\n"); return; }
    strcpy(buf, args);
    char *p = buf;
    const char *c = tok(&p);
    const char *why = "";
    if (!c) { usb_send_str("Usage: bus level 1|2 | read [N] | stat   (settings: set bus.*)\r\n"); return; }
    if (!strcmp(c, "stat")) {
        fpga_bus_stats_t s; fpga_bus_stats(&s);
        usb_debug_printf("bus: %s, tag %02X, FIFO %u words, decoder %s, ring %s\r\n",
                         fpga_bus_active() ? "core loaded" : "core not loaded", s.tag, s.depth, s.running ? "on" : "off",
                         fpga_bus_attached() ? "attached" : "none");
        usb_debug_printf("bus: polls %lu words %lu records %lu, most words in a poll %lu (%lu us), lost by the core %lu, "
                         "ring overflow %lu, no ring %lu, bad words %lu, resyncs %lu, bad counts %lu\r\n",
                         (unsigned long)s.polls, (unsigned long)s.words, (unsigned long)s.records,
                         (unsigned long)s.max_words, (unsigned long)s.max_poll_us, (unsigned long)s.lost,
                         (unsigned long)s.ring_overflow, (unsigned long)s.no_ring, (unsigned long)s.bad_words,
                         (unsigned long)s.desyncs, (unsigned long)s.bad_counts);
        return;
    }
    if (!strcmp(c, "read")) {
        const char *t = tok(&p);
        uint32_t want = t ? (uint32_t)strtoul(t, NULL, 0) : BUS_READ_DEFAULT, got = 0;
        bus_rec_t r[BUS_READ_CHUNK];
        while (got < want) {
            const uint32_t n = fpga_bus_take(r, (want - got) < BUS_READ_CHUNK ? (want - got) : BUS_READ_CHUNK);
            if (n == 0u) break;
            for (uint32_t i = 0; i < n; i++) print_rec(&r[i]);
            got += n;
        }
        usb_debug_printf("bus: %lu records\r\n", (unsigned long)got);
        return;
    }
    if (!strcmp(c, "level")) {
        const char *t = tok(&p);
        if (!t || (strcmp(t, "1") && strcmp(t, "2"))) { usb_send_str("Usage: bus level 1|2\r\n"); return; }
        const unsigned ch = (unsigned)(t[0] - '1');
        bus_level_t lv;
        if (!fpga_bus_level((uint8_t)ch, &lv, &why)) { usb_debug_printf("bus: err level: %s\r\n", why); return; }
        usb_debug_printf("bus: level CH%u: idle %u, other %u, thresholds %u..%u\r\n", ch + 1u, lv.idle, lv.other,
                         lv.th_lo, lv.th_hi);
        if (set_thresholds(ch, lv.th_lo, lv.th_hi)) usb_debug_printf("bus: ok bus.lo%u bus.hi%u set\r\n", ch + 1u, ch + 1u);
        return;
    }
    usb_send_str("bus: err unknown subcommand (bus level|read|stat; settings: set bus.*)\r\n");
}
#endif /* FEATURE_BENCHSHELL */
