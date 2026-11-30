/*
 * OpenScope 2C53T - the bus analyser core's driver: see fpga_bus.h.
 */
#include "fpga_bus.h"
#include <string.h>
#include "fpga_internal.h"
#include "fpga_boot.h"
#include "watchdog.h"
#include "../dsp/bus_ident.h"
#include "../util/fpga_slot.h"
#include "scope_frontend.h"     /* fpga_scope_posture_gen: the capture core back is the scope's posture back */

/* ---- the ring (in the shared pool while attached): the acquisition task writes, any one consumer task reads */
static bus_rec_t *volatile ring;
static volatile uint32_t ring_head, ring_tail;
static volatile uint32_t ring_load;           /* the core load (fboot.core_loads) the ring was attached for */

/* ---- the CAN catalog (in the shared pool with the ring, attached and dropped with it): the acquisition task writes,
 * any task copies out of it under cat_seq (odd while it is being written) */
static can_catalog_t *volatile cat;
static volatile uint32_t cat_seq;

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
typedef enum { REQ_NONE = 0, REQ_APPLY, REQ_LEVEL, REQ_STOP, REQ_ATTACH, REQ_DETACH, REQ_MATCH, REQ_CAT_CLEAR } req_kind_t;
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

static void sink(void *ctx, const bus_rec_t *r)
{
    (void)ctx;
    last_seq++;
    __DMB();
    last_rec = *r;
    __DMB();
    last_seq++;
    bus_rec_t *const rg = ring;
    if (!rg || ring_load != fboot.core_loads) { st.no_ring++; return; }
    can_catalog_t *const c = cat;              /* attached with the ring, for the same load */
    if (c) { cat_begin(); can_catalog_feed(c, r); cat_end(); }
    const uint32_t h = ring_head, next = (h + 1u) % BUS_POOL_RING_RECORDS;
    if (next == ring_tail) { st.ring_overflow++; return; }
    rg[h] = *r;
    __DMB();                                   /* the record before the index that publishes it */
    ring_head = next;
}

/* the match registers, the commit last (bus_cfg_match_regs), on a core that has them */
static void write_match(void)
{
    if (!(caps & FPGA_BUS_CAP_CAN_MATCH)) return;
    for (unsigned i = 0; i < match_n; i++) reg_write(match_regs[i].reg, match_regs[i].val);
}

/* thresholds, the match, then the decoder's writes (REG_EN 0 first, REG_EN last: bus_cfg.c) */
static void apply(void)
{
    reg_write(FPGA_BUS_REG_EN, 0);
    reg_write(FPGA_BUS_REG_TH_HI_A, th_hi[0]); reg_write(FPGA_BUS_REG_TH_LO_A, th_lo[0]);
    reg_write(FPGA_BUS_REG_TH_HI_B, th_hi[1]); reg_write(FPGA_BUS_REG_TH_LO_B, th_lo[1]);
    write_match();                             /* decoders off: the commit is taken at once */
    op(FPGA_BUS_OP_FIFO_DROP);
    bus_rec_init(&parser);
    cat_gap();                                 /* the dropped FIFO: no period across it */
    for (unsigned i = 0; i < cfg_n; i++) reg_write(cfg_regs[i].reg, cfg_regs[i].val);
    st.running = cfg_n > 0u;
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
        apply();                               /* decoders off, FIFO dropped, parser reset, decoder on again */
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
        apply(); req_ok = true; req = REQ_NONE; break;
    case REQ_LEVEL:
        req_ok = level(req_ch, &req_level); req = REQ_NONE; break;
    case REQ_STOP:
        stop(); req_ok = true; req = REQ_NONE; break;
    case REQ_ATTACH:
        cat_begin(); can_catalog_clear(&req_pool->catalog); cat_end();
        ring_head = ring_tail = 0; ring_load = fboot.core_loads; ring = req_pool->ring; cat = &req_pool->catalog;
        req_ok = true; req = REQ_NONE; break;
    case REQ_DETACH:
        ring = NULL; cat = NULL; ring_head = ring_tail = 0; req_ok = true; req = REQ_NONE; break;
    case REQ_MATCH:
        memcpy(match_regs, req_match, sizeof match_regs); match_n = req_match_n;
        write_match(); req_ok = true; req = REQ_NONE; break;
    case REQ_CAT_CLEAR:
        if (cat) { cat_begin(); can_catalog_clear(cat); cat_end(); }
        req_ok = cat != NULL; req = REQ_NONE; break;
    default: break;
    }
    if (st.running) poll();
    vTaskDelay(pdMS_TO_TICKS(FPGA_BUS_POLL_MS));
}

