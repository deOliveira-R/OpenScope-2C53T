/*
 * OpenScope 2C53T - binary stream sender (stream.h, docs/stream_protocol.md)
 *
 * WHO SENDS. The shell task (usb_dbg, prio 2, 768-word stack), from its own
 * loop, between commands. It is the only writer of the CDC IN endpoint:
 * usb_send_bytes() has no lock and ignores a refused packet, so a second
 * writer task would splice bytes into shell replies. On the shell task a
 * frame can never land inside a command's output, and no lock is needed.
 * What it can starve: only the shell's own RX polling while one frame is in
 * flight (a 2-channel record is ~34 packets: ~34 ms paced by the tick, a few
 * ms with `fast`). Acquisition (prio 3) and the input task (4) preempt it;
 * the display (1) runs during every tick wait. With `fast`, the per-packet
 * wait spins up to ~0.3 ms before yielding, which holds off the display and
 * the prio-2 meter tasks for the length of one frame.
 *
 * NO BUFFERS. Records go out straight from fpga's published buffers through
 * one 64-byte packet on the stack (stream_frame.c). A record is taken once:
 * its generation (fpga_acq_frame_generation, the display's tear counter) is
 * read with the metadata, the record is marked consumed whether or not it is
 * sent, and the generation is read again into the frame's trailer after the
 * samples. A commit during the ~34 ms send shows on the host as gen_end !=
 * gen (torn; counted here too). Nothing is retried, nothing waits on the
 * acquisition, and no lock is taken.
 *
 * DROP, DON'T WAIT. A frame starts only if the IN endpoint is free within
 * STREAM_START_WAIT_MS; otherwise it is dropped and counted. Mid-frame, a
 * packet that cannot leave within STREAM_PKT_WAIT_MS abandons the frame (the
 * host resynchronises on the next marker) and counts an abort. When every
 * frame attempted for STREAM_IDLE_OFF_MS has failed (the host stopped
 * reading), the stream turns itself off, so a terminal opened later sees the
 * shell, not binary. Time spent in a long command or a firmware load is not
 * failure: only failed attempts start that clock, and a success clears it.
 *
 * RAM: the state below (~170 B .bss); the writer (~84 B) and a meter
 * snapshot (~130 B) are on the shell task's stack, only inside a send.
 */
#if FEATURE_STREAM

#include "stream.h"
#include "stream_frame.h"

#include "fpga.h"
#include "fpga_bus.h"
#include "features.h"
#include "fw_loader.h"
#include "meter_data.h"
#include "model.h"
#include "scope_cal.h"
#include "scope_measure.h"
#include "scope_roll.h"
#include "scope_state.h"
#include "scope_timebase.h"
#include "scope_vpos.h"
#include "units.h"                           /* rec_rail_run */
#include "usb_debug.h"

#include "FreeRTOS.h"
#include "task.h"

#include <string.h>

void usb_delay_us(uint32_t us);              /* usb_debug.c (usb_conf.h) */

#define STREAM_START_WAIT_MS   2u     /* IN endpoint must be free this soon, else drop  */
#define STREAM_PKT_WAIT_MS     50u    /* one packet stalled this long: abandon the frame */
#define STREAM_IDLE_OFF_MS     5000u  /* every frame failing for this long: stream off  */
#define STREAM_STATS_MS        1000u
#define STREAM_PROPS_CHECK_MS  50u
#define STREAM_SPIN_POLLS      100u   /* `fast`: ~100 x 2 us polls before yielding    */

#define CAP_ALL (SF_CAP_SCOPE | SF_CAP_METER | SF_CAP_PROPS)   /* bare `stream on` (what hosts before 1.4 ask) */
#define CAP_CAN (CAP_ALL | SF_CAP_BUS)                         /* what this build can send */

static struct {
    bool        on, fast, hello_pending, props_pending, have_gen, have_meter, closing, bus_last;
    uint8_t     want;                       /* SF_CAP_* */
    uint16_t    seq, desc_next;
    uint32_t    last_gen, last_meter, props_hash, table_crc;
    uint32_t    props_ms, stats_ms, fail_ms, gen_end;   /* fail_ms: first failure in a row, 0 = none */
    const char *off_reason;
    sf_stats_t  st;
} s;

static uint32_t now_ms(void) { return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS); }

