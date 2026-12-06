/*
 * OpenScope 2C53T - what the Bus instrument is set to: see bus_setup.h.
 */
#include "bus_setup.h"
#include <string.h>
#include "can_catalog.h"     /* CAN_KEY_*: the key is the match word's {IDE, id} */
#include "can_deep.h"        /* can_deep_diff_thresholds: the differential front end's thresholds */

/* The built-in defaults, once: the live values start on them, bus_setup_defaults() hands them out. */
#define BUS_SETUP_INIT {                                                                                   \
    .line = { BUS_LINE_OFF, BUS_LINE_OFF }, .rate = BUS_RATE_DEFAULT, .parity = BUS_PARITY_NONE,             \
    .bits = BUS_BITS_MAX, .spi_mode = 0u, .spi_lsb = false,                                                  \
    .th_lo = { FPGA_BUS_RST_TH_LO, FPGA_BUS_RST_TH_LO }, .th_hi = { FPGA_BUS_RST_TH_HI, FPGA_BUS_RST_TH_HI }, \
    .run = true, .match = false, .mid = 0u, .merr = BUS_MERR_ANY, .capture = BUS_CAPTURE_RUN,                \
    .mmask = CAN_KEY_MAX, .md = { 0 },                                                                       \
    .view = BUS_VIEW_TRACE, .base = BUS_BASE_OFF,                                                            \
    .meas_front = { { BUS_FE_RANGE_NONE, 0 }, { BUS_FE_RANGE_NONE, 0 } },                                     \
    .front = { { BUS_FE_RANGE_NONE, 0 }, { BUS_FE_RANGE_NONE, 0 } },                                          \
}

bus_setup_t bus_setup = BUS_SETUP_INIT;

void bus_setup_defaults(bus_setup_t *s)
{
    *s = (bus_setup_t)BUS_SETUP_INIT;
}

typedef enum { FAM_NONE = 0, FAM_CAN, FAM_UART, FAM_KLINE, FAM_SPI, FAM_I2C, FAM_LIN } family_t;

static family_t family(uint8_t line)
{
    switch (line) {
    case BUS_LINE_CANL: case BUS_LINE_CANH: case BUS_LINE_CAN: return FAM_CAN;
    case BUS_LINE_UART:                      return FAM_UART;
    case BUS_LINE_KLINE:                     return FAM_KLINE;
    case BUS_LINE_LIN:                       return FAM_LIN;
    case BUS_LINE_SCK:  case BUS_LINE_SDATA: return FAM_SPI;
    case BUS_LINE_SCL:  case BUS_LINE_SDA:   return FAM_I2C;
    default:                                 return FAM_NONE;
    }
}

/* The probe on `want`, or -1. */
static int probe_on(const bus_setup_t *s, uint8_t want)
{
    for (unsigned i = 0; i < BUS_PROBES; i++) if (s->line[i] == want) return (int)i;
    return -1;
}

/* A two-wire bus (SPI, I2C): the clock on one probe, the data on the other. The decoder's converter is the clock's. */
static bool pair(const bus_setup_t *s, uint8_t clk, uint8_t data, bus_cfg_t *c)
{
    const int k = probe_on(s, clk), d = probe_on(s, data);
    if (k < 0 || d < 0 || k == d) return false;
    c->ch = (uint8_t)k;
    return true;
}

