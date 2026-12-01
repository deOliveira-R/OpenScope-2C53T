/*
 * OpenScope 2C53T - the bus analyser core's driver: see fpga_bus.h.
 */
#include "fpga_bus.h"
#include <string.h>
#include "fpga_internal.h"
#include "fpga_boot.h"
#include "watchdog.h"
#include "../dsp/bus_ident.h"
#include "../util/fpga_cores.h"
#include "scope_frontend.h"     /* fpga_scope_posture_gen: the capture core back is the scope's posture back */
#include "../dsp/bus_setup.h"   /* bus_capture_t */

/* ---- the ring (in the shared pool while attached): the acquisition task writes, one reader (the shell task: the
 * stream, `bus read`) takes. It fills only while a reader wants it (ring_want); every reset (attach, open, close)
 * empties it and moves ring_epoch, so a reader's count of records taken starts again. A reset never happens while
 * the reader is inside (reader_busy / ring_resetting: each side raises its flag, then looks at the other's). */
static bus_rec_t *volatile ring;
static volatile uint32_t ring_head, ring_tail;
static volatile uint32_t ring_load;           /* the core load (fboot.core_loads) the ring was attached for */
static volatile bool ring_want, ring_open;    /* a reader wants records / the ring takes them */
static volatile bool reader_busy, ring_resetting, ring_closing;
static volatile uint16_t ring_epoch;
static uint32_t ring_full_pending;            /* records the ring had no room for, not yet told (BUS_REC_GAP) */
static uint16_t rd_epoch;                     /* the reader's: the epoch its count is of */
static uint32_t rd_taken;                     /* ... records it has taken in that epoch */

/* ---- event marks */
static volatile uint16_t marks;               /* marks made (the next one's number - 1) */
static uint8_t req_mark_src;
static uint16_t req_mark_num;
static TickType_t last_rec_tick;              /* when the newest record came (its time base for marks, gaps) */

/* ---- the CAN catalog (in the shared pool with the ring, attached and dropped with it): the acquisition task writes,
 * any task copies out of it under cat_seq (odd while it is being written) */
static can_catalog_t *volatile cat;
static volatile uint32_t cat_seq;

/* ---- waveforms (in the shared pool with the ring, attached and dropped with it). The acquisition task takes a held
 * waveform from the bus core into a buffer nobody holds and publishes it (wave_pub); a reader holds the published one
 * (wave_held[reader]) until it lets go. Both under a critical section, so a buffer published or held is never
 * written. Between two captures the trigger rests (REG_WAVE_TRIG 0), so the records of the window a capture holds
 * are still in hist (the newest BUS_WAVE_HIST) when it is seen held. */
static bus_wave_t *volatile wbuf;
static bus_view_t *wview;
static bus_rec_t *hist;
static uint32_t hist_head, hist_n;
static volatile int8_t wave_pub = -1;
static volatile int8_t wave_held[BUS_POOL_WAVE_READERS] = { -1, -1 };
_Static_assert(BUS_POOL_WAVE_READERS == 2u, "wave_held's initialiser: one -1 per reader");
static volatile uint32_t wave_count;          /* waveforms published since the ring was attached */
static volatile uint8_t wave_mode = BUS_CAPTURE_RUN;   /* bus_capture_t */
static volatile bool wave_armed;              /* REG_WAVE_TRIG holds wave_trig (else: resting or stopped) */
static volatile bool single_done;             /* BUS_CAPTURE_SINGLE: its waveform came */
static bool wave_cfg;                         /* the configuration keeps a waveform (bus_cfg_t wave) */
static uint8_t wave_sh, wave_trig = 1u << FPGA_BUS_WTRIG_REC;
static uint16_t wave_pre = BUS_WAVE_PRE_RESET;   /* asked for; the core keeps its reset without the capability */
static bool wave_auto;                        /* no waveform since the trigger was armed: one forced is allowed */
static TickType_t wave_t_arm, wave_t_take;
static uint8_t dec_ch, fe_inv;                /* the decoder's converter and the front end's inversion */
static uint32_t dec_rate;                     /* ... its bit/s */
static volatile uint32_t trig_gen;            /* moves when what triggers the waveform changes (match, decoder, mode) */

/* ---- the newest record: the acquisition task writes, any task reads (seq odd while it is being written) */
static bus_rec_t last_rec;
static volatile uint32_t last_seq;

/* ---- the acquisition task's state */
static bus_rec_parser_t parser;
static fpga_bus_stats_t st;
static bus_regw_t cfg_regs[BUS_CFG_REGS_MAX];
static unsigned cfg_n;
static uint8_t th_lo[2], th_hi[2];
static uint16_t level_hist[256];
static uint8_t caps;                          /* the loaded core's FPGA_BUS_CAP_* */
static bus_regw_t match_regs[BUS_MATCH_REGS]; /* the CAN match in force (written again by every apply) */
static unsigned match_n;

/* ---- requests from the caller's task, taken by the acquisition task */
typedef enum { REQ_NONE = 0, REQ_APPLY, REQ_LEVEL, REQ_STOP, REQ_ATTACH, REQ_DETACH, REQ_MATCH, REQ_CAT_CLEAR,
               REQ_MARK, REQ_CAPTURE, REQ_PROBE,
               REQ_CLAIMED /* taken by a caller filling its values: the acquisition task leaves it alone */ } req_kind_t;
