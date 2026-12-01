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
#define BUS_DEEP_SHOW_LOG  24u   /* log entries printed (the oldest) */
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
    const int tf = bus_wave_trigger_frame(w);
    if (tf >= 0) usb_debug_printf("trigger frame ts %lu (t0 %+ld)\r\n", (unsigned long)w->rec[tf].ts,
                                  (long)(int32_t)(w->rec[tf].ts - t0));
    uint32_t t = t0;
    for (unsigned i = 0; i < sp.n && i < BUS_DEEP_SHOW_LOG; i++) {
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

void cmd_bus(const char *args)
{
    char buf[48];
    if (strlen(args) >= sizeof buf) { usb_send_str("bus: err line too long\r\n"); return; }
    strcpy(buf, args);
    char *p = buf;
    const char *c = tok(&p);
    const char *why = "";
    if (!c) { usb_send_str("Usage: bus level 1|2 | read [N]|stop | mark | stat | cat [clear] | wave [raw] | probe 1|2   (settings: set bus.*)\r\n"); return; }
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
    usb_send_str("bus: err unknown subcommand (bus level|read|mark|stat|cat|wave|probe; settings: set bus.*)\r\n");
}
#endif /* FEATURE_BENCHSHELL */
