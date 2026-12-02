/* dsp/can_bits.c: a CAN frame's bits rebuilt from its record, against the bus core bench's own CAN builders
 * (tests/can_bits_fixture.h), and placed on lines made from them (drift, a wrong bit). */
#include <stdio.h>
#include <string.h>
#include "can_bits.h"

typedef struct { uint32_t id; int ext, rtr, dlc; uint8_t data[8]; uint16_t crc; const char *bits; } fx_bits_t;
#include "can_bits_fixture.h"
#include "bus_wave_unit_fixture.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

#define FIXED_TAIL  (1u + 2u + CAN_BITS_EOF_W)   /* CRC delimiter, ACK slot + delimiter, EOF */

static can_frame_t frame_of(const fx_bits_t *x, uint8_t field)
{
    can_frame_t f;
    memset(&f, 0, sizeof f);
    f.ide = x->ext != 0; f.rtr = x->rtr != 0; f.dlc = (uint8_t)x->dlc;
    f.key = (uint32_t)x->id | (f.ide ? CAN_KEY_IDE : 0u);
    f.ndata = f.rtr ? 0u : (uint8_t)(x->dlc < 8 ? x->dlc : 8);
    memcpy(f.data, x->data, f.ndata);
    f.field = field;
    return f;
}

static bool same_prefix(const can_bits_t *b, const char *s, unsigned n)
{
    for (unsigned i = 0; i < n; i++) if (b->b[i].v != (uint8_t)(s[i] - '0')) return false;
    return true;
}

/* whole frames: every bit SOF..CRC as the bench sends it, the CRC, then the fixed tail */
static void against_bench(void)
{
    static can_bits_t b;
    unsigned nfx = sizeof fx_bits / sizeof fx_bits[0], ok = 0;
    for (unsigned k = 0; k < nfx; k++) {
        const fx_bits_t *x = &fx_bits[k];
        const can_frame_t f = frame_of(x, FPGA_BUS_CF_EOF);
        can_bits_build(&f, &b);
        const unsigned ns = (unsigned)strlen(x->bits);
        bool good = b.n == ns + FIXED_TAIL && same_prefix(&b, x->bits, ns) && b.crc_built && b.crc == x->crc;
        good = good && b.b[ns].v == 1u && b.b[ns].field == FPGA_BUS_CF_CRC_DEL && b.b[ns + 1].v == 0u &&
               b.b[ns + 2].v == 1u && b.b[b.n - 1].field == FPGA_BUS_CF_EOF && b.b[0].field == CAN_BITS_SOF;
        unsigned stuffs = 0;                     /* stuff bits: each the opposite of the five before it */
        for (unsigned i = 0; i < ns; i++)
            if (b.b[i].stuff) {
                stuffs++;
                good = good && i >= CAN_BITS_STUFF_RUN;
                for (unsigned j = 1; good && j <= CAN_BITS_STUFF_RUN; j++) good = b.b[i - j].v != b.b[i].v;
            }
        /* unstuffed: SOF, the ID and control bits (standard 11 + RTR IDE r0; extended 11 + SRR IDE + 18 + RTR r1 r0),
         * DLC, data, CRC */
        good = good && ns - stuffs == 1u + (x->ext ? 34u : 14u) + 4u + 8u * f.ndata + CAN_BITS_CRC_W;
        if (!good) printf("FAIL bench frame %u (id %X): n %u vs %u + %u, crc %04X vs %04X\n", k, (unsigned)x->id, b.n, ns,
                          FIXED_TAIL, b.crc, x->crc);
        ok += good;
        CHECK(good);
    }
    printf("bench frames: %u of %u\n", ok, nfx);
}

