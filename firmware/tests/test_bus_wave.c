/* dsp/bus_wave.c: a held waveform's samples placed in time, and the levels the front end makes of them. */
#include <stdio.h>
#include <string.h>
#include "bus_wave.h"
#include "bus_cfg.h"
#include "bus_units.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static bus_wave_t w;

static void index_time(void)
{
    memset(&w, 0, sizeof w);
    w.t_last = 1000000; w.sh = 6;
    const int64_t per = 64;
    CHECK(bus_wave_time(&w, BUS_WAVE_N - 1) == w.t_last);
    CHECK(bus_wave_time(&w, 0) == w.t_last - (int64_t)(BUS_WAVE_N - 1) * per);
    for (int32_t k = -3; k < (int32_t)BUS_WAVE_N + 3; k++) {
        const int64_t t = bus_wave_time(&w, k);
        CHECK(bus_wave_index(&w, t) == k);                       /* a sample's own time: that sample */
        CHECK(bus_wave_index(&w, t - 1) == k);                   /* just before it: the first at or after is it */
        CHECK(bus_wave_index(&w, t + 1) == k + 1);               /* just after it: the next */
    }
    w.sh = 0;                                                    /* one clock a sample */
    CHECK(bus_wave_index(&w, w.t_last - 5) == (int32_t)BUS_WAVE_N - 1 - 5);
    CHECK(bus_wave_index(&w, w.t_last + 7) == (int32_t)BUS_WAVE_N - 1 + 7);
}

/* CAN-L as measured on the unit (2026-11-30): recessive 185, dominant 151, thresholds 166..171; CAN-H inverted. */
static void levels(void)
{
    static uint8_t lv[BUS_WAVE_N];
    memset(&w, 0, sizeof w);
    w.th_lo[0] = 166; w.th_hi[0] = 171; w.th_lo[1] = 191; w.th_hi[1] = 194;
    for (uint32_t k = 0; k < BUS_WAVE_N; k++) { w.code[0][k] = 185; w.code[1][k] = 185; }
    w.code[0][100] = 151; w.code[0][101] = 168;                   /* dominant, then in the hysteresis band: stays 0 */
    w.code[0][102] = 172;                                          /* above hi: back to 1 */
    w.code[0][200] = 168;                                          /* in the band from 1: stays 1 */
    bus_wave_levels(&w, 0, lv);
    CHECK(lv[0] == 1 && lv[99] == 1 && lv[100] == 0 && lv[101] == 0 && lv[102] == 1 && lv[200] == 1);
    /* CAN-H, inverted: recessive 185 reads 0 at the threshold, 1 after the inversion; dominant 201 reads 0 */
    w.inv = 1u << 1;
    w.code[1][300] = 201; w.code[1][301] = 192;
    bus_wave_levels(&w, 1, lv);
    CHECK(lv[0] == 1 && lv[299] == 1 && lv[300] == 0 && lv[301] == 0 && lv[302] == 1);
    /* the first sample in the band: the level its code is nearer to */
    w.inv = 0; w.code[0][0] = 170;
    bus_wave_levels(&w, 0, lv);
    CHECK(lv[0] == 1);
    w.code[0][0] = 167;
    bus_wave_levels(&w, 0, lv);
    CHECK(lv[0] == 0);
}

