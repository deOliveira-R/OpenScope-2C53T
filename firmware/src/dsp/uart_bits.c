/*
 * OpenScope 2C53T - a UART byte's bits placed on the line, and a run of bytes on the band: see uart_bits.h.
 */
#include "uart_bits.h"
#include "bus_cfg.h"        /* bus_cfg_div_round, BUS_PARITY_* */
#include <stdio.h>
#include <string.h>

#define FLAG(r, f) (((r)->flags >> (f)) & 1u)

/* the decoder's bit time in core clocks: its timer counts whole clocks (bus_cfg.c period_reg at tick shift 0) */
static int32_t bit_clks(const bus_wave_t *w)
{
    return w->rate ? (int32_t)bus_cfg_div_round(FPGA_BUS_CLK_HZ, w->rate) : 0;
}

int32_t uart_bit_q(const bus_wave_t *w)
{
    return (int32_t)((int64_t)bit_clks(w) * BUS_BAND_Q >> w->sh);
}

unsigned uart_rec_converter(const bus_wave_t *w, const bus_rec_t *r)
{
    return r->type == FPGA_BUS_REC_UART_B ? 1u : w->dec_ch;
}

static uint8_t frame_bits(const bus_wave_t *w)
{
    return (uint8_t)(1u + w->data_bits + (w->parity != BUS_PARITY_NONE ? 1u : 0u) + 1u);
}

/* time (core clocks) -> position (1/BUS_BAND_Q sample) */
static int32_t q_of(const bus_wave_t *w, int64_t t)
{
    return (int32_t)((t - bus_wave_time(w, 0)) * BUS_BAND_Q / ((int64_t)1 << w->sh));
}

int64_t uart_rec_start_t(const bus_wave_t *w, const bus_rec_t *r)
{
    /* the UART samples the stop bit half a bit and a clock after the frame's other bits (uart_rx.sv: the start bit is
     * checked half a bit after its edge, then each bit one bit on); the record comes the lag after that */
    const int64_t bit = bit_clks(w);
    const int64_t lag = (r->type == FPGA_BUS_REC_UART_B ? UART_REC_LAG_B_CLKS : UART_REC_LAG_A_CLKS) - BUS_WAVE_STAMP_LAG_CLKS;
    return r->ts_ext - lag - (bit / 2 + 1 + (int64_t)(frame_bits(w) - 1u) * bit);
}

int64_t uart_frame_clks(const bus_wave_t *w)
{
    return (int64_t)bit_clks(w) * frame_bits(w);
}

static int32_t uart_rec_start_q(const bus_wave_t *w, const bus_rec_t *r)
{
    return q_of(w, uart_rec_start_t(w, r));
}

static uint8_t level_at(const uint8_t *lv, int32_t q)
{
    if (q < 0) return UART_BIT_OFF;
    const uint32_t k = (uint32_t)q / BUS_BAND_Q;
    return k < BUS_WAVE_N ? lv[k] : UART_BIT_OFF;
}

