/* dsp/lin_frame.c: LIN's protected identifier and checksums, and a frame from the bus core's records of the bench's
 * LIN frame (tests/bus_line_fixture.h, line_lin_19200) on its waveform's band. */
#include <stdio.h>
#include <string.h>
#include "lin_frame.h"
#include "uart_bits.h"
#include "bus_cfg.h"
#include "bus_rec.h"
#include "bus_line_fixture.h"

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static bus_wave_t w;
static uint8_t lv[BUS_WAVE_N];
static void sink(void *ctx, const bus_rec_t *r) { (void)ctx; if (w.nrec < BUS_WAVE_RECS) w.rec[w.nrec++] = *r; }

static void numbers(void)
{
    /* ISO 17987-3 / LIN 2.x: PIDs of the diagnostic IDs, and the specification's checksum example */
    CHECK(lin_pid(0x3Cu) == 0x3Cu && lin_pid(0x3Du) == 0x7Du && lin_pid(0x00u) == 0x80u && lin_pid(0x01u) == 0xC1u);
    const uint8_t d[3] = { 0x55u, 0x93u, 0xE5u };
    CHECK(lin_checksum(0x4Au, d, 3u) == 0xE6u);
    CHECK(lin_checksum(0u, NULL, 0u) == 0xFFu);
}

static void bench_frame(void)
{
    const fxl_case_t *c = NULL;
    for (unsigned i = 0; i < sizeof fxl_cases / sizeof fxl_cases[0]; i++) if (fxl_cases[i].proto == FXL_LIN) c = &fxl_cases[i];
    CHECK(c != NULL);
    if (!c) return;
    memset(&w, 0, sizeof w);
    w.sh = c->wave_sh; w.pre = c->pre; w.t_last = c->wts; w.dec_ch = 0; w.proto = BUS_PROTO_LIN;
    w.data_bits = 8u; w.parity = BUS_PARITY_NONE;
    memcpy(w.th_lo, c->th_lo, 2); memcpy(w.th_hi, c->th_hi, 2);
    memcpy(w.code[0], c->a, BUS_WAVE_N); memcpy(w.code[1], c->b, BUS_WAVE_N);
    w.rate = (uint32_t)bus_cfg_div_round(FPGA_BUS_CLK_HZ, c->ticks << c->sen_sh);
    bus_rec_parser_t p;
    bus_rec_init(&p);
    (void)bus_rec_feed(&p, c->w, c->nw, sink, NULL);
    bus_wave_levels(&w, 0, lv);
    /* the truth's units: break, sync, PID, data, checksum */
    uint8_t want_data[LIN_DATA_MAX], nd = 0, want_id = 0, want_ck = 0;
    for (unsigned i = 0; i < c->nu; i++) {
        if (c->u[i].lin == FXL_LIN_PID) want_id = c->u[i].value & 0x3Fu;
        if (c->u[i].lin == FXL_LIN_DATA && nd < LIN_DATA_MAX) want_data[nd++] = c->u[i].value;
        if (c->u[i].lin == FXL_LIN_CHECKSUM) want_ck = c->u[i].value;
    }
    lin_frame_t f;
    lin_frame_of(&w, 0, (uint8_t)(w.nrec - 1u), &f);
    CHECK(f.brk && f.sync_ok && f.has_pid && f.pid_ok && f.id == want_id && f.has_ck && f.ndata == nd);
    CHECK(memcmp(f.data, want_data, nd) == 0 && f.ck == want_ck && f.ck_kind == LIN_CK_ENHANCED && !f.uart_err);
    char t[96];
    lin_frame_text(&f, t, sizeof t);
    printf("  %s\n", t);
    CHECK(strstr(t, "ck ok") != NULL);
    static bus_band_t bd;
    lin_band(&w, lv, 0, (uint8_t)(w.nrec - 1u), &bd);
    CHECK(!bd.differs && !bd.err && bd.n > 0u);
    bool brk = false, sync = false, id = false, ck = false;
    char idl[BUS_BAND_LABEL];
    snprintf(idl, sizeof idl, "ID %02X", want_id);
    for (uint8_t r = 0; r < bd.n; r++) {
        brk |= strcmp(bd.run[r].label, "break") == 0;
        sync |= strcmp(bd.run[r].label, "sync") == 0 && bd.run[r].tone == BUS_TONE_CTRL;
        id |= strcmp(bd.run[r].label, idl) == 0 && bd.run[r].tone == BUS_TONE_ID;
        ck |= strcmp(bd.run[r].label, "ck") == 0 && bd.run[r].tone == BUS_TONE_CHECK;
        if (r + 1u < bd.n) CHECK(bd.run[r].b <= bd.run[r + 1u].a);
    }
    CHECK(brk && sync && id && ck);
    /* cut at the start (no break): its bytes, nothing judged; cut at the end (the newest sample just after the PID):
     * no response is not said */
    lin_frame_of(&w, 1, (uint8_t)(w.nrec - 1u), &f);
    CHECK(f.cut_start && !lin_frame_bad(&f) && f.ndata > 0u);
    {
        bus_wave_t *const wp = &w;
        const uint8_t keep = wp->nrec;
        const int64_t tl = wp->t_last;
        wp->nrec = 3u;                                    /* break, sync, PID */
        wp->t_last = wp->rec[2].ts_ext;
        lin_frame_of(wp, 0, 2, &f);
        lin_frame_text(&f, t, sizeof t);
        CHECK(f.open_end && !f.has_ck && strstr(t, "no response") == NULL && !lin_frame_bad(&f));
        wp->nrec = 5u;                                    /* ... and two bytes of its response: not judged */
        wp->t_last = wp->rec[4].ts_ext;
        lin_frame_of(wp, 0, 4, &f);
        CHECK(f.open_end && !f.has_ck && f.ndata == 2u && !lin_frame_bad(&f));
        wp->nrec = keep; wp->t_last = tl;
    }
    /* a checksum that is wrong in the record, the frame over (the next frame's break after it): marked at it; the
     * line, which has the right one, differs from there on */
    const uint8_t last = (uint8_t)(w.nrec - 1u);
    w.rec[w.nrec] = w.rec[0];
    w.rec[w.nrec].ts_ext = w.rec[last].ts_ext + (int64_t)BUS_WAVE_LIN_FRAME_BITS * FPGA_BUS_CLK_HZ / w.rate;
    w.nrec++;
    w.rec[last].pay[0] ^= 1u;
    lin_frame_of(&w, 0, last, &f);
    CHECK(f.ck_kind == LIN_CK_BAD && !f.open_end);
    lin_band(&w, lv, 0, last, &bd);
    CHECK(bd.err && strcmp(bd.err_name, "checksum") == 0 && bd.differs);
}

int main(void)
{
    numbers();
    bench_frame();
    printf("test_lin_frame: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
