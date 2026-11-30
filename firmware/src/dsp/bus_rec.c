/* Records of the bus analyser core: see bus_rec.h. */
#include "bus_rec.h"
#include <string.h>

#define HDR_TYPE(h)  ((uint8_t)((h) >> 12))
#define HDR_WORDS(h) ((uint8_t)(((h) >> 8) & 0xFu))
#define HDR_OVR(h)   ((((h) >> FPGA_BUS_F_OVR) & 1u) != 0u)
#define HDR_FLAGS(h) ((uint8_t)((h) & ((1u << FPGA_BUS_F_OVR) - 1u)))
#define TS_HALF_BITS (FPGA_BUS_TS_W / 2u)

/* CAN: the base record, then one word per two data bytes (FPGA_BUS_CAN_DATA_MAX at most) */
#define CAN_WORDS_MAX (FPGA_BUS_LEN_CAN_BASE + (FPGA_BUS_CAN_DATA_MAX + 1u) / 2u)
_Static_assert(CAN_WORDS_MAX <= FPGA_BUS_REC_WORDS_MAX, "a CAN record is the longest");

#define TS_WRAP   (1ll << FPGA_BUS_TS_W)

void bus_rec_init(bus_rec_parser_t *p)
{
    memset(p, 0, sizeof *p);
    p->hint = BUS_TS_HINT_NONE;
}

void bus_rec_resync(bus_rec_parser_t *p)
{
    const bus_ts_ext_t t = p->ts;
    bus_rec_init(p);
    p->ts = t;
}

int64_t bus_ts_extend(bus_ts_ext_t *t, uint32_t ts, int64_t hint)
{
    if (!t->any) {
        t->any = true;
        t->ext = (int64_t)ts;
    } else {
        int64_t d = (int32_t)(ts - t->prev);           /* the nearer of the two ways round the wrap */
        if (hint >= 0) {                               /* the whole wraps that bring d nearest the hint */
            const int64_t x = hint - d + TS_WRAP / 2;
            d += (x >= 0 ? x / TS_WRAP : -((-x + TS_WRAP - 1) / TS_WRAP)) * TS_WRAP;
        }
        t->ext += d;
    }
    t->prev = ts;
    return t->ext;
}

bool bus_rec_header_ok(uint16_t h)
{
    const uint8_t n = HDR_WORDS(h);
    switch (HDR_TYPE(h)) {
    case FPGA_BUS_REC_UART_A:
    case FPGA_BUS_REC_UART_B:   return n == FPGA_BUS_LEN_UART;
    case FPGA_BUS_REC_KL_WAKE:  return n == FPGA_BUS_LEN_KL_WAKE;
    case FPGA_BUS_REC_SPI_WORD: return n == FPGA_BUS_LEN_SPI_WORD;
    case FPGA_BUS_REC_SPI_END:  return n == FPGA_BUS_LEN_SPI_END;
    case FPGA_BUS_REC_I2C_BYTE: return n == FPGA_BUS_LEN_I2C_BYTE;
    case FPGA_BUS_REC_I2C_STOP: return n == FPGA_BUS_LEN_I2C_STOP;
    case FPGA_BUS_REC_CAN:      return n >= FPGA_BUS_LEN_CAN_BASE && n <= CAN_WORDS_MAX;
    case FPGA_BUS_REC_LOST:     return n == FPGA_BUS_LEN_LOST;
    default:                    return false;
    }
}

static void emit(bus_rec_parser_t *p, bus_rec_sink_fn sink, void *ctx)
{
    bus_rec_t r;
    const uint16_t h = p->part[0];
    r.type  = HDR_TYPE(h);
    r.words = HDR_WORDS(h);
    r.flags = HDR_FLAGS(h);
    r.ovr   = HDR_OVR(h);
    r.ts    = (uint32_t)p->part[1] | ((uint32_t)p->part[2] << TS_HALF_BITS);
    r.ts_ext = bus_ts_extend(&p->ts, r.ts, p->hint);
    p->hint = BUS_TS_HINT_NONE;                        /* the hint was for the first record after it */
    r.npay = (uint8_t)(r.words - FPGA_BUS_REC_HDR_W);
    memcpy(r.pay, &p->part[FPGA_BUS_REC_HDR_W], r.npay * sizeof r.pay[0]);
    if (r.type == FPGA_BUS_REC_LOST) p->lost += r.pay[0];
    p->records++;
    if (sink) sink(ctx, &r);
}

uint32_t bus_rec_feed(bus_rec_parser_t *p, const uint16_t *w, uint32_t n, bus_rec_sink_fn sink, void *ctx)
{
    const uint32_t before = p->records;
    for (uint32_t i = 0; i < n; i++) {
        if (p->npart == 0u && !bus_rec_header_ok(w[i])) { p->bad_words++; continue; }
        p->part[p->npart++] = w[i];
        if (p->npart == HDR_WORDS(p->part[0])) { emit(p, sink, ctx); p->npart = 0; }
    }
    return p->records - before;
}

bool bus_rec_feed_bytes(bus_rec_parser_t *p, const uint8_t *b, uint32_t nbytes, bus_rec_sink_fn sink, void *ctx,
                        uint32_t *nrec)
{
    if (nrec) *nrec = 0;
    if (nbytes & 1u) return false;
    uint32_t got = 0;
    for (uint32_t i = 0; i < nbytes; i += 2u) {
        const uint16_t word = (uint16_t)((b[i] << 8) | b[i + 1u]);
        got += bus_rec_feed(p, &word, 1u, sink, ctx);
    }
    if (nrec) *nrec = got;
    return true;
}
