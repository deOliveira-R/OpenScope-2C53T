/*
 * OpenScope 2C53T - the bus analyser from the bench shell (FEATURE_BENCHSHELL): what is not a setting.
 *
 * The Bus instrument is entered and set up through the properties like any other (`set sys.instrument bus`,
 * `set bus.ch1 canl`, `set bus.rate 500000`, `set bus.run off`; `describe bus.*`). This adds:
 *
 *   bus level 1|2      measure the line on CH1|CH2 (a capture by the bus core) and set bus.loN / bus.hiN from it
 *   bus read [N]|stop  take up to N records from the ring and print them; the ring fills only while a reader wants
 *                      it, so the first `bus read` opens it (records from then on); stop closes it. The stream's
 *                      `stream on bus` reads the same ring (one reader: the two would share the records)
 *   bus mark           an event mark into the records (BUS_REC_MARK; the OK key on the Bus page does the same)
 *   bus stat           the driver's counters
 *   bus cat [clear]    the CAN catalog, one ID a line (dsp/can_catalog.h); clear empties it
 *   bus base           the CAN baseline (drivers/bus_data.h; set bus.base learn|compare|off): what it holds and,
 *                      comparing, each ID that differs from it (new, gone, rate, length, bits moved)
 *   bus sig            the signals the CAN database (dsp/can_dbc.h) decodes from each ID's newest data
 *   bus data ...       the bus data store (util/busdata_store.h): list; put / data / end upload (scripts/dbc_put.py);
 *                      clear N
 *   bus probe 1|2      decode CAN on CH1|CH2 both ways round (the wire test of AUTO and Bus entry): the frames each
 *                      way gave, and the wire that makes
 *   bus wave [raw]     the newest waveform (dsp/bus_wave.h): its time, the records with it and, for each CAN frame,
 *                      its SOF placed on the samples and the line's nearest edge into dominant; raw: its records
 *                      as `bus read` prints them, and every sample (A B, hex, oldest first)
 *   bus deep [raw]     the CAN core's deep capture of the newest waveform (dsp/can_deep.h): the level log's changes
 *                      and the edge windows' edges, in core clocks from the log's oldest entry; raw: each window's
 *                      samples (A, then B, oldest first)
 *
 * The waveform runs, takes one (single) or stops with bus.capture.
 * The CAN match trigger is bus.match / bus.mid / bus.merr (UP/DOWN on the Bus page steps bus.mid through the catalog).
 */
#include "shell_bench.h"
#if FEATURE_BENCHSHELL
#include <stdlib.h>
#include <string.h>
#include "shell_parts.h"
#include "fpga_bus.h"
#include "fpga.h"            /* scope_frontend_*: the front end in force */
#include "scope_vpos.h"
#include "model_shell.h"
#include "bus_setup.h"
#include "can_catalog.h"
#include "bus_data.h"
#include "watchdog.h"         /* HEALTH_DEADLINE_MS: how soon the executor takes a request */
#include "input_handler.h"    /* input_call_sync: the store's writes run on the executor */
#include "model.h"            /* prop_format: bus.base's words */
#include <stdio.h>

#define BUS_READ_DEFAULT  16u                /* records `bus read` prints when not told */
#define BUS_READ_CHUNK    16u
#define BUS_WAVE_SOF_SEARCH  64              /* samples either side of a placed SOF searched for the line's edge */
#define BUS_WAVE_SOF_SHOW     3              /* codes printed either side of it */
#define BUS_WAVE_RAW_LINE    32u             /* sample pairs a line in `bus wave raw` */

static const char *tok(char **p)
{
    while (**p == ' ') (*p)++;
    if (!**p) return NULL;
    char *s = *p;
    while (**p && **p != ' ') (*p)++;
    if (**p) *(*p)++ = 0;
    return s;
}

static void print_rec(const bus_rec_t *r)
{
    usb_debug_printf("rec %u %02X %u %lu %lu", r->type, r->flags, r->ovr ? 1u : 0u,
                     (unsigned long)(r->ts_ext >> 32), (unsigned long)(uint32_t)r->ts_ext);
    for (unsigned i = 0; i < r->npay; i++) usb_debug_printf(" %04X", r->pay[i]);
    usb_send_str("\r\n");
}