/* ── the sink: one packet into the CDC, never waiting long ─────────────── */
static bool wait_ready(uint32_t budget_ms)
{
    if (usb_debug_stream_tx_ready(false)) return true;
    if (s.fast) {
        for (uint32_t i = 0; i < STREAM_SPIN_POLLS; i++) {
            usb_delay_us(2u);
            if (usb_debug_stream_tx_ready(false)) return true;
        }
    }
    for (uint32_t t = 0; t < budget_ms; t++) {
        vTaskDelay(1);
        if (usb_debug_stream_tx_ready(t >= 1u)) return true;   /* heal after 2 ms, like the shell */
    }
    return false;
}

static bool sink(const uint8_t *data, uint16_t len, void *ctx)
{
    (void)ctx;
    return wait_ready(STREAM_PKT_WAIT_MS) && usb_debug_stream_write(data, len);
}

static void note_failure(void)
{
    if (s.fail_ms == 0u) s.fail_ms = now_ms() | 1u;       /* never 0 while set */
}

/* Before a frame: may it start? Counts the drop when not. */
static bool frame_gate(uint8_t type)
{
    if (wait_ready(STREAM_START_WAIT_MS)) return true;
    s.st.dropped[type]++;
    note_failure();
    return false;
}

/* After a frame: count it. The seq was spent either way. */
static bool frame_done(uint8_t type, const sf_writer_t *w, bool ok)
{
    s.seq++;
    s.st.bytes += w->sent;
    if (ok) {
        s.st.sent[type]++;
        s.fail_ms = 0u;
    } else {
        s.st.aborts++;
        s.st.dropped[type]++;
        note_failure();
    }
    return ok;
}

/* ── property table identity and snapshot ─────────────────────────────── */
static uint32_t table_crc(void)
{
    uint32_t c = 0xFFFFFFFFu;
    for (uint16_t i = 0; i < prop_count(); i++) {
        const prop_desc_t *p = prop_at(i);
        c = sf_table_crc_add(c, p->id, p->type, p->unit, p->decimals, p->group);
    }
    return ~c;
}

/* Values and epochs. Epochs alone are not enough: the keys still store most
 * settings directly (only the shell's `set` and sys.mode go through the
 * executor), so a V/div key press moves no epoch. The hash catches every
 * writer, the way redraw_gate.h argues for hashes over dirty flags. */
static uint32_t props_hash(void)
{
    uint32_t c = 0xFFFFFFFFu;
    for (uint16_t i = 0; i < prop_count(); i++) {
        const prop_desc_t *p = prop_at(i);
        const int32_t v = prop_get(p);
        c = sf_crc32_update(c, (const uint8_t *)&v, sizeof v);
    }
    for (uint8_t g = 0; g < PG_COUNT; g++) {
        const uint32_t e = prop_epoch[g];
        c = sf_crc32_update(c, (const uint8_t *)&e, sizeof e);
    }
    return c;
}

static sf_prop_t prop_i(uint16_t i, void *ctx)
{
    (void)ctx;
    const prop_desc_t *p = prop_at(i);
    const sf_prop_t r = { p->id, prop_get(p) };
    return r;
}

/* ── frames ──────────────────────────────────────────────────────────── */
static bool send_hello(void)
{
    if (!frame_gate(SF_T_HELLO)) return false;
    const sf_hello_t h = {
        .caps = CAP_CAN, .on = s.want, .max_payload = SF_MAX_PAYLOAD,
        .rec_samples = FPGA_ADC_BUF_SIZE, .n_props = prop_count(), .table_crc = s.table_crc,
        .fw = "OpenScope 2C53T " __DATE__ " " __TIME__,
        .features = features_mask(),
    };
    sf_writer_t w;
    const bool ok = frame_done(SF_T_HELLO, &w, sf_send_hello(&w, sink, NULL, s.seq, &h));
    if (ok) s.hello_pending = false;
    return ok;
}

static bool send_desc(void)
{
    if (!frame_gate(SF_T_PROPDESC)) return false;
    const prop_desc_t *p = prop_at(s.desc_next);
    const sf_propdesc_t d = {
        .id = p->id, .type = p->type, .unit = p->unit, .decimals = p->decimals, .group = p->group,
        .flags = p->flags, .min = p->min, .max = p->max, .def = prop_default(p),
        .name = p->name, .unit_sym = prop_unit_symbol(p->unit),
    };
    sf_writer_t w;
    const bool ok = frame_done(SF_T_PROPDESC, &w, sf_send_propdesc(&w, sink, NULL, s.seq, &d));
    if (ok) s.desc_next++;
    return ok;
}

