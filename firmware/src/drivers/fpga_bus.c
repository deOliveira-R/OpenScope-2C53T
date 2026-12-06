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
#include "fpga_builtin_cores.h"
#include <stdio.h>                /* snprintf: the core's source */
#include "scope_frontend.h"     /* fpga_scope_posture_gen: the capture core back is the scope's posture back */
#include "../dsp/bus_setup.h"   /* bus_capture_t */
#include "../dsp/bus_units.h"   /* bus_wave_passed_over */
#include "fpga_can_regs.h"      /* the CAN core: the differential front end, the deep capture */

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
static struct {                               /* a held waveform taking its window's records (fill_add) */
    bus_wave_t *w;
    int64_t from, to;
    uint32_t keep;
    uint8_t head;
} fill;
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
static bool dec_diff, dec_diff_h_b;           /* the decoder on CAN-H minus CAN-L (a core with FPGA_CAN_CAP2_DIFF) */
static uint8_t dec_dth_lo, dec_dth_hi;
static uint32_t dec_rate;                     /* ... its bit/s */
static uint8_t dec_proto;                     /* ... its bus (bus_proto_t) */
static uint8_t dec_data_bits, dec_parity;     /* ... a UART's frame */
static uint8_t dec_spi_mode;                  /* ... an SPI's mode and bit order */
static bool dec_spi_lsb;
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
static uint8_t caps2;                         /* ... a family core's FPGA_CAN_CAP2_* (0: the bus core) */
static bus_regw_t diff_regs[BUS_CFG_DIFF_REGS_MAX];   /* the differential front end in force (written by every apply) */
static unsigned diff_n;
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
static uint8_t req_dec_proto, req_dec_data_bits, req_dec_parity, req_dec_spi_mode;
static bool req_dec_spi_lsb;
static bus_regw_t req_diff_regs[BUS_CFG_DIFF_REGS_MAX];
static unsigned req_diff_n;
static bool req_diff, req_diff_h_b;
static uint8_t req_dth_lo, req_dth_hi;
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
    fpga_frame_open(FPGA_CORE_BUS);
    (void)spi3_xfer(FPGA_BUS_OP_REG_WR);
    (void)spi3_xfer(reg);
    (void)spi3_xfer(val);
    SPI3_CS_DEASSERT();
}