static void print_catalog(void)
{
    can_cat_head_t h;
    if (!fpga_bus_catalog_head(&h)) { usb_send_str("bus: err no catalog (Bus not in)\r\n"); return; }
    usb_debug_printf("bus: cat ids %lu frames %lu full %lu gaps %lu malformed %lu (stuff %lu crc %lu form %lu ack %lu)\r\n",
                     (unsigned long)h.n, (unsigned long)h.frames, (unsigned long)h.full, (unsigned long)h.gaps,
                     (unsigned long)h.malformed, (unsigned long)h.malformed_err[FPGA_BUS_F_CAN_STUFF],
                     (unsigned long)h.malformed_err[FPGA_BUS_F_CAN_CRC], (unsigned long)h.malformed_err[FPGA_BUS_F_CAN_FORM],
                     (unsigned long)h.malformed_err[FPGA_BUS_F_CAN_ACK]);
    /* per ID: key, frames, remote, matched, errors s/c/f/a, period mean/min/max (cycles), dlc, varied, data, moved */
    for (uint32_t i = 0; i < h.n; i++) {
        can_cat_entry_t e;
        if (!fpga_bus_catalog_entry(i, &e)) break;
        char key[12];
        can_key_text(e.key, key, sizeof key);
        usb_debug_printf("cat %s %lu %lu %lu %lu/%lu/%lu/%lu %lu %lu %lu %u %u", key, (unsigned long)e.frames,
                         (unsigned long)e.rtr, (unsigned long)e.matched, (unsigned long)e.err[0], (unsigned long)e.err[1],
                         (unsigned long)e.err[2], (unsigned long)e.err[3], (unsigned long)can_cat_period(&e),
                         (unsigned long)e.period_min, (unsigned long)e.period_max, e.dlc, e.dlc_varied ? 1u : 0u);
        usb_send_str(" d");
        for (unsigned b = 0; b < e.ndata; b++) usb_debug_printf(" %02X", e.data[b]);
        usb_send_str(" m");
        for (unsigned b = 0; b < e.ndata; b++) usb_debug_printf(" %02X", e.changed[b]);
        usb_send_str("\r\n");
    }
}

/* The decoder's level of sample k (1 = recessive / idle once inverted), by the middle of the thresholds then. */
static unsigned wave_level(const bus_wave_t *w, int32_t k)
{
    const unsigned c = w->dec_ch;
    const unsigned mid = ((unsigned)w->th_lo[c] + w->th_hi[c] + 1u) / 2u;
    return (unsigned)(w->code[c][k] >= mid) ^ ((w->inv >> c) & 1u);
}

/* the CAN core's deep capture of the newest waveform (can_deep.h): its status, the level log's changes and the edge
 * windows' edges, times in core clocks from the log's oldest entry; raw: every window's samples */
#define BUS_DEEP_SHOW_LOG  24u   /* log entries printed (the oldest); raw: all of them */
static void print_deep(bool raw)
{
    const bus_wave_t *w = fpga_bus_wave_hold(FPGA_BUS_WAVE_READER_SHELL, NULL);
    if (!w) { usb_send_str("bus: no waveform yet\r\n"); return; }
    if (!w->deep) { usb_send_str("bus: the newest waveform has no deep capture (not the CAN core?)\r\n");
                    fpga_bus_wave_release(FPGA_BUS_WAVE_READER_SHELL); return; }
    const can_deep_status_t *s = &w->dst;
    const can_log_span_t sp = can_deep_log_span(s);
    usb_debug_printf("deep wave %lu %s: log %u entries (state %u, wrapped %u, newest t %lu), windows slot %u full %u, "
                     "log_cfg %02X win_cfg %02X post %u, diff %u\r\n", (unsigned long)w->num,
                     w->forced ? "forced" : "triggered", sp.n, s->log_state, s->log_wrapped, (unsigned long)s->log_t,
                     s->win_slot, s->win_full, w->log_cfg, w->win_cfg, w->win_post, w->diff);
    /* the oldest entry's time: the newest's less every later entry's DT (no copy of the log: RAM) */
    uint32_t t0 = s->log_t;
    for (unsigned i = 1; i < sp.n; i++) t0 -= w->log[i] & CAN_DEEP_DT_MASK;
    bus_units_t u;
    bus_wave_units(w, &u);
    const int tu = bus_wave_trigger_unit(w, &u);
    const int tf = tu >= 0 ? u.u[tu].first : -1;
    if (tf >= 0) usb_debug_printf("trigger frame ts %lu (t0 %+ld)\r\n", (unsigned long)w->rec[tf].ts,
                                  (long)(int32_t)(w->rec[tf].ts - t0));
    uint32_t t = t0;
    for (unsigned i = 0; i < sp.n && (raw || i < BUS_DEEP_SHOW_LOG); i++) {
        if (i > 0u) t += w->log[i] & CAN_DEEP_DT_MASK;
        usb_debug_printf("log %u t %lu a %u b %u\r\n", i, (unsigned long)(t - t0),
                         (w->log[i] >> FPGA_CAN_LOG_LINE_A) & 1u, (w->log[i] >> FPGA_CAN_LOG_LINE_B) & 1u);
    }
    const bool wrap = (w->win_cfg >> FPGA_CAN_WIN_WRAP) & 1u;
    const uint8_t nw = can_deep_win_count(s, wrap);
    for (uint8_t i = 0; i < nw; i++) {
        static can_win_t win;
        const uint8_t slot = can_deep_win_slot(s, wrap, i);
        can_deep_win_parse(&w->win[slot * CAN_DEEP_WIN_WORDS], slot, &win);
        uint8_t mn[2] = { 255, 255 }, mx[2] = { 0, 0 };
        for (unsigned k = 0; k < FPGA_CAN_WIN_LD; k++)
            for (unsigned c = 0; c < 2u; c++) {
                if (win.code[c][k] < mn[c]) mn[c] = win.code[c][k];
                if (win.code[c][k] > mx[c]) mx[c] = win.code[c][k];
            }
        usb_debug_printf("win %u slot %u edge %u t %lu A %u..%u B %u..%u\r\n", i, slot, win.edge,
                         (unsigned long)(win.t_edge - t0), mn[0], mx[0], mn[1], mx[1]);
        if (raw) {
            for (unsigned c = 0; c < 2u; c++) {
                usb_send_str(c ? " B" : " A");
                for (unsigned k = 0; k < FPGA_CAN_WIN_LD; k++) usb_debug_printf(" %u", win.code[c][k]);
                usb_send_str("\r\n");
            }
        }
    }
    fpga_bus_wave_release(FPGA_BUS_WAVE_READER_SHELL);
}

