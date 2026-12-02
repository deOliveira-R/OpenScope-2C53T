/*
 * OpenScope 2C53T - the CAN catalog: see can_catalog.h.
 */
#include "can_catalog.h"
#include <stdio.h>
#include <string.h>

#define PAY_IDHI      0u          /* {IDE, RTR, 0, id[28:16]} */
#define PAY_IDLO      1u          /* id[15:0] */
#define PAY_W2        2u          /* {DLC, 0, last byte unsure, has the count, field, whole bytes}: FPGA_BUS_CAN_W2_* */
#define PAY_DATA      3u          /* data words, the earlier byte high */
#define IDHI_IDE_BIT  15u
#define IDHI_RTR_BIT  14u
#define IDHI_ID_MASK  0x1FFFu
#define DLC_MASK      ((1u << FPGA_BUS_CAN_DLC_BITS) - 1u)
#define FIELD_MASK    ((1u << FPGA_BUS_CAN_FIELD_W) - 1u)
#define NWHOLE_MASK   ((1u << FPGA_BUS_CAN_W2_NWHOLE_W) - 1u)
#define ERR_MASK      ((1u << CAN_ERR_KINDS) - 1u)    /* F_CAN_STUFF .. F_CAN_ACK are flags bits 0..3 */
#define RECENT_ROUND  ((1u << CAN_CAT_RECENT_SHIFT) - 1u)   /* added before the shift: the step rounds away from 0 */

_Static_assert(FPGA_BUS_F_CAN_STUFF == 0u && FPGA_BUS_F_CAN_ACK == CAN_ERR_KINDS - 1u, "error kinds: flags bits 0..3");

bool can_frame_from_rec(const bus_rec_t *r, can_frame_t *f)
{
    if (r->type != FPGA_BUS_REC_CAN || r->npay < PAY_DATA) return false;
    memset(f, 0, sizeof *f);
    const uint16_t hi = r->pay[PAY_IDHI];
    f->ide = (hi >> IDHI_IDE_BIT) & 1u;
    f->rtr = (hi >> IDHI_RTR_BIT) & 1u;
    f->key = (f->ide ? CAN_KEY_IDE : 0u) | ((uint32_t)(hi & IDHI_ID_MASK) << 16) | r->pay[PAY_IDLO];
    const uint16_t w2 = r->pay[PAY_W2];
    f->dlc = (uint8_t)((w2 >> FPGA_BUS_CAN_W2_DLC) & DLC_MASK);
    f->field = (uint8_t)((w2 >> FPGA_BUS_CAN_W2_FIELD) & FIELD_MASK);
    f->errs = r->flags & ERR_MASK;
    f->matched = (r->flags >> FPGA_BUS_F_CAN_MATCH) & 1u;
    /* the IDE bit and the whole ID are in once the frame is past them: ID_B for an extended frame, IDE for a
     * standard one (whose RTR came before IDE, as SRR's place) */
    f->id_whole = f->field > (f->ide ? FPGA_BUS_CF_ID_B : FPGA_BUS_CF_IDE);
    /* the CRC checked: past the CRC field without a CRC error (an ACK or a form error after it leaves the ID good) */
    f->id_sure = f->id_whole && f->field > FPGA_BUS_CF_CRC && !(f->errs & (1u << FPGA_BUS_F_CAN_CRC));
    /* the bytes received whole, as the record says (bus_pkg CAN_W2_NWHOLE: fewer than the DLC's when the frame broke
     * in its data; the words after them are an earlier frame's). A record without the count (a core before B2) has
     * only the DLC: then every byte the DLC names, as that core wrote them. */
    unsigned nd = f->rtr ? 0u : (f->dlc > FPGA_BUS_CAN_DATA_MAX ? FPGA_BUS_CAN_DATA_MAX : f->dlc);
    unsigned whole = nd;
    if ((w2 >> FPGA_BUS_CAN_W2_HAS_NWHOLE) & 1u) {
        whole = (w2 >> FPGA_BUS_CAN_W2_NWHOLE) & NWHOLE_MASK;
        if (whole < nd) nd = whole;
    }
    const unsigned carried = 2u * (unsigned)(r->npay - PAY_DATA);
    if (carried < nd) nd = carried;                        /* never past the record's own words */
    f->ndata = (uint8_t)nd;
    /* the last whole byte may hold error-flag bits (bus_pkg CAN_W2_LAST_UNSURE): only when that byte is the last one
     * given here */
    f->last_unsure = ((w2 >> FPGA_BUS_CAN_W2_LAST_UNSURE) & 1u) && nd > 0u && nd == whole;
    /* two bytes a word, the earlier high; an odd last byte is its word's low byte (can_rx.sv) */
    for (unsigned i = 0; i < nd; i++) {
        const uint16_t w = r->pay[PAY_DATA + i / 2u];
        const bool low = (i & 1u) || i + 1u == nd;
        f->data[i] = (uint8_t)(low ? (w & 0xFFu) : (w >> 8));
    }
    return true;
}

bool can_key_valid(uint32_t key)
{
    if (key & ~CAN_KEY_MAX) return false;
    return (key & CAN_KEY_IDE) || key <= CAN_ID_STD_MAX;
}

void can_key_text(uint32_t key, char *out, unsigned n)
{
    if (key & CAN_KEY_IDE) snprintf(out, n, "%08lXx", (unsigned long)(key & CAN_ID_EXT_MAX));
    else                   snprintf(out, n, "%03lX", (unsigned long)key);
}

