/*
 * OpenScope 2C53T - the bus analyser core from the bench shell (FEATURE_BENCHSHELL): load it, configure a decoder,
 * measure a line's levels, read the records (fpga_bus.h). The first route to Bus mode; the instrument comes later.
 *
 *   bus on | off                      load the bus core from the flash slot | the capture core again
 *   bus uart  A|B BAUD [odd|even] [7] [edge] [sh N]
 *   bus kline A|B BAUD [sh N]
 *   bus can   A|B RATE [inv] [sh N]
 *   bus spi   A|B MODE [lsb] [gap US] [sh N]        (the converter SCK is on)
 *   bus i2c   A|B [glitch N] [sh N]                  (the converter SCL is on)
 *   bus level A|B                     measure the line's levels, set its thresholds from them
 *   bus th    A|B LO HI               set a converter's thresholds by hand
 *   bus stop                          decoders off
 *   bus read [N]                      take up to N records from the ring and print them
 *   bus stat                          counters
 */
#include "shell_bench.h"
#if FEATURE_BENCHSHELL
#include <stdlib.h>
#include <string.h>
#include "shell_parts.h"
#include "fpga_bus.h"

#define BUS_READ_DEFAULT  16u                /* records `bus read` prints when not told */
#define BUS_READ_CHUNK    16u

/* the shell's view: thresholds per converter (codes), last configuration */
static uint8_t sh_th_lo[2] = { FPGA_BUS_RST_TH_LO, FPGA_BUS_RST_TH_LO };
static uint8_t sh_th_hi[2] = { FPGA_BUS_RST_TH_HI, FPGA_BUS_RST_TH_HI };
static bus_cfg_t sh_cfg;
static bool sh_cfg_set;

static const char *tok(char **p)
{
    while (**p == ' ') (*p)++;
    if (!**p) return NULL;
    char *s = *p;
    while (**p && **p != ' ') (*p)++;
    if (**p) *(*p)++ = 0;
    return s;
}

static int conv(const char *t) { return (t && (t[0] == 'A' || t[0] == 'a') && !t[1]) ? 0 : (t && (t[0] == 'B' || t[0] == 'b') && !t[1]) ? 1 : -1; }

static void report(bool ok, const char *what, const char *why)
{
    if (ok) usb_debug_printf("bus: ok %s\r\n", what);
    else    usb_debug_printf("bus: err %s: %s\r\n", what, why);
}

static void configure(void)
{
    const char *why = "";
    const bool ok = fpga_bus_configure(&sh_cfg, sh_th_lo, sh_th_hi, &why);
    if (ok) sh_cfg_set = true;
    report(ok, "configured, decoder on", why);
}

static void print_rec(const bus_rec_t *r)
{
    usb_debug_printf("rec %u %02X %u %lu %lu", r->type, r->flags, r->ovr ? 1u : 0u,
                     (unsigned long)(r->ts_ext >> 32), (unsigned long)(uint32_t)r->ts_ext);
    for (unsigned i = 0; i < r->npay; i++) usb_debug_printf(" %04X", r->pay[i]);
    usb_send_str("\r\n");
}