static void print_wave(bool raw)
{
    fpga_bus_wave_info_t in;
    fpga_bus_wave_info(&in);
    usb_debug_printf("bus: wave %s, mode %u, %s, count %lu\r\n", in.on ? "on" : "off", in.mode,
                     in.waiting ? "waiting" : (in.single_done ? "single taken" : "resting or stopped"), (unsigned long)in.count);
    const bus_wave_t *w = fpga_bus_wave_hold(FPGA_BUS_WAVE_READER_SHELL, NULL);
    if (!w) { usb_send_str("bus: no waveform yet\r\n"); return; }
    usb_debug_printf("wave %lu sh %u %s t_last %lu %lu dec %c th %u..%u %u..%u inv %u recs %u\r\n", (unsigned long)w->num,
                     w->sh, w->forced ? "forced" : "triggered", (unsigned long)(w->t_last >> 32), (unsigned long)(uint32_t)w->t_last,
                     w->dec_ch ? 'B' : 'A', w->th_lo[0], w->th_hi[0], w->th_lo[1], w->th_hi[1], w->inv, w->nrec);
    for (unsigned i = 0; i < w->nrec; i++) {
        const bus_rec_t *r = &w->rec[i];
        const int32_t k = bus_wave_index(w, r->ts_ext);
        usb_debug_printf("wrec %u %02X sof %ld", r->type, r->flags, (long)k);
        if (r->type == FPGA_BUS_REC_CAN) {
            can_frame_t f;
            char key[12];
            can_frame_from_rec(r, &f);
            can_key_text(f.key, key, sizeof key);
            usb_debug_printf(" id %s dlc %u field %u", key, f.dlc, f.field);
            if (k > BUS_WAVE_SOF_SHOW && k < (int32_t)BUS_WAVE_N - BUS_WAVE_SOF_SHOW) {
                usb_send_str(" codes");
                for (int32_t j = k - BUS_WAVE_SOF_SHOW; j <= k + BUS_WAVE_SOF_SHOW; j++)
                    usb_debug_printf(j == k ? " [%u]" : " %u", w->code[w->dec_ch][j]);
                int32_t best = -1;               /* the first dominant sample of the nearest edge into it */
                for (int32_t j = k - BUS_WAVE_SOF_SEARCH; j <= k + BUS_WAVE_SOF_SEARCH; j++) {
                    if (j < 1 || j >= (int32_t)BUS_WAVE_N) continue;
                    if (wave_level(w, j - 1) == 1u && wave_level(w, j) == 0u &&
                        (best < 0 || abs(j - k) < abs(best - k))) best = j;
                }
                if (best >= 0) usb_debug_printf(" edge %ld (sof - edge %ld samples)", (long)best, (long)(k - best));
                else usb_send_str(" edge none");
            }
        }
        usb_send_str("\r\n");
    }
    for (unsigned i = 0; raw && i < w->nrec; i++) print_rec(&w->rec[i]);
    for (uint32_t k = 0; raw && k < BUS_WAVE_N; k += BUS_WAVE_RAW_LINE) {
        usb_debug_printf("raw %lu", (unsigned long)k);
        for (uint32_t j = k; j < k + BUS_WAVE_RAW_LINE; j++) usb_debug_printf(" %02X%02X", w->code[0][j], w->code[1][j]);
        usb_send_str("\r\n");
    }
    fpga_bus_wave_release(FPGA_BUS_WAVE_READER_SHELL);
}