static bool send_props(void)
{
    if (!frame_gate(SF_T_PROPS)) return false;
    uint32_t ep[PG_COUNT];
    for (uint8_t g = 0; g < PG_COUNT; g++) ep[g] = prop_epoch[g];
    const uint32_t h = props_hash();
    sf_writer_t w;
    const bool ok = frame_done(SF_T_PROPS, &w,
                               sf_send_props(&w, sink, NULL, s.seq, s.table_crc, PG_COUNT, ep,
                                             prop_count(), prop_i, NULL));
    if (ok) {
        s.props_pending = false;
        s.props_hash = h;
    }
    return ok;
}

static uint32_t gen_end_cb(void)
{
    s.gen_end = fpga_acq_frame_generation();
    return s.gen_end;
}

/* One channel entry, from the configuration the record was CAPTURED with
 * (fpga_acq_record_cfg), never from what is set now: a V/div, position or
 * probe change after the capture must not relabel it. */
static void rec_channel(sf_rec_ch_t *c, const acq_cfg_t *cap, uint8_t ch)
{
    const uint8_t chn = (uint8_t)(ch + 1u);
    const uint8_t idx = cap->vdiv[ch];
    const float pf_cap = (cap->probe[ch] == (uint8_t)PROBE_10X) ? (float)SCOPE_PROBE_10X_FACTOR : 1.0f;
    const float pf_now = scope_cal_probe_factor(chn);
    c->ch              = ch;
    c->vdiv_idx        = idx;
    c->zero_code       = scope_measure_zero_for(scope_vpos_active(), cap->pos[ch]).v;
    c->coupling        = cap->coupling[ch];
    c->position        = cap->pos[ch];
    c->probe_x         = (uint16_t)(pf_cap + 0.5f);
    c->volts_per_count = scope_cal_mv_per_count(chn, idx) / 1000.0f * pf_cap;
    c->volts_per_div   = scope_cal_volts_per_div(chn, idx) / pf_now * pf_cap;
    c->codes           = ch ? fpga_get_ch2_buf() : fpga_get_ch1_buf();
}

