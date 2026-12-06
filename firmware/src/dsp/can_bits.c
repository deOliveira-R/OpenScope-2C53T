/*
 * OpenScope 2C53T - a CAN frame's bits, rebuilt and placed on the line: see can_bits.h.
 */
#include "can_bits.h"
#include "bus_cfg.h"        /* BUS_CAN_DIFF_GLITCH_CLKS */
#include "fpga_can_regs.h"  /* FPGA_CAN_CAN_DIFF_LAT_CLKS */

/* the differential line's SOF comes later by the difference's register (can_pkg.sv) and its glitch filter */
#define CAN_SOF_TS_DIFF_EXTRA_CLKS ((int)FPGA_CAN_CAN_DIFF_LAT_CLKS + (int)BUS_CAN_DIFF_GLITCH_CLKS)
#include <stdio.h>
#include <string.h>

typedef struct {
    can_bits_t *o;
    uint8_t  run, last;        /* stuffing: equal bits in a row, and their level */
    bool     stuffing;
    uint16_t crc;
} builder_t;

static void put(builder_t *s, uint8_t v, uint8_t field, uint8_t byte)
{
    can_bits_t *const o = s->o;
    if (o->n >= CAN_BITS_MAX) return;
    o->b[o->n++] = (can_bit_t){ v, field, 0u, byte };
    if (!s->stuffing) return;
    const uint8_t nb = (uint8_t)(v ^ ((s->crc >> (CAN_BITS_CRC_W - 1u)) & 1u));   /* the CRC over the unstuffed bits */
    s->crc = (uint16_t)(((uint32_t)s->crc << 1) & ((1u << CAN_BITS_CRC_W) - 1u));
    if (nb) s->crc ^= FPGA_BUS_CAN_CRC_POLY;
    s->run = (o->n > 1u && v == s->last) ? (uint8_t)(s->run + 1u) : 1u;
    s->last = v;
    if (s->run == CAN_BITS_STUFF_RUN && o->n < CAN_BITS_MAX) {
        o->b[o->n++] = (can_bit_t){ (uint8_t)(v ^ 1u), field, 1u, byte };
        s->last = (uint8_t)(v ^ 1u);
        s->run = 1u;
    }
}

static void put_n(builder_t *s, uint32_t val, unsigned w, uint8_t field)
{
    for (unsigned i = w; i-- > 0;) put(s, (uint8_t)((val >> i) & 1u), field, 0u);
}

void can_bits_build(const can_frame_t *f, can_bits_t *out)
{
    memset(out, 0, sizeof *out);
    builder_t s = { out, 0u, 0u, true, 0u };
    const uint8_t end = f->field;                       /* the last field the frame reached */
    const uint32_t id = f->key & ~CAN_KEY_IDE;
#define PAST(cf) (end > (cf))                           /* the frame got past this field: it is whole */
    put(&s, 0u, CAN_BITS_SOF, 0u);
    if (!PAST(FPGA_BUS_CF_ID_A)) return;
    put_n(&s, f->ide ? id >> 18 : id, 11u, FPGA_BUS_CF_ID_A);
    if (!PAST(FPGA_BUS_CF_SRR)) return;
    put(&s, f->ide ? 1u : (uint8_t)f->rtr, FPGA_BUS_CF_SRR, 0u);   /* extended: SRR recessive; standard: RTR */
    if (!PAST(FPGA_BUS_CF_IDE)) return;
    put(&s, (uint8_t)f->ide, FPGA_BUS_CF_IDE, 0u);
    if (f->ide) {
        if (!PAST(FPGA_BUS_CF_ID_B)) return;
        put_n(&s, id & ((1u << 18) - 1u), 18u, FPGA_BUS_CF_ID_B);
        if (!PAST(FPGA_BUS_CF_RTR)) return;
        put(&s, (uint8_t)f->rtr, FPGA_BUS_CF_RTR, 0u);
        if (!PAST(FPGA_BUS_CF_R1)) return;
        put(&s, 0u, FPGA_BUS_CF_R1, 0u);
    }
    if (!PAST(FPGA_BUS_CF_R0)) return;
    put(&s, 0u, FPGA_BUS_CF_R0, 0u);
    if (!PAST(FPGA_BUS_CF_DLC)) return;
    put_n(&s, f->dlc, 4u, FPGA_BUS_CF_DLC);
    for (uint8_t i = 0; i < f->ndata; i++)              /* the whole bytes it had (all of them once past DATA) */
        for (unsigned k = 8u; k-- > 0;) put(&s, (uint8_t)((f->data[i] >> k) & 1u), FPGA_BUS_CF_DATA, i);
    const uint8_t nd = f->rtr ? 0u : (f->dlc < FPGA_BUS_CAN_DATA_MAX ? f->dlc : FPGA_BUS_CAN_DATA_MAX);
    if (!PAST(FPGA_BUS_CF_DATA) && f->ndata < nd) return;
    if (!PAST(FPGA_BUS_CF_CRC)) return;
    out->crc = s.crc;
    out->crc_built = true;
    put_n(&s, s.crc, CAN_BITS_CRC_W, FPGA_BUS_CF_CRC);
    s.stuffing = false;                                 /* no stuffing from the CRC delimiter on */
    put(&s, 1u, FPGA_BUS_CF_CRC_DEL, 0u);
    if (!PAST(FPGA_BUS_CF_CRC_DEL)) return;
    /* the ACK slot: dominant when a node acknowledged (an ACK error: nobody did) */
    put(&s, (uint8_t)((f->errs >> FPGA_BUS_F_CAN_ACK) & 1u), FPGA_BUS_CF_ACK, 0u);
    if (!PAST(FPGA_BUS_CF_ACK)) return;
    put(&s, 1u, FPGA_BUS_CF_ACK_DEL, 0u);
    if (!PAST(FPGA_BUS_CF_ACK_DEL)) return;
    /* a CRC error: the receivers' error flag starts at the first EOF bit, so no EOF is built over it */
    if (f->errs & (1u << FPGA_BUS_F_CAN_CRC)) return;
    for (unsigned i = 0; i < CAN_BITS_EOF_W; i++) put(&s, 1u, FPGA_BUS_CF_EOF, 0u);
#undef PAST
}