/* The pair as bus.loN / bus.hiN, in the order that never has lo >= hi on the way (each set re-applies the decoder). */
static bool set_thresholds(unsigned ch, uint8_t lo, uint8_t hi)
{
    const uint16_t id_lo = ch ? PROP_ID_BUS_LO2 : PROP_ID_BUS_LO1, id_hi = ch ? PROP_ID_BUS_HI2 : PROP_ID_BUS_HI1;
    if (lo >= bus_setup.th_hi[ch]) return model_shell_request(id_hi, hi) && model_shell_request(id_lo, lo);
    return model_shell_request(id_lo, lo) && model_shell_request(id_hi, hi);
}


/* ---- the bus data store (util/busdata_store.h): `bus data` lists it; put / data / end upload a blob in chunks
 * (scripts/dbc_put.py), as `fpga cores` does a core; clear N removes one. Every reply starts "bus data:". */
#define BUS_DATA_SHELL_CHUNK  48u      /* bytes a `bus data data` line carries at most (scripts/dbc_put.py, fpga_put.py) */
#define BUS_LINE_MAX  (sizeof "data data 4294967295 " + 2u * BUS_DATA_SHELL_CHUNK)   /* the longest `bus` line */
_Static_assert(BUS_DATA_SHELL_CHUNK <= BUSDATA_CHUNK_MAX, "a line's bytes in one store chunk");

#define BUS_DATA_CALL_START_MS  HEALTH_DEADLINE_MS   /* the executor takes a request within its own watchdog deadline */

/* a write of the store, on the executor (bus_data.h: the store's one writer); false: it did not run */
static bool store_call(bus_data_req_t *r)
{
    if (input_call_sync(bus_data_store_run, r, BUS_DATA_CALL_START_MS)) return true;
    usb_send_str("bus data: err the executor did not take it (busy?)\r\n");
    return false;
}

