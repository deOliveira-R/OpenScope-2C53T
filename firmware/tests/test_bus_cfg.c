/* dsp/bus_cfg.c: a bus configuration -> the bus core's register writes, against the bus core's bench
 * (tests/bus_cfg_fixture.h: the registers its case builders write for the same settings); then the settings the core
 * cannot do. */
#include <stdio.h>
#include <string.h>
#include "bus_cfg.h"

typedef struct { bus_cfg_t cfg; unsigned n; bus_regw_t regs[BUS_CFG_REGS_MAX]; } fx_cfg_t;
#include "bus_cfg_fixture.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* the last value c's writes give reg; -1 if none */
static int last_val(const bus_regw_t *w, unsigned n, uint8_t reg)
{
    int v = -1;
    for (unsigned i = 0; i < n; i++) if (w[i].reg == reg) v = w[i].val;
    return v;
}

static void against_bench(void)
{
    for (unsigned k = 0; k < sizeof fx_cfg / sizeof fx_cfg[0]; k++) {
        const fx_cfg_t *f = &fx_cfg[k];
        bus_regw_t w[BUS_CFG_REGS_MAX];
        const char *why = NULL;
        const unsigned n = bus_cfg_regs(&f->cfg, w, &why);
        int bad = n < 2u || w[0].reg != FPGA_BUS_REG_EN || w[0].val != 0u ||                    /* decoders off first */
                  w[n - 1].reg != FPGA_BUS_REG_EN || w[n - 1].val != f->regs[f->n - 1].val;    /* the bench's enable last */
        for (unsigned i = 0; !bad && i < f->n; i++)                     /* every register the bench writes, its value */
            bad = last_val(w, n, f->regs[i].reg) != f->regs[i].val;
        for (unsigned i = 1; !bad && i + 1 < n; i++)                    /* nothing else, but the inversion register */
            bad = w[i].reg != FPGA_BUS_REG_FE_INV && last_val(f->regs, f->n, w[i].reg) < 0;
        if (!bad && last_val(f->regs, f->n, FPGA_BUS_REG_FE_INV) < 0) bad = last_val(w, n, FPGA_BUS_REG_FE_INV) != 0;
        if (bad) {
            printf("FAIL row %u (proto %d): %s\n  ours:", k, f->cfg.proto, why);
            for (unsigned i = 0; i < n; i++) printf(" %02X=%02X", w[i].reg, w[i].val);
            printf("\n  bench:");
            for (unsigned i = 0; i < f->n; i++) printf(" %02X=%02X", f->regs[i].reg, f->regs[i].val);
            printf("\n");
            fails++;
        }
    }
    printf("bench rows: %u\n", (unsigned)(sizeof fx_cfg / sizeof fx_cfg[0]));
}

static void refused(void)
{
    bus_regw_t w[BUS_CFG_REGS_MAX];
    const char *why;
    bus_cfg_t c;
    memset(&c, 0, sizeof c); c.proto = BUS_PROTO_UART; c.rate = 0; c.data_bits = 8;
    CHECK(bus_cfg_regs(&c, w, &why) == 0 && why[0]);                    /* no rate */
    c.rate = 115200; c.data_bits = 9;
    CHECK(bus_cfg_regs(&c, w, &why) == 0);                               /* 9 data bits */
    c.data_bits = 8; c.rate = 300;                                       /* 300 baud at the full sample rate: > 16 bits */
    CHECK(bus_cfg_regs(&c, w, &why) == 0);
    c.sen_sh = 4;                                                        /* ... fits at 2^4 */
    CHECK(bus_cfg_regs(&c, w, &why) > 0);
    memset(&c, 0, sizeof c); c.proto = BUS_PROTO_CAN; c.rate = 83333;    /* no whole time quantum */
    CHECK(bus_cfg_regs(&c, w, &why) == 0);
    c.rate = 2000000;                                                    /* a tq of 2.5 clocks */
    CHECK(bus_cfg_regs(&c, w, &why) == 0);
    c.rate = 10000;                                                      /* tq 500 sample ticks: over the prescaler */
    CHECK(bus_cfg_regs(&c, w, &why) == 0);
    memset(&c, 0, sizeof c); c.proto = BUS_PROTO_SPI; c.spi_gap_ns = 1000000;   /* 1 ms: 125000 ticks */
    CHECK(bus_cfg_regs(&c, w, &why) == 0);
    c.sen_sh = 2;
    CHECK(bus_cfg_regs(&c, w, &why) > 0);
    memset(&c, 0, sizeof c); c.proto = BUS_PROTO_UART; c.rate = 9600; c.data_bits = 8; c.ch = 2;
    CHECK(bus_cfg_regs(&c, w, &why) == 0);                               /* no converter C */
    c.ch = 0; c.proto = (bus_proto_t)99;
    CHECK(bus_cfg_regs(&c, w, &why) == 0);
    /* halves round to even, as Python's round() */
    CHECK(bus_cfg_div_round(5, 2) == 2 && bus_cfg_div_round(7, 2) == 4 && bus_cfg_div_round(11, 4) == 3 && bus_cfg_div_round(9, 4) == 2);
}

int main(void)
{
    against_bench();
    refused();
    if (fails) { printf("test_bus_cfg: %d FAILED\n", fails); return 1; }
    printf("test_bus_cfg: all passed\n");
    return 0;
}
