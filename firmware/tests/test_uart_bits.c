/* dsp/uart_bits.c: UART bytes placed on the bus core's waveforms from their records, against the bench's truth (every
 * bit's time on the line: tests/bus_line_fixture.h, made by fpga/bus/bench/c_line_fixture.py); their band; the line
 * under them. */
#include <stdio.h>
#include <string.h>
#include "uart_bits.h"
#include "bus_units.h"
#include "bus_cfg.h"
#include "bus_rec.h"
#include "bus_line_fixture.h"

#define SQUARE_HALF_SAMPLES 3u      /* the other line's square: a change every 3 samples, ... */
#define SQUARE_LO           40u     /* ... between these codes (well apart: both levels would be seen) */
#define SQUARE_HI           200u

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL %s line %d: %s\n", cur, __LINE__, #c); fails++; } } while (0)
static const char *cur = "";

static bus_wave_t w;
static uint8_t lv[BUS_WAVE_N];
static bus_rec_t recs[BUS_WAVE_RECS];
static unsigned nrecs;

static void sink(void *ctx, const bus_rec_t *r) { (void)ctx; if (nrecs < BUS_WAVE_RECS) recs[nrecs++] = *r; }

/* a truth time (the line's clock) -> a position on the samples as the firmware has them (1/BUS_BAND_Q sample) */
static int32_t q_true(const fxl_case_t *c, uint32_t t)
{
    const int64_t s0 = (int64_t)c->wts - FXL_WTS_LAG - ((int64_t)(FXL_SAMPLES - 1u) << c->wave_sh);   /* sample 0's stamp */
    return (int32_t)(((int64_t)t - s0) * BUS_BAND_Q / ((int64_t)1 << c->wave_sh));
}

static int32_t absd(int32_t a, int32_t b) { return a > b ? a - b : b - a; }

