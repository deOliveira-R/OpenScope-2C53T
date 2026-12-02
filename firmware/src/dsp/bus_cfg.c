/* A bus decoder's configuration -> the bus core's register writes: see bus_cfg.h. */
#include "bus_cfg.h"

#define TIMER_MAX     0xFFFFu                        /* a 16-bit timer register: period - TIMER_OFS */
#define NS_PER_S      1000000000ull
#define CAN_BRP_MAX   ((1u << FPGA_BUS_CAN_T_BRP_W) - 1u)

_Static_assert(1u + BUS_CAN_SEG1_TQ + BUS_CAN_SEG2_TQ == BUS_CAN_TQ_PER_BIT, "a CAN bit is SYNC + SEG1 + SEG2");

uint64_t bus_cfg_div_round(uint64_t num, uint64_t den)
{
    const uint64_t q = num / den, r = num % den;
    if (2u * r > den) return q + 1u;
    if (2u * r == den) return q + (q & 1u);
    return q;
}

/* ticks of the sample clock (2^sh core clocks) in 1/rate s, minus the timer's offset; false when it does not fit */
static bool period_reg(uint32_t rate, uint8_t sh, uint16_t *reg)
{
    if (rate == 0u) return false;
    const uint64_t ticks = bus_cfg_div_round(FPGA_BUS_CLK_HZ, (uint64_t)rate << sh);
    if (ticks <= FPGA_BUS_TIMER_OFS || ticks - FPGA_BUS_TIMER_OFS > TIMER_MAX) return false;
    *reg = (uint16_t)(ticks - FPGA_BUS_TIMER_OFS);
    return true;
}

static uint8_t uart_cfg_bits(const bus_cfg_t *c)
{
    uint8_t v = 0;
    if (c->parity != BUS_PARITY_NONE) v |= 1u << FPGA_BUS_UART_CFG_PAR;
    if (c->parity == BUS_PARITY_ODD)  v |= 1u << FPGA_BUS_UART_CFG_ODD;
    if (c->at_edge)                   v |= 1u << FPGA_BUS_UART_CFG_AT_EDGE;
    if (c->data_bits == 7u)           v |= 1u << FPGA_BUS_UART_CFG_DATA7;
    return v;
}

_Static_assert(FPGA_BUS_REG_CAN_M_IDM == FPGA_BUS_REG_CAN_M_ID + BUS_MATCH_ID_BYTES &&
               FPGA_BUS_REG_CAN_M_DM == FPGA_BUS_REG_CAN_M_D + FPGA_BUS_CAN_DATA_MAX, "the match registers' layout (bus_pkg)");

uint16_t bus_cfg_wave_pre(bus_proto_t proto)
{
    return proto == BUS_PROTO_CAN ? BUS_WAVE_CAN_PRE : proto == BUS_PROTO_LIN ? BUS_WAVE_LIN_PRE : BUS_WAVE_PRE_RESET;
}

uint8_t bus_cfg_wave_sh(bus_proto_t proto, uint32_t rate, uint16_t pre)
{
    uint32_t before, after = 0u;                       /* bits wanted before the trigger's sample and after it */
    switch (proto) {
    case BUS_PROTO_CAN:   before = BUS_WAVE_CAN_BITS; break;
    case BUS_PROTO_UART: case BUS_PROTO_UART2: case BUS_PROTO_KLINE: before = BUS_WAVE_UART_BITS; break;
    case BUS_PROTO_LIN:   before = BUS_WAVE_LIN_PRE_BITS; after = BUS_WAVE_LIN_POST_BITS; break;
    case BUS_PROTO_SPI: case BUS_PROTO_I2C: before = BUS_WAVE_CLOCK_BITS; break;
    default: return FPGA_BUS_RST_WAVE_SH;
    }
    if (rate == 0u) return FPGA_BUS_RST_WAVE_SH;
    const uint64_t need_b = ((uint64_t)before * FPGA_BUS_CLK_HZ + rate - 1u) / rate;   /* clocks */
    const uint64_t need_a = ((uint64_t)after * FPGA_BUS_CLK_HZ + rate - 1u) / rate;
    const uint32_t post = (1u << FPGA_BUS_WAVE_AW) - pre;
    uint8_t sh = 0;
    while (sh < BUS_WAVE_SH_MAX && (((uint64_t)pre << sh) < need_b || ((uint64_t)post << sh) < need_a)) sh++;
    return sh;
}