static volatile req_kind_t req;
static volatile bool req_ok;
static uint8_t req_ch;
static bus_level_t req_level;
static bus_regw_t req_regs[BUS_CFG_REGS_MAX];
static unsigned req_n;
static uint8_t req_th_lo[2], req_th_hi[2];
static bus_pool_t *req_pool;
static bus_regw_t req_match[BUS_MATCH_REGS];
static unsigned req_match_n;
static uint8_t req_wave_trig, req_capture;
static bool req_wave_cfg;
static uint8_t req_wave_sh, req_dec_ch, req_fe_inv;
static uint16_t req_wave_pre;
static uint32_t req_dec_rate;
static uint8_t req_probe_ch, req_probe_lo, req_probe_hi;
static bus_regw_t req_probe_regs[2][BUS_CFG_REGS_MAX];   /* [0] as it is, [1] inverted: built by the caller */
static unsigned req_probe_n[2];
static fpga_bus_probe_t req_probe;

/* ---- a CAN probe decoded both ways round (fpga_bus_can_probe): while it runs, records are only counted */
static volatile bool probing;
static uint32_t probe_clean, probe_total;

/* ---------------------------------------------------------------- SPI frames (acquisition task) */
static void reg_write(uint8_t reg, uint8_t val)
{
    SPI3_CS_ASSERT();
    (void)spi3_xfer(FPGA_BUS_OP_REG_WR);
    (void)spi3_xfer(reg);
    (void)spi3_xfer(val);
    SPI3_CS_DEASSERT();
}

static void op(uint8_t code)
{
    SPI3_CS_ASSERT();
    (void)spi3_xfer(code);
    SPI3_CS_DEASSERT();
}

/* the catalog changes between two moves of cat_seq: a reader that saw it odd, or moved, copies again */
static void cat_begin(void) { cat_seq++; __DMB(); }
static void cat_end(void)   { __DMB(); cat_seq++; }

static void cat_gap(void)
{
    can_catalog_t *const c = cat;
    if (!c) return;
    cat_begin(); can_catalog_gap(c); cat_end();
}

/* ---- the ring's writer side (acquisition task) */
static bool ring_live(void) { return ring != NULL && ring_load == fboot.core_loads && ring_open; }

static uint32_t ring_room(void)
{
    return (ring_tail + BUS_POOL_RING_RECORDS - ring_head - 1u) % BUS_POOL_RING_RECORDS;
}

static void ring_store(const bus_rec_t *r)
{
    const uint32_t h = ring_head;
    ring[h] = *r;
    __DMB();                                   /* the record before the index that publishes it */
    ring_head = (h + 1u) % BUS_POOL_RING_RECORDS;
}

/* The bus core's time now, estimated: the newest record's and the MCU's ticks since it came. False: no record yet
 * in this load. */
static bool est_now(int64_t *ts)
{
    if (!parser.ts.any) { *ts = 0; return false; }
    *ts = parser.ts.ext + (int64_t)(xTaskGetTickCount() - last_rec_tick) * (int64_t)FPGA_BUS_CYCLES_PER_MS;
    return true;
}

static bus_rec_t synth(uint8_t type, uint8_t flags, uint16_t p0, uint32_t p12, uint8_t npay)
{
    bus_rec_t r;
    memset(&r, 0, sizeof r);
    r.type = type; r.flags = flags; r.npay = npay; r.words = (uint8_t)(FPGA_BUS_REC_HDR_W + npay);
    if (!est_now(&r.ts_ext)) r.flags |= BUS_MARK_F_NOBASE;
    r.ts = (uint32_t)r.ts_ext;
    r.pay[0] = p0; r.pay[1] = (uint16_t)p12; r.pay[2] = (uint16_t)(p12 >> 16);
    return r;
}

/* A record into the ring, after the gap the ring left before it if any (both or neither: a gap is told in place). */
static void ring_put(const bus_rec_t *r)
{
    if (!ring_live()) return;
    const uint32_t need = ring_full_pending ? 2u : 1u;
    if (ring_room() < need) { ring_full_pending++; st.ring_overflow++; return; }
    if (ring_full_pending) {
        const bus_rec_t g = synth(BUS_REC_GAP, 0u, BUS_GAP_RING_FULL, ring_full_pending, 3u);
        ring_store(&g);
        ring_full_pending = 0;
    }
    ring_store(r);
}

/* Empty the ring (open, close, attach): not while the reader is inside it; false then (the next turn tries again). */
static bool ring_reset(bool open)
{
    ring_resetting = true;
    __DMB();
    if (reader_busy) { ring_resetting = false; return false; }
    ring_head = ring_tail = 0;
    ring_full_pending = 0;
    ring_open = open;
    ring_epoch++;
    __DMB();
    ring_resetting = false;
    return true;
}

static void sink(void *ctx, const bus_rec_t *r)
{
    (void)ctx;
    last_rec_tick = xTaskGetTickCount();       /* the parser's time base moved (a trial's records too): est_now's */
    if (probing) {                             /* a trial decode: counted, never a record anyone sees */
        can_frame_t f;
        if (can_frame_from_rec(r, &f)) {
            probe_total++;
            if (f.id_sure) probe_clean++;     /* its CRC came and was right: an error after it (a form error in EOF on
                                                 a line whose recessive level steps after the ACK) does not undo that */
        }
        return;
    }
    last_seq++;
    __DMB();
    last_rec = *r;
    __DMB();
    last_seq++;
    last_rec_tick = xTaskGetTickCount();
    if (!ring || ring_load != fboot.core_loads) { st.no_ring++; return; }
    if (hist) {                                /* for the next waveform */
        hist[hist_head] = *r;
        hist_head = (hist_head + 1u) % BUS_WAVE_HIST;
        if (hist_n < BUS_WAVE_HIST) hist_n++;
    }
    can_catalog_t *const c = cat;              /* attached with the ring, for the same load */
    if (c) { cat_begin(); can_catalog_feed(c, r); cat_end(); }
    ring_put(r);
}

/* the match registers, the commit last (bus_cfg_match_regs), on a core that has them */
static void write_match(void)
{
    if (!(caps & FPGA_BUS_CAP_CAN_MATCH)) return;
    for (unsigned i = 0; i < match_n; i++) reg_write(match_regs[i].reg, match_regs[i].val);
}

