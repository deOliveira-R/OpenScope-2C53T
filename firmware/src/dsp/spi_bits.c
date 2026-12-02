/*
 * OpenScope 2C53T - an SPI word's bits placed on the lines, and a frame of words on the band: see spi_bits.h.
 */
#include "spi_bits.h"
#include <stdio.h>
#include <string.h>

#define FLAG(r, f) (((r)->flags >> (f)) & 1u)

unsigned spi_clk_converter(const bus_wave_t *w) { return w->dec_ch & 1u; }
unsigned spi_data_converter(const bus_wave_t *w) { return (w->dec_ch & 1u) ^ 1u; }

uint8_t spi_sample_level(const bus_wave_t *w)
{
    const uint8_t cpol = (uint8_t)((w->spi_mode >> SPI_MODE_CPOL) & 1u), cpha = (uint8_t)((w->spi_mode >> SPI_MODE_CPHA) & 1u);
    return cpol == cpha ? 1u : 0u;
}

/* the record's line event on the waveform's time base: its timestamp less the decoder's lag, the samples' own on */
static int64_t rec_event_t(const bus_rec_t *r)
{
    return r->ts_ext - (SPI_REC_LAG_CLKS - BUS_WAVE_STAMP_LAG_CLKS);
}

/* an edge first seen at sample k: between it and the sample before; its time and its place (1/BUS_BAND_Q sample) */
static int64_t edge_t(const bus_wave_t *w, int32_t k) { return bus_wave_time(w, k) - ((int64_t)1 << w->sh) / 2; }
static int32_t edge_q(int32_t k) { return k * BUS_BAND_Q - BUS_BAND_Q / 2; }

static uint8_t rec_nbits(const bus_rec_t *r) { return (uint8_t)((r->pay[0] >> SPI_REC_NBITS_SH) & SPI_REC_NBITS_MASK); }

int64_t spi_rec_start_t(const bus_wave_t *w, const bus_rec_t *r)
{
    const int64_t t = rec_event_t(r);
    if (r->type != FPGA_BUS_REC_SPI_WORD || r->npay < 1u) return t;
    const uint8_t nb = rec_nbits(r);
    if (nb == 0u || nb > SPI_WORD_MAX) return t;
    const int32_t k_ev = bus_wave_index(w, t);
    if (k_ev < 0 || k_ev >= (int32_t)BUS_WAVE_N) return t;
    int32_t at[SPI_WORD_MAX];
    const uint8_t n = bus_wave_edges(w, spi_clk_converter(w), k_ev + SPI_EDGE_SLACK_SAMPLES, spi_sample_level(w), at, nb);
    return n == nb ? edge_t(w, at[0]) : bus_wave_time(w, 0) - ((int64_t)1 << w->sh);
}

/* the clock's other edge nearest sample k (half a period away in a regular clock); 0: none */
static int32_t half_to_other_edge(const uint8_t *clk, int32_t k)
{
    int32_t best = 0;
    for (int32_t j = k + 1; j < (int32_t)BUS_WAVE_N; j++)
        if (clk[j] != clk[j - 1]) { best = j - k; break; }
    for (int32_t j = k - 1; j >= 1 && (best == 0 || k - j < best); j--)
        if (clk[j] != clk[j - 1] && clk[j] != clk[k]) { best = k - j; break; }
    return best * BUS_BAND_Q;
}

bool spi_word_on_wave(const bus_wave_t *w, const uint8_t *clk, const uint8_t *dat, const bus_rec_t *r, spi_word_t *out)
{
    memset(out, 0, sizeof *out);
    if (r->type != FPGA_BUS_REC_SPI_WORD || r->npay < 1u) return false;
    const uint8_t nb = rec_nbits(r);
    if (nb == 0u || nb > SPI_WORD_MAX) return false;
    out->nbits = nb;
    out->flags = r->flags;
    out->part = FLAG(r, FPGA_BUS_F_SPI_PART) != 0u;
    /* the record's bits: a partial word's are the ones its shift register took last (spi_dec.sv: MSB first they are
     * the low bits, LSB first the top ones), the rest left from the word before */
    const uint8_t data = (uint8_t)(r->pay[0] & SPI_REC_DATA_MASK);
    out->value = (uint8_t)(w->spi_lsb ? (unsigned)data >> (SPI_WORD_MAX - nb) : data & ((1u << nb) - 1u));
    for (uint8_t i = 0; i < nb; i++)
        out->want[i] = (uint8_t)(w->spi_lsb ? (out->value >> i) & 1u : (out->value >> (nb - 1u - i)) & 1u);
    out->first_bad = nb;
    /* the last sampling edge: a whole word's is at its record's event, a partial word's the last before it */
    const int32_t k_ev = bus_wave_index(w, rec_event_t(r));
    if (k_ev < 0 || k_ev >= (int32_t)BUS_WAVE_N) return true;
    int32_t k[SPI_WORD_MAX];
    if (bus_wave_edges_lv(clk, k_ev + SPI_EDGE_SLACK_SAMPLES, spi_sample_level(w), k, nb) < nb) return true;
    out->in_samples = true;
    if (!out->part && k[nb - 1u] < k_ev - SPI_EDGE_SLACK_SAMPLES) return true;
    out->synced = true;
    for (uint8_t i = 0; i < nb; i++) {
        out->edge[i] = edge_q(k[i]);
        out->seen[i] = dat[k[i]];
        if (out->seen[i] != out->want[i] && out->first_bad == nb) out->first_bad = i;
    }
    out->half = nb > 1u ? (out->edge[nb - 1u] - out->edge[0]) / (2 * (int32_t)(nb - 1u)) : half_to_other_edge(clk, k[0]);
    if (out->half <= 0) out->half = BUS_BAND_Q / 2;          /* no other edge in the samples: half a sample */
    return true;
}