/* CAN units: a frame a record, other records not units; the trigger's is the last that starts by the trigger's sample */
static void units(void)
{
    memset(&w, 0, sizeof w);
    w.t_last = 1000000; w.sh = 2; w.pre = 512; w.proto = BUS_PROTO_CAN;
    const int64_t t_pre = bus_wave_time(&w, 512);
    const uint8_t types[5] = { FPGA_BUS_REC_CAN, FPGA_BUS_REC_UART_A, FPGA_BUS_REC_CAN, FPGA_BUS_REC_CAN, FPGA_BUS_REC_CAN };
    const int64_t ts[5] = { t_pre - 4000, t_pre - 3000, t_pre - 100, t_pre, t_pre + 1 };
    for (unsigned i = 0; i < 5u; i++) { w.rec[i].type = types[i]; w.rec[i].ts_ext = ts[i]; }
    w.nrec = 5;
    bus_units_t u;
    bus_wave_units(&w, &u);
    CHECK(u.n == 4u && u.u[0].first == 0u && u.u[1].first == 2u && u.u[3].first == 4u && u.u[3].last == 4u);
    CHECK(bus_wave_trigger_unit(&w, &u) == 2);                  /* at the trigger's sample: that one */
    for (unsigned i = 0; i < 5u; i++) w.rec[i].ts_ext = t_pre + 1000 + i;
    bus_wave_units(&w, &u);
    CHECK(bus_wave_trigger_unit(&w, &u) == 0);                  /* none by then: the first */
    w.nrec = 0;
    bus_wave_units(&w, &u);
    CHECK(u.n == 0u && bus_wave_trigger_unit(&w, &u) == -1);

    /* two UARTs: each its own message across the other's bytes; a loss is a unit of its own and ends them */
    memset(w.rec, 0, sizeof w.rec);
    w.proto = BUS_PROTO_UART2; w.rate = 115200u; w.data_bits = 8u; w.parity = BUS_PARITY_NONE;
    const int64_t byte_clks = 10 * 1085;                         /* 8N1 at 115200: 1085 clocks a bit */
    const uint8_t two[6] = { FPGA_BUS_REC_UART_A, FPGA_BUS_REC_UART_B, FPGA_BUS_REC_UART_A, FPGA_BUS_REC_UART_B,
                             FPGA_BUS_REC_LOST, FPGA_BUS_REC_UART_A };
    for (unsigned i = 0; i < 6u; i++) { w.rec[i].type = two[i]; w.rec[i].npay = 1; w.rec[i].ts_ext = t_pre + byte_clks * (int64_t)(i / 2u); }
    w.nrec = 6;
    bus_wave_units(&w, &u);
    CHECK(u.n == 4u && u.u[0].first == 0u && u.u[0].last == 2u && u.u[1].first == 1u && u.u[1].last == 3u &&
          u.u[2].first == 4u && u.u[2].last == 4u && u.u[3].first == 5u);

    /* a K-line: a wake-up record is a unit of its own and ends the message before it (the bytes after it, close
     * together, are one message); on a plain UART the same record is no unit */
    memset(w.rec, 0, sizeof w.rec);
    w.proto = BUS_PROTO_KLINE; w.rate = 10400u;
    const int64_t kl_byte = 10 * 12019;                          /* 8N1 at 10400: 12019 clocks a bit */
    const struct { uint8_t type, flags; int64_t t; } kl[5] = {
        { FPGA_BUS_REC_UART_A, 0, 0 }, { FPGA_BUS_REC_UART_A, 1u << FPGA_BUS_F_UART_BRK, 40 * kl_byte },
        { FPGA_BUS_REC_KL_WAKE, 1u << FPGA_BUS_F_KL_FAST, 60 * kl_byte },
        { FPGA_BUS_REC_UART_A, 0, 61 * kl_byte }, { FPGA_BUS_REC_UART_A, 0, 62 * kl_byte + kl_byte / 2 } };
    for (unsigned i = 0; i < 5u; i++) { w.rec[i].type = kl[i].type; w.rec[i].flags = kl[i].flags; w.rec[i].npay = 1; w.rec[i].ts_ext = t_pre + kl[i].t; }
    w.nrec = 5;
    bus_wave_units(&w, &u);
    CHECK(u.n == 4u && u.u[0].last == 0u && u.u[1].first == 1u && u.u[1].last == 1u && u.u[2].first == 2u &&
          u.u[2].last == 2u && u.u[3].first == 3u && u.u[3].last == 4u);
    /* passed over: a K-line's waveform whose trigger (the sample at pre) is a break; not one triggered by a byte or
     * by the wake-up's record, not a forced one, not another bus */
    CHECK(!bus_wave_passed_over(&w));                           /* rec 0, a byte, is at the trigger */
    w.rec[0].flags = 1u << FPGA_BUS_F_UART_BRK;
    CHECK(bus_wave_passed_over(&w));
    w.forced = true;
    CHECK(!bus_wave_passed_over(&w));
    w.forced = false;
    {                                                           /* the slack's edge: within it passed over, past it shown */
        const int64_t per = 1 << w.sh, t0 = w.rec[0].ts_ext;
        w.rec[0].ts_ext = t_pre + BUS_WAVE_TRIG_SLACK * per;        CHECK(bus_wave_passed_over(&w));
        w.rec[0].ts_ext = t_pre - BUS_WAVE_TRIG_SLACK * per;        CHECK(bus_wave_passed_over(&w));
        w.rec[0].ts_ext = t_pre + (BUS_WAVE_TRIG_SLACK + 1) * per;  CHECK(!bus_wave_passed_over(&w));
        w.rec[0].ts_ext = t_pre - (BUS_WAVE_TRIG_SLACK + 1) * per;  CHECK(!bus_wave_passed_over(&w));
        w.rec[0].ts_ext = t0;
    }
    w.rec[0].type = FPGA_BUS_REC_KL_WAKE; w.rec[0].flags = 1u << FPGA_BUS_F_KL_FAST;
    CHECK(!bus_wave_passed_over(&w));                           /* the wake-up record itself: shown */
    w.rec[0].type = FPGA_BUS_REC_UART_A; w.rec[0].flags = 1u << FPGA_BUS_F_UART_BRK;
    w.proto = BUS_PROTO_UART;
    CHECK(!bus_wave_passed_over(&w));                           /* a plain UART's break is shown */
    w.rec[0].flags = 0;
    bus_wave_units(&w, &u);
    CHECK(u.n == 3u && u.u[2].first == 3u && u.u[2].last == 4u);

    /* SPI frames: up to the end or a partial word, a first word beginning one; an end with no word open is none */
    const struct { uint8_t type, flags; } spi[7] = {
        { FPGA_BUS_REC_SPI_WORD, 1u << FPGA_BUS_F_SPI_FIRST }, { FPGA_BUS_REC_SPI_WORD, 0 }, { FPGA_BUS_REC_SPI_END, 0 },
        { FPGA_BUS_REC_SPI_WORD, 1u << FPGA_BUS_F_SPI_FIRST }, { FPGA_BUS_REC_SPI_WORD, 1u << FPGA_BUS_F_SPI_PART },
        { FPGA_BUS_REC_SPI_END, 0 }, { FPGA_BUS_REC_SPI_WORD, 0 } };
    memset(w.rec, 0, sizeof w.rec);
    for (unsigned i = 0; i < 7u; i++) { w.rec[i].type = spi[i].type; w.rec[i].flags = spi[i].flags; w.rec[i].ts_ext = t_pre + 1000 * (int64_t)i; }
    w.nrec = 7; w.proto = BUS_PROTO_SPI;
    bus_wave_units(&w, &u);
    CHECK(u.n == 3u && u.u[0].first == 0u && u.u[0].last == 2u && u.u[1].first == 3u && u.u[1].last == 4u &&
          u.u[2].first == 6u && u.u[2].last == 6u);
    /* I2C transactions: START to STOP, a repeated START within; bytes whose START was before the samples make one */
    const struct { uint8_t type, flags; } i2c[8] = {
        { FPGA_BUS_REC_I2C_BYTE, 0 }, { FPGA_BUS_REC_I2C_STOP, 0 }, { FPGA_BUS_REC_I2C_STOP, 0 },
        { FPGA_BUS_REC_I2C_BYTE, (1u << FPGA_BUS_F_I2C_START) | (1u << FPGA_BUS_F_I2C_ADDR) },
        { FPGA_BUS_REC_I2C_BYTE, (1u << FPGA_BUS_F_I2C_RSTART) | (1u << FPGA_BUS_F_I2C_ADDR) },
        { FPGA_BUS_REC_I2C_BYTE, 0 }, { FPGA_BUS_REC_I2C_STOP, 0 },
        { FPGA_BUS_REC_I2C_BYTE, (1u << FPGA_BUS_F_I2C_START) | (1u << FPGA_BUS_F_I2C_ADDR) } };
    for (unsigned i = 0; i < 8u; i++) { w.rec[i].type = i2c[i].type; w.rec[i].flags = i2c[i].flags; w.rec[i].ts_ext = t_pre + 1000 * (int64_t)i; }
    w.nrec = 8; w.proto = BUS_PROTO_I2C;
    bus_wave_units(&w, &u);
    CHECK(u.n == 3u && u.u[0].first == 0u && u.u[0].last == 1u && u.u[1].first == 3u && u.u[1].last == 6u &&
          u.u[2].first == 7u && u.u[2].last == 7u);
}

int main(void)
{
    index_time();
    levels();
    units();
    if (fails) { printf("test_bus_wave: %d FAILED\n", fails); return 1; }
    printf("test_bus_wave: all passed\n");
    return 0;
}
