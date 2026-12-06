/* dsp/bus_cfg.c: a bus configuration -> the bus core's register writes, against the bus core's bench
 * (tests/bus_cfg_fixture.h: the registers its case builders write for the same settings); then the settings the core
 * cannot do. */
#include <stdio.h>
#include <string.h>
#include "bus_cfg.h"

typedef struct { bus_cfg_t cfg; unsigned n; bus_regw_t regs[BUS_CFG_REGS_MAX]; } fx_cfg_t;
#include "bus_cfg_fixture.h"

#define BUS_RATE_MIN_TEST  100u      /* bus.rate's lowest (bus_setup.h BUS_RATE_MIN) */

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
        /* nothing else, but the two registers the bench leaves at their reset (0) where a case does not need them:
         * the inversion and the glitch filter (the rows' configurations ask for the bench's: none) */
        for (unsigned i = 1; !bad && i + 1 < n; i++)
            bad = w[i].reg != FPGA_BUS_REG_FE_INV && w[i].reg != FPGA_BUS_REG_GLITCH && last_val(f->regs, f->n, w[i].reg) < 0;
        if (!bad && last_val(f->regs, f->n, FPGA_BUS_REG_FE_INV) < 0) bad = last_val(w, n, FPGA_BUS_REG_FE_INV) != 0;
        if (!bad && last_val(f->regs, f->n, FPGA_BUS_REG_GLITCH) < 0) bad = last_val(w, n, FPGA_BUS_REG_GLITCH) != 0;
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

/* The waveform's sample period: the shortest that holds BUS_WAVE_*_BITS before the trigger; the register written
 * before the enable, EN_WAVE in it, only when asked. */
static void wave(void)
{
    const uint32_t pre = bus_cfg_wave_pre(BUS_PROTO_CAN);
    CHECK(pre == BUS_WAVE_CAN_PRE && bus_cfg_wave_pre(BUS_PROTO_UART) == BUS_WAVE_PRE_RESET && BUS_WAVE_PRE_RESET == 512u);
    const uint32_t rates[] = { 125000u, 250000u, 500000u, 1000000u };
    for (unsigned i = 0; i < sizeof rates / sizeof rates[0]; i++) {
        const uint8_t sh = bus_cfg_wave_sh(BUS_PROTO_CAN, rates[i], (uint16_t)pre);
        const uint64_t need = (uint64_t)BUS_WAVE_CAN_BITS * FPGA_BUS_CLK_HZ / rates[i];
        CHECK(((uint64_t)pre << sh) >= need);                            /* holds the frame */
        CHECK(sh == 0u || ((uint64_t)pre << (sh - 1u)) < need);          /* ... and no longer than it needs */
    }
    CHECK(bus_cfg_wave_sh(BUS_PROTO_CAN, 500000u, BUS_WAVE_CAN_PRE) == 6u);   /* 512 ns, ~4 a bit: 960 samples hold 245 bits */
    CHECK(bus_cfg_wave_sh(BUS_PROTO_UART, 9600u, BUS_WAVE_PRE_RESET) == 10u); /* 40 bits = 4.17 ms; 512 << 10 = 4.19 ms */
    CHECK(bus_cfg_wave_sh(BUS_PROTO_UART, BUS_RATE_MIN_TEST, BUS_WAVE_PRE_RESET) == BUS_WAVE_SH_MAX);   /* the longest */
    CHECK(bus_cfg_wave_sh(BUS_PROTO_SPI, 0u, BUS_WAVE_PRE_RESET) == FPGA_BUS_RST_WAVE_SH);
    CHECK(bus_cfg_wave_sh(BUS_PROTO_I2C, 100000u, BUS_WAVE_PRE_RESET) == 7u);  /* 40 clocks = 400 us; 512 << 7 = 524 us */
    CHECK(bus_cfg_wave_sh(BUS_PROTO_SPI, 1000000u, BUS_WAVE_PRE_RESET) == 4u); /* 40 us; 512 << 4 = 65.5 us */
    CHECK(bus_cfg_wave_sh(BUS_PROTO_CAN, 0u, BUS_WAVE_CAN_PRE) == FPGA_BUS_RST_WAVE_SH);

    bus_cfg_t c;
    memset(&c, 0, sizeof c); c.proto = BUS_PROTO_CAN; c.rate = 500000u;
    bus_regw_t w[BUS_CFG_REGS_MAX];
    const char *why;
    unsigned n = bus_cfg_regs(&c, w, &why);
    CHECK(n > 0u && last_val(w, n, FPGA_BUS_REG_WAVE_SH) < 0 && !(w[n - 1].val & (1u << FPGA_BUS_EN_WAVE)));
    c.wave = true; c.wave_sh = 6u; c.wave_pre = BUS_WAVE_CAN_PRE;
    n = bus_cfg_regs(&c, w, &why);
    CHECK(n > 0u && last_val(w, n, FPGA_BUS_REG_WAVE_SH) == 6 && w[n - 1].reg == FPGA_BUS_REG_EN &&
          (w[n - 1].val & (1u << FPGA_BUS_EN_WAVE)) && (w[n - 1].val & (1u << FPGA_BUS_EN_CAN)));
    CHECK(last_val(w, n, FPGA_BUS_REG_WAVE_PRE) == (int)(BUS_WAVE_CAN_PRE >> FPGA_BUS_WAVE_PRE_STEP_SH));
    c.wave_pre = BUS_WAVE_CAN_PRE + 1u;                                  /* not on the register's step */
    CHECK(bus_cfg_regs(&c, w, &why) == 0u);
    c.wave_pre = BUS_WAVE_PRE_MAX + (1u << FPGA_BUS_WAVE_PRE_STEP_SH);  /* past its 8 bits */
    CHECK(bus_cfg_regs(&c, w, &why) == 0u);
    c.wave_pre = BUS_WAVE_CAN_PRE; c.wave_sh = BUS_WAVE_SH_MAX + 1u;
    CHECK(bus_cfg_regs(&c, w, &why) == 0u);
}

int main(void)
{
    against_bench();
    refused();
    wave();
    if (fails) { printf("test_bus_cfg: %d FAILED\n", fails); return 1; }
    printf("test_bus_cfg: all passed\n");
    return 0;
}
