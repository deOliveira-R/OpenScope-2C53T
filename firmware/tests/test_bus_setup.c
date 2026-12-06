/* What each probe is on -> the bus decoder (dsp/bus_setup.c). make test-bus-setup */
#include <stdio.h>
#include <string.h>
#include "bus_setup.h"
#include "scope_cal.h"           /* stock's nominal mV per code: the table the firmware hands bus_setup_front */

static unsigned checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static bus_setup_t s;
static bus_cfg_t c;
static const char *why;

static void on(uint8_t l1, uint8_t l2) { bus_setup_defaults(&s); s.line[0] = l1; s.line[1] = l2; why = ""; }
static bool ok(void) { return bus_setup_cfg(&s, &c, &why); }
static bool refused(const char *text) { return !bus_setup_cfg(&s, &c, &why) && strcmp(why, text) == 0; }

int main(void)
{
    on(BUS_LINE_OFF, BUS_LINE_OFF);
    CHECK(refused("no probe on a bus"));
    CHECK(memcmp(&s, &bus_setup, sizeof s) == 0);          /* the live values start on the defaults */

    /* CAN: CAN-L decoded as it is, CAN-H inverted; CAN-L wins when both are on. */
    on(BUS_LINE_CANL, BUS_LINE_OFF);
    CHECK(ok() && c.proto == BUS_PROTO_CAN && c.ch == 0 && !c.inv && c.rate == BUS_RATE_DEFAULT);
    CHECK(c.glitch == BUS_GLITCH_CLKS && BUS_GLITCH_CLKS >= 1u);    /* one converter sample alone is never a level */
    on(BUS_LINE_OFF, BUS_LINE_CANH);
    CHECK(ok() && c.proto == BUS_PROTO_CAN && c.ch == 1 && c.inv);
    on(BUS_LINE_CANH, BUS_LINE_CANL);
    CHECK(ok() && c.proto == BUS_PROTO_CAN && c.ch == 1 && !c.inv);
    /* Both wires measured on one scale: the differential front end, its thresholds the same whichever of a wire's
     * two levels the measurement called the commoner (unit #2's bench bus: CAN-L 122 recessive / 89 dominant,
     * CAN-H 123 / 139; CAN-L's commoner level changed in 6 of 30 measurements, CAN-H's in none) */
    {
        uint8_t lo0 = 0, hi0 = 0;
        for (unsigned swap = 0; swap < 4u; swap++) {
            on(BUS_LINE_CANL, BUS_LINE_CANH);
            s.levels_known = 3u; s.same_scale = true;
            s.level_idle[0] = (swap & 1u) ? 89 : 122;  s.level_other[0] = (swap & 1u) ? 122 : 89;
            s.level_idle[1] = (swap & 2u) ? 139 : 123; s.level_other[1] = (swap & 2u) ? 123 : 139;
            CHECK(ok() && c.diff && c.diff_h_b && c.dth_lo < c.dth_hi);
            if (swap == 0u) { lo0 = c.dth_lo; hi0 = c.dth_hi; }
            CHECK(c.dth_lo == lo0 && c.dth_hi == hi0);
        }
        on(BUS_LINE_CANH, BUS_LINE_CANL);                       /* the probes the other way round: the same band */
        s.levels_known = 3u; s.same_scale = true;
        s.level_idle[0] = 139; s.level_other[0] = 123; s.level_idle[1] = 122; s.level_other[1] = 89;
        CHECK(ok() && c.diff && !c.diff_h_b);
        s.same_scale = false;
        CHECK(ok() && !c.diff);
    }
    /* a "can" probe: decoded by the wire found on it; not found yet: no decoder, and why */
    on(BUS_LINE_CAN, BUS_LINE_CAN);
    CHECK(refused("which CAN wire? (AUTO finds it)"));
    s.found[0] = BUS_WIRE_CANH; s.found[1] = BUS_WIRE_CANL;
    CHECK(ok() && c.ch == 1 && !c.inv);                    /* CAN-L found on CH2: decoded as it is */
    s.found[1] = BUS_WIRE_UNKNOWN;
    CHECK(ok() && c.ch == 0 && c.inv);                     /* only CAN-H known (CH1): inverted */
    CHECK(bus_setup_wire(&s, 0) == BUS_WIRE_CANH && bus_setup_wire(&s, 1) == BUS_WIRE_UNKNOWN);
    CHECK(bus_setup_is_can(&s) && !bus_setup_wire_conflict(&s, 0));
    /* specified: the setting decides, what was found only checks it */
    on(BUS_LINE_CANL, BUS_LINE_CANH); s.found[0] = BUS_WIRE_CANH; s.found[1] = BUS_WIRE_CANL;
    CHECK(ok() && c.ch == 0 && !c.inv);
    CHECK(bus_setup_wire_conflict(&s, 0) && bus_setup_wire_conflict(&s, 1));
    s.found[0] = BUS_WIRE_CANL; s.found[1] = BUS_WIRE_UNKNOWN;
    CHECK(!bus_setup_wire_conflict(&s, 0) && !bus_setup_wire_conflict(&s, 1));
    on(BUS_LINE_UART, BUS_LINE_OFF); s.found[0] = BUS_WIRE_CANH;
    CHECK(!bus_setup_wire_conflict(&s, 0) && bus_setup_wire(&s, 0) == BUS_WIRE_UNKNOWN && !bus_setup_is_can(&s));
    /* the decode trial: only one way round gives frames */
    CHECK(bus_wire_from_decode(BUS_WIRE_MIN_FRAMES, 0) == BUS_WIRE_CANL);
    CHECK(bus_wire_from_decode(0, BUS_WIRE_MIN_FRAMES) == BUS_WIRE_CANH);
    CHECK(bus_wire_from_decode(0, 0) == BUS_WIRE_UNKNOWN);                                       /* no traffic */
    CHECK(bus_wire_from_decode(BUS_WIRE_MIN_FRAMES, BUS_WIRE_MIN_FRAMES) == BUS_WIRE_UNKNOWN);   /* both: no answer */
    CHECK(bus_wire_from_decode(BUS_WIRE_MIN_FRAMES - 1u, 0) == BUS_WIRE_UNKNOWN);                /* one is chance */

    on(BUS_LINE_CANL, BUS_LINE_OFF); s.rate = 3000000u;    /* no whole time quantum */
    CHECK(!ok() && strncmp(why, "CAN", 3) == 0);

    /* UART: one line, or two at the same rate; the frame options pass through. */
    on(BUS_LINE_OFF, BUS_LINE_UART); s.rate = 9600u; s.parity = BUS_PARITY_EVEN; s.bits = 7u;
    CHECK(ok() && c.proto == BUS_PROTO_UART && c.ch == 1 && c.parity == BUS_PARITY_EVEN && c.data_bits == 7u);
    on(BUS_LINE_UART, BUS_LINE_UART); s.rate = 115200u;
    CHECK(ok() && c.proto == BUS_PROTO_UART2 && c.ch == 0 && c.rate == 115200u && c.rate_b == 115200u);

    /* K-line: one probe. */
    on(BUS_LINE_OFF, BUS_LINE_KLINE); s.rate = 10400u;
    CHECK(ok() && c.proto == BUS_PROTO_KLINE && c.ch == 1);
    on(BUS_LINE_KLINE, BUS_LINE_KLINE); s.rate = 10400u;
    CHECK(refused("one K-line probe"));
    on(BUS_LINE_OFF, BUS_LINE_KLINE); s.rate = 10400u; s.parity = BUS_PARITY_EVEN; s.bits = 7u;   /* 8N1, as decoded */
    CHECK(ok() && c.parity == BUS_PARITY_NONE && c.data_bits == 8u);

    /* LIN: one probe, 8N1 whatever bus.parity and bus.bits say; its waveform triggered by the break (a framing error),
     * the break's bits before it and the longest frame after it at 19200 */
    on(BUS_LINE_LIN, BUS_LINE_OFF); s.rate = 19200u; s.parity = BUS_PARITY_EVEN; s.bits = 7u;
    CHECK(ok() && c.proto == BUS_PROTO_LIN && c.ch == 0 && c.parity == BUS_PARITY_NONE && c.data_bits == 8u &&
          c.wave_pre == BUS_WAVE_LIN_PRE);
    CHECK(((uint64_t)(1024u - c.wave_pre) << c.wave_sh) * 19200u >= (uint64_t)BUS_WAVE_LIN_POST_BITS * FPGA_BUS_CLK_HZ);
    CHECK(((uint64_t)(1024u - c.wave_pre) << (c.wave_sh - 1u)) * 19200u < (uint64_t)BUS_WAVE_LIN_POST_BITS * FPGA_BUS_CLK_HZ);
    {
        bus_match_t mt;
        bus_setup_match(&s, &mt);
        CHECK(mt.wave_trig == (1u << FPGA_BUS_WTRIG_ERR));
    }
    on(BUS_LINE_LIN, BUS_LINE_LIN);
    CHECK(refused("one LIN probe"));
    {                                                    /* the CAN match left on: not LIN's trigger, and off */
        bus_match_t mt;
        on(BUS_LINE_LIN, BUS_LINE_OFF); s.match = true;
        bus_setup_match(&s, &mt);
        CHECK(mt.wave_trig == (1u << FPGA_BUS_WTRIG_ERR) && mt.err == BUS_MATCH_ERR_NEVER);
        on(BUS_LINE_CANL, BUS_LINE_OFF); s.match = true;
        bus_setup_match(&s, &mt);
        CHECK(mt.wave_trig == (1u << FPGA_BUS_WTRIG_CAN_MATCH));
    }

    /* SPI and I2C: the clock's converter, the data on the other; half a bus is refused. */
    on(BUS_LINE_SDATA, BUS_LINE_SCK); s.spi_mode = 3u; s.spi_lsb = true;
    CHECK(ok() && c.proto == BUS_PROTO_SPI && c.ch == 1 && c.spi_mode == 3u && c.spi_lsb &&
          c.spi_gap_ns == BUS_SPI_GAP_NS);
    on(BUS_LINE_SCK, BUS_LINE_OFF);
    CHECK(refused("SPI: a clock + a data"));
    on(BUS_LINE_SCK, BUS_LINE_SCK);
    CHECK(refused("SPI: a clock + a data"));
    on(BUS_LINE_SCL, BUS_LINE_SDA);
    CHECK(ok() && c.proto == BUS_PROTO_I2C && c.ch == 0 && c.glitch == BUS_GLITCH_CLKS);
    on(BUS_LINE_SDA, BUS_LINE_OFF);
    CHECK(refused("I2C: SCL + SDA"));

    /* One family at a time. */
    on(BUS_LINE_CANL, BUS_LINE_UART);
    CHECK(refused("two buses at once"));

    /* Thresholds: the pair of a probe in use must be the right way round; an unused probe's is not looked at. */
    on(BUS_LINE_CANL, BUS_LINE_OFF); s.th_lo[0] = 170u; s.th_hi[0] = 166u;
    CHECK(refused("thresholds: lo >= hi"));
    on(BUS_LINE_CANL, BUS_LINE_OFF); s.th_lo[1] = 200u; s.th_hi[1] = 100u;
    CHECK(ok());

    /* The registers the decoder gets are bus_cfg's for the same configuration (the bench-checked path). */
    on(BUS_LINE_OFF, BUS_LINE_CANH);
    bus_regw_t a[BUS_CFG_REGS_MAX], b[BUS_CFG_REGS_MAX];
    const char *w = "";
    bus_cfg_t manual = { .proto = BUS_PROTO_CAN, .ch = 1, .rate = BUS_RATE_DEFAULT, .inv = true, .data_bits = 8,
                         .spi_gap_ns = BUS_SPI_GAP_NS, .wave = true, .glitch = BUS_GLITCH_CLKS,
                         .wave_pre = BUS_WAVE_CAN_PRE,
                         .wave_sh = bus_cfg_wave_sh(BUS_PROTO_CAN, BUS_RATE_DEFAULT, BUS_WAVE_CAN_PRE) };
    CHECK(ok());
    const unsigned na = bus_cfg_regs(&c, a, &w), nb = bus_cfg_regs(&manual, b, &w);
    CHECK(na > 0u && na == nb && memcmp(a, b, na * sizeof a[0]) == 0);

    /* The front end Bus holds (stock's nominal mV per code, ui/scope_cal.c). CAN: 1 V/div, -2..+7 V inside the codes;
     * both wires one range; a x10 probe a finer range for the same volts at the tip. */
    const float *nom = scope_cal_nominal_table();
    bus_front_t f = bus_setup_front(BUS_LINE_CANL, 1u, nom, SCOPE_CAL_RANGE_COUNT);
    CHECK(f.range == 6u && f.pos == -63);
    bus_front_t g = bus_setup_front(BUS_LINE_CANH, 1u, nom, SCOPE_CAL_RANGE_COUNT);
    CHECK(g.range == f.range && g.pos == f.pos);
    g = bus_setup_front(BUS_LINE_CAN, 1u, nom, SCOPE_CAL_RANGE_COUNT);
    CHECK(g.range == f.range && g.pos == f.pos);
    for (unsigned l = 0; l < BUS_LINE_COUNT; l++) {           /* every window inside the codes, margins kept */
        int32_t lo, hi;
        bus_setup_window((uint8_t)l, &lo, &hi);
        for (uint32_t px = 1u; px <= 10u; px += 9u) {
            const bus_front_t h = bus_setup_front((uint8_t)l, px, nom, SCOPE_CAL_RANGE_COUNT);
            const float mv = nom[h.range] * (float)px;
            CHECK(h.range >= BUS_FE_RANGE_MIN && h.pos >= -BUS_FE_POS_MAX && h.pos <= BUS_FE_POS_MAX);
            CHECK(BUS_FE_ZERO_CODE + h.pos + (float)lo / mv >= BUS_FE_MARGIN_CODES);
            CHECK(BUS_FE_ZERO_CODE + h.pos + (float)hi / mv <= BUS_FE_CODE_MAX - BUS_FE_MARGIN_CODES);
            /* and the next finer range would not hold it */
            if (h.range > BUS_FE_RANGE_MIN) CHECK((float)(hi - lo) / (nom[h.range - 1u] * (float)px) >
                                                  BUS_FE_CODE_MAX - 2 * BUS_FE_MARGIN_CODES ||
                                                  (float)(lo + hi) / 2.0f / (nom[h.range - 1u] * (float)px) > BUS_FE_POS_MAX + 1);
        }
    }
    CHECK(bus_setup_front(BUS_LINE_UART, 1u, nom, SCOPE_CAL_RANGE_COUNT).range == 6u);     /* 5 V logic: 1 V/div */
    CHECK(bus_setup_front(BUS_LINE_KLINE, 1u, nom, SCOPE_CAL_RANGE_COUNT).range == 7u);    /* 16 V: 2 V/div */
    CHECK(bus_setup_front(BUS_LINE_CANL, 10u, nom, SCOPE_CAL_RANGE_COUNT).range == 4u);    /* x10: 200 mV/div at the BNC */

    /* stale: thresholds and levels taken on another front end than the one Bus holds */
    on(BUS_LINE_CANL, BUS_LINE_CANH);
    CHECK(bus_setup_stale(&s) == 0u);                       /* Bus holds none, none taken */
    bus_setup_taken(&s, 0);
    CHECK(s.meas_front[0].range == BUS_FE_RANGE_NONE);      /* nothing held: nothing taken */
    const bus_front_t held = { 6u, -63 }, other = { 4u, -31 };
    s.front[0] = s.front[1] = held;
    CHECK(bus_setup_stale(&s) == 3u);                       /* first entry: both to measure */
    CHECK(bus_setup_owed(&s) == 3u);
    bus_setup_taken(&s, 0);                                 /* CH1 measured; CH2's measurement failed (no traffic) */
    CHECK(bus_setup_stale(&s) == 2u);
    CHECK(bus_setup_owed(&s) == 2u);                        /* ... so it is owed one: tried again */
    s.line[1] = BUS_LINE_OFF;
    CHECK(bus_setup_owed(&s) == 0u && bus_setup_stale(&s) == 2u);   /* a probe on no line is owed nothing */
    s.line[1] = BUS_LINE_CANH;
    bus_setup_taken(&s, 1);                                 /* ... then the user set CH2's pair by hand: kept */
    CHECK(bus_setup_stale(&s) == 0u);
    s.front[0] = other;                                     /* CH1 to x10: its range moved */
    CHECK(bus_setup_stale(&s) == 1u);                       /* stale until a measurement (or the user) takes it */
    s.front[0] = held;                                      /* back to x1: the pair is the one taken there */
    CHECK(bus_setup_stale(&s) == 0u);

    printf("test_bus_setup: %u checks, %u failures\n", checks, fails);
    return fails ? 1 : 0;
}