/* ---- waveforms (acquisition task) */
static bool wave_on(void) { return wbuf != NULL && wave_cfg && st.running && (caps & FPGA_BUS_CAP_WAVE) != 0u; }

static bool wave_holders(void);

/* the trigger wanted now: running, or a single not taken yet */
static bool wave_wanted(void)
{
    return wave_mode == BUS_CAPTURE_RUN || (wave_mode == BUS_CAPTURE_SINGLE && !single_done);
}

/* REG_WAVE_TRIG: the trigger, or none (a rest, a stop). Either restarts the capture, dropping a held one. */
static void wave_arm(bool on)
{
    reg_write(FPGA_BUS_REG_WAVE_TRIG, on ? wave_trig : 0u);
    wave_armed = on;
    wave_auto = on;
    wave_t_arm = xTaskGetTickCount();
}

/* E0: is the waveform held? *wts: its newest sample's timestamp */
static bool wave_held_now(uint32_t *wts)
{
    uint8_t b[FPGA_BUS_ST_I_WTS + FPGA_BUS_ST_WTS_BYTES];
    SPI3_CS_ASSERT();
    b[0] = spi3_xfer(FPGA_BUS_OP_STATUS);
    for (unsigned i = 1; i < sizeof b; i++) b[i] = spi3_xfer(0xFF);
    SPI3_CS_DEASSERT();
    *wts = 0;
    for (unsigned i = 0; i < FPGA_BUS_ST_WTS_BYTES; i++) *wts = (*wts << 8) | b[FPGA_BUS_ST_I_WTS + i];
    return (b[FPGA_BUS_ST_I_STATE] & FPGA_BUS_ST_WAVE_STATE_MASK) == FPGA_BUS_WS_HELD;
}

/* a buffer neither published nor held; -1: none (the waveform stays held for the next turn) */
static int8_t wave_free(void)
{
    int8_t w = -1;
    taskENTER_CRITICAL();
    for (int8_t i = 0; i < (int8_t)BUS_POOL_WAVES && w < 0; i++) {
        bool busy = i == wave_pub;
        for (unsigned r = 0; r < BUS_POOL_WAVE_READERS; r++) busy = busy || i == wave_held[r];
        if (!busy) w = i;
    }
    taskEXIT_CRITICAL();
    return w;
}

/* The held waveform into a free buffer, with the records whose frames fall in it, then published. Op 13 re-arms the
 * capture in the core; the trigger then rests (run: until FPGA_BUS_WAVE_REST_MS have passed; single: for good). */
static void wave_take(uint32_t wts)
{
    const int8_t wi = wave_free();
    if (wi < 0) return;
    bus_wave_t *const w = &wbuf[wi];
    SPI3_CS_ASSERT();
    (void)spi3_xfer(FPGA_BUS_OP_WAVE_RD);
    const uint8_t s1 = spi3_xfer(0xFF), s0 = spi3_xfer(0xFF);
    const bool valid = (s1 & FPGA_BUS_SEAM_VALID) != 0u;
    const uint32_t seam = ((uint32_t)(s1 & FPGA_BUS_SEAM_HI_MASK) << 8) | s0;
    for (uint32_t a = 0; valid && a < BUS_WAVE_N; a++) {   /* address a holds the sample (a - seam) after the oldest */
        const uint32_t k = (a - seam) & (BUS_WAVE_N - 1u);
        w->code[0][k] = spi3_xfer(0xFF);
        w->code[1][k] = spi3_xfer(0xFF);
    }
    SPI3_CS_DEASSERT();
    if (!valid) return;                        /* restarted meanwhile (a resync's apply): nothing held */
    int64_t now;
    w->t_last = est_now(&now) ? now + (int32_t)(wts - (uint32_t)now) : (int64_t)wts;
    w->sh = wave_sh;
    w->pre = (caps & FPGA_BUS_CAP_WAVE_PRE_NWHOLE) ? wave_pre : BUS_WAVE_PRE_RESET;
    w->forced = (s1 & FPGA_BUS_SEAM_FORCED) != 0u;
    memcpy(w->th_lo, th_lo, sizeof w->th_lo);
    memcpy(w->th_hi, th_hi, sizeof w->th_hi);
    w->inv = fe_inv;
    w->dec_ch = dec_ch;
    w->rate = dec_rate;
    w->trig_gen = trig_gen;
    /* the records whose SOF is within one window before the first sample (a frame that began off the left edge)
     * up to the newest sample: the newest BUS_WAVE_RECS of them, in arrival order */
    const int64_t span = (int64_t)BUS_WAVE_N << wave_sh;
    const int64_t from = w->t_last - 2 * span;
    uint32_t pick[BUS_WAVE_RECS], np = 0;
    for (uint32_t j = 0; j < hist_n && np < BUS_WAVE_RECS; j++) {
        const uint32_t i = (hist_head + BUS_WAVE_HIST - 1u - j) % BUS_WAVE_HIST;
        if (hist[i].ts_ext >= from && hist[i].ts_ext <= w->t_last) pick[np++] = i;
    }
    w->nrec = (uint8_t)np;
    for (uint32_t j = 0; j < np; j++) w->rec[j] = hist[pick[np - 1u - j]];
    w->can_before = w->can_after = 0;
    const int tf = bus_wave_trigger_frame(w);
    for (int j = 0; tf >= 0 && j < (int)w->nrec; j++)
        if (w->rec[j].type == FPGA_BUS_REC_CAN && j != tf) { if (j < tf) w->can_before++; else w->can_after++; }
    w->num = wave_count + 1u;
    taskENTER_CRITICAL();
    wave_pub = wi;
    wave_count = w->num;
    taskEXIT_CRITICAL();
    wave_t_take = xTaskGetTickCount();
    if (wave_mode == BUS_CAPTURE_SINGLE) single_done = true;
    wave_arm(false);                           /* rest */
}