static bool poll_record(void)
{
    const uint32_t g0 = fpga_acq_frame_generation();
    if (g0 == 0u || (g0 & 1u) != 0u) return false;        /* none committed yet / committing */
    if (s.have_gen && g0 == s.last_gen) return false;     /* already taken */
    if (!fpga_data_ready() || fpga_get_ch1_buf() == NULL) return false;

    const scope_state_t *ss = scope_state_get();
    acq_cfg_t cap, now;
    fpga_acq_record_cfg(&cap);                             /* inside the generation check */
    fpga_acq_cfg_snapshot(&now);
    sf_record_t r;
    memset(&r, 0, sizeof r);
    r.gen  = g0;
    r.t_ms = now_ms();
    r.fs_hz = fpga_record_sample_rate();
    r.s_per_div = ss->roll ? scope_roll_seconds_per_div(ss->roll_step)
                           : scope_timebase_seconds_per_div(cap.mask ? cap.rate_idx : ss->timebase_idx);
    /* n and trig_idx as the record states them (a forced record is in time
     * order but has no trigger in it; a peak record's words are (min, max)
     * points, its trig_idx the min word of the crossing point) */
    const rec_geom_t g = *fpga_acq_record_geom();         /* inside the generation check */
    sf_record_geom(&r, &g);
    const bool ordered = fpga_acq_record_time_ordered();
    r.flags = (uint8_t)((fpga_acq_record_interleaved() ? SF_REC_INTERLEAVED : 0u) |
                        (ordered ? SF_REC_TIME_ORDERED : 0u) |
                        ((ss->roll || fpga_roll_active()) ? SF_REC_ROLL : 0u) |
                        SF_REC_COHERENT |      /* every published record is one moment on both channels */
                        (ss->running ? SF_REC_RUNNING : 0u) |
                        (ss->true_scale ? SF_REC_TRUE_SCALE : 0u) |
                        (acq_cfg_equal(&cap, &now) ? 0u : SF_REC_STALE) |
                        (rec_geom_is_peak(&g) ? SF_REC_PEAK : 0u));
    r.kind = fpga_acq_record_kind();
    r.tb_code = cap.rate_idx;
    /* The channels the record holds, as captured (not the enables now). */
    if (acq_cfg_has_ch(&cap, 0u)) rec_channel(&r.ch[r.nch++], &cap, 0u);
    if (acq_cfg_has_ch(&cap, 1u) && !fpga_acq_record_interleaved()) rec_channel(&r.ch[r.nch++], &cap, 1u);
    if (r.nch == 0u) rec_channel(&r.ch[r.nch++], &cap, 0u);
    r.trig_level = cap.trig_level;
    r.trig_edge  = cap.trig_edge;
    r.trig_src   = cap.trig_src;
    r.trig_mode  = cap.trig_mode;
    r.cap_mask   = cap.mask;
    /* Clip mask: a channel's bit is set when the samples this frame sends are
     * clipped (rec_geom_clipped, the rule the screen's badge uses): the
     * input went past the range and the record holds the
     * rail, not the signal. It is in the stream so a host does not draw or
     * analyse cut-off data as if it were the signal, and does not need to
     * know the rail codes. Bit by channel number; scanned before the
     * generation check below, so a record replaced meanwhile is not sent
     * with another record's mask. */
    for (uint8_t i = 0; i < r.nch; i++)
        if (rec_geom_clipped(r.ch[i].codes, &g))
            r.clip_mask |= r.ch[i].ch ? SF_CLIP_CH2 : SF_CLIP_CH1;
    if (fpga_acq_frame_generation() != g0) return false;  /* a commit hit the metadata: next pass */

    if (s.have_gen) {
        const uint32_t steps = (g0 - s.last_gen) / 2u;
        if (steps > 1u) s.st.rec_missed += steps - 1u;
    }
    s.have_gen = true;
    s.last_gen = g0;                                       /* consumed, sent or not */

    if (!frame_gate(SF_T_RECORD)) return false;
    sf_writer_t w;
    const bool ok = frame_done(SF_T_RECORD, &w, sf_send_record(&w, sink, NULL, s.seq, &r, gen_end_cb));
    if (ok && s.gen_end != g0) s.st.rec_torn++;
    return ok;
}

static bool poll_meter(void)
{
    if (meter_reading.update_count == s.last_meter && s.have_meter) return false;
    meter_reading_t m;
    if (!meter_data_snapshot(&m) || !m.valid) return false;
    if (s.have_meter && m.update_count == s.last_meter) return false;
    s.have_meter = true;
    s.last_meter = m.update_count;
    if (!frame_gate(SF_T_METER)) return false;
    const sf_meter_t f = {
        .update_count = m.update_count, .t_ms = now_ms(), .value = m.value, .bcd = m.bcd_value,
        .func = m.submode, .auto_fn = m.auto_fn, .result_class = (uint8_t)m.result_class,
        .status_code = m.status_code, .decimal_pos = m.decimal_pos, .range_index = m.range_index,
        .flags = (uint8_t)((m.valid ? SF_MTR_VALID : 0u) | (m.negative ? SF_MTR_NEGATIVE : 0u) |
                           (m.is_ac ? SF_MTR_AC : 0u) | (m.is_auto_range ? SF_MTR_AUTORANGE : 0u) |
                           (m.is_hold ? SF_MTR_HOLD : 0u) | (m.continuity_beep ? SF_MTR_BEEP : 0u)),
        .unit = m.unit_suffix, .display = m.display_str, .range_label = m.range_label,
    };
    sf_writer_t w;
    return frame_done(SF_T_METER, &w, sf_send_meter(&w, sink, NULL, s.seq, &f));
}

static bool send_stats(void)
{
    s.stats_ms = now_ms();
    if (!frame_gate(SF_T_STATS)) return false;
    s.st.t_ms = s.stats_ms;
    sf_writer_t w;
    return frame_done(SF_T_STATS, &w, sf_send_stats(&w, sink, NULL, s.seq, &s.st));
}

/* The bus analyser's records (fpga_bus.h's ring), a batch: sized in place, sent, and given back to the ring only
 * when the frame went out whole; a frame refused or abandoned leaves them for the next one. Losses are records in
 * the batch, in place (BUS_REC_GAP, REC_LOST); the batch numbers (epoch, first) let the host check it has every
 * one. The ring is in the shared pool: inside it, the reader holds off leaving Bus (fpga_bus_reader_enter). */
