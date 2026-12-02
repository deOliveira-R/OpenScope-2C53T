/* dsp/bus_wave.c: a held waveform's samples placed in time, and the levels the front end makes of them. */
#include <stdio.h>
#include <string.h>
#include "bus_wave.h"
#include "bus_cfg.h"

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