/* frames that broke: the bits stop in the field they broke in (data: the whole bytes it had) */
static void broken(void)
{
    static can_bits_t b;
    const fx_bits_t *x = &fx_bits[0];                    /* 0x123, 8 bytes */
    can_frame_t f = frame_of(x, FPGA_BUS_CF_DATA);
    f.ndata = 3;                                         /* a stuff error in byte 3 */
    can_bits_build(&f, &b);
    CHECK(!b.crc_built && same_prefix(&b, x->bits, b.n) && b.b[b.n - 1].field == FPGA_BUS_CF_DATA && b.b[b.n - 1].byte == 2u);
    f = frame_of(x, FPGA_BUS_CF_ID_A);                   /* broke in the ID: the SOF only */
    can_bits_build(&f, &b);
    CHECK(b.n == 1u && b.b[0].v == 0u);
    f = frame_of(x, FPGA_BUS_CF_CRC_DEL);                /* a form error at the CRC delimiter: up to it */
    can_bits_build(&f, &b);
    CHECK(b.crc_built && b.b[b.n - 1].field == FPGA_BUS_CF_CRC_DEL && b.n == strlen(x->bits) + 1u);
    f = frame_of(x, FPGA_BUS_CF_EOF);                    /* nobody acknowledged: the ACK slot recessive */
    f.errs = 1u << FPGA_BUS_F_CAN_ACK;
    can_bits_build(&f, &b);
    CHECK(b.b[strlen(x->bits) + 1u].field == FPGA_BUS_CF_ACK && b.b[strlen(x->bits) + 1u].v == 1u);
}

#define LINE_N        1024u
#define IDLE_BEFORE   37                       /* samples of recessive before the SOF */

/* a line from the bits: spb samples a bit (1/CAN_BITS_Q), recessive around; flip: a bit drawn the other way (-1 none) */
static void line_of(const can_bits_t *b, int32_t sof, int32_t spb, int flip, uint8_t *lv)
{
    memset(lv, 1, LINE_N);
    for (unsigned i = 0; i < b->n; i++) {
        const int32_t s = sof + (int32_t)i * spb, e = s + spb;
        for (int32_t k = (s + CAN_BITS_Q - 1) / CAN_BITS_Q; k < (e + CAN_BITS_Q - 1) / CAN_BITS_Q && k < (int32_t)LINE_N; k++)
            lv[k] = (uint8_t)(b->b[i].v ^ ((int)i == flip));
    }
}

static void placed(void)
{
    static can_bits_t b;
    static can_place_t p;
    static uint8_t lv[LINE_N];
    const can_frame_t f = frame_of(&fx_bits[0], FPGA_BUS_CF_EOF);
    can_bits_build(&f, &b);
    const int32_t nominal = 125000000 / 500000 * CAN_BITS_Q / 64;      /* 500 kbit/s at 512 ns a sample: 3.906 */
    const int32_t sof = IDLE_BEFORE * CAN_BITS_Q;
    /* the transmitter's clock off by up to 1 % either way: every bit read right, each start near the truth */
    const int drift_permille[] = { -10, -5, 0, 5, 10 };
    for (unsigned d = 0; d < sizeof drift_permille / sizeof drift_permille[0]; d++) {
        const int32_t spb = nominal + nominal * drift_permille[d] / 1000;
        line_of(&b, sof, spb, -1, lv);
        can_bits_place(lv, LINE_N, sof, nominal, &b, &p);
        CHECK(p.bad == 0u && p.first_bad == b.n && p.resyncs > 0u);
        int32_t worst = 0;
        for (unsigned i = 0; i < b.n; i++) {
            const int32_t e = p.start[i] - (sof + (int32_t)i * spb);
            if ((e < 0 ? -e : e) > worst) worst = e < 0 ? -e : e;
        }
        CHECK(worst <= CAN_BITS_Q + nominal / 2);        /* a sample of quantisation, and the drift until the next edge */
        if (drift_permille[d] == 0) CHECK(worst <= CAN_BITS_Q);
    }
    /* a bit the line has the other way: the first disagreement is that bit */
    const int flip = 40;
    line_of(&b, sof, nominal, flip, lv);
    can_bits_place(lv, LINE_N, sof, nominal, &b, &p);
    CHECK(p.bad >= 1u && p.first_bad == flip);
    {
        static bus_wave_t w;                     /* a frame the line disagrees with: no bit time from it */
        memset(&w, 0, sizeof w);
        can_phys_t ph;
        can_phys_measure(&w, &b, &p, &ph);
        CHECK(ph.bit_q == 0);
    }
    /* the frame running off the right edge: the bits there are off the samples, not wrong */
    line_of(&b, sof, nominal, -1, lv);
    can_bits_place(lv, 300u, sof, nominal, &b, &p);
    CHECK(p.bad == 0u && p.seen[b.n - 1] == CAN_BIT_OFF);
    /* the SOF before the first sample: those bits are off too */
    can_bits_place(lv + 100, LINE_N - 100u, sof - 100 * CAN_BITS_Q, nominal, &b, &p);
    CHECK(p.bad == 0u && p.seen[0] == CAN_BIT_OFF);
}