bool uart_frame_on_wave(const bus_wave_t *w, const uint8_t *lv, const bus_rec_t *r, uart_frame_t *out)
{
    memset(out, 0, sizeof *out);
    if ((r->type != FPGA_BUS_REC_UART_A && r->type != FPGA_BUS_REC_UART_B) || r->npay < 1u || w->rate == 0u) return false;
    const int32_t bit = uart_bit_q(w);
    if (bit <= 0) return false;
    out->data_bits = w->data_bits;
    out->parity = w->parity != BUS_PARITY_NONE;
    out->nbits = frame_bits(w);
    out->value = (uint8_t)(r->pay[0] & ((1u << w->data_bits) - 1u));
    out->flags = r->flags;
    out->brk = FLAG(r, FPGA_BUS_F_UART_BRK) != 0u;
    /* the bits as the record has them: start 0, data LSB first, the parity bit as sent (its error flag: not what the
     * byte's parity asks), the stop bit 1 (0 with a framing error) */
    uint8_t n = 0, ones = 0;
    out->want[n++] = 0u;
    for (uint8_t i = 0; i < w->data_bits; i++) { const uint8_t b = (out->value >> i) & 1u; out->want[n++] = b; ones += b; }
    if (out->parity) {
        const uint8_t even = (uint8_t)(ones & 1u);                        /* the bit that makes the ones even */
        const uint8_t p = w->parity == BUS_PARITY_EVEN ? even : (uint8_t)(even ^ 1u);
        out->want[n++] = (uint8_t)(p ^ FLAG(r, FPGA_BUS_F_UART_PERR));
    }
    out->want[n++] = FLAG(r, FPGA_BUS_F_UART_FERR) ? 0u : 1u;
    /* the start edge: where the timestamp puts it, moved to the line's falling edge within half a bit (the nearest);
     * the edge is between the last high sample and the first low one */
    const int32_t nominal = uart_rec_start_q(w, r);
    int32_t pos = nominal, best = bit / 2 + 1;
    const int32_t k_lo = (nominal - bit / 2) / BUS_BAND_Q, k_hi = (nominal + bit / 2) / BUS_BAND_Q + 1;
    for (int32_t k = k_lo < 1 ? 1 : k_lo; k <= k_hi && k < (int32_t)BUS_WAVE_N; k++)
        if (lv[k - 1] == 1u && lv[k] == 0u) {
            const int32_t at = k * BUS_BAND_Q - BUS_BAND_Q / 2;
            const int32_t d = at > nominal ? at - nominal : nominal - at;
            if (d < best) { best = d; pos = at; out->synced = true; }
        }
    out->first_bad = out->nbits;
    for (uint8_t i = 0; i <= out->nbits; i++) out->start[i] = pos + i * bit;
    for (uint8_t i = 0; i < out->nbits; i++) {
        out->seen[i] = level_at(lv, out->start[i] + bit / 2);
        if (out->seen[i] != UART_BIT_OFF && out->seen[i] != out->want[i] && out->first_bad == out->nbits) out->first_bad = i;
    }
    out->brk_end = out->start[out->nbits];
    if (out->brk) {                                        /* the low goes on past the frame: to the line's next high */
        int32_t k = out->start[out->nbits] / BUS_BAND_Q;
        if (k < 0) k = 0;
        while (k < (int32_t)BUS_WAVE_N && lv[k] == 0u) k++;
        out->brk_end = k * BUS_BAND_Q - BUS_BAND_Q / 2;
        if (out->brk_end < out->start[out->nbits]) out->brk_end = out->start[out->nbits];
    }
    return true;
}

void uart_band_roles(const bus_wave_t *w, const uint8_t *lv, uint8_t first, uint8_t last, uart_role_fn role, void *ctx,
                     bus_band_t *out)
{
    bus_band_clear(out);
    uart_frame_t f;
    bool any = false;
    for (uint8_t i = first; i <= last && i < w->nrec; i++) {
        if (w->rec[i].type != w->rec[first].type) continue;       /* the other UART's (bus_units.h) */
        if (!uart_frame_on_wave(w, lv, &w->rec[i], &f)) continue;
        uart_role_t rb;
        const uart_role_t *ro = &rb;
        role(ctx, w, i, &rb);                                 /* every byte, in order: the roles count them */
        /* a byte the window cut (or before it: a message's records reach back a window) is not drawn, and says
         * nothing wrong with the line (as SPI's and I2C's) */
        const int32_t last_q = (int32_t)(BUS_WAVE_N * BUS_BAND_Q);
        if (f.start[0] < 0 || (f.brk ? f.start[0] : f.start[f.nbits]) > last_q) continue;
        if (out->n + UART_FRAME_RUNS_MAX > BUS_BAND_RUNS) break;   /* the band is full: the rest is not drawn */
        if (!any) { out->start = f.start[0]; out->bit = uart_bit_q(w); any = true; }
        out->end = f.brk ? f.brk_end : f.start[f.nbits];
        const uint8_t known = f.first_bad;
        const uint8_t d0 = 1u, p = (uint8_t)(1u + f.data_bits), stop = (uint8_t)(f.nbits - 1u);
        if (f.brk && known == f.nbits) {
            (void)bus_band_run(out, f.start[0], f.brk_end, BUS_TONE_START, "break");
        } else {
            if (known > 0u) (void)bus_band_run(out, f.start[0], f.start[d0], BUS_TONE_START, NULL);
            if (known > d0) (void)bus_band_run(out, f.start[d0], f.start[known < p ? known : p], ro->tone,
                                               known >= p ? ro->label : NULL);
            if (f.parity && known > p) (void)bus_band_run(out, f.start[p], f.start[p + 1u], BUS_TONE_CHECK, NULL);
            if (known > stop) (void)bus_band_run(out, f.start[stop], f.start[f.nbits], BUS_TONE_END, NULL);
            if (!out->err && FLAG(&w->rec[i], FPGA_BUS_F_UART_PERR) && f.parity) {
                out->err = true; out->err_at = f.start[p]; out->err_name = "parity";
            }
            if (!out->err && FLAG(&w->rec[i], FPGA_BUS_F_UART_FERR)) {
                out->err = true; out->err_at = f.start[stop]; out->err_name = "frame";
            }
        }
        if (!out->err && ro->err) { out->err = true; out->err_at = f.start[d0]; out->err_name = ro->err; }
        if (known < f.nbits && !out->differs) {
            out->differs = true; out->differs_a = f.start[known];
            out->end = f.start[f.nbits];
            break;                                         /* nothing after it is drawn as known */
        }
    }
}

