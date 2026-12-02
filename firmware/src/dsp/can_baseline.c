/*
 * OpenScope 2C53T - the CAN baseline: see can_baseline.h.
 */
#include "can_baseline.h"
#include <string.h>

#define FLAG_DLC_VARIED  0x01u          /* the blob's flags byte */
#define FLAG_HAS_DATA    0x02u
#define FLAGS_KNOWN      (FLAG_DLC_VARIED | FLAG_HAS_DATA)
#define DLC_MAX          0x0Fu          /* a DLC is 4 bits */

_Static_assert(CAN_CATALOG_IDS <= UINT16_MAX, "the blob's count is 16 bits");

static uint16_t held(uint32_t n)
{
    return n > CAN_BASE_COUNT_MAX ? (uint16_t)CAN_BASE_COUNT_MAX : (uint16_t)n;
}

void can_base_learn(can_base_t *b, const can_catalog_t *c)
{
    memset(&b->h, 0, sizeof b->h);
    int64_t first = 0, last = 0;
    for (uint32_t i = 0; i < c->h.n; i++) {
        const can_cat_entry_t *s = &c->e[i];
        can_base_entry_t *e = &b->e[i];
        if (i == 0u || s->first_ts < first) first = s->first_ts;
        if (i == 0u || s->last_ts > last) last = s->last_ts;
        memset(e, 0, sizeof *e);
        e->key = s->key;
        e->period = can_cat_period(s);
        e->period_min = s->period_min;
        e->period_max = s->period_max;
        e->frames = held(s->frames);
        e->periods = held(s->periods);
        e->dlc = s->dlc;
        e->ndata = s->ndata;
        e->dlc_varied = s->dlc_varied;
        e->has_data = s->has_data;
        memcpy(e->data, s->data, sizeof e->data);
        memcpy(e->noisy, s->changed, sizeof e->noisy);
    }
    b->h.n = c->h.n;
    b->h.span = last - first;
}

const can_base_entry_t *can_base_find(const can_base_t *b, uint32_t key)
{
    for (uint32_t i = 0; i < b->h.n; i++) if (b->e[i].key == key) return &b->e[i];
    return NULL;
}

/* How long the ID may be silent before it counts as stopped (cycles). An ID that came once while learning has no
 * period: what it showed is one frame in the whole learn, so the learn's length is its period. */
static int64_t silence_limit(const can_base_t *b, const can_base_entry_t *e)
{
    const int64_t expected = e->periods ? (int64_t)e->period : b->h.span;
    int64_t lim = (int64_t)CAN_BASE_STOP_PERIODS * expected;
    if ((int64_t)e->period_max > lim) lim = e->period_max;
    const int64_t floor = (int64_t)CAN_BASE_STOP_MIN_MS * CAN_BASE_CYCLES_PER_MS;
    return lim > floor ? lim : floor;
}

void can_base_compare(const can_base_t *b, const can_cat_entry_t *e, int64_t now, can_base_cmp_t *out)
{
    memset(out, 0, sizeof *out);
    const can_base_entry_t *be = can_base_find(b, e->key);
    if (!be) {
        out->flags = CAN_BASE_NEW;
        if (e->has_data) memset(out->moved, 0xFF, e->ndata);
        if (e->has_data && e->ndata) out->flags |= CAN_BASE_MOVED;
        return;
    }
    if (now - e->last_ts > silence_limit(b, be)) out->flags |= CAN_BASE_STOPPED;
    if (be->periods >= CAN_BASE_RATE_MIN_PERIODS && e->periods >= CAN_BASE_RATE_MIN_PERIODS) {
        /* off the band of learned gaps by more than the fraction of the longer period (can_baseline.h) */
        const uint64_t p = can_cat_period_recent(e);
        const uint64_t keep = CAN_BASE_RATE_CHANGE_FRACTION_DEN - CAN_BASE_RATE_CHANGE_FRACTION_NUM;
        if (p * CAN_BASE_RATE_CHANGE_FRACTION_DEN < (uint64_t)be->period_min * keep ||
            p * keep > (uint64_t)be->period_max * CAN_BASE_RATE_CHANGE_FRACTION_DEN) out->flags |= CAN_BASE_RATE;
    }
    if (be->frames < CAN_BASE_NOISE_MIN_FRAMES) out->flags |= CAN_BASE_LOW_CONF;
    /* data on both sides, or nothing to set side by side (a remote-only or broken-only ID has no length or bits) */
    if (!be->has_data || !e->has_data) return;
    if (!be->dlc_varied && (e->dlc != be->dlc || e->dlc_varied)) out->flags |= CAN_BASE_DLC;
    const unsigned both = e->ndata < be->ndata ? e->ndata : be->ndata;
    for (unsigned i = 0; i < both; i++) {
        out->moved[i] = (uint8_t)((e->changed[i] | (e->data[i] ^ be->data[i])) & ~be->noisy[i]);
        if (out->moved[i]) out->flags |= CAN_BASE_MOVED;
    }
}

