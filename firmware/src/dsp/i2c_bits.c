/*
 * OpenScope 2C53T - an I2C byte's bits placed on SCL and SDA, and a transaction on the band: see i2c_bits.h.
 */
#include "i2c_bits.h"
#include <stdio.h>
#include <string.h>

#define FLAG(r, f) (((r)->flags >> (f)) & 1u)
#define NS_PER_S   1000000000LL

unsigned i2c_scl_converter(const bus_wave_t *w) { return w->dec_ch & 1u; }
unsigned i2c_sda_converter(const bus_wave_t *w) { return (w->dec_ch & 1u) ^ 1u; }

/* the record's line event on the waveform's time base: its timestamp less the decoder's lag, the samples' own on */
static int64_t rec_event_t(const bus_rec_t *r)
{
    return r->ts_ext - (I2C_REC_LAG_CLKS - BUS_WAVE_STAMP_LAG_CLKS);
}

/* an edge first seen at sample k: between it and the sample before; its time and its place (1/BUS_BAND_Q sample) */
static int64_t edge_t(const bus_wave_t *w, int32_t k) { return bus_wave_time(w, k) - ((int64_t)1 << w->sh) / 2; }
static int32_t edge_q(int32_t k) { return k * BUS_BAND_Q - BUS_BAND_Q / 2; }

static bool has_start_flag(const bus_rec_t *r) { return FLAG(r, FPGA_BUS_F_I2C_START) || FLAG(r, FPGA_BUS_F_I2C_RSTART); }

int64_t i2c_rec_start_t(const bus_wave_t *w, const bus_rec_t *r)
{
    const int64_t t = rec_event_t(r);
    const int32_t k_ev = bus_wave_index(w, t);
    if (k_ev < 0 || k_ev >= (int32_t)BUS_WAVE_N) return t;
    int32_t k[I2C_BITS];
    if (r->type == FPGA_BUS_REC_I2C_STOP)
        return bus_wave_edges(w, i2c_sda_converter(w), k_ev + I2C_EDGE_SLACK_SAMPLES, 1u, k, 1u) ? edge_t(w, k[0]) : t;
    if (r->type != FPGA_BUS_REC_I2C_BYTE) return t;
    if (bus_wave_edges(w, i2c_scl_converter(w), k_ev + I2C_EDGE_SLACK_SAMPLES, 1u, k, I2C_BITS) < I2C_BITS)
        return bus_wave_time(w, 0) - ((int64_t)1 << w->sh);
    int32_t s;
    if (has_start_flag(r) && bus_wave_edges(w, i2c_sda_converter(w), k[0] - 1, 0u, &s, 1u)) return edge_t(w, s);
    return edge_t(w, k[0]);
}

/* the first change of lv to `to` after sample k; -1: none in the samples */
static int32_t next_edge(const uint8_t *lv, int32_t k, uint8_t to)
{
    for (int32_t j = k + 1; j < (int32_t)BUS_WAVE_N; j++)
        if (j >= 1 && lv[j] == to && lv[j - 1] != to) return j;
    return -1;
}