int32_t can_bits_bit_q(const bus_wave_t *w, uint32_t rate)
{
    return rate ? (int32_t)((int64_t)FPGA_BUS_CLK_HZ * CAN_BITS_Q / ((int64_t)rate << w->sh)) : 0;
}

bool can_bits_on_wave(const bus_wave_t *w, const uint8_t *lv, const bus_rec_t *r, uint32_t rate, can_frame_t *f,
                      can_bits_t *b, can_place_t *p)
{
    if (rate == 0u || !can_frame_from_rec(r, f)) return false;
    can_bits_build(f, b);
    const int64_t per = (int64_t)1 << w->sh;
    const int64_t lag = CAN_SOF_TS_LAG_CLKS + (w->diff ? CAN_SOF_TS_DIFF_EXTRA_CLKS : (int)BUS_GLITCH_CLKS);   /* each path's own filter */
    const int64_t from_first = r->ts_ext - lag - bus_wave_time(w, 0);
    const int32_t sof = (int32_t)(from_first * CAN_BITS_Q / per);
    can_bits_place(lv, BUS_WAVE_N, sof, can_bits_bit_q(w, rate), b, p);
    return true;
}

static int32_t abs_i32(int32_t x) { return x < 0 ? -x : x; }

can_err_mark_t can_bits_error(const can_frame_t *f, const can_bits_t *b, const can_place_t *p, const uint8_t *lv,
                              uint32_t n, int32_t bit)
{
    can_err_mark_t m = { false, 0u, 0 };
    if (b->n == 0u || f->errs == 0u) return m;
    m.any = true;
    if (f->errs & (1u << FPGA_BUS_F_CAN_STUFF)) {
        m.kind = FPGA_BUS_F_CAN_STUFF;
        /* the bits from the SOF at their places, then on at one bit time: the first run of six equal levels */
        uint8_t last = 2u, run = 0u;
        int32_t pos = p->start[0];
        for (uint32_t i = 0; i < (uint32_t)b->n + CAN_BITS_MAX; i++) {
            pos = i < b->n ? p->start[i] : pos + bit;
            if (pos + bit / 2 < 0) continue;                /* before the first sample */
            const int32_t k = (pos + bit / 2) / CAN_BITS_Q;
            if ((uint32_t)k >= n) break;
            run = lv[k] == last ? (uint8_t)(run + 1u) : 1u;
            last = lv[k];
            if (run == CAN_BITS_STUFF_ERR_RUN) { m.at = pos; return m; }
        }
        m.at = p->end;                                   /* not on the line (off the samples) */
        return m;
    }
    if (f->errs & ((1u << FPGA_BUS_F_CAN_CRC) | (1u << FPGA_BUS_F_CAN_FORM))) {
        m.kind = (f->errs & (1u << FPGA_BUS_F_CAN_CRC)) ? FPGA_BUS_F_CAN_CRC : FPGA_BUS_F_CAN_FORM;
        m.at = p->first_bad < b->n ? p->start[p->first_bad] : p->end;
        return m;
    }
    m.kind = FPGA_BUS_F_CAN_ACK;                         /* only the ACK: the slot nobody pulled dominant */
    m.at = p->end;
    for (uint8_t i = 0; i < b->n; i++) if (b->b[i].field == FPGA_BUS_CF_ACK) { m.at = p->start[i]; break; }
    return m;
}