/* run: the rest over, the trigger again; nothing since it was armed for FPGA_BUS_WAVE_AUTO_MS: one forced waveform
 * (the line as it is), then waiting for a real trigger */
static void wave_tick(void)
{
    const TickType_t now = xTaskGetTickCount();
    if (!wave_armed && wave_wanted() && now - wave_t_take >= pdMS_TO_TICKS(FPGA_BUS_WAVE_REST_MS)) wave_arm(true);
    else if (wave_armed && wave_auto && wave_mode == BUS_CAPTURE_RUN && wave_count == 0u &&
             now - wave_t_arm >= pdMS_TO_TICKS(FPGA_BUS_WAVE_AUTO_MS)) {
        op(FPGA_BUS_OP_WAVE_FORCE);
        wave_auto = false;
    }
}

static void wave_detach(void)
{
    wbuf = NULL; hist = NULL; hist_n = hist_head = 0;
    wave_pub = -1; wave_count = 0;
}

/* thresholds, the match, then the decoder's writes (REG_EN 0 first, REG_EN last: bus_cfg.c) */
static void apply(void)
{
    reg_write(FPGA_BUS_REG_EN, 0);
    reg_write(FPGA_BUS_REG_TH_HI_A, th_hi[0]); reg_write(FPGA_BUS_REG_TH_LO_A, th_lo[0]);
    reg_write(FPGA_BUS_REG_TH_HI_B, th_hi[1]); reg_write(FPGA_BUS_REG_TH_LO_B, th_lo[1]);
    write_match();                             /* decoders off: the commit is taken at once */
    op(FPGA_BUS_OP_FIFO_DROP);
    bus_rec_resync(&parser);                   /* the time base stays: the core's clock runs on */
    cat_gap();                                 /* the dropped FIFO: no period across it */
    const bus_rec_t g = synth(BUS_REC_GAP, 0u, BUS_GAP_RESTART, 0u, 3u);
    ring_put(&g);                              /* ... and the reader is told where */
    for (unsigned i = 0; i < cfg_n; i++) reg_write(cfg_regs[i].reg, cfg_regs[i].val);
    st.running = cfg_n > 0u;
    if (wave_on()) wave_arm(wave_wanted());    /* the sample period went in with the decoder; the trigger now */
}

static void stop(void)
{
    reg_write(FPGA_BUS_REG_EN, 0);
    st.running = false;
}

/* one read of everything the FIFO holds: its count, then exactly that many words */
static void poll(void)
{
    const uint32_t c0 = DWT->CYCCNT;
    const uint32_t bad0 = parser.bad_words, lost0 = parser.lost, rec0 = parser.records;
    uint32_t lost_seen = lost0;
    if (parser.ts.any)                         /* how long since the newest record: a quiet bus may pass the wrap */
        parser.hint = (int64_t)(xTaskGetTickCount() - last_rec_tick) * (int64_t)FPGA_BUS_CYCLES_PER_MS;
    SPI3_CS_ASSERT();
    (void)spi3_xfer(FPGA_BUS_OP_FIFO_RD);
    const uint8_t chi = spi3_xfer(0xFF), clo = spi3_xfer(0xFF);
    uint32_t n = ((uint32_t)chi << 8) | clo;
    if (n > st.depth) { st.bad_counts++; n = 0; }    /* not a count the core can give: read nothing */
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t whi = spi3_xfer(0xFF), wlo = spi3_xfer(0xFF);
        const uint16_t w = (uint16_t)((whi << 8) | wlo);
        (void)bus_rec_feed(&parser, &w, 1u, sink, NULL);
        if (parser.lost != lost_seen) { lost_seen = parser.lost; cat_gap(); }   /* records the core dropped here */
    }
    SPI3_CS_DEASSERT();
    st.polls++; st.words += n;
    st.records += parser.records - rec0; st.lost += parser.lost - lost0;
    if (n > st.max_words) st.max_words = n;
    const uint32_t us = (DWT->CYCCNT - c0) / (system_core_clock / 1000000u);
    if (n >= st.max_words && us > st.max_poll_us) st.max_poll_us = us;
    if (parser.bad_words != bad0) {            /* a word no record starts with: out of step with the FIFO */
        st.bad_words += parser.bad_words - bad0;
        st.desyncs++;
        if (probing) { op(FPGA_BUS_OP_FIFO_DROP); bus_rec_resync(&parser); }   /* a trial: on, as it is */
        else apply();                          /* decoders off, FIFO dropped, parser reset, decoder on again */
    }
}

/* converter ch's levels from a forced capture; the running decoder again after it */
static bool level(uint8_t ch, bus_level_t *out)
{
    memset(level_hist, 0, sizeof level_hist);
    reg_write(FPGA_BUS_REG_EN, 0);
    reg_write(FPGA_BUS_REG_WAVE_TRIG, 0);
    reg_write(FPGA_BUS_REG_WAVE_SH, FPGA_BUS_LEVEL_WAVE_SH);
    reg_write(FPGA_BUS_REG_EN, 1u << FPGA_BUS_EN_WAVE);
    vTaskDelay(pdMS_TO_TICKS(FPGA_BUS_LEVEL_FILL_MS));
    op(FPGA_BUS_OP_WAVE_FORCE);
    vTaskDelay(pdMS_TO_TICKS(FPGA_BUS_LEVEL_HOLD_MS));
    SPI3_CS_ASSERT();
    (void)spi3_xfer(FPGA_BUS_OP_WAVE_RD);
    const uint8_t s1 = spi3_xfer(0xFF);
    (void)spi3_xfer(0xFF);
    const bool held = (s1 & FPGA_BUS_SEAM_VALID) != 0u;
    for (uint32_t i = 0; held && i < (1u << FPGA_BUS_WAVE_AW); i++) {
        const uint8_t a = spi3_xfer(0xFF), b = spi3_xfer(0xFF);  /* converter A first */
        const uint8_t c = ch ? b : a;
        if (level_hist[c] != UINT16_MAX) level_hist[c]++;
    }
    SPI3_CS_DEASSERT();
    reg_write(FPGA_BUS_REG_EN, 0);
    if (st.running) apply();
    *out = held ? bus_level_from_hist(level_hist) : (bus_level_t){ false, 0u, 0u, 0u, 0u };
    return held && out->ok;
}