bool bus_setup_cfg(const bus_setup_t *s, bus_cfg_t *c, const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    memset(c, 0, sizeof *c);
    c->data_bits = s->bits;
    c->parity = (bus_parity_t)s->parity;
    c->spi_mode = s->spi_mode;
    c->spi_lsb = s->spi_lsb;
    c->spi_gap_ns = BUS_SPI_GAP_NS;
    c->i2c_glitch = BUS_I2C_GLITCH_CLKS;
    c->rate = c->rate_b = s->rate;
    for (unsigned i = 0; i < BUS_PROBES; i++)
        if (s->line[i] != BUS_LINE_OFF && s->th_lo[i] >= s->th_hi[i]) { *why = "thresholds: lo >= hi"; return false; }

    const family_t f0 = family(s->line[0]), f1 = family(s->line[1]);
    if (f0 == FAM_NONE && f1 == FAM_NONE) { *why = "no probe on a bus"; return false; }
    if (f0 != FAM_NONE && f1 != FAM_NONE && f0 != f1) { *why = "two buses at once"; return false; }
    switch (f0 != FAM_NONE ? f0 : f1) {
    case FAM_CAN: {
        /* One decoder: on CAN-L when a probe is on it (the other probe only shows its wire), else on CAN-H inverted;
         * a "can" probe by the wire found on it */
        int l = -1, h = -1;
        for (unsigned i = 0; i < BUS_PROBES; i++) {
            const bus_wire_t w = bus_setup_wire(s, i);
            if (w == BUS_WIRE_CANL && l < 0) l = (int)i;
            if (w == BUS_WIRE_CANH && h < 0) h = (int)i;
        }
        if (l < 0 && h < 0) { *why = "which CAN wire? (AUTO finds it)"; return false; }
        c->proto = BUS_PROTO_CAN;
        c->ch = (uint8_t)(l >= 0 ? l : h);
        c->inv = l < 0;
        /* Both wires, measured, on the same scale: the differential front end (CAN-H minus CAN-L, as a transceiver
         * decides), which a common-mode step of both wires does not move; a core without it decodes as above. */
        const unsigned both = (1u << BUS_PROBES) - 1u;
        if (l >= 0 && h >= 0 && (s->levels_known & both) == both && s->same_scale) {
            const unsigned a = 0u, b = 1u;           /* converter A = probe 0, B = probe 1 */
            /* Which of a wire's two levels is recessive comes from the wire, not from which is the commoner
             * (level_idle): CAN-L is pulled down when dominant and CAN-H up, whatever the traffic. (On a full bus
             * the commoner level is the dominant one on one wire and the recessive one on the other, about one
             * measurement in five on the bench bus: the pairs then crossed, and the swing came out at the limit.) */
            const bool h_on_b = h == (int)b;
            const uint8_t lo_a = s->level_idle[a] < s->level_other[a] ? s->level_idle[a] : s->level_other[a];
            const uint8_t hi_a = s->level_idle[a] < s->level_other[a] ? s->level_other[a] : s->level_idle[a];
            const uint8_t lo_b = s->level_idle[b] < s->level_other[b] ? s->level_idle[b] : s->level_other[b];
            const uint8_t hi_b = s->level_idle[b] < s->level_other[b] ? s->level_other[b] : s->level_idle[b];
            const can_diff_levels_t lv = { h_on_b ? hi_a : lo_a, h_on_b ? lo_a : hi_a,     /* A: CAN-L, or CAN-H */
                                           h_on_b ? lo_b : hi_b, h_on_b ? hi_b : lo_b, h_on_b };
            c->diff = can_deep_diff_thresholds(&lv, &c->dth_lo, &c->dth_hi);
            c->diff_h_b = lv.h_on_b;
        }
        break;
    }
    case FAM_UART:
        c->proto = (f0 == FAM_UART && f1 == FAM_UART) ? BUS_PROTO_UART2 : BUS_PROTO_UART;
        c->ch = (uint8_t)probe_on(s, BUS_LINE_UART);
        break;
    case FAM_KLINE:                                   /* 8N1 (ISO 14230-2), as the core decodes it */
        if (f0 == f1) { *why = "one K-line probe"; return false; }
        c->proto = BUS_PROTO_KLINE;
        c->ch = (uint8_t)probe_on(s, BUS_LINE_KLINE);
        c->data_bits = BUS_BITS_MAX;
        c->parity = BUS_PARITY_NONE;
        break;
    case FAM_LIN:                                     /* 8N1 by the standard, whatever bus.parity / bus.bits say */
        if (f0 == f1) { *why = "one LIN probe"; return false; }
        c->proto = BUS_PROTO_LIN;
        c->ch = (uint8_t)probe_on(s, BUS_LINE_LIN);
        c->data_bits = BUS_BITS_MAX;
        c->parity = BUS_PARITY_NONE;
        break;
    case FAM_SPI:
        if (!pair(s, BUS_LINE_SCK, BUS_LINE_SDATA, c)) { *why = "SPI: a clock + a data"; return false; }
        c->proto = BUS_PROTO_SPI;
        break;
    case FAM_I2C:
        if (!pair(s, BUS_LINE_SCL, BUS_LINE_SDA, c)) { *why = "I2C: SCL + SDA"; return false; }
        c->proto = BUS_PROTO_I2C;
        break;
    default:
        *why = "no probe on a bus"; return false;
    }
    c->wave = true;                                    /* the Bus page's trace */
    c->wave_pre = bus_cfg_wave_pre(c->proto);
    c->wave_sh = bus_cfg_wave_sh(c->proto, c->rate, c->wave_pre);
    bus_regw_t regs[BUS_CFG_REGS_MAX];
    const char *cfg_why = "";
    if (bus_cfg_regs(c, regs, &cfg_why) == 0u) { *why = cfg_why; return false; }
    return true;
}

