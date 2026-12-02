/* dsp/i2c_bits.c: I2C bytes and STOPs placed on the bus core's waveforms from their records, against the bench's truth
 * (every SCL rise, START and STOP on the line: tests/bus_line_fixture.h, made by fpga/bus/bench/c_line_fixture.py);
 * their transactions (dsp/bus_units.c), their band; the lines under them. */
#include <stdio.h>
#include <string.h>
#include "i2c_bits.h"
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

static uint8_t scl[BUS_WAVE_N], sda[BUS_WAVE_N];
static int32_t worst;                                   /* the largest placement error seen, 1/BUS_BAND_Q sample */

static void levels(void)
{
    bus_wave_levels(&w, i2c_scl_converter(&w), scl);
    bus_wave_levels(&w, i2c_sda_converter(&w), sda);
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

static const bus_run_t *find_run(const bus_band_t *bd, const char *label)
{
    for (uint8_t r = 0; r < bd->n; r++) if (strcmp(bd->run[r].label, label) == 0) return &bd->run[r];
    return NULL;
}

static void one_case(const fxl_case_t *c)
{
    cur = c->name;
    load(c, BUS_PROTO_I2C, c->cfg & 1u);                   /* REG_I2C_CFG bit 0: SCL on B */
    levels();
    unsigned placed = 0, stops = 0, ui = 0, nacks = 0;
    int32_t period_true = 0, periods = 0;
    for (unsigned i = 0; i < nrecs && ui < c->nu; i++) {
        const fxl_unit_t *t = &c->u[ui++];
        i2c_byte_t f;
        i2c_stop_t p;
        if (i2c_stop_on_wave(&w, scl, sda, &recs[i], &p)) {
            CHECK(t->kind == FXL_U_I2C_STOP && p.synced);
            const int32_t e = absd(p.at, q_true(c, t->t0));
            CHECK(e <= BUS_BAND_Q && p.scl_rise <= p.at);
            if (e > worst) worst = e;
            stops++;
            continue;
        }
        CHECK(i2c_byte_on_wave(&w, scl, sda, &recs[i], &f));
        CHECK(t->kind == FXL_U_I2C_BYTE);
        CHECK(f.value == t->value && f.flags == t->flags && f.ack == (t->aux != 0u));
        CHECK(f.synced && f.first_bad == I2C_BITS);
        if (!f.synced) continue;
        placed++;
        nacks += !f.ack;
        for (uint8_t b = 0; b < I2C_BITS; b++) {
            const int32_t e = absd(f.rise[b], q_true(c, t->t_bit[b]));
            CHECK(e <= BUS_BAND_Q);
            if (e > worst) worst = e;
            CHECK(f.cell[b] < f.rise[b] && f.rise[b] < f.cell[b + 1u]);
        }
        CHECK(f.has_start == (t->t0 != 0u));
        if (t->t0) {
            const int32_t e = absd(f.start_at, q_true(c, t->t0));
            CHECK(e <= BUS_BAND_Q && f.start_at < f.cell[0]);
            if (e > worst) worst = e;
        }
        period_true += q_true(c, t->t_bit[I2C_ACK]) - q_true(c, t->t_bit[0]);
        periods += I2C_ACK;
    }
    period_true /= periods;
    CHECK(stops == 1u && placed + stops == nrecs);
    /* one transaction (a repeated START stays in it), from its START */
    bus_units_t us;
    bus_wave_units(&w, &us);
    CHECK(us.n == 1u && us.u[0].first == 0u && us.u[0].last == nrecs - 1u);
    CHECK(bus_wave_trigger_unit(&w, &us) == 0);
    const int32_t se = absd(q_wave(bus_unit_start(&w, &us.u[0])), q_true(c, c->u[0].t0));
    CHECK(se <= BUS_BAND_Q);
    /* the band: S, the address and its direction, the ACKs, the bytes, P; in order */
    static bus_band_t bd;
    i2c_band(&w, scl, sda, us.u[0].first, us.u[0].last, &bd);
    band_in_order(&bd);
    CHECK(!bd.differs && !bd.err && bd.n > 0u);
    CHECK(strcmp(bd.run[0].label, "S") == 0 && bd.run[0].tone == BUS_TONE_START);
    CHECK(strcmp(bd.run[bd.n - 1u].label, "P") == 0 && bd.run[bd.n - 1u].tone == BUS_TONE_END);
    char want[BUS_BAND_LABEL];
    snprintf(want, sizeof want, "%02X %c", c->u[0].value >> 1, (c->u[0].value & 1u) ? 'R' : 'W');
    const bus_run_t *ad = find_run(&bd, want);
    CHECK(ad && ad->tone == BUS_TONE_ID && (ad + 1)->tone == BUS_TONE_CTRL && strcmp((ad + 2)->label, "A") == 0);
    unsigned acks = 0, ns = 0, srs = 0;
    for (uint8_t r = 0; r < bd.n; r++) {
        acks += strcmp(bd.run[r].label, "A") == 0;
        ns += strcmp(bd.run[r].label, "N") == 0;
        srs += strcmp(bd.run[r].label, "Sr") == 0;
    }
    CHECK(acks + ns == placed && ns == nacks);
    for (unsigned i = 0; i < nrecs; i++)
        if (c->u[i].kind == FXL_U_I2C_BYTE && !(c->u[i].flags >> FPGA_BUS_F_I2C_ADDR & 1u)) {
            snprintf(want, sizeof want, "%02X", c->u[i].value);
            CHECK(find_run(&bd, want) != NULL);
        }
    CHECK(srs == (strstr(c->name, "read") ? 1u : 0u));
    /* the lines: both levels on both, one SCL period within 1 % (a stretched clock has none), the rises */
    i2c_phys_t ph;
    i2c_phys_measure(&w, scl, sda, us.u[0].first, us.u[0].last, &ph);
    for (unsigned cv = 0; cv < 2u; cv++) {
        CHECK(ph.phys.ok[cv] && ph.phys.rec_q[cv] / BUS_PHYS_CODE_Q == 192 && ph.phys.dom_q[cv] / BUS_PHYS_CODE_Q == 64);
        CHECK(ph.rises[cv] > 0u && ph.rise_q[cv] > 0 && ph.rise_q[cv] <= BUS_BAND_Q);   /* a step: under a sample */
    }
    if (!strstr(c->name, "stretch")) CHECK(ph.phys.bit_q > 0 && absd(ph.phys.bit_q, period_true) <= period_true / 100);
    printf("%-24s %u records, %u bytes + %u STOP placed (worst %ld/%d sample), period %ld (true %ld)/%d, rise %ld ns,"
           " start %ld/%d off\n", c->name, nrecs, placed, stops, (long)worst, BUS_BAND_Q, (long)ph.phys.bit_q,
           (long)period_true, BUS_BAND_Q, (long)i2c_q_ns(&w, ph.rise_q[i2c_sda_converter(&w)]), (long)se, BUS_BAND_Q);

    /* an address no device answers: SDA high in its ACK bit, the record's ack 0 -> "N" and the unit's error there */
    i2c_byte_t a0;
    CHECK(i2c_byte_on_wave(&w, scl, sda, &recs[0], &a0) && a0.addr);
    const unsigned dc = i2c_sda_converter(&w);
    for (int32_t k = a0.cell[I2C_ACK] / BUS_BAND_Q + 1; k <= a0.cell[I2C_BITS] / BUS_BAND_Q; k++) w.code[dc][k] = w.th_hi[dc];
    w.rec[0].pay[0] &= (uint16_t)~(1u << I2C_REC_ACK_BIT);
    levels();
    i2c_band(&w, scl, sda, us.u[0].first, us.u[0].last, &bd);
    CHECK(!bd.differs && bd.err && strcmp(bd.err_name, "NACK") == 0 && bd.err_at == a0.cell[I2C_ACK]);
    CHECK(ad && strcmp(bd.run[(ad - bd.run) + 2].label, "N") == 0);
    /* ... and the record's ack against a line that acknowledged: the line differs at the ACK bit */
    memcpy(w.code[dc], dc ? c->b : c->a, BUS_WAVE_N);
    levels();
    i2c_band(&w, scl, sda, us.u[0].first, us.u[0].last, &bd);
    CHECK(bd.differs && bd.differs_a == a0.cell[I2C_ACK]);
    memcpy(w.rec, recs, sizeof recs);

    /* the window cuts the first byte (its START and first bits before the samples): skipped, the line does not
     * differ, the rest drawn to the STOP; the unit begins before the samples */
    codes(c, (q_true(c, c->u[0].t_bit[I2C_BITS / 2u]) + BUS_BAND_Q - 1) / BUS_BAND_Q, false);
    i2c_band(&w, scl, sda, us.u[0].first, us.u[0].last, &bd);
    CHECK(!bd.differs && bd.n > 0u && strcmp(bd.run[0].label, "S") != 0 && strcmp(bd.run[bd.n - 1u].label, "P") == 0);
    CHECK(q_wave(bus_unit_start(&w, &us.u[0])) < 0);
    /* ... and the STOP after the samples */
    codes(c, q_true(c, c->u[nrecs - 1u].t0) / BUS_BAND_Q - (int32_t)BUS_WAVE_N - 2, false);
    i2c_band(&w, scl, sda, us.u[0].first, us.u[0].last, &bd);
    CHECK(!bd.differs && bd.n > 0u && strcmp(bd.run[0].label, "S") == 0 && strcmp(bd.run[bd.n - 1u].label, "P") != 0);
    /* SCL on converter B: the same transaction */
    const uint8_t runs = bd.n;
    codes(c, 0, true);
    i2c_band(&w, scl, sda, us.u[0].first, us.u[0].last, &bd);
    if (bd.differs || bd.err || bd.n <= runs) printf("  swap: differs %d at %ld, err %d, n %u (cut %u)\n", bd.differs, (long)bd.differs_a, bd.err, bd.n, runs);
    CHECK(!bd.differs && !bd.err && bd.n > runs && strcmp(bd.run[0].label, "S") == 0 && strcmp(bd.run[bd.n - 1u].label, "P") == 0);
}

int main(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof fxl_cases / sizeof fxl_cases[0]; i++)
        if (fxl_cases[i].proto == FXL_I2C) { one_case(&fxl_cases[i]); n++; }
    cur = "";
    CHECK(n >= 3u);
    printf("test_i2c_bits: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