bool i2c_byte_on_wave(const bus_wave_t *w, const uint8_t *scl, const uint8_t *sda, const bus_rec_t *r, i2c_byte_t *out)
{
    memset(out, 0, sizeof *out);
    if (r->type != FPGA_BUS_REC_I2C_BYTE || r->npay < 1u) return false;
    out->value = (uint8_t)(r->pay[0] & I2C_REC_DATA_MASK);
    out->ack = ((r->pay[0] >> I2C_REC_ACK_BIT) & 1u) != 0u;
    out->flags = r->flags;
    out->addr = FLAG(r, FPGA_BUS_F_I2C_ADDR) != 0u;
    for (uint8_t i = 0; i < I2C_ACK; i++) out->want[i] = (uint8_t)((out->value >> (I2C_ACK - 1u - i)) & 1u);   /* MSB first */
    out->want[I2C_ACK] = out->ack ? 0u : 1u;
    out->first_bad = I2C_BITS;
    /* the ACK's rise at the record's event, the byte's other bits the rises before it */
    const int32_t k_ev = bus_wave_index(w, rec_event_t(r));
    if (k_ev < 0 || k_ev >= (int32_t)BUS_WAVE_N) return true;
    int32_t k[I2C_BITS], f[I2C_BITS + 1u];
    if (bus_wave_edges_lv(scl, k_ev + I2C_EDGE_SLACK_SAMPLES, 1u, k, I2C_BITS) < I2C_BITS) return true;
    out->in_samples = true;
    if (k[I2C_ACK] < k_ev - I2C_EDGE_SLACK_SAMPLES) return true;
    out->synced = true;
    /* the cells: SCL's fall before each rise (between two rises SCL has fallen), and the one after the ACK's */
    for (uint8_t i = 0; i < I2C_BITS; i++) {
        int32_t fall;
        f[i] = bus_wave_edges_lv(scl, k[i] - 1, 0u, &fall, 1u) && (i == 0u || fall > k[i - 1u]) ? fall : -1;
    }
    f[I2C_BITS] = next_edge(scl, k[I2C_ACK], 0u);
    for (uint8_t i = 0; i < I2C_BITS; i++) {
        out->rise[i] = edge_q(k[i]);
        /* SDA in the middle of SCL's high (where it holds still: it changes only while SCL is low) */
        const int32_t fall = f[i + 1u] > k[i] ? f[i + 1u] : k[i] + 1;
        const int32_t mid = (k[i] + fall - 1) / 2;
        out->seen[i] = sda[mid];
        if (out->seen[i] != out->want[i] && out->first_bad == I2C_BITS) out->first_bad = i;
    }
    /* a cell with no fall in the samples (the window's edges): as far from its rise as the next bit's is */
    for (uint8_t i = 0; i <= I2C_BITS; i++) out->cell[i] = f[i] >= 0 ? edge_q(f[i]) : 0;
    if (f[0] < 0) out->cell[0] = out->rise[0] - (out->rise[1] - out->cell[1]);
    if (f[I2C_BITS] < 0) out->cell[I2C_BITS] = out->rise[I2C_ACK] + (out->rise[I2C_ACK] - out->cell[I2C_ACK]);
    /* the START: SDA's last fall before the first rise, SCL high (i2c_dec.sv: SCL high at it and the tick before) */
    int32_t s;
    if (has_start_flag(r) && bus_wave_edges_lv(sda, k[0] - 1, 0u, &s, 1u) && scl[s] == 1u && scl[s - 1] == 1u) {
        out->has_start = true;
        out->start_at = edge_q(s);
    }
    return true;
}

bool i2c_stop_on_wave(const bus_wave_t *w, const uint8_t *scl, const uint8_t *sda, const bus_rec_t *r, i2c_stop_t *out)
{
    memset(out, 0, sizeof *out);
    if (r->type != FPGA_BUS_REC_I2C_STOP) return false;
    const int32_t k_ev = bus_wave_index(w, rec_event_t(r));
    if (k_ev < 0 || k_ev >= (int32_t)BUS_WAVE_N) return true;
    out->in_samples = true;
    int32_t s, c;
    if (!bus_wave_edges_lv(sda, k_ev + I2C_EDGE_SLACK_SAMPLES, 1u, &s, 1u) || s < k_ev - I2C_EDGE_SLACK_SAMPLES ||
        scl[s] != 1u) return true;
    out->synced = true;
    out->at = edge_q(s);
    out->scl_rise = bus_wave_edges_lv(scl, s, 1u, &c, 1u) ? edge_q(c) : out->at;
    return true;
}

/* a run of at least a sample: a START or STOP whose two edges fall in one sample still shows */
static void run_min(bus_band_t *b, int32_t a, int32_t e, uint8_t tone, const char *label)
{
    (void)bus_band_run(b, a, e - a < BUS_BAND_Q ? a + BUS_BAND_Q : e, tone, label);
}