static sf_busrec_t bus_rec_i(uint8_t i, void *ctx)
{
    const bus_rec_t *r = fpga_bus_reader_at((const fpga_bus_batch_t *)ctx, i);
    const sf_busrec_t o = { r->type, (uint8_t)(r->flags | (r->ovr ? SF_BUS_F_OVR : 0u)), r->npay, r->ts_ext, r->pay };
    return o;
}

static bool poll_bus(void)
{
    fpga_bus_batch_t b;
    if (!fpga_bus_reader_enter(&b)) return false;
    if (b.avail == 0u) { fpga_bus_reader_leave(0u); return false; }
    const int64_t base = fpga_bus_reader_at(&b, 0u)->ts_ext;
    uint16_t len = SF_BUS_HEAD_LEN;
    uint32_t n = 0;
    while (n < b.avail && n < SF_BUS_MAX_RECS) {
        const bus_rec_t *r = fpga_bus_reader_at(&b, n);
        const uint16_t l = sf_busrec_rec_len(r->npay);
        if ((uint32_t)len + l > SF_MAX_PAYLOAD || !sf_busrec_fits(base, r->ts_ext)) break;
        len = (uint16_t)(len + l);
        n++;
    }
    if (!frame_gate(SF_T_BUSREC)) { fpga_bus_reader_leave(0u); return false; }
    const sf_bushead_t h = { (uint16_t)b.load, b.epoch, b.first, base, now_ms(), (uint8_t)n };
    sf_writer_t w;
    const bool ok = frame_done(SF_T_BUSREC, &w, sf_send_busrec(&w, sink, NULL, s.seq, &h, len, bus_rec_i, &b));
    fpga_bus_reader_leave(ok ? n : 0u);
    return ok;
}

/* ── the loop hook ───────────────────────────────────────────────────── */
static void stream_stop(const char *why)
{
    if (s.want & SF_CAP_BUS) fpga_bus_ring_want(false);
    s.on = false;
    s.off_reason = why;
}

bool stream_poll(void)
{
    if (!s.on) return false;
    if (!usb_debug_connected()) { stream_stop("usb disconnected"); return false; }
    if (fw_loader_active()) return false;                 /* the loader owns the channel */
    const uint32_t now = now_ms();
    if (s.fail_ms != 0u && (uint32_t)(now - s.fail_ms) > STREAM_IDLE_OFF_MS) {
        stream_stop("host not reading");
        return false;
    }
    if (s.closing) {                                      /* `stream off`: the last STATS, after the prompt */
        const bool ok = send_stats();
        stream_stop("off");
        return ok;
    }

    if (s.hello_pending) return send_hello();
    if (s.want & SF_CAP_PROPS) {
        if (s.desc_next < prop_count()) return send_desc();
        if (!s.props_pending && (uint32_t)(now - s.props_ms) >= STREAM_PROPS_CHECK_MS) {
            s.props_ms = now;
            if (props_hash() != s.props_hash) s.props_pending = true;
        }
        if (s.props_pending) return send_props();
    }
    /* the bus's batches take turns with the rest: a busy bus never starves the scope and meter, nor they it */
    if ((s.want & SF_CAP_BUS) && !s.bus_last && poll_bus()) { s.bus_last = true; return true; }
    s.bus_last = false;
    if ((s.want & SF_CAP_SCOPE) && poll_record()) return true;
    if ((s.want & SF_CAP_METER) && poll_meter()) return true;
    if ((s.want & SF_CAP_BUS) && poll_bus()) { s.bus_last = true; return true; }
    if ((uint32_t)(now - s.stats_ms) >= STREAM_STATS_MS) return send_stats();
    return false;
}