/* One trial: CAN on converter ch at the probe's rate and thresholds, inverted or not, until BUS_WIRE_MIN_FRAMES
 * clean frames or FPGA_BUS_PROBE_MS; the clean and all CAN frames it decoded. */
static void probe_one(unsigned inv, uint32_t *clean, uint32_t *total)
{
    const bus_regw_t *const regs = req_probe_regs[inv];
    const unsigned n = req_probe_n[inv];
    *clean = *total = 0;
    if (n == 0u) return;
    reg_write(FPGA_BUS_REG_EN, 0);
    reg_write(req_probe_ch ? FPGA_BUS_REG_TH_HI_B : FPGA_BUS_REG_TH_HI_A, req_probe_hi);
    reg_write(req_probe_ch ? FPGA_BUS_REG_TH_LO_B : FPGA_BUS_REG_TH_LO_A, req_probe_lo);
    op(FPGA_BUS_OP_FIFO_DROP);
    bus_rec_resync(&parser);
    probe_clean = probe_total = 0;
    for (unsigned i = 0; i < n; i++) reg_write(regs[i].reg, regs[i].val);
    for (uint32_t t = 0; t < FPGA_BUS_PROBE_MS && probe_clean < BUS_WIRE_MIN_FRAMES; t += FPGA_BUS_POLL_MS) {
        poll();
        vTaskDelay(pdMS_TO_TICKS(FPGA_BUS_POLL_MS));
    }
    reg_write(FPGA_BUS_REG_EN, 0);
    *clean = probe_clean; *total = probe_total;
}

/* Both ways round, then the decoder that was running (thresholds included) again. */
static void probe(void)
{
    probing = true;
    probe_one(0u, &req_probe.clean[0], &req_probe.total[0]);
    probe_one(1u, &req_probe.clean[1], &req_probe.total[1]);
    op(FPGA_BUS_OP_FIFO_DROP);
    bus_rec_resync(&parser);
    probing = false;
    if (st.running) apply();
    else {
        reg_write(FPGA_BUS_REG_TH_HI_A, th_hi[0]); reg_write(FPGA_BUS_REG_TH_LO_A, th_lo[0]);
        reg_write(FPGA_BUS_REG_TH_HI_B, th_hi[1]); reg_write(FPGA_BUS_REG_TH_LO_B, th_lo[1]);
    }
}

/* Take the loaded bus core as this driver's: its FIFO depth and tag, an empty ring and parser, no configuration.
 * Once per load (fboot.core_loads), whoever loaded it: the Bus posture here, or scripts/fpga_put.py --load through the
 * shell (before, a core loaded that way was never taken: depth 0, every count refused). In the acquisition task,
 * which owns this state, before any request. */
static uint32_t adopted_load;
static void adopt_if_new(void)
{
    if (adopted_load == fboot.core_loads) return;
    uint8_t r[BUS_IDENT_REPLY_LEN];
    for (unsigned i = 0; i < BUS_IDENT_REPLY_LEN; i++) r[i] = fboot.core_ident[i];
    const bus_ident_t id = bus_ident_parse(r);
    memset(&st, 0, sizeof st);
    st.depth = (uint16_t)(1u << id.depth_log2); st.tag = id.tag;
    caps = id.caps;
    ring = NULL;                               /* a ring belongs to one load: the posture attaches it again */
    cat = NULL;
    wave_detach();
    wave_cfg = false; wave_armed = false;
    ring_open = false;
    ring_head = ring_tail = 0;
    cfg_n = 0;
    bus_rec_init(&parser);
    adopted_load = fboot.core_loads;
}