void can_catalog_clear(can_catalog_t *c)
{
    memset(&c->h, 0, sizeof c->h);
}

void can_catalog_gap(can_catalog_t *c)
{
    c->h.gaps++;
    c->h.epoch++;
}

int can_catalog_find(const can_catalog_t *c, uint32_t key)
{
    for (uint32_t i = 0; i < c->h.n; i++) if (c->e[i].key == key) return (int)i;
    return -1;
}

/* The ID's entry; a new one only for an ID the CRC vouches for (sure); NULL: none (not sure, or the catalog full). */
static can_cat_entry_t *entry_for(can_catalog_t *c, uint32_t key, bool sure, int64_t ts)
{
    const int i = can_catalog_find(c, key);
    if (i >= 0) return &c->e[i];
    if (!sure) return NULL;
    if (c->h.n >= CAN_CATALOG_IDS) { c->h.full++; return NULL; }
    can_cat_entry_t *e = &c->e[c->h.n++];
    memset(e, 0, sizeof *e);
    e->key = key;
    e->first_ts = e->last_ts = ts;
    e->epoch = c->h.epoch;
    return e;
}

/* The recent period moved toward a new gap: a step of the difference over 2^shift, rounded toward the gap (at least 1
 * while they differ, never past it), so it settles on a steady gap exactly. */
static uint32_t recent_step(uint32_t recent, uint32_t gap)
{
    if (gap >= recent) return recent + (uint32_t)(((uint64_t)gap - recent + RECENT_ROUND) >> CAN_CAT_RECENT_SHIFT);
    return recent - (uint32_t)(((uint64_t)recent - gap + RECENT_ROUND) >> CAN_CAT_RECENT_SHIFT);
}

static void file_frame(can_catalog_t *c, const bus_rec_t *r, const can_frame_t *fp)
{
    const can_frame_t f = *fp;
    can_cat_entry_t *e = f.id_whole ? entry_for(c, f.key, f.id_sure, r->ts_ext) : NULL;
    if (!e) {
        if (f.id_sure) return;                 /* the catalog is full (counted) */
        c->h.malformed++;
        for (unsigned k = 0; k < CAN_ERR_KINDS; k++) if (f.errs & (1u << k)) c->h.malformed_err[k]++;
        return;
    }
    if (e->frames > 0u) {
        const int64_t gap = r->ts_ext - e->last_ts;
        /* a gap over a lost stretch is not a period; nor one a 32-bit count cannot hold (34 s) */
        if (e->epoch == c->h.epoch && gap > 0 && gap <= (int64_t)UINT32_MAX) {
            const uint32_t g = (uint32_t)gap;
            if (e->periods == 0u || g < e->period_min) e->period_min = g;
            if (e->periods == 0u || g > e->period_max) e->period_max = g;
            e->period_sum += g;
            e->period_recent = e->periods == 0u ? g : recent_step(e->period_recent, g);
            e->periods++;
        }
    }
    e->frames++;
    e->last_ts = r->ts_ext;
    e->epoch = c->h.epoch;
    if (f.rtr) e->rtr++;
    if (f.matched) e->matched++;
    for (unsigned k = 0; k < CAN_ERR_KINDS; k++) if (f.errs & (1u << k)) e->err[k]++;
    /* the data: only a whole data frame without errors (a remote frame carries none; a broken one, a part) */
    if (f.rtr || f.errs || f.field != FPGA_BUS_CF_EOF) return;
    if (e->has_data) {
        if (f.dlc != e->dlc) e->dlc_varied = true;
        const unsigned both = f.ndata < e->ndata ? f.ndata : e->ndata;
        for (unsigned i = 0; i < both; i++) e->changed[i] |= (uint8_t)(f.data[i] ^ e->data[i]);
    }
    e->has_data = true;
    e->dlc = f.dlc;
    e->ndata = f.ndata;
    memcpy(e->data, f.data, sizeof e->data);
}

void can_catalog_feed(can_catalog_t *c, const bus_rec_t *r)
{
    can_frame_t f;
    if (!can_frame_from_rec(r, &f)) return;
    c->h.frames++;
    file_frame(c, r, &f);
    if (r->ovr) can_catalog_gap(c);            /* the source had another record waiting: no period across it */
}

uint32_t can_cat_period(const can_cat_entry_t *e)
{
    return e->periods ? (uint32_t)(e->period_sum / e->periods) : 0u;
}

uint32_t can_cat_period_recent(const can_cat_entry_t *e)
{
    return e->periods ? e->period_recent : 0u;
}

uint32_t can_cat_jitter(const can_cat_entry_t *e)
{
    return e->periods ? e->period_max - e->period_min : 0u;
}

can_step_t can_catalog_step(const can_catalog_t *c, bool on, uint32_t key, int dir)
{
    const can_step_t off = { false, key };
    const uint32_t n = c->h.n;
    if (n == 0u || dir == 0) return (can_step_t){ on, key };
    const int i = on ? can_catalog_find(c, key) : -1;
    if (i < 0) return (can_step_t){ true, c->e[dir > 0 ? 0u : n - 1u].key };
    const int j = i + (dir > 0 ? 1 : -1);
    if (j < 0 || (uint32_t)j >= n) return off;
    return (can_step_t){ true, c->e[j].key };
}
