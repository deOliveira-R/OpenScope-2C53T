/*
 * OpenScope 2C53T - a LIN frame from the bus core's UART records: see lin_frame.h.
 */
#include "lin_frame.h"
#include "uart_bits.h"
#include "bus_cfg.h"       /* BUS_WAVE_LIN_FRAME_BITS: a frame's longest time */
#include <stdio.h>
#include <string.h>

#define BIT(v, i) (((v) >> (i)) & 1u)
#define LIN_PID_P0 6u
#define LIN_PID_P1 7u
#define BYTE_MAX   0xFFu

uint8_t lin_pid(uint8_t id)
{
    id &= (1u << LIN_ID_BITS) - 1u;
    const uint8_t p0 = (uint8_t)(BIT(id, 0) ^ BIT(id, 1) ^ BIT(id, 2) ^ BIT(id, 4));
    const uint8_t p1 = (uint8_t)(!(BIT(id, 1) ^ BIT(id, 3) ^ BIT(id, 4) ^ BIT(id, 5)));
    return (uint8_t)(id | (p0 << LIN_PID_P0) | (p1 << LIN_PID_P1));
}

uint8_t lin_checksum(uint8_t seed, const uint8_t *data, uint8_t n)
{
    uint32_t s = seed;
    for (uint8_t i = 0; i < n; i++) { s += data[i]; if (s > BYTE_MAX) s -= BYTE_MAX; }   /* carry added back */
    return (uint8_t)~s;
}

static bool is_brk(const bus_rec_t *r) { return BIT(r->flags, FPGA_BUS_F_UART_BRK) != 0u; }

void lin_frame_of(const bus_wave_t *w, uint8_t first, uint8_t last, lin_frame_t *out)
{
    memset(out, 0, sizeof *out);
    uint8_t b[LIN_DATA_MAX + 3u], n = 0;                     /* sync, PID, data, checksum */
    for (uint8_t i = first; i <= last && i < w->nrec; i++) {
        const bus_rec_t *r = &w->rec[i];
        if (i == first && is_brk(r)) { out->brk = true; continue; }
        if (r->flags & ((1u << FPGA_BUS_F_UART_FERR) | (1u << FPGA_BUS_F_UART_PERR))) out->uart_err = true;
        if (n < sizeof b) b[n++] = (uint8_t)r->pay[0];
    }
    out->cut_start = !out->brk;
    if (last + 1u >= w->nrec && w->rate) {
        const int64_t frame_clks = (int64_t)BUS_WAVE_LIN_FRAME_BITS * FPGA_BUS_CLK_HZ / w->rate;
        out->open_end = w->t_last - w->rec[first].ts_ext < frame_clks;
    }
    if (out->cut_start) {                                    /* its bytes as they are: data, nothing judged */
        out->ndata = n < LIN_DATA_MAX ? n : (uint8_t)LIN_DATA_MAX;
        memcpy(out->data, b, out->ndata);
        return;
    }
    if (n == 0u) return;
    out->sync_ok = b[0] == LIN_SYNC;
    if (n < 2u) return;
    out->has_pid = true;
    out->pid = b[1];
    out->id = (uint8_t)(b[1] & ((1u << LIN_ID_BITS) - 1u));
    out->pid_ok = lin_pid(out->id) == out->pid;
    if (n < 3u) return;                                      /* the header alone: no response (or cut: open_end) */
    out->ndata = (uint8_t)(n - 3u < LIN_DATA_MAX ? n - 3u : LIN_DATA_MAX);
    memcpy(out->data, &b[2], out->ndata);
    out->ck = b[n - 1u];
    const bool diag = out->id == LIN_ID_DIAG_MASTER || out->id == LIN_ID_DIAG_SLAVE;
    if (!diag && lin_checksum(out->pid, out->data, out->ndata) == out->ck) out->ck_kind = LIN_CK_ENHANCED;
    else if (lin_checksum(0u, out->data, out->ndata) == out->ck)          out->ck_kind = LIN_CK_CLASSIC;
    else                                                                  out->ck_kind = LIN_CK_BAD;
    /* the last byte is the checksum when it is one (a wrong one passes by chance once in 256), or when the frame
     * ended in the waveform; cut at its end with no checksum yet, its bytes so far are data */
    if (out->ck_kind == LIN_CK_BAD && out->open_end) {
        out->ck_kind = LIN_CK_NONE;
        out->ndata = (uint8_t)(n - 2u < LIN_DATA_MAX ? n - 2u : LIN_DATA_MAX);
        memcpy(out->data, &b[2], out->ndata);
        return;
    }
    out->has_ck = true;
}