void fpga_bus_service(void)
{
    adopt_if_new();
    switch (req) {
    case REQ_APPLY:
        memcpy(cfg_regs, req_regs, sizeof cfg_regs); cfg_n = req_n;
        memcpy(th_lo, req_th_lo, sizeof th_lo); memcpy(th_hi, req_th_hi, sizeof th_hi);
        wave_cfg = req_wave_cfg; wave_sh = req_wave_sh; wave_pre = req_wave_pre; dec_ch = req_dec_ch; fe_inv = req_fe_inv; dec_rate = req_dec_rate;
        trig_gen++;
        single_done = false;                   /* single: a new setting takes a new waveform */
        apply(); req_ok = true; req = REQ_NONE; break;
    case REQ_LEVEL:
        req_ok = level(req_ch, &req_level); req = REQ_NONE; break;
    case REQ_STOP:
        stop(); req_ok = true; req = REQ_NONE; break;
    case REQ_PROBE:
        probe(); req_ok = true; req = REQ_NONE; break;
    case REQ_ATTACH:                           /* the ring was NULL: no reader can be inside it */
        cat_begin(); can_catalog_clear(&req_pool->catalog); cat_end();
        ring_load = fboot.core_loads; ring = req_pool->ring; cat = &req_pool->catalog;
        wave_pub = -1; wave_count = 0; hist_n = hist_head = 0;
        hist = req_pool->hist; wview = req_pool->view; wbuf = req_pool->wave;
        (void)ring_reset(ring_want);
        req_ok = true; req = REQ_NONE; break;
    case REQ_DETACH:                           /* fpga_bus_detach saw the reader out and keeps it out */
        ring = NULL; cat = NULL; ring_open = false; ring_head = ring_tail = 0; wave_detach();
        req_ok = true; req = REQ_NONE; break;
    case REQ_MATCH:                            /* a held waveform of the old match is dropped with the new trigger */
        memcpy(match_regs, req_match, sizeof match_regs); match_n = req_match_n;
        write_match();
        wave_trig = req_wave_trig;
        trig_gen++;
        if (wave_mode == BUS_CAPTURE_SINGLE && single_done) { single_done = false; wave_armed = true; }  /* re-armed below */
        if (wave_on() && wave_armed) wave_arm(true);
        req_ok = true; req = REQ_NONE; break;
    case REQ_CAPTURE:                          /* run, a new single, or stop (a held waveform is dropped) */
        wave_mode = req_capture; single_done = false;
        if (req_capture != BUS_CAPTURE_STOP) trig_gen++;   /* a new waveform wanted: what is shown is older */
        if (wave_on()) wave_arm(wave_wanted());
        req_ok = true; req = REQ_NONE; break;
    case REQ_CAT_CLEAR:
        if (cat) { cat_begin(); can_catalog_clear(cat); cat_end(); }
        req_ok = cat != NULL; req = REQ_NONE; break;
    default: break;
    }
    if (ring && ring_want != ring_open) (void)ring_reset(ring_want);   /* a reader came or went */
    /* E0 before the poll: a waveform seen held has every record of its window in the FIFO, so the poll puts them in
     * hist before the waveform is taken */
    uint32_t wts = 0;
    const bool held = wave_on() && wave_armed && wave_held_now(&wts);
    if (st.running) poll();
    if (held && wave_on()) wave_take(wts);     /* (a resync in the poll restarted it: op 13 then finds nothing) */
    if (wave_on()) wave_tick();
    if (req == REQ_MARK) {                     /* after the poll: behind every record the core had at the press */
        const bus_rec_t m = synth(BUS_REC_MARK, BUS_MARK_F_EST, req_mark_num, req_mark_src, 2u);
        ring_put(&m);
        req_ok = true; req = REQ_NONE;
    }
    vTaskDelay(pdMS_TO_TICKS(FPGA_BUS_POLL_MS));
}

/* ---------------------------------------------------------------- the caller's side */
/* The request slot, taken before its req_* values are written: two tasks (the input task, the shell) never fill it
 * at once. Given back by post (always), or by release when the caller gives up before posting. */
static bool claim(const char **why)
{
    bool ok;
    taskENTER_CRITICAL();
    ok = req == REQ_NONE;
    if (ok) req = REQ_CLAIMED;
    taskEXIT_CRITICAL();
    if (!ok) *why = "a request is still waiting";
    return ok;
}

static void release(void) { req = REQ_NONE; }

static bool post(req_kind_t k, const char **why)
{
    if (fpga_core_kind() != FPGA_CORE_BUS) { release(); *why = "the bus core is not loaded (set sys.instrument bus)"; return false; }
    req_ok = false;
    req = k;
    for (uint32_t t = 0; t < FPGA_BUS_REQ_TIMEOUT_MS && req != REQ_NONE; t++) vTaskDelay(pdMS_TO_TICKS(1));
    if (req != REQ_NONE) { req = REQ_NONE; *why = "the acquisition task did not take the request"; return false; }
    if (!req_ok) *why = "the bus core did not do it";
    return req_ok;
}

static bool slot_payload(void *ctx, uint32_t off, uint8_t *buf, uint32_t n)
{
    const fcore_info_t *core = ctx;
    return fcore_read(core->entry, off, buf, n) == FCORE_OK;
}

static void slot_tick(void)
{
    health_checkin_self();
    vTaskDelay(1);
}

bool fpga_bus_enter(fcore_family_t fam, const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (fpga_core_kind() == FPGA_CORE_BUS) return true;
    fcore_info_t info;
    if (fcore_find(fam, &info, slot_tick) != FCORE_OK) { *why = "no valid core of that family in the flash (scripts/fpga_put.py)"; return false; }
    fpga_reload_report_t rep;
    const fpga_reload_status_t rs = fpga_reload(slot_payload, &info, info.len, &rep);
    if (rs == FPGA_RELOAD_OK && fpga_core_kind() == FPGA_CORE_BUS) return true;   /* fpga_bus_service adopts it */
    *why = (rs != FPGA_RELOAD_OK) ? "the stored core did not load" : "the stored core is not the bus core";
    if (rs != FPGA_RELOAD_NOT_EMPTY) (void)fpga_reload(NULL, NULL, 0, &rep);   /* the capture core back */
    return false;
}

bool fpga_bus_exit(const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (fpga_core_kind() != FPGA_CORE_BUS) return true;
    fpga_reload_report_t rep;
    if (fpga_reload(NULL, NULL, 0, &rep) != FPGA_RELOAD_OK || fpga_core_kind() != FPGA_CORE_CAPTURE) {
        *why = "the capture core did not come back (fpga reload builtin)"; return false;
    }
    st.running = false;
    fpga_scope_posture_gen++;                  /* the scope's settings stored meanwhile go to the core (model_hw_fw.c) */
    return true;
}

bool fpga_bus_active(void) { return fpga_core_kind() == FPGA_CORE_BUS; }