static void one_case(const fxl_case_t *c)
{
    cur = c->name;
    memset(&w, 0, sizeof w);
    w.sh = c->wave_sh; w.pre = c->pre; w.t_last = c->wts; w.dec_ch = 0;
    memcpy(w.th_lo, c->th_lo, 2); memcpy(w.th_hi, c->th_hi, 2);
    memcpy(w.code[0], c->a, BUS_WAVE_N); memcpy(w.code[1], c->b, BUS_WAVE_N);
    w.rate = (uint32_t)bus_cfg_div_round(FPGA_BUS_CLK_HZ, c->ticks << c->sen_sh);
    w.proto = BUS_PROTO_UART;
    w.data_bits = (c->cfg >> FPGA_BUS_UART_CFG_DATA7) & 1u ? 7u : 8u;
    w.parity = !((c->cfg >> FPGA_BUS_UART_CFG_PAR) & 1u) ? BUS_PARITY_NONE :
               ((c->cfg >> FPGA_BUS_UART_CFG_ODD) & 1u) ? BUS_PARITY_ODD : BUS_PARITY_EVEN;
    bus_rec_parser_t p;
    bus_rec_init(&p);
    nrecs = 0;
    (void)bus_rec_feed(&p, c->w, c->nw, sink, NULL);
    CHECK(nrecs > 0u && recs[0].ts_ext == recs[0].ts);       /* the records' time base is the stamps' */
    memcpy(w.rec, recs, sizeof recs); w.nrec = (uint8_t)nrecs;
    bus_wave_levels(&w, 0, lv);
    const int32_t bit = uart_bit_q(&w);
    unsigned placed = 0, ui = 0;
    for (unsigned i = 0; i < nrecs && ui < c->nu; i++) {
        const fxl_unit_t *t = &c->u[ui];
        if (t->kind != FXL_U_BYTE && t->kind != FXL_U_BREAK) { ui++; i--; continue; }
        uart_frame_t f;
        if (!uart_frame_on_wave(&w, lv, &recs[i], &f)) continue;
        ui++;
        if (t->t0 == 0u || q_true(c, t->t0) < 0 || q_true(c, t->t_end) >= (int32_t)(BUS_WAVE_N * BUS_BAND_Q)) continue;
        placed++;
        CHECK(f.value == t->value && f.brk == (t->kind == FXL_U_BREAK));
        CHECK(f.synced && f.first_bad == f.nbits);
        /* the start edge within half a sample of the truth (the change falls between two samples), each bit within a
         * sample (the bit time is the decoder's, whole clocks), the end likewise */
        CHECK(absd(f.start[0], q_true(c, t->t0)) <= BUS_BAND_Q / 2 + 1);
        for (uint8_t b = 0; b < f.nbits && b < t->nbits; b++) CHECK(absd(f.start[b], q_true(c, t->t_bit[b])) <= BUS_BAND_Q);
        if (f.brk) CHECK(absd(f.brk_end, q_true(c, t->t_end)) <= BUS_BAND_Q);
        else       CHECK(absd(f.start[f.nbits], q_true(c, t->t_end)) <= BUS_BAND_Q);
    }
    CHECK(placed > 0u);
    /* the units: messages (a break begins one); the band of each: runs in order, touching or apart, the bytes' labels */
    bus_units_t us;
    bus_wave_units(&w, &us);
    CHECK(us.n > 0u && bus_wave_trigger_unit(&w, &us) >= 0);
    static bus_band_t bd;
    unsigned errs = 0;
    for (uint8_t k = 0; k < us.n; k++) {
        uart_band(&w, lv, us.u[k].first, us.u[k].last, &bd);
        CHECK(!bd.differs && bd.bit == bit);
        for (uint8_t r = 0; r < bd.n; r++) {
            CHECK(bd.run[r].b > bd.run[r].a);
            if (r + 1u < bd.n) CHECK(bd.run[r].b <= bd.run[r + 1u].a);
        }
        if (bd.err) { errs++; CHECK(strcmp(bd.err_name, "parity") == 0 || strcmp(bd.err_name, "frame") == 0); }
        bus_phys_t ph;
        /* the message's own line only: the other converter (here a busy square of its own) is not judged by these
         * bits (it was: a second UART's levels came out as a mix of both) */
        const unsigned other = uart_rec_converter(&w, &w.rec[us.u[k].first]) ^ 1u;
        static uint8_t keep[BUS_WAVE_N];
        memcpy(keep, w.code[other], sizeof keep);
        for (uint32_t s = 0; s < BUS_WAVE_N; s++) w.code[other][s] = (s / SQUARE_HALF_SAMPLES) & 1u ? SQUARE_HI : SQUARE_LO;
        uart_phys_measure(&w, lv, us.u[k].first, us.u[k].last, &ph);
        memcpy(w.code[other], keep, sizeof keep);
        CHECK(ph.line == (other ^ 1u) && !ph.ok[other]);
        if (bd.n > 4u) {                                   /* a few bytes: both levels, the bit time within 1 % */
            CHECK(ph.ok[ph.line] && ph.rec_q[ph.line] / BUS_PHYS_CODE_Q > ph.dom_q[ph.line] / BUS_PHYS_CODE_Q);
            CHECK(ph.bit_q > 0 && absd(ph.bit_q, bit) <= bit / 100);
        }
    }
    /* a long stream: the message's bytes reach back past the window's start (the driver keeps records two windows
     * back) as one unit; those are not drawn and do not fill the band, the bytes in the samples are */
    if (strcmp(c->name, "line_uart_8n1") == 0 && nrecs + 24u <= BUS_WAVE_RECS) {
        const uint8_t n0 = (uint8_t)nrecs, extra = 24u;
        const int64_t frame = uart_frame_clks(&w);
        memmove(&w.rec[extra], &w.rec[0], n0 * sizeof w.rec[0]);
        for (uint8_t k = 0; k < extra; k++) {
            w.rec[k] = w.rec[extra];
            w.rec[k].ts_ext = w.rec[extra].ts_ext - (int64_t)(extra - k) * frame;   /* back to back before the first */
            w.rec[k].pay[0] = k;
        }
        w.nrec = (uint8_t)(n0 + extra);
        bus_units_t u2;
        bus_wave_units(&w, &u2);
        static bus_band_t b2;
        uart_band(&w, lv, u2.u[u2.n - 1u].first, u2.u[u2.n - 1u].last, &b2);
        unsigned in_view = 0;
        for (uint8_t r = 0; r < b2.n; r++) {
            CHECK(b2.run[r].a >= 0);
            if (b2.run[r].tone == BUS_TONE_DATA || b2.run[r].tone == BUS_TONE_DATA_ALT) in_view++;
        }
        CHECK(in_view == placed && !b2.differs);
        memmove(&w.rec[0], &w.rec[extra], n0 * sizeof w.rec[0]);
        w.nrec = n0;
    }
    const bool want_err = strstr(c->name, "perr") || strstr(c->name, "ferr") || strstr(c->name, "parity") || strstr(c->name, "frame");
    if (want_err) CHECK(errs > 0u);
    printf("%-24s %u records, %u placed, %u units, bit %ld/%d sample%s\n", c->name, nrecs, placed, us.n, (long)bit,
           BUS_BAND_Q, errs ? ", error marked" : "");
}

int main(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof fxl_cases / sizeof fxl_cases[0]; i++)
        if (fxl_cases[i].proto == FXL_UART || fxl_cases[i].proto == FXL_LIN) { one_case(&fxl_cases[i]); n++; }
    cur = "";
    CHECK(n >= 5u);
    printf("test_uart_bits: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