static bool cat_at(void *ctx, uint32_t i, can_cat_entry_t *out)
{
    const can_catalog_t *c = ctx;
    if (i >= c->h.n) return false;
    *out = c->e[i];
    return true;
}

static bool cat_find(void *ctx, uint32_t key, can_cat_entry_t *out)
{
    const can_catalog_t *c = ctx;
    const int i = can_catalog_find(c, key);
    if (i < 0) return false;
    *out = c->e[i];
    return true;
}

can_base_src_t can_base_src_catalog(const can_catalog_t *c)
{
    return (can_base_src_t){ cat_at, cat_find, (void *)c };
}

uint32_t can_base_gone(const can_base_t *b, const can_base_src_t *src, int64_t since, int64_t now,
                       uint16_t *idx, uint32_t max)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < b->h.n; i++) {
        can_cat_entry_t e;
        const int64_t last = src->find(src->ctx, b->e[i].key, &e) ? e.last_ts : since;
        if (now - last <= silence_limit(b, &b->e[i])) continue;
        if (n < max) idx[n] = (uint16_t)i;
        n++;
    }
    return n;
}

void can_base_summary(const can_base_t *b, const can_base_src_t *src, int64_t since, int64_t now, can_base_sum_t *out)
{
    memset(out, 0, sizeof *out);
    out->gone = can_base_gone(b, src, since, now, NULL, 0);
    can_cat_entry_t e;
    for (uint32_t i = 0; src->at(src->ctx, i, &e); i++) {
        can_base_cmp_t c;
        can_base_compare(b, &e, now, &c);
        if (c.flags & CAN_BASE_NEW) { out->new_ids++; continue; }
        if (c.flags & CAN_BASE_RATE) out->rate++;
        if (c.flags & CAN_BASE_DLC) out->dlc++;
        if (c.flags & CAN_BASE_MOVED) out->moved++;
    }
}

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }
static uint32_t get16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return get16(p) | (get16(p + 2) << 16); }
static uint64_t get64(const uint8_t *p) { return get32(p) | ((uint64_t)get32(p + 4) << 32); }

/* The blob's places: the header, then per entry (CAN_BASE_BLOB_HEAD, CAN_BASE_BLOB_ENTRY). */
enum { H_MAGIC = 0, H_VERSION = 4, H_COUNT = 6, H_SPAN = 8, H_END = 16 };
enum { E_KEY = 0, E_PERIOD = 4, E_PERIOD_MIN = 8, E_PERIOD_MAX = 12, E_FRAMES = 16, E_PERIODS = 18, E_DLC = 20,
       E_NDATA = 21, E_FLAGS = 22, E_DATA = 23, E_NOISY = E_DATA + FPGA_BUS_CAN_DATA_MAX,
       E_END = E_NOISY + FPGA_BUS_CAN_DATA_MAX };
_Static_assert(H_END == CAN_BASE_BLOB_HEAD && E_END == CAN_BASE_BLOB_ENTRY, "the blob's layout");

/* entry i's bytes (CAN_BASE_BLOB_ENTRY) */
static void entry_bytes(const can_base_entry_t *e, uint8_t *p)
{
    put32(p + E_KEY, e->key);
    put32(p + E_PERIOD, e->period);
    put32(p + E_PERIOD_MIN, e->period_min);
    put32(p + E_PERIOD_MAX, e->period_max);
    put16(p + E_FRAMES, e->frames);
    put16(p + E_PERIODS, e->periods);
    p[E_DLC] = e->dlc;
    p[E_NDATA] = e->ndata;
    p[E_FLAGS] = (uint8_t)((e->dlc_varied ? FLAG_DLC_VARIED : 0u) | (e->has_data ? FLAG_HAS_DATA : 0u));
    memcpy(p + E_DATA, e->data, FPGA_BUS_CAN_DATA_MAX);
    memcpy(p + E_NOISY, e->noisy, FPGA_BUS_CAN_DATA_MAX);
}

static void head_bytes(const can_base_t *b, uint8_t *p)
{
    put32(p + H_MAGIC, CAN_BASE_MAGIC);
    put16(p + H_VERSION, CAN_BASE_VERSION);
    put16(p + H_COUNT, b->h.n);
    put64(p + H_SPAN, (uint64_t)b->h.span);
}