bool lin_frame_bad(const lin_frame_t *f)
{
    if (f->cut_start) return f->uart_err;
    return !f->sync_ok || (f->has_pid && !f->pid_ok) || f->ck_kind == LIN_CK_BAD || f->uart_err;
}

void lin_frame_text(const lin_frame_t *f, char *out, unsigned n)
{
    if (f->cut_start) {
        int k = snprintf(out, n, "cut:");
        for (uint8_t i = 0; i < f->ndata && k < (int)n; i++) k += snprintf(out + k, n - (unsigned)k, " %02X", f->data[i]);
        return;
    }
    if (!f->has_pid && f->open_end) { snprintf(out, n, "break ..."); return; }
    if (!f->has_pid) { snprintf(out, n, f->brk ? (f->sync_ok ? "header cut short" : "no sync") : "no break"); return; }
    int k = snprintf(out, n, "ID %02X", f->id);
    if (!f->sync_ok && k < (int)n) k += snprintf(out + k, n - (unsigned)k, " no sync!");
    if (!f->pid_ok && k < (int)n)  k += snprintf(out + k, n - (unsigned)k, " PID parity!");
    if (!f->has_ck) {
        for (uint8_t i = 0; i < f->ndata && k < (int)n; i++) k += snprintf(out + k, n - (unsigned)k, " %02X", f->data[i]);
        if (k < (int)n) snprintf(out + k, n - (unsigned)k, f->open_end ? " ..." : " no response");
        return;
    }
    if (k < (int)n) k += snprintf(out + k, n - (unsigned)k, " [%u]", f->ndata);
    for (uint8_t i = 0; i < f->ndata && k < (int)n; i++) k += snprintf(out + k, n - (unsigned)k, " %02X", f->data[i]);
    if (k < (int)n) snprintf(out + k, n - (unsigned)k, f->ck_kind == LIN_CK_BAD ? " ck BAD" :
                             f->ck_kind == LIN_CK_CLASSIC ? " ck classic" : " ck ok");
}

typedef struct {
    const lin_frame_t *f;
    uint8_t first, pos, data, nbytes;      /* the byte's place after the break: sync 0, PID 1, ... */
} lin_roles_t;

static void lin_role(void *ctx, const bus_wave_t *w, uint8_t i, uart_role_t *ro)
{
    lin_roles_t *const s = ctx;
    const lin_frame_t *f = s->f;
    ro->err = NULL;
    ro->label[0] = '\0';
    ro->tone = BUS_TONE_START;
    if (i == s->first && f->brk) return;                      /* the break: its own run */
    const uint8_t v = (uint8_t)w->rec[i].pay[0];
    if (f->cut_start) {                                       /* no start: bytes, nothing judged */
        ro->tone = (s->data++ & 1u) ? BUS_TONE_DATA_ALT : BUS_TONE_DATA;
        snprintf(ro->label, sizeof ro->label, "%02X", v);
        return;
    }
    if (s->pos == 0u) {
        ro->tone = BUS_TONE_CTRL; snprintf(ro->label, sizeof ro->label, "sync");
        if (!f->sync_ok) { ro->err = "sync"; snprintf(ro->label, sizeof ro->label, "%02X", v); }
    } else if (s->pos == 1u) {
        ro->tone = BUS_TONE_ID; snprintf(ro->label, sizeof ro->label, "ID %02X", f->id);
        if (!f->pid_ok) ro->err = "PID parity";
    } else if (f->has_ck && s->pos + 1u == s->nbytes) {
        ro->tone = BUS_TONE_CHECK; snprintf(ro->label, sizeof ro->label, "ck");
        if (f->ck_kind == LIN_CK_BAD) ro->err = "checksum";
    } else {
        ro->tone = (s->data++ & 1u) ? BUS_TONE_DATA_ALT : BUS_TONE_DATA;
        snprintf(ro->label, sizeof ro->label, "%02X", v);
    }
    s->pos++;
}

void lin_band(const bus_wave_t *w, const uint8_t *lv, uint8_t first, uint8_t last, bus_band_t *out)
{
    lin_frame_t f;
    lin_frame_of(w, first, last, &f);
    lin_roles_t s = { &f, first, 0u, 0u, (uint8_t)(f.has_ck ? f.ndata + 3u : (f.has_pid ? 2u + f.ndata : 1u)) };
    uart_band_roles(w, lv, first, last, lin_role, &s, out);
}