/* a UART message's bytes: data, in hex, the tones alternating byte by byte */
static void byte_role(void *ctx, const bus_wave_t *w, uint8_t i, uart_role_t *ro)
{
    uint8_t *const byte = ctx;
    ro->tone = ((*byte)++ & 1u) ? BUS_TONE_DATA_ALT : BUS_TONE_DATA;
    snprintf(ro->label, sizeof ro->label, "%02X", (unsigned)(w->rec[i].pay[0] & ((1u << w->data_bits) - 1u)));
    ro->err = NULL;
}

void uart_band(const bus_wave_t *w, const uint8_t *lv, uint8_t first, uint8_t last, bus_band_t *out)
{
    uint8_t byte = 0;
    uart_band_roles(w, lv, first, last, byte_role, &byte, out);
}

void uart_phys_measure(const bus_wave_t *w, const uint8_t *lv, uint8_t first, uint8_t last, bus_phys_t *out)
{
    memset(out, 0, sizeof *out);
    const int32_t bit = uart_bit_q(w);
    int32_t sum[2][2] = { { 0, 0 }, { 0, 0 } }, cnt[2][2] = { { 0, 0 }, { 0, 0 } };
    int64_t span = 0, nbits = 0;
    /* the message's own line only: the other probe (a second UART, anything else) has its own bits, not these */
    const unsigned conv = first < w->nrec ? uart_rec_converter(w, &w->rec[first]) : w->dec_ch;
    out->line = (uint8_t)conv;
    uart_frame_t f;
    for (uint8_t i = first; i <= last && i < w->nrec; i++) {
        if (w->rec[i].type != w->rec[first].type) continue;       /* the other UART's (bus_units.h) */
        if (!uart_frame_on_wave(w, lv, &w->rec[i], &f) || f.brk) continue;
        for (uint8_t b = 0; b < f.first_bad; b++) {
            if (f.seen[b] == UART_BIT_OFF) continue;
            const int32_t k = (f.start[b] + bit / 2) / BUS_BAND_Q;
            sum[conv][f.want[b]] += w->code[conv][k];
            cnt[conv][f.want[b]]++;
        }
        if (!f.synced || f.first_bad < f.nbits) continue;
        /* the bit time: each later edge of the byte (a change between two bits) against the start edge, on the line */
        for (uint8_t b = 1; b < f.nbits; b++) {
            if (f.want[b] == f.want[b - 1u]) continue;
            const int32_t nom = f.start[b];
            for (int32_t k = (nom - bit / 2) / BUS_BAND_Q; k <= (nom + bit / 2) / BUS_BAND_Q; k++) {
                if (k < 1 || k >= (int32_t)BUS_WAVE_N || lv[k - 1] == lv[k] || lv[k] != f.want[b]) continue;
                span += (int64_t)(k * BUS_BAND_Q - BUS_BAND_Q / 2) - f.start[0];
                nbits += b;
                break;
            }
        }
    }
    for (unsigned c = 0; c < 2u; c++) {
        out->ok[c] = cnt[c][0] > 0 && cnt[c][1] > 0;
        if (out->ok[c]) {
            out->rec_q[c] = sum[c][1] * BUS_PHYS_CODE_Q / cnt[c][1];
            out->dom_q[c] = sum[c][0] * BUS_PHYS_CODE_Q / cnt[c][0];
        }
    }
    if (nbits > 0) out->bit_q = (int32_t)(span / nbits);
    /* edges on the bytes' converter: the samples around each change of level strictly between the 10 and 90 % levels */
    if (!out->ok[conv]) return;
    const int32_t hi_l = out->rec_q[conv], lo_l = out->dom_q[conv], swing = lo_l - hi_l;
    const int32_t a = hi_l + swing * BUS_PHYS_EDGE_LO / 100, b = hi_l + swing * BUS_PHYS_EDGE_HI / 100;
    for (uint32_t k = 1; k < BUS_WAVE_N; k++) {
        if (lv[k] == lv[k - 1u]) continue;
        const unsigned kind = lv[k] == 0u ? BUS_PHYS_EDGE_IN : BUS_PHYS_EDGE_OUT;
        uint8_t between = 0;
        for (int32_t j = (int32_t)k - 2; j <= (int32_t)k + 1; j++) {
            if (j < 0 || j >= (int32_t)BUS_WAVE_N) continue;
            const int32_t x = w->code[conv][j] * BUS_PHYS_CODE_Q;
            if ((x - a) * (x - b) < 0) between++;
        }
        if (out->edges[kind] < UINT8_MAX) out->edges[kind]++;
        if (between > out->edge_samples[kind]) out->edge_samples[kind] = between;
    }
}