uint32_t can_base_blob_len(const can_base_t *b) { return CAN_BASE_BLOB_HEAD + b->h.n * CAN_BASE_BLOB_ENTRY; }

void can_base_blob_read(const can_base_t *b, uint32_t off, uint8_t *buf, uint32_t n)
{
    uint8_t part[CAN_BASE_BLOB_ENTRY > CAN_BASE_BLOB_HEAD ? CAN_BASE_BLOB_ENTRY : CAN_BASE_BLOB_HEAD];
    while (n > 0u) {
        uint32_t at, size;                     /* the part off falls in: its start and length */
        if (off < CAN_BASE_BLOB_HEAD) { head_bytes(b, part); at = 0; size = CAN_BASE_BLOB_HEAD; }
        else {
            const uint32_t i = (off - CAN_BASE_BLOB_HEAD) / CAN_BASE_BLOB_ENTRY;
            entry_bytes(&b->e[i], part);
            at = CAN_BASE_BLOB_HEAD + i * CAN_BASE_BLOB_ENTRY;
            size = CAN_BASE_BLOB_ENTRY;
        }
        uint32_t k = at + size - off;
        if (k > n) k = n;
        memcpy(buf, part + (off - at), k);
        buf += k; off += k; n -= k;
    }
}

static bool entry_ok(const uint8_t *p)
{
    return can_key_valid(get32(p + E_KEY)) && p[E_DLC] <= DLC_MAX && p[E_NDATA] <= FPGA_BUS_CAN_DATA_MAX &&
           !(p[E_FLAGS] & ~FLAGS_KNOWN);
}

static void entry_from(const uint8_t *p, can_base_entry_t *e)
{
    memset(e, 0, sizeof *e);
    e->key = get32(p + E_KEY);
    e->period = get32(p + E_PERIOD);
    e->period_min = get32(p + E_PERIOD_MIN);
    e->period_max = get32(p + E_PERIOD_MAX);
    e->frames = (uint16_t)get16(p + E_FRAMES);
    e->periods = (uint16_t)get16(p + E_PERIODS);
    e->dlc = p[E_DLC];
    e->ndata = p[E_NDATA];
    e->dlc_varied = (p[E_FLAGS] & FLAG_DLC_VARIED) != 0u;
    e->has_data = (p[E_FLAGS] & FLAG_HAS_DATA) != 0u;
    memcpy(e->data, p + E_DATA, FPGA_BUS_CAN_DATA_MAX);
    memcpy(e->noisy, p + E_NOISY, FPGA_BUS_CAN_DATA_MAX);
}

/* Two passes over the reader: every entry checked before any is taken, so a refused blob leaves the baseline as it
 * was (the blob is read a part at a time: RAM holds no copy of it). */
bool can_base_load(can_base_read_fn rd, void *ctx, uint32_t len, can_base_t *b)
{
    uint8_t p[CAN_BASE_BLOB_ENTRY > CAN_BASE_BLOB_HEAD ? CAN_BASE_BLOB_ENTRY : CAN_BASE_BLOB_HEAD];
    if (len < CAN_BASE_BLOB_HEAD || !rd(ctx, 0, p, CAN_BASE_BLOB_HEAD)) return false;
    const uint32_t n = get16(p + H_COUNT);
    const int64_t span = (int64_t)get64(p + H_SPAN);
    if (get32(p + H_MAGIC) != CAN_BASE_MAGIC || get16(p + H_VERSION) != CAN_BASE_VERSION) return false;
    if (n > CAN_CATALOG_IDS || len != CAN_BASE_BLOB_HEAD + n * CAN_BASE_BLOB_ENTRY || span < 0) return false;
    for (uint32_t i = 0; i < n; i++)
        if (!rd(ctx, CAN_BASE_BLOB_HEAD + i * CAN_BASE_BLOB_ENTRY, p, CAN_BASE_BLOB_ENTRY) || !entry_ok(p)) return false;
    for (uint32_t i = 0; i < n; i++) {
        if (!rd(ctx, CAN_BASE_BLOB_HEAD + i * CAN_BASE_BLOB_ENTRY, p, CAN_BASE_BLOB_ENTRY) || !entry_ok(p)) {
            b->h.n = i;                        /* the reader failed between the passes: what was taken, no more */
            return false;
        }
        entry_from(p, &b->e[i]);
    }
    b->h.n = n;
    b->h.span = span;
    return true;
}