bool bus_view_valid(bool can, uint8_t v)
{
    return v < BUS_VIEW_COUNT && (can || v == BUS_VIEW_TRACE || v == BUS_VIEW_IDS);
}

uint8_t bus_setup_view_shown(const bus_setup_t *s)
{
    return bus_view_valid(bus_setup_is_can(s), s->view) ? s->view : (uint8_t)BUS_VIEW_TRACE;
}

bus_wire_t bus_setup_wire(const bus_setup_t *s, unsigned ch)
{
    if (ch >= BUS_PROBES) return BUS_WIRE_UNKNOWN;
    switch (s->line[ch]) {
    case BUS_LINE_CANL: return BUS_WIRE_CANL;
    case BUS_LINE_CANH: return BUS_WIRE_CANH;
    case BUS_LINE_CAN:  return (bus_wire_t)s->found[ch];
    default:            return BUS_WIRE_UNKNOWN;
    }
}

bool bus_setup_wire_conflict(const bus_setup_t *s, unsigned ch)
{
    if (ch >= BUS_PROBES || (s->line[ch] != BUS_LINE_CANL && s->line[ch] != BUS_LINE_CANH)) return false;
    return s->found[ch] != BUS_WIRE_UNKNOWN && s->found[ch] != bus_setup_wire(s, ch);
}

bus_wire_t bus_wire_from_decode(uint32_t clean_as_is, uint32_t clean_inverted)
{
    const bool as_is = clean_as_is >= BUS_WIRE_MIN_FRAMES, inverted = clean_inverted >= BUS_WIRE_MIN_FRAMES;
    if (as_is == inverted) return BUS_WIRE_UNKNOWN;
    return as_is ? BUS_WIRE_CANL : BUS_WIRE_CANH;
}

_Static_assert(BUS_MERR_STUFF + FPGA_BUS_F_CAN_ACK == BUS_MERR_ACK, "bus.merr's kinds in flag order");

void bus_setup_match(const bus_setup_t *s, bus_match_t *m)
{
    memset(m, 0, sizeof *m);
    /* the trace: the match's frames, or with the match off any record (the newest frame); the match is CAN's, so on
     * another bus it is off whatever bus.match says (kept for when CAN is back) */
    /* LIN: the break (a framing error to the UART), so each waveform holds a frame from its start */
    const bool lin = s->line[0] == BUS_LINE_LIN || s->line[1] == BUS_LINE_LIN;
    const bool match = s->match && bus_setup_is_can(s);
    m->wave_trig = (uint8_t)(1u << (match ? FPGA_BUS_WTRIG_CAN_MATCH : lin ? FPGA_BUS_WTRIG_ERR : FPGA_BUS_WTRIG_REC));
    if (!match) { m->err = BUS_MATCH_ERR_NEVER; return; }
    m->word = s->mid & CAN_KEY_MAX;
    m->mask = s->mmask & CAN_KEY_MAX;
    for (unsigned i = 0; i < FPGA_BUS_CAN_DATA_MAX; i++) {
        m->d[i]  = (uint8_t)(s->md[i] & BUS_MD_VALUE_MASK);
        m->dm[i] = (uint8_t)(s->md[i] >> BUS_MD_MASK_SHIFT);
    }
    switch (s->merr) {
    case BUS_MERR_CLEAN: m->err = BUS_MATCH_ERR_CLEAN; break;
    case BUS_MERR_ERROR: m->err = BUS_MATCH_ERR_KINDS; break;
    case BUS_MERR_STUFF: case BUS_MERR_CRC: case BUS_MERR_FORM: case BUS_MERR_ACK:
        m->err = (uint8_t)(1u << (s->merr - BUS_MERR_STUFF)); break;
    default: m->err = 0u; break;                                    /* any */
    }
}