void can_phys_measure(const bus_wave_t *w, const can_bits_t *b, const can_place_t *p, bus_phys_t *out)
{
    memset(out, 0, sizeof *out);
    out->line = w->dec_ch;
    const uint8_t good = p->first_bad < b->n ? p->first_bad : b->n;   /* the bits the line agreed with */
    for (unsigned c = 0; c < 2u; c++) {
        int32_t sum[2] = { 0, 0 }, cnt[2] = { 0, 0 };
        for (uint8_t i = 0; i < good; i++) {
            if (p->seen[i] == CAN_BIT_OFF) continue;
            const int32_t k = (p->start[i] + (p->start[i + 1u < b->n ? i + 1u : i] - p->start[i]) / 2) / CAN_BITS_Q;
            if (k < 0 || k >= (int32_t)BUS_WAVE_N) continue;
            sum[b->b[i].v] += w->code[c][k];
            cnt[b->b[i].v]++;
        }
        out->ok[c] = cnt[0] > 0 && cnt[1] > 0;
        if (out->ok[c]) {
            out->rec_q[c] = sum[1] * BUS_PHYS_CODE_Q / cnt[1];
            out->dom_q[c] = sum[0] * BUS_PHYS_CODE_Q / cnt[0];
        }
    }
    /* the frame's bit time only when the line agreed with all of it: a few bits that agree by chance (a wrong rate)
     * would give a number that means nothing */
    if (p->first_bad == b->n && p->last_sync_ok > 0u) out->bit_q = (p->start[p->last_sync_ok] - p->start[0]) / p->last_sync_ok;
    /* edges on the decoder's converter: the samples around each change of level strictly between the levels */
    const unsigned c = w->dec_ch;
    if (!out->ok[c]) return;
    const int32_t rec = out->rec_q[c], dom = out->dom_q[c], swing = dom - rec;
    const int32_t lo = rec + swing * BUS_PHYS_EDGE_LO / 100, hi = rec + swing * BUS_PHYS_EDGE_HI / 100;
    for (uint8_t i = 1; i < good; i++) {
        if (b->b[i].v == b->b[i - 1u].v || p->seen[i] == CAN_BIT_OFF || p->seen[i - 1u] == CAN_BIT_OFF) continue;
        const unsigned kind = b->b[i].v == 0u ? BUS_PHYS_EDGE_IN : BUS_PHYS_EDGE_OUT;
        const int32_t mid = p->start[i] / CAN_BITS_Q;
        uint8_t between = 0;
        for (int32_t k = mid - 1; k <= mid + 1; k++) {       /* the edge falls within a sample of where it was placed */
            if (k < 0 || k >= (int32_t)BUS_WAVE_N) continue;
            const int32_t x = w->code[c][k] * BUS_PHYS_CODE_Q;
            if ((x - lo) * (x - hi) < 0) between++;           /* strictly between the 10 % and 90 % levels */
        }
        out->edges[kind]++;
        if (between > out->edge_samples[kind]) out->edge_samples[kind] = between;
    }
}

static uint8_t level_at(const uint8_t *lv, uint32_t n, int32_t q)
{
    if (q < 0) return CAN_BIT_OFF;
    const uint32_t k = (uint32_t)q / CAN_BITS_Q;
    return k < n ? lv[k] : CAN_BIT_OFF;
}

void can_bits_place(const uint8_t *lv, uint32_t n, int32_t sof, int32_t bit, const can_bits_t *b, can_place_t *out)
{
    memset(out, 0, sizeof *out);
    out->n = b->n;
    out->first_bad = b->n;
    int32_t pos = sof;
    const int32_t half = bit / 2;
    for (uint8_t i = 0; i < b->n; i++) {
        out->start[i] = pos;
        const uint8_t seen = level_at(lv, n, pos + half);
        out->seen[i] = seen;
        if (seen != CAN_BIT_OFF && seen != b->b[i].v) {
            if (out->bad == 0u) out->first_bad = i;
            out->bad++;
        }
        int32_t next = pos + bit;
        /* the transmitter's edge into dominant within half a bit of where this bit should end moves the next one there
         * (the first dominant sample is the edge) */
        if (i + 1u < b->n && b->b[i].v == 1u && b->b[i + 1u].v == 0u) {
            const int32_t lo = (next - half) / CAN_BITS_Q, hi = (next + half) / CAN_BITS_Q;
            int32_t best = -1;
            for (int32_t k = lo < 1 ? 1 : lo; k <= hi && k < (int32_t)n; k++)
                if (lv[k - 1] == 1u && lv[k] == 0u &&
                    (best < 0 || abs_i32(k * CAN_BITS_Q - next) < abs_i32(best * CAN_BITS_Q - next))) best = k;
            if (best >= 0) {
                next = best * CAN_BITS_Q;
                out->resyncs++;
                out->last_sync = (uint8_t)(i + 1u);
                if (out->bad == 0u) out->last_sync_ok = (uint8_t)(i + 1u);
            }
        }
        pos = next;
    }
    out->end = pos;
}