bool fpga_bus_configure(const bus_cfg_t *cfg, const uint8_t lo[2], const uint8_t hi[2], const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    for (unsigned c = 0; c < 2u; c++)
        if (lo[c] >= hi[c]) { *why = "a threshold pair must have lo < hi"; return false; }
    if (!claim(why)) return false;
    req_n = bus_cfg_regs(cfg, req_regs, why);
    if (req_n == 0u) { release(); return false; }
    req_wave_cfg = cfg->wave; req_wave_sh = cfg->wave_sh; req_wave_pre = cfg->wave_pre; req_dec_ch = cfg->ch; req_dec_rate = cfg->rate;
    req_fe_inv = cfg->inv ? (uint8_t)(1u << cfg->ch) : 0u;
    for (unsigned c = 0; c < 2u; c++) { req_th_lo[c] = lo[c]; req_th_hi[c] = hi[c]; }
    return post(REQ_APPLY, why);
}

bool fpga_bus_level(uint8_t ch, bus_level_t *out, const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (ch > 1u) { *why = "converter A or B"; return false; }
    if (!claim(why)) return false;
    req_ch = ch;
    const bool ok = post(REQ_LEVEL, why);
    *out = req_level;
    if (!ok && req_level.ok == false) *why = "no second level in the capture (no traffic on that line?)";
    return ok;
}

bool fpga_bus_stop(const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (!claim(why)) return false;
    return post(REQ_STOP, why);
}

bool fpga_bus_attach(bus_pool_t *pool, const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (!pool) { *why = "no pool"; return false; }
    if (!claim(why)) return false;
    req_pool = pool;
    return post(REQ_ATTACH, why);
}

bool fpga_bus_detach(const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    /* The reader out first, and kept out: it reads the pool, which goes back after this. */
    ring_closing = true;
    __DMB();
    for (uint32_t t = 0; t < FPGA_BUS_READER_WAIT_MS && (reader_busy || wave_holders()); t++) vTaskDelay(pdMS_TO_TICKS(1));
    if (reader_busy || wave_holders()) { ring_closing = false; *why = "a reader of the ring or a waveform did not leave"; return false; }
    bool ok;
    if (fpga_core_kind() != FPGA_CORE_BUS) {   /* the acquisition task does not serve the bus: nothing writes */
        ring = NULL; cat = NULL; ring_open = false; ring_head = ring_tail = 0; wave_detach();
        ok = true;
    } else {
        /* A request in flight (a `bus level` from the shell) is let finish: the detach must not be refused. */
        bool claimed = claim(why);
        for (uint32_t t = 0; t < FPGA_BUS_REQ_TIMEOUT_MS && !claimed; t++) { vTaskDelay(pdMS_TO_TICKS(1)); claimed = claim(why); }
        ok = claimed && post(REQ_DETACH, why);
    }
    ring_closing = false;                      /* the ring is NULL now (or kept, with the pool) */
    return ok;
}

static bool wave_holders(void)
{
    for (unsigned r = 0; r < BUS_POOL_WAVE_READERS; r++) if (wave_held[r] >= 0) return true;
    return false;
}

bool fpga_bus_attached(void)
{
    return ring != NULL && ring_load == fboot.core_loads && fpga_core_kind() == FPGA_CORE_BUS;
}

/* ---------------------------------------------------------------- the ring's reader (one task) */
void fpga_bus_ring_want(bool on) { ring_want = on; }
bool fpga_bus_ring_wanted(void)  { return ring_want; }

bool fpga_bus_reader_enter(fpga_bus_batch_t *b)
{
    reader_busy = true;
    __DMB();
    if (ring_resetting || ring_closing || !ring_open || !fpga_bus_attached()) { reader_busy = false; return false; }
    const uint16_t e = ring_epoch;
    if (e != rd_epoch) { rd_epoch = e; rd_taken = 0; }
    b->load = ring_load;
    b->epoch = e;
    b->first = rd_taken;
    b->avail = (ring_head + BUS_POOL_RING_RECORDS - ring_tail) % BUS_POOL_RING_RECORDS;
    __DMB();                                   /* the index before the records it publishes */
    return true;
}

const bus_rec_t *fpga_bus_reader_at(const fpga_bus_batch_t *b, uint32_t i)
{
    if (i >= b->avail) return NULL;
    return &ring[(ring_tail + i) % BUS_POOL_RING_RECORDS];
}

void fpga_bus_reader_leave(uint32_t taken)
{
    if (taken) {
        __DMB();                               /* done with the records before they are given back */
        ring_tail = (ring_tail + taken) % BUS_POOL_RING_RECORDS;
        rd_taken += taken;
    }
    __DMB();
    reader_busy = false;
}

uint32_t fpga_bus_take(bus_rec_t *out, uint32_t max)
{
    fpga_bus_batch_t b;
    if (!fpga_bus_reader_enter(&b)) return 0;
    const uint32_t n = b.avail < max ? b.avail : max;
    for (uint32_t i = 0; i < n; i++) out[i] = *fpga_bus_reader_at(&b, i);
    fpga_bus_reader_leave(n);
    return n;
}

bool fpga_bus_mark(uint8_t source, uint16_t *num, const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (!claim(why)) return false;
    req_mark_src = source;
    req_mark_num = (uint16_t)(marks + 1u);
    if (!post(REQ_MARK, why)) return false;
    marks = req_mark_num;
    if (num) *num = req_mark_num;
    return true;
}

uint16_t fpga_bus_marks(void) { return marks; }

bool fpga_bus_last(bus_rec_t *out, uint32_t *seq)
{
    for (unsigned tries = 0; tries < 3u; tries++) {
        const uint32_t s0 = last_seq;
        if (s0 & 1u) continue;
        __DMB();
        *out = last_rec;
        __DMB();
        if (last_seq == s0) { *seq = s0 / 2u; return s0 != 0u; }
    }
    return false;
}

void fpga_bus_stats(fpga_bus_stats_t *out) { *out = st; }

