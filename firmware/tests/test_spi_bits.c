/* dsp/spi_bits.c: SPI words placed on the bus core's waveforms from their records, against the bench's truth (every
 * sampling edge's time on the line: tests/bus_line_fixture.h, made by fpga/bus/bench/c_line_fixture.py); their frames
 * (dsp/bus_units.c), their band; the lines under them. */
#include <stdio.h>
#include <string.h>
#include "spi_bits.h"
#include "bus_units.h"
#include "bus_cfg.h"
#include "bus_rec.h"
#include "bus_line_fixture.h"

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL %s line %d: %s\n", cur, __LINE__, #c); fails++; } } while (0)
static const char *cur = "";

static bus_wave_t w;
static bus_rec_t recs[BUS_WAVE_RECS];
static unsigned nrecs;

static void sink(void *ctx, const bus_rec_t *r) { (void)ctx; if (nrecs < BUS_WAVE_RECS) recs[nrecs++] = *r; }

/* a truth time (the line's clock) -> a position on the samples as the firmware has them (1/BUS_BAND_Q sample) */
static int32_t q_true(const fxl_case_t *c, uint32_t t)
{
    const int64_t s0 = (int64_t)c->wts - FXL_WTS_LAG - ((int64_t)(FXL_SAMPLES - 1u) << c->wave_sh);   /* sample 0's stamp */
    return (int32_t)(((int64_t)t - s0) * BUS_BAND_Q / ((int64_t)1 << c->wave_sh));
}

/* a time on the waveform's time base (bus_wave_time) -> its position */
static int32_t q_wave(int64_t t)
{
    return (int32_t)((t - bus_wave_time(&w, 0)) * BUS_BAND_Q / ((int64_t)1 << w.sh));
}

static int32_t absd(int32_t a, int32_t b) { return a > b ? a - b : b - a; }

/* the case's waveform and records into w, as the driver has them (t_last = the E0 time) */
static void load(const fxl_case_t *c, uint8_t proto, uint8_t dec_ch)
{
    memset(&w, 0, sizeof w);
    w.sh = c->wave_sh; w.pre = c->pre; w.t_last = c->wts; w.dec_ch = dec_ch; w.proto = proto;
    memcpy(w.th_lo, c->th_lo, 2); memcpy(w.th_hi, c->th_hi, 2);
    memcpy(w.code[0], c->a, BUS_WAVE_N); memcpy(w.code[1], c->b, BUS_WAVE_N);
    bus_rec_parser_t p;
    bus_rec_init(&p);
    nrecs = 0;
    (void)bus_rec_feed(&p, c->w, c->nw, sink, NULL);
    CHECK(nrecs > 0u && recs[0].ts_ext == recs[0].ts);       /* the records' time base is the stamps' */
    memcpy(w.rec, recs, sizeof recs); w.nrec = (uint8_t)nrecs;
}

static void band_in_order(const bus_band_t *bd)
{
    for (uint8_t r = 0; r < bd->n; r++) {
        CHECK(bd->run[r].b > bd->run[r].a);
        if (r + 1u < bd->n) CHECK(bd->run[r].b <= bd->run[r + 1u].a);
    }
}

static uint8_t clk[BUS_WAVE_N], dat[BUS_WAVE_N];
static int32_t worst;                                   /* the largest placement error seen, 1/BUS_BAND_Q sample */

static void levels(void)
{
    bus_wave_levels(&w, spi_clk_converter(&w), clk);
    bus_wave_levels(&w, spi_data_converter(&w), dat);
}

/* the case's codes again, the window moved s samples later (the samples beyond the capture: its first or last level),
 * and with swap the two converters exchanged (the clock on B: dec_ch 1) */
static void codes(const fxl_case_t *c, int32_t s, bool swap)
{
    for (unsigned cv = 0; cv < 2u; cv++) {
        const uint8_t *src = (cv ^ (swap ? 1u : 0u)) ? c->b : c->a;
        for (int32_t k = 0; k < (int32_t)BUS_WAVE_N; k++) {
            const int32_t j = k + s < 0 ? 0 : k + s >= (int32_t)BUS_WAVE_N ? (int32_t)BUS_WAVE_N - 1 : k + s;
            w.code[cv][k] = src[j];
        }
        w.th_lo[cv] = c->th_lo[cv ^ (swap ? 1u : 0u)]; w.th_hi[cv] = c->th_hi[cv ^ (swap ? 1u : 0u)];
    }
    w.t_last = (int64_t)c->wts + ((int64_t)s << c->wave_sh);
    w.dec_ch = swap ? 1u : 0u;
    levels();
}