/* A placed frame's band (bus_band.h): runs in order and touching from the SOF to the end, one per field and data
 * byte, the ID's label, every byte's, a notch per stuff bit; an extended ID's label over both its parts. */
static void band_check(const can_frame_t *f, const can_bits_t *b, const can_place_t *p)
{
    static bus_band_t bd;
    can_bits_band(f, b, p, NULL, &bd);
    CHECK(bd.n > 0u && bd.start == p->start[0] && bd.end == p->end && bd.bit > 0 && !bd.differs && !bd.err);
    CHECK(bd.run[0].a == p->start[0] && bd.run[0].tone == BUS_TONE_START && bd.run[bd.n - 1u].b == p->end);
    unsigned data = 0, stuff = 0;
    char key[BUS_BAND_LABEL], t[BUS_BAND_LABEL];
    can_key_text(f->key, key, sizeof key);
    bool id_label = false;
    for (uint8_t i = 0; i < bd.n; i++) {
        CHECK(bd.run[i].b > bd.run[i].a);
        if (i + 1u < bd.n) CHECK(bd.run[i].b == bd.run[i + 1u].a);
        if (bd.run[i].tone == BUS_TONE_DATA || bd.run[i].tone == BUS_TONE_DATA_ALT) {
            snprintf(t, sizeof t, "%02X", f->data[data]);
            CHECK(strcmp(bd.run[i].label, t) == 0 && bd.run[i].tone == ((data & 1u) ? BUS_TONE_DATA_ALT : BUS_TONE_DATA));
            data++;
        }
        if (bd.run[i].tone == BUS_TONE_ID && strcmp(bd.run[i].label, key) == 0) id_label = true;
    }
    for (uint8_t i = 0; i < b->n; i++) stuff += b->b[i].stuff;
    CHECK(data == f->ndata && bd.notches == stuff);
    CHECK(f->ide ? (bd.over && strcmp(bd.over_label, key) == 0) : (id_label && !bd.over));
    /* an error mark comes through by its kind */
    const can_err_mark_t em = { true, FPGA_BUS_F_CAN_ACK, p->end };
    can_bits_band(f, b, p, &em, &bd);
    CHECK(bd.err && bd.err_at == p->end && strcmp(bd.err_name, "no ACK") == 0);
}

/* the waveform from the unit: both frames' bits read as the line has them, the SOF on the edge, and the frames' fields
 * where the line shows them (0x123's data byte 0 = A2, the counter then) */