void spi_band(const bus_wave_t *w, const uint8_t *clk, const uint8_t *dat, uint8_t first, uint8_t last, bus_band_t *out)
{
    bus_band_clear(out);
    spi_word_t f;
    bool any = false;
    uint8_t word = 0;
    for (uint8_t i = first; i <= last && i < w->nrec; i++) {
        if (!spi_word_on_wave(w, clk, dat, &w->rec[i], &f) || !f.in_samples) continue;   /* REC_SPI_END: not a run */
        if (!f.synced) {                                   /* its edges are not where the record says: nothing on */
            const int32_t at = edge_q(bus_wave_index(w, rec_event_t(&w->rec[i])));
            if (!any) { out->start = out->end = at; any = true; }
            out->differs = true; out->differs_a = out->end;           /* from the last place known on */
            if (at > out->end) out->end = at;
            break;
        }
        const int32_t a = f.edge[0] - f.half, b = f.edge[f.nbits - 1u] + f.half;
        if (!any) { out->start = a; out->bit = 2 * f.half; any = true; }
        out->end = b;
        char t[BUS_BAND_LABEL];
        if (f.part) {
            const size_t p = strlen(SPI_PART_PREFIX);
            memcpy(t, SPI_PART_PREFIX, p);
            uint8_t j = 0;
            for (; j < f.nbits && p + j + 1u < sizeof t; j++) t[p + j] = (char)('0' + f.want[j]);
            t[p + j] = '\0';
        } else {
            snprintf(t, sizeof t, "%02X", f.value);
        }
        const uint8_t tone = (word & 1u) ? BUS_TONE_DATA_ALT : BUS_TONE_DATA;
        if (f.first_bad == f.nbits) {
            (void)bus_band_run(out, a, b, tone, t);
        } else {
            const int32_t bad = f.edge[f.first_bad] - f.half;
            if (f.first_bad > 0u) (void)bus_band_run(out, a, bad, tone, NULL);
            out->differs = true; out->differs_a = bad;
            break;                                         /* nothing after it is drawn as known */
        }
        word++;
    }
}

void spi_phys_measure(const bus_wave_t *w, const uint8_t *clk, const uint8_t *dat, uint8_t first, uint8_t last,
                      bus_phys_t *out)
{
    memset(out, 0, sizeof *out);
    out->line = w->dec_ch;
    int64_t span = 0, periods = 0;
    int32_t k0 = (int32_t)BUS_WAVE_N, k1 = 0;
    spi_word_t f;
    for (uint8_t i = first; i <= last && i < w->nrec; i++) {
        if (!spi_word_on_wave(w, clk, dat, &w->rec[i], &f) || !f.synced || f.first_bad < f.nbits) continue;
        const int32_t a = (f.edge[0] - f.half) / BUS_BAND_Q, b = (f.edge[f.nbits - 1u] + f.half) / BUS_BAND_Q + 1;
        if (a < k0) k0 = a;
        if (b > k1) k1 = b;
        if (f.nbits > 1u) { span += f.edge[f.nbits - 1u] - f.edge[0]; periods += f.nbits - 1u; }
    }
    if (k1 <= k0) return;
    const unsigned cc = spi_clk_converter(w), dc = spi_data_converter(w);
    bus_phys_levels(w->code[cc], clk, (int32_t)BUS_WAVE_N, k0, k1, cc, out);
    bus_phys_levels(w->code[dc], dat, (int32_t)BUS_WAVE_N, k0, k1, dc, out);
    if (periods > 0) out->bit_q = (int32_t)(span / periods);
    bus_phys_edges(w->code[cc], clk, (int32_t)BUS_WAVE_N, k0, k1, cc, out);
}