void bus_setup_window(uint8_t line, int32_t *min_mv, int32_t *max_mv)
{
    if (bus_setup_line_can(line))     { *min_mv = BUS_FE_CAN_MIN_MV;   *max_mv = BUS_FE_CAN_MAX_MV; }
    else if (line == BUS_LINE_KLINE || line == BUS_LINE_LIN)   /* both on the car's battery voltage */
                                      { *min_mv = BUS_FE_KLINE_MIN_MV; *max_mv = BUS_FE_KLINE_MAX_MV; }
    else                              { *min_mv = BUS_FE_LOGIC_MIN_MV; *max_mv = BUS_FE_LOGIC_MAX_MV; }
}

static int round_i(float x) { return (int)(x >= 0.0f ? x + 0.5f : x - 0.5f); }

bus_front_t bus_setup_front(uint8_t line, uint32_t probe_x, const float *nominal_mv, unsigned ranges)
{
    int32_t lo, hi;
    bus_setup_window(line, &lo, &hi);
    const float centre_mv = (float)(lo + hi) / 2.0f;
    bus_front_t f = { (uint8_t)(ranges - 1u), 0 };
    for (unsigned r = BUS_FE_RANGE_MIN; r < ranges; r++) {
        const float mv = nominal_mv[r] * (float)(probe_x ? probe_x : 1u);       /* mV per code at the tip */
        if (!(mv > 0.0f)) continue;
        /* the window's centre on the converter's middle code: code(V) = ZERO + pos * CODES_PER_POS + V / mv */
        const int pos = round_i(-(centre_mv / mv) / (float)BUS_FE_CODES_PER_POS);
        const float c_lo = (float)(BUS_FE_ZERO_CODE + pos * BUS_FE_CODES_PER_POS) + (float)lo / mv;
        const float c_hi = (float)(BUS_FE_ZERO_CODE + pos * BUS_FE_CODES_PER_POS) + (float)hi / mv;
        const bool fits = c_lo >= (float)BUS_FE_MARGIN_CODES && c_hi <= (float)(BUS_FE_CODE_MAX - BUS_FE_MARGIN_CODES) &&
                          pos >= -BUS_FE_POS_MAX && pos <= BUS_FE_POS_MAX;
        f.range = (uint8_t)r;
        f.pos = (int8_t)(pos < -BUS_FE_POS_MAX ? -BUS_FE_POS_MAX : pos > BUS_FE_POS_MAX ? BUS_FE_POS_MAX : pos);
        if (fits) break;
    }
    return f;
}

void bus_setup_taken(bus_setup_t *s, uint8_t ch)
{
    if (ch < BUS_PROBES && s->front[ch].range != BUS_FE_RANGE_NONE) s->meas_front[ch] = s->front[ch];
}

uint8_t bus_setup_owed(const bus_setup_t *s)
{
    uint8_t on = 0u;
    for (uint8_t ch = 0; ch < BUS_PROBES; ch++) if (s->line[ch] != BUS_LINE_OFF) on |= (uint8_t)(1u << ch);
    return bus_setup_stale(s) & on;
}

uint8_t bus_setup_stale(const bus_setup_t *s)
{
    uint8_t stale = 0u;
    for (uint8_t ch = 0; ch < BUS_PROBES; ch++)
        if (s->meas_front[ch].range != s->front[ch].range || s->meas_front[ch].pos != s->front[ch].pos)
            stale |= (uint8_t)(1u << ch);
    return stale;
}