void i2c_band(const bus_wave_t *w, const uint8_t *scl, const uint8_t *sda, uint8_t first, uint8_t last, bus_band_t *out)
{
    bus_band_clear(out);
    bool any = false;
    uint8_t data = 0;
    for (uint8_t i = first; i <= last && i < w->nrec; i++) {
        const bus_rec_t *r = &w->rec[i];
        i2c_byte_t f;
        i2c_stop_t p;
        bool in, synced;
        if (i2c_stop_on_wave(w, scl, sda, r, &p)) { in = p.in_samples; synced = p.synced; }
        else if (i2c_byte_on_wave(w, scl, sda, r, &f)) { in = f.in_samples; synced = f.synced; }
        else continue;
        if (!in) continue;                                 /* the window cut it */
        if (!synced) {                                     /* its edges are not where the record says: nothing on */
            const int32_t at = edge_q(bus_wave_index(w, rec_event_t(r)));
            if (!any) { out->start = out->end = at; any = true; }
            out->differs = true; out->differs_a = out->end;           /* from the last place known on */
            if (at > out->end) out->end = at;
            break;
        }
        if (r->type == FPGA_BUS_REC_I2C_STOP) {
            if (!any) { out->start = p.scl_rise; any = true; }
            run_min(out, p.scl_rise, p.at, BUS_TONE_END, "P");
            out->end = p.at > p.scl_rise + BUS_BAND_Q ? p.at : p.scl_rise + BUS_BAND_Q;
            continue;
        }
        if (!any) {
            out->start = f.has_start ? f.start_at : f.cell[0];
            out->bit = (f.rise[I2C_ACK] - f.rise[0]) / (int32_t)I2C_ACK;
            any = true;
        }
        if (f.has_start) run_min(out, f.start_at, f.cell[0], BUS_TONE_START, FLAG(r, FPGA_BUS_F_I2C_RSTART) ? "Sr" : "S");
        const uint8_t known = f.first_bad;
        char t[BUS_BAND_LABEL];
        if (f.addr) {
            snprintf(t, sizeof t, "%02X %c", f.value >> 1, (f.value & 1u) ? 'R' : 'W');
            (void)bus_band_run(out, f.cell[0], f.cell[known < I2C_RW ? known : I2C_RW], BUS_TONE_ID, known >= I2C_RW ? t : NULL);
            if (known > I2C_RW) (void)bus_band_run(out, f.cell[I2C_RW], f.cell[I2C_ACK], BUS_TONE_CTRL, NULL);
        } else {
            snprintf(t, sizeof t, "%02X", f.value);
            const uint8_t tone = (data & 1u) ? BUS_TONE_DATA_ALT : BUS_TONE_DATA;
            (void)bus_band_run(out, f.cell[0], f.cell[known < I2C_ACK ? known : I2C_ACK], tone, known >= I2C_ACK ? t : NULL);
            data++;
        }
        if (known > I2C_ACK) {
            (void)bus_band_run(out, f.cell[I2C_ACK], f.cell[I2C_BITS], BUS_TONE_END, f.ack ? "A" : "N");
            if (f.addr && !f.ack && !out->err) { out->err = true; out->err_at = f.cell[I2C_ACK]; out->err_name = "NACK"; }
        }
        out->end = f.cell[I2C_BITS];
        if (known < I2C_BITS) {
            out->differs = true; out->differs_a = f.cell[known];
            out->end = f.cell[I2C_BITS];
            break;                                         /* nothing after it is drawn as known */
        }
    }
}

/* the slowest rise (I2C_TR_LO_PCT to _HI_PCT) of converter c (code its codes, lv its levels, lo / hi its levels x BUS_PHYS_CODE_Q) over
 * samples [k0, k1), each crossing interpolated between the two samples either side of it, looked for between the
 * rise's neighbouring changes of level */