void cmd_bus(const char *args)
{
    char buf[96];
    if (strlen(args) >= sizeof buf) { usb_send_str("bus: err line too long\r\n"); return; }
    strcpy(buf, args);
    char *p = buf;
    const char *c = tok(&p);
    const char *why = "";
    if (!c) { usb_send_str("Usage: bus on|off|uart|kline|can|spi|i2c|level|th|stop|read|stat (see help)\r\n"); return; }
    if (!strcmp(c, "on"))  { report(fpga_bus_enter(&why), "bus core loaded", why); return; }
    if (!strcmp(c, "off")) { report(fpga_bus_exit(&why), "capture core loaded", why); return; }
    if (!strcmp(c, "stop")) { report(fpga_bus_stop(&why), "decoders off", why); return; }
    if (!strcmp(c, "stat")) {
        fpga_bus_stats_t s; fpga_bus_stats(&s);
        usb_debug_printf("bus: %s, tag %02X, FIFO %u words, decoder %s\r\n", fpga_bus_active() ? "core loaded" : "core not loaded",
                         s.tag, s.depth, s.running ? "on" : "off");
        usb_debug_printf("bus: polls %lu words %lu records %lu, most words in a poll %lu (%lu us), lost by the core %lu, ring overflow %lu, "
                         "bad words %lu, resyncs %lu, bad counts %lu\r\n",
                         (unsigned long)s.polls, (unsigned long)s.words, (unsigned long)s.records, (unsigned long)s.max_words,
                         (unsigned long)s.max_poll_us, (unsigned long)s.lost, (unsigned long)s.ring_overflow,
                         (unsigned long)s.bad_words, (unsigned long)s.desyncs, (unsigned long)s.bad_counts);
        usb_debug_printf("bus: thresholds A %u..%u B %u..%u\r\n", sh_th_lo[0], sh_th_hi[0], sh_th_lo[1], sh_th_hi[1]);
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
    if (!strcmp(c, "th") || !strcmp(c, "level")) {
        const int ch = conv(tok(&p));
        if (ch < 0) { usb_send_str("bus: err converter A or B\r\n"); return; }
        if (!strcmp(c, "th")) {
            const char *a = tok(&p), *b = tok(&p);
            if (!a || !b) { usb_send_str("Usage: bus th A|B LO HI\r\n"); return; }
            const unsigned lo = (unsigned)strtoul(a, NULL, 0), hi = (unsigned)strtoul(b, NULL, 0);
            if (lo >= hi || hi > 255u) { usb_send_str("bus: err LO < HI <= 255\r\n"); return; }
            sh_th_lo[ch] = (uint8_t)lo; sh_th_hi[ch] = (uint8_t)hi;
            usb_debug_printf("bus: ok thresholds %c %u..%u%s\r\n", 'A' + ch, lo, hi, sh_cfg_set ? "" : " (used at the next configuration)");
            if (sh_cfg_set) configure();
            return;
        }
        bus_level_t lv;
        if (!fpga_bus_level((uint8_t)ch, &lv, &why)) { report(false, "level", why); return; }
        sh_th_lo[ch] = lv.th_lo; sh_th_hi[ch] = lv.th_hi;
        usb_debug_printf("bus: ok level %c: idle %u, other %u, thresholds %u..%u\r\n", 'A' + ch, lv.idle, lv.other, lv.th_lo, lv.th_hi);
        if (sh_cfg_set) configure();
        return;
    }
    /* a decoder: bus PROTO A|B [RATE|MODE] [options] */
    bus_cfg_t k;
    memset(&k, 0, sizeof k);
    k.data_bits = 8;
    if      (!strcmp(c, "uart"))  k.proto = BUS_PROTO_UART;
    else if (!strcmp(c, "kline")) k.proto = BUS_PROTO_KLINE;
    else if (!strcmp(c, "can"))   k.proto = BUS_PROTO_CAN;
    else if (!strcmp(c, "spi"))   k.proto = BUS_PROTO_SPI;
    else if (!strcmp(c, "i2c"))   k.proto = BUS_PROTO_I2C;
    else { usb_send_str("bus: err unknown subcommand\r\n"); return; }
    const int ch = conv(tok(&p));
    if (ch < 0) { usb_send_str("bus: err converter A or B\r\n"); return; }
    k.ch = (uint8_t)ch;
    if (k.proto != BUS_PROTO_I2C) {
        const char *v = tok(&p);
        if (!v) { usb_send_str("bus: err a rate (SPI: a mode 0..3)\r\n"); return; }
        if (k.proto == BUS_PROTO_SPI) k.spi_mode = (uint8_t)(strtoul(v, NULL, 0) & 3u);
        else k.rate = (uint32_t)strtoul(v, NULL, 0);
    }
    k.spi_gap_ns = 5000u;                     /* SPI: 5 us of still SCK ends a frame unless told (the bench's default) */
    for (const char *o; (o = tok(&p)) != NULL; ) {
        if      (!strcmp(o, "odd"))  k.parity = BUS_PARITY_ODD;
        else if (!strcmp(o, "even")) k.parity = BUS_PARITY_EVEN;
        else if (!strcmp(o, "7"))    k.data_bits = 7;
        else if (!strcmp(o, "edge")) k.at_edge = true;
        else if (!strcmp(o, "inv"))  k.inv = true;
        else if (!strcmp(o, "lsb"))  k.spi_lsb = true;
        else if (!strcmp(o, "sh"))     { const char *v = tok(&p); k.sen_sh = v ? (uint8_t)strtoul(v, NULL, 0) : 0; }
        else if (!strcmp(o, "gap"))    { const char *v = tok(&p); k.spi_gap_ns = v ? (uint32_t)strtoul(v, NULL, 0) * 1000u : 0; }
        else if (!strcmp(o, "glitch")) { const char *v = tok(&p); k.i2c_glitch = v ? (uint8_t)strtoul(v, NULL, 0) : 0; }
        else { usb_debug_printf("bus: err unknown option '%s'\r\n", o); return; }
    }
    sh_cfg = k;
    configure();
}
#endif /* FEATURE_BENCHSHELL */