/* ── the band (bus_band.h) ── */

_Static_assert(BUS_BAND_Q == CAN_BITS_Q, "the band's places are the bits' places");

static uint8_t field_tone(uint8_t field, uint8_t byte)
{
    switch (field) {
    case CAN_BITS_SOF:          return BUS_TONE_START;
    case FPGA_BUS_CF_ID_A: case FPGA_BUS_CF_ID_B: return BUS_TONE_ID;
    case FPGA_BUS_CF_SRR: case FPGA_BUS_CF_IDE: case FPGA_BUS_CF_RTR: case FPGA_BUS_CF_R1: case FPGA_BUS_CF_R0:
    case FPGA_BUS_CF_DLC:       return BUS_TONE_CTRL;
    case FPGA_BUS_CF_DATA:      return (byte & 1u) ? BUS_TONE_DATA_ALT : BUS_TONE_DATA;
    case FPGA_BUS_CF_CRC:       return BUS_TONE_CHECK;
    default:                    return BUS_TONE_END;    /* delimiters, ACK, EOF */
    }
}

static void field_label(const can_frame_t *f, uint8_t field, uint8_t byte, char *t, size_t n)
{
    t[0] = '\0';
    switch (field) {
    case FPGA_BUS_CF_ID_A: if (!f->ide) can_key_text(f->key, t, (unsigned)n); break;
    case FPGA_BUS_CF_ID_B: can_key_text(f->key, t, (unsigned)n); break;
    case FPGA_BUS_CF_DLC:  snprintf(t, n, "%u", f->dlc); break;
    case FPGA_BUS_CF_DATA: snprintf(t, n, f->last_unsure && byte + 1u == f->ndata ? "%02X?" : "%02X", f->data[byte]); break;
    case FPGA_BUS_CF_CRC:  snprintf(t, n, "CRC"); break;
    case FPGA_BUS_CF_ACK:  snprintf(t, n, "A"); break;
    case FPGA_BUS_CF_EOF:  snprintf(t, n, "EOF"); break;
    default: break;
    }
}

static const char *err_name(uint8_t kind)
{
    switch (kind) {
    case FPGA_BUS_F_CAN_STUFF: return "stuff";
    case FPGA_BUS_F_CAN_CRC:   return "CRC";
    case FPGA_BUS_F_CAN_FORM:  return "form";
    default:                   return "no ACK";
    }
}

void can_bits_band(const can_frame_t *f, const can_bits_t *b, const can_place_t *p, const can_err_mark_t *em,
                   bus_band_t *out)
{
    bus_band_clear(out);
    if (p->n == 0u) return;
    out->start = p->start[0];
    out->end = p->end;
    out->bit = (p->end - p->start[0]) / p->n;
    const uint8_t known = p->first_bad;                       /* bits the line agreed with, up to the first it did not */
    char t[BUS_BAND_LABEL];
    for (uint8_t i = 0; i < known;) {
        uint8_t j = i + 1u;
        while (j < known && b->b[j].field == b->b[i].field && b->b[j].byte == b->b[i].byte) j++;
        field_label(f, b->b[i].field, b->b[i].byte, t, sizeof t);
        (void)bus_band_run(out, p->start[i], j < b->n ? p->start[j] : p->end, field_tone(b->b[i].field, b->b[i].byte), t);
        i = j;
    }
    if (f->ide) {                                              /* an extended ID: its label over ID_A .. ID_B */
        int a = -1, e = -1;
        for (uint8_t k = 0; k < known; k++) {
            if (b->b[k].field == FPGA_BUS_CF_ID_A && a < 0) a = k;
            if (b->b[k].field == FPGA_BUS_CF_ID_B) e = k + 1;
        }
        if (a >= 0 && e > a) {
            out->over = true;
            out->over_a = p->start[a];
            out->over_b = e < b->n ? p->start[e] : p->end;
            out->over_tone = BUS_TONE_ID;
            can_key_text(f->key, out->over_label, sizeof out->over_label);
        }
    }
    for (uint8_t s = 0; s < known; s++) if (b->b[s].stuff) (void)bus_band_notch(out, p->start[s]);
    if (known < b->n) { out->differs = true; out->differs_a = p->start[known]; }
    if (em && em->any) { out->err = true; out->err_at = em->at; out->err_name = err_name(em->kind); }
}