static void op(uint8_t code)
{
    fpga_frame_open(FPGA_CORE_BUS);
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

/* est_now for any task: the parser's 64-bit time and its tick are written by the acquisition task, so read together */
bool fpga_bus_now(int64_t *ts)
{
    taskENTER_CRITICAL();
    const bool ok = est_now(ts);
    taskEXIT_CRITICAL();
    return ok;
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

static void fill_add(const bus_rec_t *r);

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
    if (fill.w) fill_add(r);                   /* the waveform held now */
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
static void deep_drop(void);
static bool deep_on(void);
static void deep_write_regs(void);

/* the trigger wanted now: running, or a single not taken yet */
static bool wave_wanted(void)
{
    return wave_mode == BUS_CAPTURE_RUN || (wave_mode == BUS_CAPTURE_SINGLE && !single_done);
}

/* REG_WAVE_TRIG: the trigger, or none (a rest, a stop). Either restarts the capture, dropping a held one. */
static void wave_arm(bool on)
{
    deep_drop();                               /* the write restarts the core's capture, the deep parts with it */
    reg_write(FPGA_BUS_REG_WAVE_TRIG, on ? wave_trig : 0u);
    wave_armed = on;
    wave_auto = on;
    wave_t_arm = xTaskGetTickCount();
}

/* E0: is the waveform held? *wts: its newest sample's timestamp */
static bool wave_held_now(uint32_t *wts)
{
    uint8_t b[FPGA_BUS_ST_I_WTS + FPGA_BUS_ST_WTS_BYTES];
    fpga_frame_open(FPGA_CORE_BUS);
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

/* A held waveform's settings and the records whose frames fall in it, those in hist (taken when it is first seen
 * held, before the poll; the poll adds the rest: fill_add). */
static void wave_meta(bus_wave_t *w, uint32_t wts)
{
    int64_t now;
    w->t_last = est_now(&now) ? now + (int32_t)(wts - (uint32_t)now) : (int64_t)wts;
    w->sh = wave_sh;
    w->pre = (caps & FPGA_BUS_CAP_WAVE_PRE_NWHOLE) ? wave_pre : BUS_WAVE_PRE_RESET;
    memcpy(w->th_lo, th_lo, sizeof w->th_lo);
    memcpy(w->th_hi, th_hi, sizeof w->th_hi);
    w->inv = fe_inv;
    w->dec_ch = dec_ch;
    w->diff = dec_diff; w->diff_h_b = dec_diff_h_b; w->dth_lo = dec_dth_lo; w->dth_hi = dec_dth_hi;
    w->rate = dec_rate;
    w->proto = dec_proto;
    w->data_bits = dec_data_bits; w->parity = dec_parity;
    w->spi_mode = dec_spi_mode; w->spi_lsb = dec_spi_lsb;
    w->trig_gen = trig_gen;
    w->deep = false;
    /* the records whose SOF is within one window before the first sample (a frame that began off the left edge)
     * up to the newest sample: the newest of them (as many as the waveform keeps), in arrival order */
    const int64_t span = (int64_t)BUS_WAVE_N << wave_sh;
    const int64_t from = w->t_last - 2 * span;
    /* a core with a deep capture keeps it in the place of the records past BUS_WAVE_CAN_RECS (bus_wave_t) */
    const uint32_t keep = (caps2 & FPGA_CAN_CAP2_DEEP) ? BUS_WAVE_CAN_RECS : BUS_WAVE_RECS;
    fill.from = from; fill.to = w->t_last; fill.keep = keep;
    _Static_assert(BUS_WAVE_HIST <= UINT8_MAX + 1u, "pick holds hist's indices in bytes");
    uint8_t pick[BUS_WAVE_RECS];
    uint32_t np = 0;
    for (uint32_t j = 0; j < hist_n && np < keep; j++) {
        const uint32_t i = (hist_head + BUS_WAVE_HIST - 1u - j) % BUS_WAVE_HIST;
        if (hist[i].ts_ext >= from && hist[i].ts_ext <= w->t_last) pick[np++] = (uint8_t)i;
    }
    w->nrec = (uint8_t)np;
    for (uint32_t j = 0; j < np; j++) w->rec[j] = hist[pick[np - 1u - j]];
    fill.head = (uint8_t)(np % keep);
}

/* The poll after a waveform was seen held drains the records of its window still in the FIFO: they go into it as
 * they come (fill_add), oldest dropped past keep, so however many records that poll brings (more than hist holds,
 * on a dense bus) none of the window's is pushed out by newer ones; then the ring is put in arrival order. */
static void fill_add(const bus_rec_t *r)
{
    bus_wave_t *const w = fill.w;
    if (r->ts_ext < fill.from || r->ts_ext > fill.to) return;
    w->rec[fill.head] = *r;
    fill.head = (uint8_t)((fill.head + 1u) % fill.keep);
    if (w->nrec < fill.keep) w->nrec++;
}

static void rec_swap(bus_rec_t *a, bus_rec_t *b) { const bus_rec_t t = *a; *a = *b; *b = t; }
static void rec_reverse(bus_rec_t *r, uint32_t n) { for (uint32_t i = 0; i < n / 2u; i++) rec_swap(&r[i], &r[n - 1u - i]); }

static void fill_end(void)
{
    bus_wave_t *const w = fill.w;
    fill.w = NULL;
    if (!w || w->nrec < fill.keep || fill.head == 0u) return;   /* not wrapped: in order already */
    /* full and wrapped: the oldest at head; rotate left by head (three reversals) */
    rec_reverse(w->rec, fill.head);
    rec_reverse(w->rec + fill.head, fill.keep - fill.head);
    rec_reverse(w->rec, fill.keep);
}

/* Buffer wi published; the trigger then rests (run: until FPGA_BUS_WAVE_REST_MS have passed; single: for good). */
static void wave_publish(int8_t wi)
{
    bus_wave_t *const w = &wbuf[wi];
    w->num = wave_count + 1u;
    taskENTER_CRITICAL();
    wave_pub = wi;
    wave_count = w->num;
    taskEXIT_CRITICAL();
    wave_t_take = xTaskGetTickCount();
    if (wave_mode == BUS_CAPTURE_SINGLE) single_done = true;
    wave_arm(false);                           /* rest */
}

/* The bus core: the held waveform read whole (op 13, which re-arms the capture in the core), then published; its
 * settings and records already in buffer wi (wave_meta, fill_add). */
static void wave_take(int8_t wi)
{
    bus_wave_t *const w = &wbuf[wi];
    fpga_frame_open(FPGA_CORE_BUS);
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
    w->forced = (s1 & FPGA_BUS_SEAM_FORCED) != 0u;
    if (bus_wave_passed_over(w)) {             /* a K-line's wake-up low: armed again for the wake-up's record */
        wave_arm(wave_wanted());
        return;
    }
    wave_publish(wi);
}

/* ---- the CAN core's deep capture (FPGA_CAN_CAP2_DEEP): the waveform, the level log and the edge windows of one
 * trigger, held in the core until they are read. Read FPGA_BUS_DEEP_CHUNK_WORDS a turn with addressed reads (which
 * never re-arm), between the FIFO polls; published only when the deep status still shows the same capture at the
 * end; dropped by anything that restarts it (deep_drop: an apply, a level, a probe, the trigger armed or rested). */
typedef enum { DR_IDLE = 0, DR_HOLD, DR_WAVE, DR_LOG, DR_WIN } dr_phase_t;
static dr_phase_t dr_phase;
static int8_t dr_wi = -1;
static uint32_t dr_done;                      /* the phase's words (waveform: pairs) read */
static uint32_t dr_seam;
static can_log_span_t dr_span;
static TickType_t dr_t0;

static void deep_drop(void) { dr_phase = DR_IDLE; dr_wi = -1; }

/* The deep capture's registers (written by every apply of a core with FPGA_CAN_CAP2_DEEP; each restarts the capture):
 * the level log of both lines, FPGA_CAN_RST_LOG_POST entries after the trigger; edge windows from the frame's first
 * edge on, FPGA_CAN_RST_WIN_POST samples after each edge. */
static const bus_regw_t deep_regs[] = {
    { FPGA_CAN_REG_LOG_POST,  FPGA_CAN_RST_LOG_POST },
    { FPGA_CAN_REG_WIN_POST,  FPGA_CAN_RST_WIN_POST },
    { FPGA_CAN_REG_WIN_FIRST, FPGA_BUS_DEEP_WIN_FIRST },
    { FPGA_CAN_REG_LOG_CFG,   (1u << FPGA_CAN_LOG_ON_A) | (1u << FPGA_CAN_LOG_ON_B) },
    { FPGA_CAN_REG_WIN_CFG,   1u << FPGA_CAN_WIN_ON },
};

static uint8_t deep_regs_val(uint8_t reg)
{
    for (unsigned i = 0; i < sizeof deep_regs / sizeof deep_regs[0]; i++) if (deep_regs[i].reg == reg) return deep_regs[i].val;
    return 0u;
}

static void deep_write_regs(void)
{
    for (unsigned i = 0; i < sizeof deep_regs / sizeof deep_regs[0]; i++) reg_write(deep_regs[i].reg, deep_regs[i].val);
}

static bool deep_on(void) { return (caps2 & FPGA_CAN_CAP2_DEEP) != 0u; }

static can_deep_status_t deep_status(void)
{
    uint8_t r[FPGA_CAN_ST3_LEN];
    fpga_frame_open(FPGA_CORE_BUS);
    r[0] = spi3_xfer(FPGA_CAN_OP_DEEP_STATUS);
    for (unsigned i = 1; i < sizeof r; i++) r[i] = spi3_xfer(0xFF);
    SPI3_CS_DEASSERT();
    return can_deep_status_parse(r);
}

/* an addressed read (ops 15, 16, 17): the opcode, the address, the turnaround byte; the bytes received with the
 * address are the reply's 1 and 2 (op 17: the seam) */
#define RDA_AL_BITS  8u                                                   /* the address's low byte */
#define RDA_AL_MASK  ((1u << RDA_AL_BITS) - 1u)
#define RDA_AH_MASK  ((1u << (FPGA_CAN_MEM_AW - RDA_AL_BITS)) - 1u)       /* ... the bits above it (can_cmd.sv ah) */
static void rda_begin(uint8_t opc, uint32_t addr, uint8_t *b1, uint8_t *b2)
{
    fpga_frame_open(FPGA_CORE_BUS);
    (void)spi3_xfer(opc);
    *b1 = spi3_xfer((uint8_t)((addr >> RDA_AL_BITS) & RDA_AH_MASK));
    *b2 = spi3_xfer((uint8_t)(addr & RDA_AL_MASK));
    (void)spi3_xfer(0xFF);
}

static bool deep_same(const can_deep_status_t *a, const can_deep_status_t *b)
{
    return a->wave_held == b->wave_held && a->log_state == b->log_state && a->win_held == b->win_held &&
           a->log_wrapped == b->log_wrapped && a->log_wp == b->log_wp && a->log_t == b->log_t &&
           a->win_slot == b->win_slot && a->win_full == b->win_full;
}

static void deep_start(int8_t wi)
{
    bus_wave_t *const w = &wbuf[wi];
    w->deep = true;
    w->log_cfg = deep_regs_val(FPGA_CAN_REG_LOG_CFG);
    w->win_cfg = deep_regs_val(FPGA_CAN_REG_WIN_CFG);
    w->win_post = deep_regs_val(FPGA_CAN_REG_WIN_POST);
    dr_wi = wi;
    dr_phase = DR_HOLD;
    dr_t0 = xTaskGetTickCount();
}

static void deep_step(void)
{
    bus_wave_t *const w = &wbuf[dr_wi];
    const bool log_on = (w->log_cfg & ((1u << FPGA_CAN_LOG_ON_A) | (1u << FPGA_CAN_LOG_ON_B))) != 0u;
    const bool win_on = (w->win_cfg & (1u << FPGA_CAN_WIN_ON)) != 0u;
    uint8_t b1, b2;
    switch (dr_phase) {
    case DR_HOLD: {                            /* every part held: the log may write its entries after the trigger */
        const can_deep_status_t s = deep_status();
        if (!s.wave_held) { deep_drop(); return; }                 /* restarted */
        if (!can_deep_all_held(&s, log_on, win_on)) {
            if (xTaskGetTickCount() - dr_t0 >= pdMS_TO_TICKS(FPGA_BUS_DEEP_HOLD_MS)) { deep_drop(); wave_arm(wave_wanted()); }
            return;
        }
        w->dst = s;
        dr_span = log_on ? can_deep_log_span(&s) : (can_log_span_t){ 0u, 0u };
        dr_phase = DR_WAVE; dr_done = 0;
        return;
    }
    case DR_WAVE: {                            /* pairs {A, B} from address dr_done; the seam with the first chunk */
        const uint32_t n = BUS_WAVE_N - dr_done < FPGA_BUS_DEEP_CHUNK_WORDS ? BUS_WAVE_N - dr_done : FPGA_BUS_DEEP_CHUNK_WORDS;
        rda_begin(FPGA_CAN_OP_WAVE_RDA, dr_done, &b1, &b2);
        if (dr_done == 0u) {
            if ((b1 & FPGA_BUS_SEAM_VALID) == 0u) { SPI3_CS_DEASSERT(); deep_drop(); return; }
            dr_seam = ((uint32_t)(b1 & FPGA_BUS_SEAM_HI_MASK) << 8) | b2;
            w->forced = (b1 & FPGA_BUS_SEAM_FORCED) != 0u;
        }
        for (uint32_t a = dr_done; a < dr_done + n; a++) {
            const uint32_t k = (a - dr_seam) & (BUS_WAVE_N - 1u);
            w->code[0][k] = spi3_xfer(0xFF);
            w->code[1][k] = spi3_xfer(0xFF);
        }
        SPI3_CS_DEASSERT();
        dr_done += n;
        if (dr_done >= BUS_WAVE_N) { dr_phase = DR_LOG; dr_done = 0; }
        return;
    }
    case DR_LOG: {                             /* the span's entries, oldest first, wrapping at the memory's end */
        const uint32_t left = dr_span.n - dr_done;
        const uint32_t n = left < FPGA_BUS_DEEP_CHUNK_WORDS ? left : FPGA_BUS_DEEP_CHUNK_WORDS;
        if (n > 0u) {
            rda_begin(FPGA_CAN_OP_LOG_RD, (dr_span.first + dr_done) & (CAN_DEEP_MEM_WORDS - 1u), &b1, &b2);
            for (uint32_t i = 0; i < n; i++) {
                const uint8_t hi = spi3_xfer(0xFF), lo = spi3_xfer(0xFF);
                w->log[dr_done + i] = (uint16_t)((hi << 8) | lo);
            }
            SPI3_CS_DEASSERT();
            dr_done += n;
        }
        if (dr_done >= dr_span.n) { dr_phase = win_on ? DR_WIN : DR_IDLE; dr_done = 0; }
        if (dr_phase != DR_IDLE) return;
        break;                                 /* no windows: done */
    }
    case DR_WIN: {
        const uint32_t n = CAN_DEEP_MEM_WORDS - dr_done < FPGA_BUS_DEEP_CHUNK_WORDS ? CAN_DEEP_MEM_WORDS - dr_done
                                                                                      : FPGA_BUS_DEEP_CHUNK_WORDS;
        rda_begin(FPGA_CAN_OP_WIN_RD, dr_done, &b1, &b2);
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t hi = spi3_xfer(0xFF), lo = spi3_xfer(0xFF);
            w->win[dr_done + i] = (uint16_t)((hi << 8) | lo);
        }
        SPI3_CS_DEASSERT();
        dr_done += n;
        if (dr_done < CAN_DEEP_MEM_WORDS) return;
        break;
    }
    default: return;
    }
    /* all read: still the capture the reads began on? */
    const can_deep_status_t s = deep_status();
    const int8_t wi = dr_wi;
    deep_drop();
    if (deep_same(&s, &w->dst)) {
        op(FPGA_CAN_OP_DEEP_ARM);              /* all three parts start again together (the rest below then stops the
                                                  trigger, not the log and windows) */
        wave_publish(wi);
    }
    else wave_arm(wave_wanted());              /* (a restart re-armed it in the core: this arms ours to match) */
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
    deep_drop();
    wbuf = NULL; hist = NULL; hist_n = hist_head = 0;
    wave_pub = -1; wave_count = 0;
}

/* thresholds, the match, then the decoder's writes (REG_EN 0 first, REG_EN last: bus_cfg.c) */
static void bus_apply(void)
{
    deep_drop();
    reg_write(FPGA_BUS_REG_EN, 0);
    reg_write(FPGA_BUS_REG_TH_HI_A, th_hi[0]); reg_write(FPGA_BUS_REG_TH_LO_A, th_lo[0]);
    reg_write(FPGA_BUS_REG_TH_HI_B, th_hi[1]); reg_write(FPGA_BUS_REG_TH_LO_B, th_lo[1]);
    if (caps2 & FPGA_CAN_CAP2_DIFF)            /* the differential front end, on or off (decoder off meanwhile) */
        for (unsigned i = 0; i < diff_n; i++) reg_write(diff_regs[i].reg, diff_regs[i].val);
    write_match();                             /* decoders off: the commit is taken at once */
    op(FPGA_BUS_OP_FIFO_DROP);
    bus_rec_resync(&parser);                   /* the time base stays: the core's clock runs on */
    cat_gap();                                 /* the dropped FIFO: no period across it */
    const bus_rec_t g = synth(BUS_REC_GAP, 0u, BUS_GAP_RESTART, 0u, 3u);
    ring_put(&g);                              /* ... and the reader is told where */
    if (deep_on()) deep_write_regs();         /* before the decoder's REG_EN: the capture starts with it */
    for (unsigned i = 0; i < cfg_n; i++) reg_write(cfg_regs[i].reg, cfg_regs[i].val);
    st.running = cfg_n > 0u;
    if (wave_on()) wave_arm(wave_wanted());    /* the sample period went in with the decoder; the trigger now */
}

static void stop(void)
{
    reg_write(FPGA_BUS_REG_EN, 0);
    st.running = false;
}

/* one read of everything the FIFO holds: its count, then exactly that many words. The one part of the Bus turn
 * that runs per word, so it and what it reaches are in the zero-wait flash (a root in scripts/check_zero_wait.py;
 * the rest of the turn, once per FPGA_BUS_POLL_MS, is not): from the waiting flash a word cost 6 us instead of 2
 * (unit #2, CAN at full load), more than SPI at 1 MHz leaves. */
static void bus_poll(void)
{
    const uint32_t c0 = DWT->CYCCNT;
    const uint32_t bad0 = parser.bad_words, lost0 = parser.lost, rec0 = parser.records;
    uint32_t lost_seen = lost0;
    if (parser.ts.any)                         /* how long since the newest record: a quiet bus may pass the wrap */
        parser.hint = (int64_t)(xTaskGetTickCount() - last_rec_tick) * (int64_t)FPGA_BUS_CYCLES_PER_MS;
    fpga_frame_open(FPGA_CORE_BUS);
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
        else bus_apply();                          /* decoders off, FIFO dropped, parser reset, decoder on again */
    }
}

/* converter ch's levels from a forced capture; the running decoder again after it */
static bool level(uint8_t ch, bus_level_t *out)
{
    deep_drop();
    memset(level_hist, 0, sizeof level_hist);
    reg_write(FPGA_BUS_REG_EN, 0);
    reg_write(FPGA_BUS_REG_WAVE_TRIG, 0);
    reg_write(FPGA_BUS_REG_WAVE_SH, FPGA_BUS_LEVEL_WAVE_SH);
    reg_write(FPGA_BUS_REG_EN, 1u << FPGA_BUS_EN_WAVE);
    vTaskDelay(pdMS_TO_TICKS(FPGA_BUS_LEVEL_FILL_MS));
    op(FPGA_BUS_OP_WAVE_FORCE);
    vTaskDelay(pdMS_TO_TICKS(FPGA_BUS_LEVEL_HOLD_MS));
    fpga_frame_open(FPGA_CORE_BUS);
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
    if (st.running) bus_apply();
    *out = held ? bus_level_from_hist(level_hist) : (bus_level_t){ .ok = false };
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
    deep_drop();
    reg_write(FPGA_BUS_REG_EN, 0);
    if (caps2 & FPGA_CAN_CAP2_DIFF) reg_write(FPGA_CAN_REG_DIFF_CFG, 0u);   /* a trial is of one wire: single-ended */
    reg_write(req_probe_ch ? FPGA_BUS_REG_TH_HI_B : FPGA_BUS_REG_TH_HI_A, req_probe_hi);
    reg_write(req_probe_ch ? FPGA_BUS_REG_TH_LO_B : FPGA_BUS_REG_TH_LO_A, req_probe_lo);
    op(FPGA_BUS_OP_FIFO_DROP);
    bus_rec_resync(&parser);
    probe_clean = probe_total = 0;
    for (unsigned i = 0; i < n; i++) reg_write(regs[i].reg, regs[i].val);
    for (uint32_t t = 0; t < FPGA_BUS_PROBE_MS && probe_clean < BUS_WIRE_MIN_FRAMES; t += FPGA_BUS_POLL_MS) {
        bus_poll();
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
    if (st.running) bus_apply();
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
    uint8_t r[FPGA_IDENT_READ_LEN];
    for (unsigned i = 0; i < FPGA_IDENT_READ_LEN; i++) r[i] = fboot.core_ident[i];
    const bus_ident_t id = bus_ident_parse(r);
    memset(&st, 0, sizeof st);
    st.depth = (uint16_t)(1u << id.depth_log2); st.tag = id.tag;
    st.family = id.family; st.caps2 = id.caps2;
    caps = id.caps;
    caps2 = id.caps2;
    diff_n = 0;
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
        wave_cfg = req_wave_cfg; wave_sh = req_wave_sh; wave_pre = req_wave_pre; dec_ch = req_dec_ch; fe_inv = req_fe_inv; dec_rate = req_dec_rate; dec_proto = req_dec_proto; dec_data_bits = req_dec_data_bits; dec_parity = req_dec_parity;
        dec_spi_mode = req_dec_spi_mode; dec_spi_lsb = req_dec_spi_lsb;
        memcpy(diff_regs, req_diff_regs, sizeof diff_regs); diff_n = req_diff_n;
        dec_diff = req_diff && (caps2 & FPGA_CAN_CAP2_DIFF) != 0u;
        dec_diff_h_b = req_diff_h_b; dec_dth_lo = req_dth_lo; dec_dth_hi = req_dth_hi;
        trig_gen++;
        single_done = false;                   /* single: a new setting takes a new waveform */
        bus_apply(); req_ok = true; req = REQ_NONE; break;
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
        hist = req_pool->hist; wview = &req_pool->view; wbuf = req_pool->wave;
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
    const bool reading = dr_phase != DR_IDLE;  /* a deep capture being read: no E0 needed */
    const bool held = !reading && wave_on() && wave_armed && wave_held_now(&wts);
    const int8_t wi = held ? wave_free() : -1; /* every buffer busy: still held, tried again next turn */
    if (wi >= 0) { wave_meta(&wbuf[wi], wts); fill.w = &wbuf[wi]; }
    if (st.running) bus_poll();
    fill_end();
    if (dr_phase != DR_IDLE && wave_on()) deep_step();   /* (a resync in the poll dropped it: nothing to step) */
    else if (wi >= 0 && wave_on()) {           /* (a resync in the poll restarted it: op 13 then finds nothing) */
        if (deep_on()) deep_start(wi);
        else wave_take(wi);
    }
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

static const char REQ_NOT_DONE[] = "the bus core did not do it";   /* post: taken, done, and it failed */

static bool post(req_kind_t k, const char **why)
{
    if (fpga_core_kind() != FPGA_CORE_BUS) { release(); *why = "the bus core is not loaded (set sys.instrument bus)"; return false; }
    req_ok = false;
    req = k;
    for (uint32_t t = 0; t < FPGA_BUS_REQ_TIMEOUT_MS && req != REQ_NONE; t++) vTaskDelay(pdMS_TO_TICKS(1));
    if (req != REQ_NONE) { req = REQ_NONE; *why = "the acquisition task did not take the request"; return false; }
    if (!req_ok) *why = REQ_NOT_DONE;
    return req_ok;
}

static void store_tick(void)
{
    health_checkin_self();
    vTaskDelay(1);
}

uint8_t fpga_bus_loaded_family(void)
{
    if (fpga_core_kind() != FPGA_CORE_BUS) return FPGA_BUS_FAMILY_NONE;
    uint8_t r[FPGA_IDENT_READ_LEN];
    for (unsigned i = 0; i < FPGA_IDENT_READ_LEN; i++) r[i] = fboot.core_ident[i];
    return bus_ident_parse(r).family;
}

/* Which core the last fpga_bus_load sent and the load it was (fboot.core_loads): a later load by another path
 * (`fpga reload core N`, a boot core) is not named after it. */
static char     src_text[FPGA_BUS_SOURCE_LEN];
static uint32_t src_load;

const char *fpga_bus_core_source(void)
{
    if (fpga_core_kind() != FPGA_CORE_BUS) return "none (no bus core in)";
    if (src_load != fboot.core_loads || src_text[0] == '\0') return "loaded another way (fpga reload core / boot core)";
    return src_text;
}

bool fpga_bus_load(fcore_family_t fam, fcore_pick_t pick, const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    fcore_info_t info;
    const bool stored = pick != FCORE_PICK_BUILTIN && fcore_find(fam, &info, store_tick) == FCORE_OK;
    const fpga_builtin_core_t *const bi = fpga_builtin_core((uint8_t)fam);
    fcore_src_t srcs[FCORE_SOURCES_MAX];
    const uint8_t n = fcore_sources(pick, stored, bi != NULL, srcs);
    if (n == 0u) {
        *why = pick == FCORE_PICK_STORED ? "no valid core of that family in the store" :
               pick == FCORE_PICK_BUILTIN ? "no core of that family built in" : "no core of that family, stored or built in";
        return false;
    }
    fpga_reload_report_t rep;
    fpga_reload_status_t rs = FPGA_RELOAD_OK;
    bool reloaded = false;                     /* a try of this call has cycled the FPGA */
    for (uint8_t i = 0u; i < n; i++) {
        const bool from_store = srcs[i] == FCORE_SRC_STORED;
        rs = from_store ? fpga_reload(fcore_payload, &info, info.len, &rep)
                        : fpga_reload_builtin((uint8_t)fam, &rep);
        /* the core's own identity must name the family asked for (fpga_bus_service adopts it) */
        if (rs == FPGA_RELOAD_OK && fpga_bus_loaded_family() == (uint8_t)fam) {
            if (from_store) snprintf(src_text, sizeof src_text, "stored, entry %u '%s'", (unsigned)info.entry, info.name);
            else            snprintf(src_text, sizeof src_text, "built-in '%s'", bi->name);
            src_load = fboot.core_loads;
            return true;
        }
        *why = rs == FPGA_RELOAD_NO_MEMORY ? "no memory to unpack the built-in core" :
               rs == FPGA_RELOAD_BUSY ? "SPI3 busy (the acquisition task did not park): nothing touched" :
               rs != FPGA_RELOAD_OK ? (from_store ? "the stored core did not load" : "the built-in core did not load") :
               fpga_core_kind() != FPGA_CORE_BUS ? (from_store ? "the stored core is not a bus core" : "the built-in core is not a bus core") :
               (from_store ? "the stored core is of another family" : "the built-in core is of another family");
        if (rs == FPGA_RELOAD_NOT_EMPTY) return false;   /* the FPGA did not power down: the design in stays */
        /* no memory, or no bus, before any try touched the FPGA: the design in stays */
        const bool untouched = rs == FPGA_RELOAD_NO_MEMORY || rs == FPGA_RELOAD_BUSY;
        if (untouched && !reloaded) return false;
        reloaded = reloaded || !untouched;
    }
    (void)fpga_reload_builtin(FCORE_FAMILY_CAPTURE, &rep);   /* none would do: the capture core back */
    return false;
}

bool fpga_bus_enter(fcore_family_t fam, const char **why)
{
    if (fpga_bus_loaded_family() == (uint8_t)fam) return true;
    return fpga_bus_load(fam, FCORE_PICK_AUTO, why);
}

bool fpga_bus_exit(const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (fpga_core_kind() != FPGA_CORE_BUS) return true;
    fpga_reload_report_t rep;
    const fpga_reload_status_t rs = fpga_reload_builtin(FCORE_FAMILY_CAPTURE, &rep);
    if (rs != FPGA_RELOAD_OK || fpga_core_kind() != FPGA_CORE_CAPTURE) {
        *why = rs == FPGA_RELOAD_NO_MEMORY ? "no memory to unpack the capture core; the bus core stays"
             : rs == FPGA_RELOAD_BUSY      ? "SPI3 busy (the acquisition task did not park); the bus core stays"
                                           : "the capture core did not come back (fpga reload builtin)";
        return false;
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
    req_wave_cfg = cfg->wave; req_wave_sh = cfg->wave_sh; req_wave_pre = cfg->wave_pre; req_dec_ch = cfg->ch; req_dec_rate = cfg->rate; req_dec_proto = (uint8_t)cfg->proto;
    req_dec_data_bits = cfg->data_bits; req_dec_parity = (uint8_t)cfg->parity;
    req_dec_spi_mode = cfg->spi_mode; req_dec_spi_lsb = cfg->spi_lsb;
    req_diff_n = bus_cfg_diff_regs(cfg, req_diff_regs);
    req_diff = cfg->diff; req_diff_h_b = cfg->diff_h_b; req_dth_lo = cfg->dth_lo; req_dth_hi = cfg->dth_hi;
    req_fe_inv = cfg->inv ? (uint8_t)(1u << cfg->ch) : 0u;
    for (unsigned c = 0; c < 2u; c++) { req_th_lo[c] = lo[c]; req_th_hi[c] = hi[c]; }
    return post(REQ_APPLY, why);
}

bool fpga_bus_level(uint8_t ch, bus_level_t *out, const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    static const bus_level_t none = { .ok = false };
    *out = none;                              /* nothing measured: no levels, no off-scale samples */
    if (ch > 1u) { *why = "converter A or B"; return false; }
    if (!claim(why)) return false;
    req_ch = ch;
    req_level = none;                         /* the acquisition task's measurement replaces it, if it runs one */
    const bool ok = post(REQ_LEVEL, why);
    *out = req_level;
    if (!ok && *why == REQ_NOT_DONE) *why = "no second level in the capture (no traffic on that line?)";   /* it ran */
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
        if (work && reader == FPGA_BUS_WAVE_READER_DISPLAY) *work = wview;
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

typedef struct { uint32_t key; can_cat_entry_t *out; bool ok; } key_ctx_t;
static void copy_key(const can_catalog_t *c, void *ctx)
{
    key_ctx_t *const x = ctx;
    const int i = can_catalog_find(c, x->key);
    x->ok = i >= 0;
    if (x->ok) *x->out = c->e[i];
}
bool fpga_bus_catalog_entry_of(uint32_t key, can_cat_entry_t *out)
{
    key_ctx_t x = { key, out, false };
    return cat_read(copy_key, &x) && x.ok;
}

static void learn(const can_catalog_t *c, void *ctx) { can_base_learn((can_base_t *)ctx, c); }
bool fpga_bus_catalog_learn(can_base_t *b) { return cat_read(learn, b); }

can_base_t *fpga_bus_base_mem(void) { return fpga_bus_attached() && req_pool ? &req_pool->base : NULL; }
