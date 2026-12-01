/* dsp/bus_level.c and dsp/bus_ident.h: the levels and thresholds of a bus line from a capture (the shapes of the
 * captures taken on the unit), and the bus core's identity reply. */
#include <stdio.h>
#include <string.h>
#include "bus_level.h"
#include "bus_ident.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

#define N 1024u
static uint8_t buf[2u * N];

/* idle at a +/- 1 code, other at b +/- 1 for n_other samples spread over the capture, edges between */
static void line(uint8_t *out, uint32_t stride, unsigned a, unsigned b, unsigned n_other)
{
    for (uint32_t i = 0; i < N; i++) out[i * stride] = (uint8_t)(a + (i % 3u) - 1u);
    for (uint32_t k = 0; k < n_other; k++) {
        const uint32_t i = (k * 7u) % N;
        out[i * stride] = (uint8_t)(b + (k % 3u) - 1u);
    }
}

static void check_between(bus_level_t r, unsigned lo, unsigned hi)
{
    CHECK(r.ok && r.th_lo < r.th_hi && r.th_lo > lo + 1u && r.th_hi < hi - 1u);
    CHECK(r.th_hi - r.th_lo >= BUS_LEVEL_HYST_MIN);
}

int main(void)
{
    bus_level_t r;
    /* CANL on the unit: recessive 185, dominant 150, a frame in the capture */
    line(buf, 1, 185, 150, 300); r = bus_level_find(buf, N, 1);
    CHECK(r.idle >= 184 && r.idle <= 186 && r.other >= 149 && r.other <= 151); check_between(r, 151, 184);
    /* CANH: recessive 185, dominant 201 (a 16-code swing) */
    line(buf, 1, 185, 201, 300); r = bus_level_find(buf, N, 1);
    check_between(r, 186, 200);
    CHECK(r.th_lo >= 191 && r.th_hi <= 196);                    /* what worked on the unit: 191 / 196 */
    /* a UART idle high at 210, 0 V at 126, a few bytes only */
    line(buf, 1, 210, 126, 40); r = bus_level_find(buf, N, 1);
    CHECK(r.idle >= 209 && r.other <= 127); check_between(r, 127, 209);
    /* every other byte of an interleaved capture (op 13 sends pairs A, B): stride 2 */
    line(buf, 2, 120, 200, 200); line(buf + 1, 2, 60, 60, 0); r = bus_level_find(buf, N, 2);
    CHECK(r.ok && r.idle >= 119 && r.idle <= 121);
    r = bus_level_find(buf + 1, N, 2); CHECK(!r.ok);            /* the flat line: no second level */
    /* noise alone: no level */
    line(buf, 1, 128, 128, 0); r = bus_level_find(buf, N, 1); CHECK(!r.ok);
    /* a second level with too few samples (one edge passing): none */
    line(buf, 1, 185, 150, 2); r = bus_level_find(buf, N, 1); CHECK(!r.ok);
    /* a swing just under the minimum: none; at the minimum: found */
    line(buf, 1, 100, 100 + BUS_LEVEL_MIN_SWING - 1, 300); r = bus_level_find(buf, N, 1); CHECK(!r.ok || r.other - r.idle >= BUS_LEVEL_MIN_SWING);
    memset(buf, 100, N); for (unsigned i = 0; i < 300; i++) buf[i * 3] = 100 + BUS_LEVEL_MIN_SWING;
    r = bus_level_find(buf, N, 1); CHECK(r.ok && r.th_lo >= 100 && r.th_hi <= 100 + BUS_LEVEL_MIN_SWING);
    CHECK(!bus_level_find(buf, N, 0).ok);
    CHECK(!bus_level_offscale(&r));                              /* the lines above sit inside the range */
    /* off-scale (unit #2, CAN-H at 500 mV/div: idle 240, dominant 255): levels found, and the rail counted */
    line(buf, 1, 240, 240, 0);
    for (unsigned k = 0; k < 100; k++) buf[(k * 7u) % N] = BUS_LEVEL_RAIL_HI;   /* clipped flat, no +/- 1 past 255 */
    r = bus_level_find(buf, N, 1); CHECK(r.ok && r.other == BUS_LEVEL_RAIL_HI && bus_level_offscale(&r));
    /* all of it past the range (200 mV/div: "no second level"): no levels, but off-scale */
    memset(buf, BUS_LEVEL_RAIL_HI, N); r = bus_level_find(buf, N, 1); CHECK(!r.ok && r.rail == N && bus_level_offscale(&r));
    memset(buf, BUS_LEVEL_RAIL_LO, N); r = bus_level_find(buf, N, 1); CHECK(!r.ok && bus_level_offscale(&r));
    /* one sample at the end (a spike): not off-scale */
    line(buf, 1, 185, 150, 300); buf[5] = BUS_LEVEL_RAIL_HI; r = bus_level_find(buf, N, 1); CHECK(r.ok && !bus_level_offscale(&r));

    /* identity: what the bus core sent on the unit (2026-11-30) */
    const uint8_t b0[BUS_IDENT_EXT_LEN] = { 0x80, 0x00, 0x4F, 0x42, 0x01, 0xB0, 0x3F, 0x0A, 0x89 };
    bus_ident_t id = bus_ident_parse(b0);
    CHECK(id.valid && id.tag == 0xB0 && id.depth_log2 == 10);      /* build B0: before the CAN match */
    CHECK(id.caps == (FPGA_BUS_CAPS & ~(FPGA_BUS_CAP_CAN_MATCH | FPGA_BUS_CAP_WAVE_PRE_NWHOLE)) &&
          !(id.caps & FPGA_BUS_CAP_CAN_MATCH));
    /* build B1 (the CAN match and the waveform's time), on the unit the same day */
    const uint8_t b1[BUS_IDENT_EXT_LEN] = { 0x80, 0x00, 0x4F, 0x42, 0x01, 0xB1, 0x7F, 0x0A, 0xC8 };
    id = bus_ident_parse(b1);
    CHECK(id.valid && id.tag == 0xB1u && id.caps == (FPGA_BUS_CAPS & ~FPGA_BUS_CAP_WAVE_PRE_NWHOLE) && id.depth_log2 == 10);
    /* build B2 (a CAN record's whole data bytes, the trigger position) and B3 (a CAN record's last byte the error flag
     * may hold, in the same record format): every capability (the bench's identity reads) */
    const uint8_t b2[BUS_IDENT_EXT_LEN] = { 0x80, 0x00, 0x4F, 0x42, 0x01, 0xB2, 0xFF, 0x0A, 0x4B };
    id = bus_ident_parse(b2);
    CHECK(id.valid && id.tag == 0xB2u && id.caps == FPGA_BUS_CAPS && id.depth_log2 == 10);
    const uint8_t b3[BUS_IDENT_EXT_LEN] = { 0x80, 0x00, 0x4F, 0x42, 0x01, 0xB3, 0xFF, 0x0A, 0x4A };
    id = bus_ident_parse(b3);
    CHECK(id.valid && id.tag == 0xB3u && id.tag == FPGA_BUS_TAG && id.caps == FPGA_BUS_CAPS && id.depth_log2 == 10);
    CHECK(id.family == FPGA_CAN_ID_FAM_BUS && id.caps2 == 0u);   /* zeros past byte 8: no extension, the bus family */
    /* the CAN core: the bus core's nine bytes with its own tag and CAPS (the check byte follows the tag), then family,
     * CAPS2 and their check */
    uint8_t c1[BUS_IDENT_EXT_LEN] = { 0x80, 0x00, 0x4F, 0x42, 0x01, FPGA_CAN_CAN_TAG, 0xF0, 0x0A,
                                      (uint8_t)(0x4F ^ 0x42 ^ 0x01 ^ FPGA_CAN_CAN_TAG ^ 0xF0 ^ 0x0A),
                                      FPGA_CAN_ID_FAM_CAN, FPGA_CAN_CAPS2_CAN,
                                      FPGA_CAN_ID_FAM_CAN ^ FPGA_CAN_CAPS2_CAN ^ FPGA_CAN_ID_XCHECK_SEED };
    id = bus_ident_parse(c1);
    CHECK(id.valid && id.tag == FPGA_CAN_CAN_TAG && id.family == FPGA_CAN_ID_FAM_CAN && id.caps2 == FPGA_CAN_CAPS2_CAN);
    c1[FPGA_CAN_ID_I_XCHECK] ^= 0x01u;                           /* a wrong extension check: the bus family */
    id = bus_ident_parse(c1);
    CHECK(id.valid && id.family == FPGA_CAN_ID_FAM_BUS && id.caps2 == 0u);
    /* the capture core's reply (core D6): not the bus core */
    const uint8_t d6[BUS_IDENT_EXT_LEN] = { 0x80, 0x00, 0x4F, 0x53, 0x01, 0xD6, 0x1F, 0x0A, 0xDE };
    CHECK(!bus_ident_parse(d6).valid);
    uint8_t x[BUS_IDENT_EXT_LEN] = { 0 };
    for (unsigned i = 0; i < BUS_IDENT_REPLY_LEN; i++)            /* one wrong bit anywhere: refused */
        for (unsigned bit = 0; bit < 8; bit++) {
            memcpy(x, b0, sizeof x); x[i] ^= (uint8_t)(1u << bit);
            CHECK(!bus_ident_parse(x).valid);
        }
    memset(x, 0xFF, sizeof x); CHECK(!bus_ident_parse(x).valid);
    memset(x, 0x00, sizeof x); CHECK(!bus_ident_parse(x).valid);

    if (fails) { printf("test_bus_level: %d FAILED\n", fails); return 1; }
    printf("test_bus_level: all passed\n");
    return 0;
}