static void unit_wave(void)
{
    static bus_wave_t w;
    static uint8_t lv[BUS_WAVE_N];
    static can_bits_t b;
    static can_place_t p;
    memset(&w, 0, sizeof w);
    const uint8_t lo[2] = FXW_TH_LO, hi[2] = FXW_TH_HI;
    w.sh = FXW_SH; w.t_last = FXW_T_LAST; w.dec_ch = FXW_DEC_CH; w.inv = FXW_INV;
    memcpy(w.th_lo, lo, 2); memcpy(w.th_hi, hi, 2);
    memcpy(w.code[0], fxw_a, BUS_WAVE_N); memcpy(w.code[1], fxw_b, BUS_WAVE_N);
    bus_wave_levels(&w, w.dec_ch, lv);
    unsigned frames = 0;
    for (unsigned i = 0; i < sizeof fxw_recs / sizeof fxw_recs[0]; i++) {
        bus_rec_t r;
        memset(&r, 0, sizeof r);
        r.type = fxw_recs[i].type; r.flags = fxw_recs[i].flags; r.ovr = fxw_recs[i].ovr != 0;
        r.ts_ext = fxw_recs[i].ts_ext; r.ts = (uint32_t)r.ts_ext; r.npay = fxw_recs[i].npay;
        r.words = (uint8_t)(FPGA_BUS_REC_HDR_W + r.npay);
        memcpy(r.pay, fxw_recs[i].pay, sizeof r.pay);
        can_frame_t f;
        if (!can_bits_on_wave(&w, lv, &r, FXW_RATE, &f, &b, &p)) continue;
        frames++;
        const int32_t sof_k = (p.start[0] + CAN_BITS_Q - 1) / CAN_BITS_Q;        /* the SOF's first sample */
        CHECK(sof_k >= 1 && lv[sof_k] == 0u && lv[sof_k - 1] == 1u);           /* ... is the edge into dominant */
        CHECK(p.bad == 0u && p.first_bad == b.n);                               /* every bit as the line has it */
        CHECK(p.seen[b.n - 1] != CAN_BIT_OFF);                                   /* ... the whole frame in the window */
        CHECK(p.resyncs > 0u);
        if (i == 0) CHECK(f.key == 0x123u && f.data[0] == 0xA2u && f.ndata == 8u);
        band_check(&f, &b, &p);
        /* the line under it: CAN-L recessive ~185, dominant ~152; CAN-H recessive ~185, dominant ~200; the bit time
         * 500 kbit/s at 512 ns a sample (3.906) within half a percent; the edges within a sample */
        can_phys_t ph;
        can_phys_measure(&w, &b, &p, &ph);
        CHECK(ph.ok[0] && ph.ok[1]);
        CHECK(ph.rec_q[0] / CAN_PHYS_CODE_Q >= 182 && ph.rec_q[0] / CAN_PHYS_CODE_Q <= 188);
        CHECK(ph.dom_q[0] / CAN_PHYS_CODE_Q >= 148 && ph.dom_q[0] / CAN_PHYS_CODE_Q <= 156);
        CHECK(ph.rec_q[1] / CAN_PHYS_CODE_Q >= 182 && ph.rec_q[1] / CAN_PHYS_CODE_Q <= 188);
        CHECK(ph.dom_q[1] / CAN_PHYS_CODE_Q >= 196 && ph.dom_q[1] / CAN_PHYS_CODE_Q <= 204);
        const int32_t nominal = 125000000 / 500000 * CAN_BITS_Q / 64;
        CHECK(ph.bit_q > nominal - nominal / 200 && ph.bit_q < nominal + nominal / 200);
        CHECK(ph.edges[CAN_PHYS_EDGE_IN] > 0u && ph.edges[CAN_PHYS_EDGE_OUT] > 0u);
        CHECK(ph.edge_samples[CAN_PHYS_EDGE_IN] <= 1u && ph.edge_samples[CAN_PHYS_EDGE_OUT] <= 1u);
        printf("  phys: CH1 %ld/%ld CH2 %ld/%ld (x%d), bit %ld/%d sample, edges in %u (%u) out %u (%u)\n",
               (long)ph.rec_q[0], (long)ph.dom_q[0], (long)ph.rec_q[1], (long)ph.dom_q[1], CAN_PHYS_CODE_Q,
               (long)ph.bit_q, CAN_BITS_Q, ph.edges[0], ph.edge_samples[0], ph.edges[1], ph.edge_samples[1]);
        printf("unit frame %u: %u bits, SOF at sample %ld, end %ld, resyncs %u\n", i, b.n, (long)sof_k,
               (long)(p.end / CAN_BITS_Q), p.resyncs);
    }
    CHECK(frames == 2u);
    /* the line's own bit time, from its pulses alone: 500 kbit/s at 512 ns a sample = 3.906 samples, within 2 % */
    const int32_t est = bus_wave_bit_estimate(lv);
    const int32_t want = 125000000 / 500000 * BUS_WAVE_BIT_Q / 64;
    CHECK(est > want - want / 50 && est < want + want / 50);
    printf("the line's bit: %ld/%d sample (500 kbit/s: %ld)\n", (long)est, BUS_WAVE_BIT_Q, (long)want);
}

int main(void)
{
    unit_wave();
    against_bench();
    broken();
    placed();
    printf("test_can_bits: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