bool fpga_bus_match(const bus_match_t *m, const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (!claim(why)) return false;
    req_match_n = bus_cfg_match_regs(m, req_match);
    req_wave_trig = m->wave_trig;
    return post(REQ_MATCH, why);
}

bool fpga_bus_can_probe(uint8_t ch, uint32_t rate, uint8_t lo, uint8_t hi, fpga_bus_probe_t *out, const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (ch > 1u || lo >= hi) { *why = "converter A or B, lo < hi"; return false; }
    if (!claim(why)) return false;
    for (unsigned inv = 0; inv < 2u; inv++) {       /* the trial decoders' writes, here: the acquisition task only writes */
        bus_cfg_t c;
        memset(&c, 0, sizeof c);
        c.proto = BUS_PROTO_CAN; c.ch = ch; c.rate = rate; c.inv = inv != 0u;
        req_probe_n[inv] = bus_cfg_regs(&c, req_probe_regs[inv], why);
        if (req_probe_n[inv] == 0u) { release(); return false; }
    }
    req_probe_ch = ch; req_probe_lo = lo; req_probe_hi = hi;
    const bool ok = post(REQ_PROBE, why);
    *out = req_probe;
    return ok;
}

bool fpga_bus_capture(uint8_t mode, const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (mode >= BUS_CAPTURE_COUNT) { *why = "run, single or stop"; return false; }
    if (!claim(why)) return false;
    req_capture = mode;
    return post(REQ_CAPTURE, why);
}

const bus_wave_t *fpga_bus_wave_hold(unsigned reader, bus_view_t **work)
{
    const bus_wave_t *w = NULL;
    if (work) *work = NULL;
    if (reader >= BUS_POOL_WAVE_READERS) return NULL;
    taskENTER_CRITICAL();
    bus_wave_t *const b = wbuf;
    if (!ring_closing && b && wave_pub >= 0 && ring_load == fboot.core_loads) {
        wave_held[reader] = wave_pub;
        w = &b[wave_pub];
        if (work) *work = &wview[reader];
    }
    taskEXIT_CRITICAL();
    return w;
}

void fpga_bus_wave_release(unsigned reader)
{
    if (reader < BUS_POOL_WAVE_READERS) wave_held[reader] = -1;
}

void fpga_bus_wave_info(fpga_bus_wave_info_t *out)
{
    out->count = wave_count;
    out->trig_gen = trig_gen;
    out->age_ms = wave_count ? (uint32_t)((xTaskGetTickCount() - wave_t_take) * portTICK_PERIOD_MS) : 0u;
    const int8_t pub = wave_pub;
    bus_wave_t *const b = wbuf;
    out->can_before = (b && pub >= 0) ? b[pub].can_before : 0u;
    out->can_after  = (b && pub >= 0) ? b[pub].can_after : 0u;
    out->on = wbuf != NULL && wave_cfg && st.running && (caps & FPGA_BUS_CAP_WAVE) != 0u;
    out->mode = wave_mode;
    out->waiting = out->on && wave_armed;
    out->single_done = single_done;
}

bool fpga_bus_catalog_clear(const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (!claim(why)) return false;
    if (!post(REQ_CAT_CLEAR, why)) { *why = "no catalog (Bus not in)"; return false; }
    return true;
}

/* fn copies out of the catalog; again when the acquisition task wrote meanwhile. A reader of higher priority that
 * finds a write half done gives the writer a tick. False: no catalog attached, or no quiet moment in time. */
typedef void (*cat_copy_fn)(const can_catalog_t *c, void *ctx);
static bool cat_read(cat_copy_fn fn, void *ctx)
{
    for (unsigned t = 0; t < FPGA_BUS_CAT_READ_TRIES; t++) {
        const can_catalog_t *const c = fpga_bus_attached() ? cat : NULL;
        if (!c) return false;
        const uint32_t s0 = cat_seq;
        if (s0 & 1u) { vTaskDelay(1); continue; }
        __DMB();
        fn(c, ctx);
        __DMB();
        if (cat_seq == s0) return true;
    }
    return false;
}

static void copy_head(const can_catalog_t *c, void *ctx) { *(can_cat_head_t *)ctx = c->h; }
bool fpga_bus_catalog_head(can_cat_head_t *out) { return cat_read(copy_head, out); }

typedef struct { uint32_t i; can_cat_entry_t *out; bool ok; } entry_ctx_t;
static void copy_entry(const can_catalog_t *c, void *ctx)
{
    entry_ctx_t *const x = ctx;
    x->ok = x->i < c->h.n && x->i < CAN_CATALOG_IDS;
    if (x->ok) *x->out = c->e[x->i];
}
bool fpga_bus_catalog_entry(uint32_t i, can_cat_entry_t *out)
{
    entry_ctx_t x = { i, out, false };
    return cat_read(copy_entry, &x) && x.ok;
}

typedef struct { bool on; uint32_t key; int dir; can_step_t out; } step_ctx_t;
static void do_step(const can_catalog_t *c, void *ctx)
{
    step_ctx_t *const x = ctx;
    x->out = can_catalog_step(c, x->on, x->key, x->dir);
}
bool fpga_bus_catalog_step(bool on, uint32_t key, int dir, can_step_t *out)
{
    step_ctx_t x = { on, key, dir, { on, key } };
    if (!cat_read(do_step, &x)) return false;
    *out = x.out;
    return true;
}

typedef struct { uint32_t key; int idx; } find_ctx_t;
static void do_find(const can_catalog_t *c, void *ctx)
{
    find_ctx_t *const x = ctx;
    x->idx = can_catalog_find(c, x->key);
}
int fpga_bus_catalog_find(uint32_t key)
{
    find_ctx_t x = { key, -1 };
    return cat_read(do_find, &x) ? x.idx : -1;
}

uint32_t fpga_bus_catalog_seq(void) { return cat_seq; }