unsigned bus_cfg_match_regs(const bus_match_t *m, bus_regw_t *out)
{
    unsigned n = 0;
    for (unsigned i = 0; i < BUS_MATCH_ID_BYTES; i++) {                /* low byte first */
        out[n++] = (bus_regw_t){ (uint8_t)(FPGA_BUS_REG_CAN_M_ID + i),  (uint8_t)(m->word >> (8u * i)) };
        out[n++] = (bus_regw_t){ (uint8_t)(FPGA_BUS_REG_CAN_M_IDM + i), (uint8_t)(m->mask >> (8u * i)) };
    }
    for (unsigned i = 0; i < FPGA_BUS_CAN_DATA_MAX; i++) {
        out[n++] = (bus_regw_t){ (uint8_t)(FPGA_BUS_REG_CAN_M_D + i),  m->d[i] };
        out[n++] = (bus_regw_t){ (uint8_t)(FPGA_BUS_REG_CAN_M_DM + i), m->dm[i] };
    }
    out[n++] = (bus_regw_t){ FPGA_BUS_REG_CAN_M_ERR, m->err };       /* last: the commit */
    return n;
}

unsigned bus_cfg_regs(const bus_cfg_t *c, bus_regw_t *out, const char **why)
{
    unsigned n = 0;
    uint8_t en = 0;
    uint16_t t;
    const char *dummy;
    if (!why) why = &dummy;
    *why = "";
#define W(r, v) do { out[n].reg = (uint8_t)(r); out[n].val = (uint8_t)(v); n++; } while (0)
    if (c->ch > 1u || c->sen_sh > 15u) { *why = "converter or sample tick out of range"; return 0; }
    W(FPGA_BUS_REG_EN, 0);                                       /* the switching contract: everything off first */
    W(FPGA_BUS_REG_SEN_SH, c->sen_sh);
    switch (c->proto) {
    case BUS_PROTO_UART:
    case BUS_PROTO_UART2:
    case BUS_PROTO_LIN:                                          /* LIN: one UART on ch (its 8N1: bus_setup_cfg) */
        if (c->data_bits != 7u && c->data_bits != 8u) { *why = "data bits must be 7 or 8"; return 0; }
        if (c->proto == BUS_PROTO_UART2 || c->ch == 0u) {
            if (!period_reg(c->rate, c->sen_sh, &t)) { *why = "UART A: no bit time at this rate and sample tick"; return 0; }
            W(FPGA_BUS_REG_UA_BIT_LO, t); W(FPGA_BUS_REG_UA_BIT_HI, t >> 8); W(FPGA_BUS_REG_UA_CFG, uart_cfg_bits(c));
            en |= 1u << FPGA_BUS_EN_UA;
        }
        if (c->proto == BUS_PROTO_UART2 || c->ch == 1u) {
            const uint32_t rb = (c->proto == BUS_PROTO_UART2) ? c->rate_b : c->rate;
            if (!period_reg(rb, c->sen_sh, &t)) { *why = "UART B: no bit time at this rate and sample tick"; return 0; }
            W(FPGA_BUS_REG_UB_BIT_LO, t); W(FPGA_BUS_REG_UB_BIT_HI, t >> 8); W(FPGA_BUS_REG_UB_CFG, uart_cfg_bits(c));
            en |= 1u << FPGA_BUS_EN_UB;
        }
        break;
    case BUS_PROTO_KLINE:
        if (!period_reg(c->rate, c->sen_sh, &t)) { *why = "K-line: no bit time at this rate and sample tick"; return 0; }
        W(FPGA_BUS_REG_UA_BIT_LO, t); W(FPGA_BUS_REG_UA_BIT_HI, t >> 8);
        W(FPGA_BUS_REG_UA_CFG, c->ch ? (1u << FPGA_BUS_UART_CFG_CH_B) : 0u);
        en = (1u << FPGA_BUS_EN_UA) | (1u << FPGA_BUS_EN_KL);
        break;
    case BUS_PROTO_SPI: {
        const uint64_t gap = bus_cfg_div_round((uint64_t)c->spi_gap_ns * FPGA_BUS_CLK_HZ, NS_PER_S << c->sen_sh);
        if (gap <= FPGA_BUS_TIMER_OFS || gap - FPGA_BUS_TIMER_OFS > TIMER_MAX) { *why = "SPI: the frame gap does not fit the timer"; return 0; }
        t = (uint16_t)(gap - FPGA_BUS_TIMER_OFS);
        W(FPGA_BUS_REG_UB_BIT_LO, t); W(FPGA_BUS_REG_UB_BIT_HI, t >> 8);
        W(FPGA_BUS_REG_SPI_CFG, ((uint32_t)c->ch << FPGA_BUS_SPI_CFG_SCK_B) | (((c->spi_mode >> 1) & 1u) << FPGA_BUS_SPI_CFG_CPOL) |
                                ((c->spi_mode & 1u) << FPGA_BUS_SPI_CFG_CPHA) | ((uint32_t)c->spi_lsb << FPGA_BUS_SPI_CFG_LSB));
        en = 1u << FPGA_BUS_EN_SPI;
        break;
    }
    case BUS_PROTO_I2C:
        W(FPGA_BUS_REG_I2C_CFG, c->ch);
        W(FPGA_BUS_REG_GLITCH, (c->i2c_glitch & 0xFu) | ((c->i2c_glitch & 0xFu) << 4));
        en = 1u << FPGA_BUS_EN_I2C;
        break;
    case BUS_PROTO_CAN: {
        const uint64_t per_tq = (uint64_t)c->rate * BUS_CAN_TQ_PER_BIT << c->sen_sh;
        if (c->rate == 0u || FPGA_BUS_CLK_HZ % per_tq != 0u) { *why = "CAN: no whole time quantum at this rate and sample tick"; return 0; }
        const uint64_t tq = FPGA_BUS_CLK_HZ / per_tq;                   /* sample ticks */
        if ((tq << c->sen_sh) < FPGA_BUS_CAN_TQ_MIN_CLKS || tq - FPGA_BUS_TIMER_OFS > CAN_BRP_MAX) {
            *why = "CAN: the time quantum is outside the decoder's range"; return 0;
        }
        t = (uint16_t)((tq - FPGA_BUS_TIMER_OFS) | ((BUS_CAN_SEG1_TQ - 1u) << FPGA_BUS_CAN_T_TSEG1) |
                       ((BUS_CAN_SEG2_TQ - 1u) << FPGA_BUS_CAN_T_TSEG2) | ((BUS_CAN_SJW_TQ - 1u) << FPGA_BUS_CAN_T_SJW));
        W(FPGA_BUS_REG_UA_BIT_LO, t); W(FPGA_BUS_REG_UA_BIT_HI, t >> 8);
        W(FPGA_BUS_REG_CAN_CFG, c->ch);
        en = 1u << FPGA_BUS_EN_CAN;
        break;
    }
    default:
        *why = "no such bus"; return 0;
    }
    W(FPGA_BUS_REG_FE_INV, c->inv ? (1u << c->ch) : 0u);
    if (c->wave) {
        if (c->wave_sh > BUS_WAVE_SH_MAX) { *why = "waveform sample period out of range"; return 0; }
        if (c->wave_pre > BUS_WAVE_PRE_MAX || (c->wave_pre & ((1u << FPGA_BUS_WAVE_PRE_STEP_SH) - 1u))) {
            *why = "waveform trigger position out of range"; return 0;
        }
        W(FPGA_BUS_REG_WAVE_SH, c->wave_sh);
        W(FPGA_BUS_REG_WAVE_PRE, c->wave_pre >> FPGA_BUS_WAVE_PRE_STEP_SH);
        en |= 1u << FPGA_BUS_EN_WAVE;
    }
    W(FPGA_BUS_REG_EN, en);                                      /* the decoder on last */
#undef W
    return n;
}

unsigned bus_cfg_diff_regs(const bus_cfg_t *c, bus_regw_t out[BUS_CFG_DIFF_REGS_MAX])
{
    const bool on = c->proto == BUS_PROTO_CAN && c->diff;
    unsigned n = 0;
    if (on) {                                        /* the thresholds before the switch */
        out[n++] = (bus_regw_t){ FPGA_CAN_REG_DTH_HI, c->dth_hi };
        out[n++] = (bus_regw_t){ FPGA_CAN_REG_DTH_LO, c->dth_lo };
    }
    out[n++] = (bus_regw_t){ FPGA_CAN_REG_DIFF_CFG,
                             on ? (uint8_t)((1u << FPGA_CAN_DIFF_ON) | (c->diff_h_b ? 1u << FPGA_CAN_DIFF_H_ON_B : 0u) |
                                       (BUS_CAN_DIFF_GLITCH_CLKS << FPGA_CAN_DIFF_GLITCH)) : 0u };
    return n;
}