static void one_case(const fxl_case_t *c)
{
    cur = c->name;
    load(c, BUS_PROTO_SPI, (c->cfg >> FPGA_BUS_SPI_CFG_SCK_B) & 1u);
    w.spi_mode = (uint8_t)((((c->cfg >> FPGA_BUS_SPI_CFG_CPOL) & 1u) << SPI_MODE_CPOL) |
                           (((c->cfg >> FPGA_BUS_SPI_CFG_CPHA) & 1u) << SPI_MODE_CPHA));
    w.spi_lsb = (c->cfg >> FPGA_BUS_SPI_CFG_LSB) & 1u;
    levels();
    /* each word: its value, flags and bits; every sampling edge within a sample of the truth */
    unsigned placed = 0, ui = 0, words = 0;
    int32_t period_true = 0;
    spi_word_t f;
    for (unsigned i = 0; i < nrecs && ui < c->nu; i++) {
        if (!spi_word_on_wave(&w, clk, dat, &recs[i], &f)) continue;
        while (ui < c->nu && c->u[ui].kind != FXL_U_SPI_WORD) ui++;
        if (ui >= c->nu) break;
        const fxl_unit_t *t = &c->u[ui++];
        words++;
        CHECK(f.value == t->value && f.nbits == t->nbits && f.flags == t->flags);
        CHECK(f.part == (t->nbits < SPI_WORD_MAX));
        CHECK(f.synced && f.first_bad == f.nbits);
        if (!f.synced) continue;
        placed++;
        for (uint8_t b = 0; b < f.nbits; b++) {
            const int32_t e = absd(f.edge[b], q_true(c, t->t_bit[b]));
            CHECK(e <= BUS_BAND_Q);
            if (e > worst) worst = e;
        }
        if (t->nbits == SPI_WORD_MAX && !period_true)
            period_true = (q_true(c, t->t_bit[SPI_WORD_MAX - 1u]) - q_true(c, t->t_bit[0])) / (int32_t)(SPI_WORD_MAX - 1u);
    }
    CHECK(placed == words && placed >= 4u);
    /* one frame (it ends with a partial word); it starts at its first sampling edge */
    bus_units_t us;
    bus_wave_units(&w, &us);
    CHECK(us.n == 1u && us.u[0].first == 0u && us.u[0].last == nrecs - 1u);
    CHECK(bus_wave_trigger_unit(&w, &us) == 0);
    const int32_t se = absd(q_wave(bus_unit_start(&w, &us.u[0])), q_true(c, c->u[0].t_bit[0]));
    CHECK(se <= BUS_BAND_Q);
    /* the band: a run a word, in order, touching, labelled */
    static bus_band_t bd;
    spi_band(&w, clk, dat, us.u[0].first, us.u[0].last, &bd);
    band_in_order(&bd);
    CHECK(!bd.differs && !bd.err && bd.n == words);
    char want[BUS_BAND_LABEL];
    for (uint8_t r = 0; r < bd.n && r < c->nu; r++) {
        const fxl_unit_t *t = &c->u[r];
        if (t->nbits == SPI_WORD_MAX) snprintf(want, sizeof want, "%02X", t->value);
        else {
            size_t p = (size_t)snprintf(want, sizeof want, "%s", SPI_PART_PREFIX);
            for (uint8_t b = 0; b < t->nbits; b++) want[p++] = (char)('0' + ((t->value >> (t->nbits - 1u - b)) & 1u));
            want[p] = '\0';
        }
        CHECK(strcmp(bd.run[r].label, want) == 0);
        CHECK(bd.run[r].tone == ((r & 1u) ? BUS_TONE_DATA_ALT : BUS_TONE_DATA));
        if (r + 1u < bd.n) CHECK(absd(bd.run[r].b, bd.run[r + 1u].a) <= BUS_BAND_Q);   /* back to back: SCK runs on */
    }
    CHECK(absd(bd.bit, period_true) <= BUS_BAND_Q / 4);
    /* the lines: both levels on both, one SCK period within 1 % */
    bus_phys_t ph;
    spi_phys_measure(&w, clk, dat, us.u[0].first, us.u[0].last, &ph);
    for (unsigned cv = 0; cv < 2u; cv++) CHECK(ph.ok[cv] && ph.rec_q[cv] / BUS_PHYS_CODE_Q == 192 && ph.dom_q[cv] / BUS_PHYS_CODE_Q == 64);
    CHECK(ph.bit_q > 0 && absd(ph.bit_q, period_true) <= period_true / 100);
    CHECK(ph.edges[BUS_PHYS_EDGE_IN] > 0u && ph.edges[BUS_PHYS_EDGE_OUT] > 0u && ph.edge_samples[BUS_PHYS_EDGE_OUT] <= 1u);
    printf("%-24s %u records, %u words placed (worst %ld/%d sample), period %ld (true %ld)/%d, start %ld/%d off\n",
           c->name, nrecs, placed, (long)worst, BUS_BAND_Q, (long)ph.bit_q, (long)period_true, BUS_BAND_Q, (long)se, BUS_BAND_Q);

    /* the wrong edge (the mode's other polarity): no word is where its record says, the line differs from the first */
    w.spi_mode ^= 1u << SPI_MODE_CPHA;
    spi_band(&w, clk, dat, us.u[0].first, us.u[0].last, &bd);
    CHECK(bd.differs && bd.n == 0u);
    w.spi_mode ^= 1u << SPI_MODE_CPHA;
    /* the wrong bit order: a word that is not its own mirror (0x0F) differs, the ones before it stand */
    w.spi_lsb = !w.spi_lsb;
    spi_band(&w, clk, dat, us.u[0].first, us.u[0].last, &bd);
    bool pal = true;
    uint8_t first_np = 0;
    for (uint8_t r = 0; r < nrecs && pal; r++) {
        uint8_t v = (uint8_t)recs[r].pay[0], m = 0;
        for (uint8_t b = 0; b < 8u; b++) m |= (uint8_t)(((v >> b) & 1u) << (7u - b));
        if (m != v && ((recs[r].pay[0] >> SPI_REC_NBITS_SH) & SPI_REC_NBITS_MASK) == SPI_WORD_MAX) { pal = false; first_np = r; }
    }
    if (!pal) CHECK(bd.differs && bd.n >= first_np);
    w.spi_lsb = !w.spi_lsb;

    /* the window cuts the first word (begun before the samples): it is skipped, the line does not differ, the others
     * are drawn; the unit begins before the samples */
    char second[BUS_BAND_LABEL];
    snprintf(second, sizeof second, "%02X", c->u[1].value);
    const int32_t cut0 = (q_true(c, c->u[0].t_bit[SPI_WORD_MAX / 2u]) + BUS_BAND_Q - 1) / BUS_BAND_Q;   /* mid-word */
    codes(c, cut0, false);
    spi_band(&w, clk, dat, us.u[0].first, us.u[0].last, &bd);
    CHECK(!bd.differs && bd.n == words - 1u && strcmp(bd.run[0].label, second) == 0);
    CHECK(q_wave(bus_unit_start(&w, &us.u[0])) < 0);
    /* ... and the last's end (the partial word's gap) after the samples */
    const int32_t cut1 = q_true(c, c->u[words - 1u].t_end) / BUS_BAND_Q - (int32_t)BUS_WAVE_N - 2;
    codes(c, cut1, false);
    spi_band(&w, clk, dat, us.u[0].first, us.u[0].last, &bd);
    CHECK(!bd.differs && bd.n == words - 1u && strcmp(bd.run[bd.n - 1u].label, second) != 0);
    /* SCK on converter B: the same words */
    codes(c, 0, true);
    spi_band(&w, clk, dat, us.u[0].first, us.u[0].last, &bd);
    CHECK(!bd.differs && bd.n == words && strcmp(bd.run[1].label, second) == 0);
}

int main(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof fxl_cases / sizeof fxl_cases[0]; i++)
        if (fxl_cases[i].proto == FXL_SPI) { one_case(&fxl_cases[i]); n++; }
    cur = "";
    CHECK(n >= 2u);
    printf("test_spi_bits: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