/* ── shell ───────────────────────────────────────────────────────────── */
static void print_status(void)
{
    const sf_stats_t *t = &s.st;
    usb_debug_printf("stream: on=%u scope=%u meter=%u props=%u fast=%u seq=%u gen=%lu bytes=%lu "
                     "aborts=%lu%s%s\r\n",
                     (unsigned)(s.on && !s.closing), !!(s.want & SF_CAP_SCOPE), !!(s.want & SF_CAP_METER),
                     !!(s.want & SF_CAP_PROPS), s.fast, s.seq,
                     (unsigned long)fpga_acq_frame_generation(), (unsigned long)t->bytes,
                     (unsigned long)t->aborts,
                     s.off_reason ? " off_reason=" : "", s.off_reason ? s.off_reason : "");
    usb_debug_printf("stream: acq records refused (capture config not settled, `fpga cfgsettle`)=%lu\r\n",
                     (unsigned long)fpga_acq_cfg_drops());
    usb_debug_printf("stream: sent/dropped record=%lu/%lu missed=%lu torn=%lu meter=%lu/%lu "
                     "props=%lu/%lu desc=%lu/%lu hello=%lu/%lu stats=%lu/%lu bus=%lu/%lu\r\n",
                     (unsigned long)t->sent[SF_T_RECORD], (unsigned long)t->dropped[SF_T_RECORD],
                     (unsigned long)t->rec_missed, (unsigned long)t->rec_torn,
                     (unsigned long)t->sent[SF_T_METER], (unsigned long)t->dropped[SF_T_METER],
                     (unsigned long)t->sent[SF_T_PROPS], (unsigned long)t->dropped[SF_T_PROPS],
                     (unsigned long)t->sent[SF_T_PROPDESC], (unsigned long)t->dropped[SF_T_PROPDESC],
                     (unsigned long)t->sent[SF_T_HELLO], (unsigned long)t->dropped[SF_T_HELLO],
                     (unsigned long)t->sent[SF_T_STATS], (unsigned long)t->dropped[SF_T_STATS],
                     (unsigned long)t->sent[SF_T_BUSREC], (unsigned long)t->dropped[SF_T_BUSREC]);
}

void cmd_stream(const char *args)
{
    while (*args == ' ') args++;
    if (strncmp(args, "on", 2) == 0 && (args[2] == '\0' || args[2] == ' ')) {
        uint8_t want = 0;
        bool fast = false;
        const char *p = args + 2;
        while (*p) {
            while (*p == ' ') p++;
            const char *e = p;
            while (*e && *e != ' ') e++;
            const size_t n = (size_t)(e - p);
            if (n == 0u) break;
            if (n == 5u && strncmp(p, "scope", 5) == 0) want |= SF_CAP_SCOPE;
            else if (n == 5u && strncmp(p, "meter", 5) == 0) want |= SF_CAP_METER;
            else if (n == 5u && strncmp(p, "props", 5) == 0) want |= SF_CAP_PROPS;
            else if (n == 4u && strncmp(p, "fast", 4) == 0) fast = true;
            else if (n == 3u && strncmp(p, "all", 3) == 0) want |= CAP_ALL;
            else if (n == 3u && strncmp(p, "bus", 3) == 0) want |= SF_CAP_BUS;
            else {
                usb_debug_printf("stream: unknown '%.*s' (scope meter props bus all fast)\r\n", (int)n, p);
                return;
            }
            p = e;
        }
        if (want == 0u) want = CAP_ALL;
        const uint16_t seq = s.seq;
        if (s.on && (s.want & SF_CAP_BUS) && !(want & SF_CAP_BUS)) fpga_bus_ring_want(false);
        memset(&s, 0, sizeof s);
        s.seq = seq;
        s.want = want;
        s.fast = fast;
        s.table_crc = table_crc();
        s.hello_pending = true;
        s.props_pending = true;
        s.props_ms = s.stats_ms = now_ms();
        s.on = true;
        if (want & SF_CAP_BUS) fpga_bus_ring_want(true);     /* the ring fills from now on */
        usb_debug_printf("stream: on%s%s%s%s%s (frames follow; docs/stream_protocol.md)\r\n",
                         (want & SF_CAP_SCOPE) ? " scope" : "", (want & SF_CAP_METER) ? " meter" : "",
                         (want & SF_CAP_PROPS) ? " props" : "", (want & SF_CAP_BUS) ? " bus" : "", fast ? " fast" : "");
        return;
    }
    if (strcmp(args, "off") == 0) {
        /* No frame inside this reply: the shell loop sends the last STATS
         * after the prompt, then stops. Already off: nothing follows. */
        if (s.on) s.closing = true;
        print_status();
        return;
    }
    if (*args == '\0' || strcmp(args, "status") == 0) {
        print_status();
        return;
    }
    usb_debug_printf("usage: stream on [scope] [meter] [props] [bus] [fast] | off | status\r\n");
}

#endif /* FEATURE_STREAM */