/* ---------------------------------------------------------------- the caller's side */
static bool post(req_kind_t k, const char **why)
{
    if (fpga_core_kind() != FPGA_CORE_BUS) { *why = "the bus core is not loaded (set sys.instrument bus)"; return false; }
    req_ok = false;
    req = k;
    for (uint32_t t = 0; t < FPGA_BUS_REQ_TIMEOUT_MS && req != REQ_NONE; t++) vTaskDelay(pdMS_TO_TICKS(1));
    if (req != REQ_NONE) { req = REQ_NONE; *why = "the acquisition task did not take the request"; return false; }
    if (!req_ok) *why = "the bus core did not do it";
    return req_ok;
}

static bool slot_payload(void *ctx, uint32_t off, uint8_t *buf, uint32_t n)
{
    (void)ctx;
    return fslot_read(off, buf, n) == FSLOT_OK;
}

static void slot_tick(void)
{
    health_checkin_self();
    vTaskDelay(1);
}

bool fpga_bus_enter(const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (fpga_core_kind() == FPGA_CORE_BUS) return true;
    fslot_info_t info;
    if (fslot_verify(&info, slot_tick) != FSLOT_OK) { *why = "no valid design in the flash slot (scripts/fpga_put.py)"; return false; }
    fpga_reload_report_t rep;
    const fpga_reload_status_t rs = fpga_reload(slot_payload, NULL, info.len, &rep);
    if (rs == FPGA_RELOAD_OK && fpga_core_kind() == FPGA_CORE_BUS) return true;   /* fpga_bus_service adopts it */
    *why = (rs != FPGA_RELOAD_OK) ? "the slot's design did not load" : "the slot's design is not the bus core";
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
    if (req != REQ_NONE) { *why = "a request is still waiting"; return false; }
    req_n = bus_cfg_regs(cfg, req_regs, why);
    if (req_n == 0u) return false;
    for (unsigned c = 0; c < 2u; c++) {
        if (lo[c] >= hi[c]) { *why = "a threshold pair must have lo < hi"; return false; }
        req_th_lo[c] = lo[c]; req_th_hi[c] = hi[c];
    }
    return post(REQ_APPLY, why);
}

bool fpga_bus_level(uint8_t ch, bus_level_t *out, const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (ch > 1u) { *why = "converter A or B"; return false; }
    if (req != REQ_NONE) { *why = "a request is still waiting"; return false; }
    req_ch = ch;
    const bool ok = post(REQ_LEVEL, why);
    *out = req_level;
    if (!ok && req_level.ok == false) *why = "no second level in the capture (no traffic on that line?)";
    return ok;
}

bool fpga_bus_stop(const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (req != REQ_NONE) { *why = "a request is still waiting"; return false; }
    return post(REQ_STOP, why);
}

bool fpga_bus_attach(bus_pool_t *pool, const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (!pool) { *why = "no pool"; return false; }
    if (req != REQ_NONE) { *why = "a request is still waiting"; return false; }
    req_pool = pool;
    return post(REQ_ATTACH, why);
}

bool fpga_bus_detach(const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (fpga_core_kind() != FPGA_CORE_BUS) {   /* the acquisition task does not serve the bus: nothing writes */
        ring = NULL; cat = NULL; ring_head = ring_tail = 0;
        return true;
    }
    /* A request in flight (a `bus level` from the shell) is let finish: the detach must not be refused. */
    for (uint32_t t = 0; t < FPGA_BUS_REQ_TIMEOUT_MS && req != REQ_NONE; t++) vTaskDelay(pdMS_TO_TICKS(1));
    if (req != REQ_NONE) { *why = "a request is still waiting"; return false; }
    return post(REQ_DETACH, why);
}

bool fpga_bus_attached(void)
{
    return ring != NULL && ring_load == fboot.core_loads && fpga_core_kind() == FPGA_CORE_BUS;
}

uint32_t fpga_bus_take(bus_rec_t *out, uint32_t max)
{
    const bus_rec_t *const rg = fpga_bus_attached() ? ring : NULL;
    uint32_t n = 0;
    while (rg && n < max && ring_tail != ring_head) {
        __DMB();                               /* the index before the record it publishes */
        out[n++] = rg[ring_tail];
        ring_tail = (ring_tail + 1u) % BUS_POOL_RING_RECORDS;
    }
    return n;
}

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
    if (req != REQ_NONE) { *why = "a request is still waiting"; return false; }
    req_match_n = bus_cfg_match_regs(m, req_match);
    return post(REQ_MATCH, why);
}

bool fpga_bus_catalog_clear(const char **why)
{
    const char *dummy; if (!why) why = &dummy;
    if (req != REQ_NONE) { *why = "a request is still waiting"; return false; }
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