static int hexbyte(const char *s)
{
    int v = 0;
    for (int i = 0; i < 2; i++) {
        const char c = s[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= c - '0';
        else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
        else return -1;
    }
    return v;
}

static bool entry_arg(const char *t, uint8_t *entry)
{
    char *e;
    const unsigned long v = t ? strtoul(t, &e, 10) : 0ul;
    if (!t || *e != '\0' || v >= BUSDATA_ENTRIES) return false;
    *entry = (uint8_t)v;
    return true;
}

static void bus_data_list(void)
{
    for (uint8_t e = 0; e < BUSDATA_ENTRIES; e++) {
        blob_info_t in;
        if (busdata_info(e, &in) != BLOB_OK || in.state == BLOB_EMPTY) continue;
        if (in.state != BLOB_VALID) { usb_debug_printf("bus data: entry %u damaged\r\n", e); continue; }
        const char *k = busdata_kind_name(in.tag);
        usb_debug_printf("bus data: entry %u %s '%s' %lu B seq %lu\r\n", e, k ? k : "?", in.name,
                         (unsigned long)in.len, (unsigned long)in.seq);
    }
    can_dbc_t db;
    char name[BLOB_NAME_LEN + 1];
    const char *why = "";
    if (bus_data_dbc(&db, name, &why))
        usb_debug_printf("bus data: database '%s': %lu messages, %lu signals\r\n", name, (unsigned long)db.n_msgs,
                         (unsigned long)db.n_sigs);
    else usb_debug_printf("bus data: no database: %s\r\n", why);
}

static void bus_data_cmd(char *p)
{
    static const char usage[] = "Usage: bus data [put <auto|N> <base|dbc> <len> <crc32hex> <name> | data <off> <hex> | end | clear <N>]\r\n";
    const char *w = tok(&p);
    if (!w) { bus_data_list(); return; }
    if (!strcmp(w, "put")) {
        const char *te = tok(&p), *tk = tok(&p), *tl = tok(&p), *tc = tok(&p), *tn = tok(&p);
        uint8_t entry = BUSDATA_ENTRY_AUTO;
        busdata_kind_t kind;
        uint32_t crc;
        char *e;
        const unsigned long len = tl ? strtoul(tl, &e, 10) : 0ul;
        if (!te || (strcmp(te, "auto") && !entry_arg(te, &entry)) || !tk || !busdata_kind_parse(tk, &kind) || !tl ||
            *e != '\0' || !tc || strlen(tc) > 8u || parse_hex32(tc, &crc) != 0 || !tn || strlen(tn) > BLOB_NAME_LEN || tok(&p)) {
            usb_send_str(usage); return;
        }
        bus_data_req_t r = { .op = BUS_DATA_PUT_BEGIN, .entry = entry, .kind = kind, .len = (uint32_t)len, .crc = crc, .name = tn };
        if (!store_call(&r)) return;
        if (r.st == BLOB_OK) usb_debug_printf("bus data: ok put entry %u %lu\r\n", (unsigned)r.info.entry, len);
        else usb_debug_printf("bus data: err %s\r\n", busdata_status_str(r.st));
        return;
    }
    if (!strcmp(w, "data")) {
        const char *to = tok(&p), *th = tok(&p);
        char *e;
        const unsigned long off = to ? strtoul(to, &e, 10) : 0ul;
        if (!to || *e != '\0' || !th || tok(&p)) { usb_send_str(usage); return; }
        uint8_t b[BUS_DATA_SHELL_CHUNK];
        uint32_t n = 0;
        for (; th[0] && th[1]; th += 2) {
            const int v = hexbyte(th);
            if (v < 0 || n >= sizeof b) { usb_send_str("bus data: err bad hex\r\n"); return; }
            b[n++] = (uint8_t)v;
        }
        if (n == 0u || *th) { usb_send_str("bus data: err bad hex\r\n"); return; }
        const blob_status_t st = bus_data_put_data((uint32_t)off, b, n);
        if (st == BLOB_OK) usb_debug_printf("bus data: ok %lu\r\n", (unsigned long)bus_data_put_received());
        else usb_debug_printf("bus data: err %s (expect %lu)\r\n", busdata_status_str(st), (unsigned long)bus_data_put_received());
        return;
    }
    if (!strcmp(w, "end") && !tok(&p)) {
        bus_data_req_t r = { .op = BUS_DATA_PUT_END };
        if (!store_call(&r)) return;
        if (r.st != BLOB_OK) { usb_debug_printf("bus data: err %s (nothing committed)\r\n", busdata_status_str(r.st)); return; }
        usb_debug_printf("bus data: ok committed entry %u seq %lu\r\n", (unsigned)r.info.entry, (unsigned long)r.info.seq);
        return;
    }
    if (!strcmp(w, "clear")) {
        uint8_t entry;
        if (!entry_arg(tok(&p), &entry) || tok(&p)) { usb_send_str(usage); return; }
        bus_data_req_t r = { .op = BUS_DATA_CLEAR, .entry = entry };
        if (!store_call(&r)) return;
        if (r.st != BLOB_OK) { usb_debug_printf("bus data: err %s\r\n", busdata_status_str(r.st)); return; }
        usb_debug_printf("bus data: ok entry %u cleared\r\n", (unsigned)entry);
        return;
    }
    usb_send_str(usage);
}

/* ---- `bus base`: the baseline (drivers/bus_data.h; set bus.base learn|compare|off): what it holds and, comparing,
 * each ID that differs from it */
#define US_PER_MS        1000u
#define US_PER_CENTI_MS    10u      /* the hundredths of a millisecond shown */
static void ms2(uint32_t cycles, char *out, size_t n)
{
    const uint32_t us = cycles / (CAN_BASE_CYCLES_PER_MS / US_PER_MS);
    snprintf(out, n, "%lu.%02lu", (unsigned long)(us / US_PER_MS), (unsigned long)(us % US_PER_MS / US_PER_CENTI_MS));
}

static void print_base(void)
{
    bus_base_state_t s;
    bus_data_base_state(&s);
    const can_base_t *b = bus_data_base();
    char mode[12];
    prop_format(P(BUS_BASE), s.mode, mode, sizeof mode);
    if (s.mode == BUS_BASE_LEARN) usb_debug_printf("bus: base learn, %lu ms so far\r\n", (unsigned long)s.mode_ms);
    if (!b) { usb_debug_printf("bus: base %s, none in memory\r\n", mode); return; }
    usb_debug_printf("bus: base %s, %lu IDs over %lu ms (%s%s)\r\n", mode, (unsigned long)b->h.n,
                     (unsigned long)(b->h.span / CAN_BASE_CYCLES_PER_MS), s.saved ? "saved" : "NOT saved: ", s.save_why);
    if (s.mode != BUS_BASE_COMPARE) return;
    int64_t now;
    if (!fpga_bus_now(&now)) now = s.since;
    const can_base_src_t src = bus_data_catalog_src();
    can_base_sum_t sum;
    can_base_summary(b, &src, s.since, now, &sum);
    usb_debug_printf("bus: new %lu gone %lu rate %lu dlc %lu moved %lu\r\n", (unsigned long)sum.new_ids,
                     (unsigned long)sum.gone, (unsigned long)sum.rate, (unsigned long)sum.dlc, (unsigned long)sum.moved);
    char key[12], a[16], c[16];
    can_cat_entry_t e;
    for (uint32_t i = 0; fpga_bus_catalog_entry(i, &e); i++) {
        can_base_cmp_t r;
        can_base_compare(b, &e, now, &r);
        if (!(r.flags & (CAN_BASE_NEW | CAN_BASE_RATE | CAN_BASE_DLC | CAN_BASE_MOVED | CAN_BASE_STOPPED))) continue;
        can_key_text(e.key, key, sizeof key);
        usb_debug_printf("base %s%s%s%s%s%s", key, r.flags & CAN_BASE_NEW ? " NEW" : "", r.flags & CAN_BASE_STOPPED ? " STOPPED" : "",
                         r.flags & CAN_BASE_DLC ? " DLC" : "", r.flags & CAN_BASE_LOW_CONF ? " LOW-CONF" : "",
                         r.flags & CAN_BASE_MOVED ? " MOVED" : "");
        const can_base_entry_t *be = can_base_find(b, e.key);
        if ((r.flags & CAN_BASE_RATE) && be) {              /* the baseline's gaps, then the period now */
            char lo[16], hi[16];
            ms2(be->period_min, lo, sizeof lo); ms2(be->period_max, hi, sizeof hi); ms2(can_cat_period_recent(&e), c, sizeof c);
            ms2(be->period, a, sizeof a);
            usb_debug_printf(" RATE %s (%s..%s) -> %s ms", a, lo, hi, c);
        }
        if (r.flags & CAN_BASE_MOVED)
            for (unsigned k = 0; k < FPGA_BUS_CAN_DATA_MAX; k++) usb_debug_printf(" %02X", r.moved[k]);
        usb_send_str("\r\n");
    }
    uint16_t idx[CAN_CATALOG_IDS];
    const uint32_t ng = can_base_gone(b, &src, s.since, now, idx, CAN_CATALOG_IDS);
    for (uint32_t i = 0; i < ng && i < CAN_CATALOG_IDS; i++) {
        can_key_text(b->e[idx[i]].key, key, sizeof key);
        ms2(b->e[idx[i]].period, a, sizeof a);
        usb_debug_printf("base %s GONE (period %s ms)\r\n", key, a);
    }
}

/* ---- `bus sig`: every signal of the catalog's IDs the database knows, decoded from each ID's newest data (what the
 * Signals page shows; scripts/bus_dbc.py decodes a capture the same way) */
static void print_signals(void)
{
    can_dbc_t db;
    const char *why = "";
    if (!bus_data_dbc(&db, NULL, &why)) { usb_debug_printf("bus: err no database: %s\r\n", why); return; }
    can_cat_entry_t e;
    char key[12], mn[CAN_DBC_NAME_MAX + 1], sn[CAN_DBC_NAME_MAX + 1], v[CAN_DBC_TEXT_MAX];
    uint32_t shown = 0;
    for (uint32_t i = 0; fpga_bus_catalog_entry(i, &e); i++) {
        can_dbc_msg_t m;
        if (!e.has_data || !can_dbc_find(&db, e.key, &m)) continue;
        can_key_text(e.key, key, sizeof key);
        if (!can_dbc_str(&db, m.name, mn, sizeof mn)) mn[0] = '\0';
        for (uint32_t k = 0; k < m.n_sigs; k++) {
            can_dbc_sig_t sg;
            uint64_t raw;
            if (!can_dbc_sig(&db, &m, k, &sg) || !can_dbc_active(&db, &m, &sg, e.data, e.ndata) ||
                !can_dbc_raw(&sg, e.data, e.ndata, &raw)) continue;
            if (!can_dbc_str(&db, sg.name, sn, sizeof sn)) sn[0] = '\0';
            if (!can_dbc_value_text(&db, &sg, raw, v, sizeof v)) snprintf(v, sizeof v, "?");
            if (raw >> 32) usb_debug_printf("sig %s %s.%s %lX%08lX %s\r\n", key, mn, sn, (unsigned long)(raw >> 32),
                                            (unsigned long)(uint32_t)raw, v);
            else           usb_debug_printf("sig %s %s.%s %lX %s\r\n", key, mn, sn, (unsigned long)raw, v);
            shown++;
        }
    }
    usb_debug_printf("bus: %lu signals\r\n", (unsigned long)shown);
}

void cmd_bus(const char *args)
{
    char buf[BUS_LINE_MAX];
    if (strlen(args) >= sizeof buf) { usb_send_str("bus: err line too long\r\n"); return; }
    strcpy(buf, args);
    char *p = buf;
    const char *c = tok(&p);
    const char *why = "";
    if (!c) { usb_send_str("Usage: bus level 1|2 | read [N]|stop | mark | stat | cat [clear] | wave [raw] | probe 1|2 | base | sig | data ...   (settings: set bus.*)\r\n"); return; }
    if (!strcmp(c, "data")) { bus_data_cmd(p); return; }
    if (!strcmp(c, "base") && !tok(&p)) { print_base(); return; }
    if (!strcmp(c, "sig") && !tok(&p)) { print_signals(); return; }
    if (!strcmp(c, "cat")) {
        const char *t = tok(&p);
        if (!t) { print_catalog(); return; }
        if (strcmp(t, "clear")) { usb_send_str("Usage: bus cat [clear]\r\n"); return; }
        if (fpga_bus_catalog_clear(&why)) usb_send_str("bus: ok catalog cleared\r\n");
        else usb_debug_printf("bus: err %s\r\n", why);
        return;
    }
    if (!strcmp(c, "stat")) {
        fpga_bus_stats_t s; fpga_bus_stats(&s);
        usb_debug_printf("bus: %s, tag %02X, family %u caps2 %02X, FIFO %u words, decoder %s, ring %s%s, marks %u\r\n",
                         fpga_bus_active() ? "core loaded" : "core not loaded", s.tag, s.family, s.caps2, s.depth,
                         s.running ? "on" : "off",
                         fpga_bus_attached() ? "attached" : "none", fpga_bus_ring_wanted() ? " (read)" : "",
                         fpga_bus_marks());
        usb_debug_printf("bus: polls %lu words %lu records %lu, most words in a poll %lu (%lu us), lost by the core %lu, "
                         "ring overflow %lu, no ring %lu, bad words %lu, resyncs %lu, bad counts %lu\r\n",
                         (unsigned long)s.polls, (unsigned long)s.words, (unsigned long)s.records,
                         (unsigned long)s.max_words, (unsigned long)s.max_poll_us, (unsigned long)s.lost,
                         (unsigned long)s.ring_overflow, (unsigned long)s.no_ring, (unsigned long)s.bad_words,
                         (unsigned long)s.desyncs, (unsigned long)s.bad_counts);
        for (uint8_t ch = 1u; ch <= 2u; ch++) {      /* the front end in force (Bus's while it holds it) */
            uint8_t bank = 0u, vr = 0u; uint16_t code = 0u;
            const bool w = scope_vpos_last(ch, &bank, &vr, &code);
            usb_debug_printf("bus: CH%u front %s: range %u pos %d; offset DAC %s range %u code %u%s\r\n", ch,
                             scope_frontend_held() ? "Bus's" : "the scope's", scope_frontend_range(ch),
                             scope_frontend_pos(ch), w ? "written" : "not written", vr, code,
                             (bus_setup.offscale >> (ch - 1u)) & 1u ? ", OFF-SCALE" : "");
        }
        usb_debug_printf("bus: same scale %s; core %s\r\n", bus_setup.same_scale ? "yes" : "no", fpga_bus_core_source());
        {   /* what the set-up asks of the decoder: each probe's two measured levels (the commoner first), and for
             * CAN the difference of the wires or one wire alone */
            bus_cfg_t cf;
            const char *wy = "";
            const bool cok = bus_setup_cfg(&bus_setup, &cf, &wy);
            usb_debug_printf("bus: levels known %u%u (CH1 %u/%u, CH2 %u/%u); ", bus_setup.levels_known & 1u,
                             (bus_setup.levels_known >> 1) & 1u, bus_setup.level_idle[0], bus_setup.level_other[0],
                             bus_setup.level_idle[1], bus_setup.level_other[1]);
            if (!cok) usb_debug_printf("no decoder: %s\r\n", wy);
            else if (cf.proto != BUS_PROTO_CAN) usb_send_str("not CAN\r\n");
            else if (cf.diff) usb_debug_printf("CAN on the difference of the wires, thresholds %u..%u\r\n", cf.dth_lo, cf.dth_hi);
            else usb_debug_printf("CAN on CH%u alone\r\n", cf.ch + 1u);
        }
        return;
    }
    if (!strcmp(c, "probe")) {                  /* which way round a CAN probe decodes (the AUTO key's wire test) */
        const char *t = tok(&p);
        if (!t || (strcmp(t, "1") && strcmp(t, "2"))) { usb_send_str("Usage: bus probe 1|2\r\n"); return; }
        const uint8_t ch = (uint8_t)(t[0] - '1');
        fpga_bus_probe_t pr;
        if (!fpga_bus_can_probe(ch, bus_setup.rate, bus_setup.th_lo[ch], bus_setup.th_hi[ch], &pr, &why)) {
            usb_debug_printf("bus: err probe: %s\r\n", why); return;
        }
        static const char *const wn[] = { "unknown", "CAN-L", "CAN-H" };
        usb_debug_printf("bus: probe CH%u at %lu..%u..%u: as it is %lu clean of %lu, inverted %lu clean of %lu: %s\r\n",
                         ch + 1u, (unsigned long)bus_setup.rate, bus_setup.th_lo[ch], bus_setup.th_hi[ch],
                         (unsigned long)pr.clean[0], (unsigned long)pr.total[0], (unsigned long)pr.clean[1],
                         (unsigned long)pr.total[1], wn[bus_wire_from_decode(pr.clean[0], pr.clean[1])]);
        return;
    }
    if (!strcmp(c, "wave")) {
        const char *t = tok(&p);
        if (t && strcmp(t, "raw")) { usb_send_str("Usage: bus wave [raw]\r\n"); return; }
        print_wave(t != NULL);
        return;
    }
    if (!strcmp(c, "deep")) {
        const char *t = tok(&p);
        if (t && strcmp(t, "raw")) { usb_send_str("Usage: bus deep [raw]\r\n"); return; }
        print_deep(t != NULL);
        return;
    }
    if (!strcmp(c, "mark")) {
        uint16_t num = 0;
        if (fpga_bus_mark(BUS_MARK_SRC_SHELL, &num, &why)) usb_debug_printf("bus: ok mark %u\r\n", num);
        else usb_debug_printf("bus: err mark: %s\r\n", why);
        return;
    }
    if (!strcmp(c, "read")) {
        const char *t = tok(&p);
        if (t && !strcmp(t, "stop")) { fpga_bus_ring_want(false); usb_send_str("bus: ok ring closed\r\n"); return; }
        if (!fpga_bus_ring_wanted()) {
            fpga_bus_ring_want(true);
            usb_send_str("bus: ok ring opened: records from now on (bus read again; bus read stop)\r\n");
            return;
        }
        uint32_t want = t ? (uint32_t)strtoul(t, NULL, 0) : BUS_READ_DEFAULT, got = 0;
        bus_rec_t r[BUS_READ_CHUNK];
        while (got < want) {
            const uint32_t n = fpga_bus_take(r, (want - got) < BUS_READ_CHUNK ? (want - got) : BUS_READ_CHUNK);
            if (n == 0u) break;
            for (uint32_t i = 0; i < n; i++) print_rec(&r[i]);
            got += n;
        }
        usb_debug_printf("bus: %lu records\r\n", (unsigned long)got);
        return;
    }
    if (!strcmp(c, "level")) {
        const char *t = tok(&p);
        if (!t || (strcmp(t, "1") && strcmp(t, "2"))) { usb_send_str("Usage: bus level 1|2\r\n"); return; }
        const unsigned ch = (unsigned)(t[0] - '1');
        bus_level_t lv;
        const bool lv_ok = fpga_bus_level((uint8_t)ch, &lv, &why);
        if (bus_level_offscale(&lv)) usb_debug_printf("bus: CH%u off-scale: %u samples at the converter's ends\r\n", ch + 1u, lv.rail);
        if (!lv_ok) { usb_debug_printf("bus: err level: %s\r\n", why); return; }
        usb_debug_printf("bus: level CH%u: idle %u, other %u, thresholds %u..%u\r\n", ch + 1u, lv.idle, lv.other,
                         lv.th_lo, lv.th_hi);
        if (set_thresholds(ch, lv.th_lo, lv.th_hi)) usb_debug_printf("bus: ok bus.lo%u bus.hi%u set\r\n", ch + 1u, ch + 1u);
        return;
    }
    usb_send_str("bus: err unknown subcommand (bus level|read|mark|stat|cat|wave|probe|base|sig|data; settings: set bus.*)\r\n");
}
#endif /* FEATURE_BENCHSHELL */