static void slowest_rise(const uint8_t *code, const uint8_t *lv, int32_t k0, int32_t k1, int32_t lo, int32_t hi,
                         int32_t *rise_q, uint8_t *rises)
{
    const int32_t a = lo + (hi - lo) * I2C_TR_LO_PCT / 100, b = lo + (hi - lo) * I2C_TR_HI_PCT / 100;
    int32_t prev = 0;
    if (k0 < 1) k0 = 1;
    if (k1 > (int32_t)BUS_WAVE_N) k1 = (int32_t)BUS_WAVE_N;
    for (int32_t k = 1; k < k1; k++) {
        if (lv[k] == lv[k - 1]) continue;
        const int32_t here = prev;
        prev = k;
        if (lv[k] != 1u || k < k0) continue;
        int32_t next = next_edge(lv, k, 0u);
        if (next < 0) next = (int32_t)BUS_WAVE_N;
        int32_t j = k;                                     /* back to the last sample at or below the low mark */
        while (j - 1 > here && code[j - 1] * BUS_PHYS_CODE_Q > a) j--;
        int32_t m = k;                                     /* on to the first at or above the high mark */
        while (m < next - 1 && code[m] * BUS_PHYS_CODE_Q < b) m++;
        const int32_t x0 = code[j - 1] * BUS_PHYS_CODE_Q, x1 = code[j] * BUS_PHYS_CODE_Q;
        const int32_t y0 = code[m - 1] * BUS_PHYS_CODE_Q, y1 = code[m] * BUS_PHYS_CODE_Q;
        if (!(x0 <= a && x1 > a && y0 < b && y1 >= b)) continue;      /* not both crossings between the changes */
        const int32_t t10 = (j - 1) * BUS_BAND_Q + (a - x0) * BUS_BAND_Q / (x1 - x0);
        const int32_t t90 = (m - 1) * BUS_BAND_Q + (b - y0) * BUS_BAND_Q / (y1 - y0);
        if (*rises < UINT8_MAX) (*rises)++;
        if (t90 - t10 > *rise_q) *rise_q = t90 - t10;
    }
}

void i2c_phys_measure(const bus_wave_t *w, const uint8_t *scl, const uint8_t *sda, uint8_t first, uint8_t last,
                      i2c_phys_t *out)
{
    memset(out, 0, sizeof *out);
    out->phys.line = w->dec_ch;
    int64_t span = 0, periods = 0;
    int32_t k0 = (int32_t)BUS_WAVE_N, k1 = 0;
    for (uint8_t i = first; i <= last && i < w->nrec; i++) {
        i2c_byte_t f;
        i2c_stop_t p;
        int32_t a, b;
        if (i2c_stop_on_wave(w, scl, sda, &w->rec[i], &p)) {
            if (!p.synced) continue;
            a = p.scl_rise; b = p.at;
        } else if (i2c_byte_on_wave(w, scl, sda, &w->rec[i], &f)) {
            if (!f.synced || f.first_bad < I2C_BITS) continue;
            a = f.has_start ? f.start_at : f.cell[0]; b = f.cell[I2C_BITS];
            span += f.rise[I2C_ACK] - f.rise[0]; periods += I2C_ACK;
        } else {
            continue;
        }
        if (a / BUS_BAND_Q < k0) k0 = a / BUS_BAND_Q;
        if (b / BUS_BAND_Q + 1 > k1) k1 = b / BUS_BAND_Q + 1;
    }
    if (k1 <= k0) return;
    const unsigned cc = i2c_scl_converter(w), dc = i2c_sda_converter(w);
    bus_phys_levels(w->code[cc], scl, (int32_t)BUS_WAVE_N, k0, k1, cc, &out->phys);
    bus_phys_levels(w->code[dc], sda, (int32_t)BUS_WAVE_N, k0, k1, dc, &out->phys);
    if (periods > 0) out->phys.bit_q = (int32_t)(span / periods);
    bus_phys_edges(w->code[cc], scl, (int32_t)BUS_WAVE_N, k0, k1, cc, &out->phys);
    for (unsigned c = 0; c < 2u; c++)
        if (out->phys.ok[c])
            slowest_rise(w->code[c], c == cc ? scl : sda, k0, k1, out->phys.dom_q[c], out->phys.rec_q[c],
                         &out->rise_q[c], &out->rises[c]);
}

int32_t i2c_q_ns(const bus_wave_t *w, int32_t q)
{
    return (int32_t)(((int64_t)q << w->sh) * NS_PER_S / ((int64_t)FPGA_BUS_CLK_HZ * BUS_BAND_Q));
}
