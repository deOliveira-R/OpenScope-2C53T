/* The CAN catalog (dsp/can_catalog.c) and the CAN match the bus.* values ask for (dsp/bus_setup.c, dsp/bus_cfg.c).
 * make test-can-catalog */
#include <stdio.h>
#include <string.h>
#include "can_catalog.h"
#include "bus_setup.h"

typedef struct { uint8_t type, flags, ovr; uint32_t ts; uint8_t npay; uint16_t pay[FPGA_BUS_REC_PAY_MAX]; } fx_rec_t;
typedef struct { const char *name; const uint16_t *w; uint32_t nw; const uint32_t *cut; uint32_t ncut;
                 const fx_rec_t *r; uint32_t nr; } fx_case_t;
#include "bus_rec_fixture.h"     /* the records the bus core wrote on its bench (fpga/bus/bench/c_fixture.py) */

static unsigned checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

#define MS  125000                       /* bus core cycles (125 MHz) in a millisecond */

#define STALE 0xEEu                      /* a data byte the record carries but the frame did not: an earlier frame's */

/* A CAN record as the bus core writes it: {IDE, RTR, 0, id[28:16]}, id[15:0], word 2 (FPGA_BUS_CAN_W2_*: DLC, the
 * count's flag, field, whole bytes), then the DLC's data words with the earlier byte high (an odd last byte in its
 * word's low byte): the first ndata bytes the frame's, the rest STALE. has_count false: a core before B2 (no count). */
static bus_rec_t can_rec_core(uint32_t key, bool rtr, uint8_t dlc, const uint8_t *d, uint8_t ndata, uint8_t field,
                              uint8_t flags, int64_t ts, bool has_count)
{
    bus_rec_t r;
    memset(&r, 0, sizeof r);
    r.type = FPGA_BUS_REC_CAN;
    r.flags = flags;
    r.ts_ext = ts;
    const bool ide = (key & CAN_KEY_IDE) != 0;
    const uint32_t id = key & CAN_ID_EXT_MAX;
    r.pay[0] = (uint16_t)((ide ? 0x8000u : 0u) | (rtr ? 0x4000u : 0u) | (id >> 16));
    r.pay[1] = (uint16_t)id;
    r.pay[2] = (uint16_t)(((unsigned)dlc << FPGA_BUS_CAN_W2_DLC) | ((unsigned)field << FPGA_BUS_CAN_W2_FIELD)
                          | (has_count ? (1u << FPGA_BUS_CAN_W2_HAS_NWHOLE) | ((unsigned)ndata << FPGA_BUS_CAN_W2_NWHOLE) : 0u));
    r.npay = 3;
    const unsigned nd = rtr ? 0u : (dlc > FPGA_BUS_CAN_DATA_MAX ? FPGA_BUS_CAN_DATA_MAX : dlc);   /* the record's length */
    for (unsigned i = 0; i < nd; i += 2) {
        const uint8_t hi = i < ndata ? d[i] : STALE, lo = i + 1u < ndata ? d[i + 1] : STALE;
        r.pay[r.npay++] = (i + 1u < nd) ? (uint16_t)((hi << 8) | lo) : (uint16_t)((STALE << 8) | hi);
    }
    if (ndata & 1u) r.pay[3u + ndata / 2u] = (uint16_t)((STALE << 8) | d[ndata - 1u]);   /* an odd count's last: low */
    r.words = (uint8_t)(3u + r.npay);
    return r;
}

static bus_rec_t can_rec(uint32_t key, bool rtr, uint8_t dlc, const uint8_t *d, uint8_t ndata, uint8_t field,
                         uint8_t flags, int64_t ts)
{
    return can_rec_core(key, rtr, dlc, d, ndata, field, flags, ts, true);
}

static bus_rec_t whole(uint32_t key, const uint8_t *d, uint8_t n, int64_t ts)
{
    return can_rec(key, false, n, d, n, FPGA_BUS_CF_EOF, 0u, ts);
}

static can_catalog_t cat;

static void frames(void)
{
    const uint8_t d3[3] = { 0x11, 0x22, 0x33 };
    bus_rec_t r = whole(0x123u, d3, 3, 0);
    can_frame_t f;
    CHECK(can_frame_from_rec(&r, &f));
    CHECK(f.key == 0x123u && !f.ide && !f.rtr && f.dlc == 3 && f.ndata == 3 && f.id_whole && f.errs == 0);
    CHECK(f.data[0] == 0x11 && f.data[1] == 0x22 && f.data[2] == 0x33);          /* the odd last byte: its word's low */
    r = can_rec(CAN_KEY_IDE | 0x18DAF110u, true, 8, NULL, 0, FPGA_BUS_CF_EOF, 1u << FPGA_BUS_F_CAN_MATCH, 0);
    CHECK(can_frame_from_rec(&r, &f) && f.ide && f.rtr && f.key == (CAN_KEY_IDE | 0x18DAF110u) && f.ndata == 0 && f.matched);
    /* the ID is whole past IDE (standard) / ID_B (extended) */
    r = can_rec(0x123u, false, 0, NULL, 0, FPGA_BUS_CF_IDE, 1u << FPGA_BUS_F_CAN_STUFF, 0);
    CHECK(can_frame_from_rec(&r, &f) && !f.id_whole);
    r = can_rec(0x123u, false, 0, NULL, 0, FPGA_BUS_CF_R0, 1u << FPGA_BUS_F_CAN_STUFF, 0);
    CHECK(can_frame_from_rec(&r, &f) && f.id_whole);
    r = can_rec(CAN_KEY_IDE | 0x100u, false, 0, NULL, 0, FPGA_BUS_CF_ID_B, 1u << FPGA_BUS_F_CAN_FORM, 0);
    CHECK(can_frame_from_rec(&r, &f) && !f.id_whole);
    r.type = FPGA_BUS_REC_UART_A;
    CHECK(!can_frame_from_rec(&r, &f));

    /* broken in its data: the bytes received whole, as the record counts them (an odd count's last in its word's low
     * byte); the record still has the DLC's words, the rest an earlier frame's */
    const uint8_t d8[8] = { 0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87 };
    for (uint8_t k = 0; k <= 8u; k++) {
        r = can_rec(0x321u, false, 8, d8, k, k < 8u ? FPGA_BUS_CF_DATA : FPGA_BUS_CF_CRC, 1u << FPGA_BUS_F_CAN_STUFF, 0);
        CHECK(r.npay == 3u + 4u);
        CHECK(can_frame_from_rec(&r, &f) && f.dlc == 8 && f.ndata == k && memcmp(f.data, d8, k) == 0);
    }
    /* the last whole byte may hold error-flag bits (FPGA_BUS_CAN_W2_LAST_UNSURE): told only with a byte to tell of */
    r = can_rec(0x321u, false, 8, d8, 3, FPGA_BUS_CF_DATA, 1u << FPGA_BUS_F_CAN_STUFF, 0);
    CHECK(can_frame_from_rec(&r, &f) && !f.last_unsure);
    r.pay[2] |= 1u << FPGA_BUS_CAN_W2_LAST_UNSURE;
    CHECK(can_frame_from_rec(&r, &f) && f.ndata == 3 && f.last_unsure && f.data[2] == d8[2]);
    r.npay = 4;                                                  /* a record cut short: byte 2 is not given, nor told of */
    CHECK(can_frame_from_rec(&r, &f) && f.ndata == 2 && !f.last_unsure);
    /* a core before B2 has no count: every byte the DLC names */
    r = can_rec_core(0x321u, false, 5, d8, 5, FPGA_BUS_CF_EOF, 0u, 0, false);
    CHECK(can_frame_from_rec(&r, &f) && f.ndata == 5 && memcmp(f.data, d8, 5) == 0);
    /* a DLC above 8: 8 bytes */
    r = can_rec(0x321u, false, 12, d8, 8, FPGA_BUS_CF_EOF, 0u, 0);
    CHECK(can_frame_from_rec(&r, &f) && f.dlc == 12 && f.ndata == 8 && memcmp(f.data, d8, 8) == 0);

    char t[12];
    can_key_text(0x07Bu, t, sizeof t);                         CHECK(strcmp(t, "07B") == 0);
    can_key_text(CAN_KEY_IDE | 0x18DAF110u, t, sizeof t);      CHECK(strcmp(t, "18DAF110x") == 0);
    CHECK(can_key_valid(0x7FFu) && !can_key_valid(0x800u) && can_key_valid(CAN_KEY_IDE | 0x800u));
    CHECK(!can_key_valid(CAN_KEY_MAX + 1u));
}

static void catalog(void)
{
    const uint8_t a[2] = { 0x00, 0xF0 }, b[2] = { 0x01, 0xF0 }, c4[4] = { 0x01, 0xF0, 0, 0 };
    can_catalog_clear(&cat);
    bus_rec_t r = whole(0x200u, a, 2, 0);              can_catalog_feed(&cat, &r);
    r = whole(0x100u, a, 2, 1 * MS);                   can_catalog_feed(&cat, &r);
    r = whole(0x200u, b, 2, 10 * MS);                  can_catalog_feed(&cat, &r);
    r = whole(0x200u, a, 2, 20 * MS + MS / 10);        can_catalog_feed(&cat, &r);
    CHECK(cat.h.n == 2 && cat.h.frames == 4);
    CHECK(cat.e[0].key == 0x200u && cat.e[1].key == 0x100u);             /* in the order they came */
    const can_cat_entry_t *e = &cat.e[0];
    CHECK(e->frames == 3 && e->periods == 2);
    CHECK(e->period_min == 10u * MS && e->period_max == 10u * MS + MS / 10);
    CHECK(can_cat_period(e) == 10u * MS + MS / 20 && can_cat_jitter(e) == MS / 10);
    CHECK(e->changed[0] == 0x01 && e->changed[1] == 0 && e->data[0] == 0x00 && !e->dlc_varied);
    CHECK(can_catalog_find(&cat, 0x100u) == 1 && can_catalog_find(&cat, 0x300u) == -1);

    /* a remote frame, and a frame with an error: counted, not data */
    r = can_rec(0x200u, true, 2, NULL, 0, FPGA_BUS_CF_EOF, 0u, 30 * MS);                    can_catalog_feed(&cat, &r);
    r = can_rec(0x200u, false, 2, b, 2, FPGA_BUS_CF_EOF, 1u << FPGA_BUS_F_CAN_CRC, 40 * MS); can_catalog_feed(&cat, &r);
    CHECK(e->rtr == 1 && e->err[FPGA_BUS_F_CAN_CRC] == 1 && e->changed[0] == 0x01 && e->data[0] == 0x00);
    /* a longer frame of the same ID: the length varied */
    r = whole(0x200u, c4, 4, 50 * MS);                 can_catalog_feed(&cat, &r);
    CHECK(e->dlc_varied && e->dlc == 4 && e->ndata == 4 && e->changed[0] == 0x01);

    /* errors on an ID not seen: an ACK error comes after a good CRC (a new ID); a CRC error or a break before the CRC
     * does not vouch for the ID (malformed) */
    r = can_rec(0x555u, false, 2, b, 2, FPGA_BUS_CF_EOF, 1u << FPGA_BUS_F_CAN_CRC, 52 * MS);   can_catalog_feed(&cat, &r);
    r = can_rec(0x556u, false, 2, b, 1, FPGA_BUS_CF_DATA, 1u << FPGA_BUS_F_CAN_STUFF, 53 * MS); can_catalog_feed(&cat, &r);
    CHECK(cat.h.n == 2 && cat.h.malformed == 2 && can_catalog_find(&cat, 0x555u) < 0);
    r = can_rec(0x557u, false, 2, b, 2, FPGA_BUS_CF_ACK, 1u << FPGA_BUS_F_CAN_ACK, 54 * MS);    can_catalog_feed(&cat, &r);
    CHECK(cat.h.n == 3 && cat.e[2].key == 0x557u && cat.e[2].err[FPGA_BUS_F_CAN_ACK] == 1 && !cat.e[2].has_data);

    /* broken before the ID was whole: malformed, under no ID */
    r = can_rec(0x7FFu, false, 0, NULL, 0, FPGA_BUS_CF_ID_A, 1u << FPGA_BUS_F_CAN_STUFF, 55 * MS);
    can_catalog_feed(&cat, &r);
    CHECK(cat.h.malformed == 3 && cat.h.malformed_err[FPGA_BUS_F_CAN_STUFF] == 2 && cat.h.n == 3);

    /* a gap: the period across it is not counted */
    const uint32_t periods = e->periods;
    can_catalog_gap(&cat);
    r = whole(0x200u, c4, 4, 500 * MS);                can_catalog_feed(&cat, &r);
    CHECK(e->periods == periods && e->frames == 7);
    r = whole(0x200u, c4, 4, 510 * MS);                can_catalog_feed(&cat, &r);
    CHECK(e->periods == periods + 1 && e->period_max == 10u * MS + MS / 10);

    /* other records are not CAN frames */
    bus_rec_t u; memset(&u, 0, sizeof u); u.type = FPGA_BUS_REC_UART_A; u.npay = 1;
    can_catalog_feed(&cat, &u);
    CHECK(cat.h.frames == 13);                    /* 7 under 0x200, 1 under 0x100, 1 under 0x557, 3 malformed, 1 more */

    /* a record whose source had another one waiting: no period across it */
    const uint32_t p2 = e->periods;
    r = whole(0x200u, c4, 4, 520 * MS); r.ovr = true; can_catalog_feed(&cat, &r);
    CHECK(e->periods == p2 + 1);
    r = whole(0x200u, c4, 4, 530 * MS);           can_catalog_feed(&cat, &r);
    CHECK(e->periods == p2 + 1);

    /* full */
    can_catalog_clear(&cat);
    for (uint32_t i = 0; i <= CAN_CATALOG_IDS; i++) { r = whole(CAN_KEY_IDE | i, a, 2, i); can_catalog_feed(&cat, &r); }
    CHECK(cat.h.n == CAN_CATALOG_IDS && cat.h.full == 1);
}

/* The recent period: the first gap at first, a doubled rate past 30 % within 7 frames and reached exactly (no drift),
 * a halved one likewise; a gap across a lost stretch, or a record with another waiting, leaves it as it was. */
#define RECENT_FRAMES_30PC 7u            /* 0.5 * (7/8)^7 < 0.2: P/2 is within 20 % of P of it, past the 30 % change */
#define RECENT_SETTLE      200u          /* frames: far past 32 bits of difference shrinking by 7/8 */
static void recent_period(void)
{
    const uint8_t d[1] = { 0 };
    const uint32_t p = 20u * MS;
    can_catalog_clear(&cat);
    int64_t t = 0;
    bus_rec_t r = whole(0x300u, d, 1, t);          can_catalog_feed(&cat, &r);
    const can_cat_entry_t *e = &cat.e[0];
    CHECK(can_cat_period_recent(e) == 0u);
    t += p + MS / 3;
    r = whole(0x300u, d, 1, t);                    can_catalog_feed(&cat, &r);
    CHECK(can_cat_period_recent(e) == p + MS / 3);                       /* seeded with the first gap */
    for (unsigned i = 0; i < RECENT_SETTLE; i++) { t += p; r = whole(0x300u, d, 1, t); can_catalog_feed(&cat, &r); }
    CHECK(can_cat_period_recent(e) == p);                                /* settled exactly */
    for (unsigned i = 1; i <= RECENT_FRAMES_30PC; i++) {
        t += p / 2u; r = whole(0x300u, d, 1, t); can_catalog_feed(&cat, &r);
        const uint32_t rp = can_cat_period_recent(e);
        CHECK(rp >= p / 2u && rp < p);                                   /* toward the gap, never past it */
        CHECK((10u * (p - rp) > 3u * p) == (i == RECENT_FRAMES_30PC));   /* past 30 % at the 7th, not before */
    }
    for (unsigned i = 0; i < RECENT_SETTLE; i++) { t += p / 2u; r = whole(0x300u, d, 1, t); can_catalog_feed(&cat, &r); }
    CHECK(can_cat_period_recent(e) == p / 2u);
    CHECK(can_cat_period(e) != p / 2u);                                  /* the mean still carries the old rate */
    for (unsigned i = 0; i < RECENT_SETTLE; i++) { t += 2u * p; r = whole(0x300u, d, 1, t); can_catalog_feed(&cat, &r); }
    CHECK(can_cat_period_recent(e) == 2u * p);
    /* across a lost stretch: not a period */
    can_catalog_gap(&cat);
    t += 1000u * MS; r = whole(0x300u, d, 1, t);   can_catalog_feed(&cat, &r);
    CHECK(can_cat_period_recent(e) == 2u * p);
    t += 2u * p; r = whole(0x300u, d, 1, t); r.ovr = true; can_catalog_feed(&cat, &r);
    t += 1000u * MS; r = whole(0x300u, d, 1, t);   can_catalog_feed(&cat, &r);
    CHECK(can_cat_period_recent(e) == 2u * p);
}

/* The bus core's own CAN records (its bench): every one reads as a CAN frame; a clean one ends at EOF with its ID
 * whole and vouched for; one with an error is vouched for only past a good CRC; filing them all, each lands under
 * an ID or as malformed. The bench's error cases (NAK, stuff, CRC, form) are among them. */
static void bench_records(void)
{
    unsigned n = 0, errs = 0, crc = 0, stuff = 0, ack = 0, ide = 0, rtr = 0, short_ = 0, unsure = 0;
    can_catalog_clear(&cat);
    for (unsigned k = 0; k < sizeof fx_cases / sizeof fx_cases[0]; k++) {
        const fx_case_t *fc = &fx_cases[k];
        if (strncmp(fc->name, "can_", 4) != 0) continue;
        for (uint32_t i = 0; i < fc->nr; i++) {
            const fx_rec_t *x = &fc->r[i];
            if (x->type != FPGA_BUS_REC_CAN) continue;
            bus_rec_t r;
            memset(&r, 0, sizeof r);
            r.type = x->type; r.flags = x->flags; r.ovr = x->ovr != 0u; r.ts = x->ts; r.ts_ext = (int64_t)x->ts + k;
            r.npay = x->npay; memcpy(r.pay, x->pay, sizeof r.pay);
            can_frame_t f;
            CHECK(can_frame_from_rec(&r, &f));
            n++;
            if (!f.errs) CHECK(f.field == FPGA_BUS_CF_EOF && f.id_whole && f.id_sure);
            else         CHECK(f.id_sure == (f.id_whole && f.field > FPGA_BUS_CF_CRC && !(f.errs & (1u << FPGA_BUS_F_CAN_CRC))));
            if (f.errs & (1u << FPGA_BUS_F_CAN_CRC)) CHECK(!f.id_sure);
            CHECK(f.ndata <= FPGA_BUS_CAN_DATA_MAX && (!f.rtr || f.ndata == 0));
            CHECK((r.pay[2] >> FPGA_BUS_CAN_W2_HAS_NWHOLE) & 1u);                    /* every record since B2 has the count */
            const unsigned dlc_n = f.rtr ? 0u : (f.dlc > FPGA_BUS_CAN_DATA_MAX ? FPGA_BUS_CAN_DATA_MAX : f.dlc);
            if (f.field > FPGA_BUS_CF_DATA) CHECK(f.ndata == dlc_n);                 /* past its data: all of them */
            else                            CHECK(f.ndata < dlc_n || dlc_n == 0u);   /* broken before its end: fewer */
            short_ += f.ndata < dlc_n;
            CHECK(r.npay == 3u + (dlc_n + 1u) / 2u);                                /* the DLC's words, as received */
            if (f.last_unsure) CHECK((f.errs & (1u << FPGA_BUS_F_CAN_STUFF)) && f.ndata > 0u);   /* a stuff error, a byte */
            unsure += f.last_unsure;
            errs += f.errs != 0; crc += (f.errs >> FPGA_BUS_F_CAN_CRC) & 1u; stuff += (f.errs >> FPGA_BUS_F_CAN_STUFF) & 1u;
            ack += (f.errs >> FPGA_BUS_F_CAN_ACK) & 1u; ide += f.ide; rtr += f.rtr;
            can_catalog_feed(&cat, &r);
        }
    }
    uint32_t filed = 0;
    for (uint32_t i = 0; i < cat.h.n; i++) filed += cat.e[i].frames;
    CHECK(n > 0 && cat.h.frames == n && filed + cat.h.malformed + cat.h.full == n);
    CHECK(crc > 0 && stuff > 0 && ack > 0 && ide > 0 && rtr > 0);       /* the error cases and frame kinds are there */
    CHECK(short_ > 0);                                                  /* ... and frames broken inside their data */
    CHECK(unsure > 0);                                                  /* ... and last bytes the flag may hold */
    printf("bench CAN records: %u (%u with errors: crc %u, stuff %u, ack %u; %u broke in their data, %u with the last "
           "byte unsure), %u IDs, %u malformed\n",
           n, errs, crc, stuff, ack, short_, unsure, (unsigned)cat.h.n, (unsigned)cat.h.malformed);
}

static void stepping(void)
{
    const uint8_t a[1] = { 0 };
    can_catalog_clear(&cat);
    can_step_t s = can_catalog_step(&cat, false, 0x55u, +1);
    CHECK(!s.on);                                                         /* empty: stays off */
    bus_rec_t r;
    r = whole(0x300u, a, 1, 0); can_catalog_feed(&cat, &r);
    r = whole(0x100u, a, 1, 1); can_catalog_feed(&cat, &r);
    r = whole(0x200u, a, 1, 2); can_catalog_feed(&cat, &r);
    s = can_catalog_step(&cat, false, 0u, +1);      CHECK(s.on && s.key == 0x300u);   /* off -> first */
    s = can_catalog_step(&cat, true, s.key, +1);    CHECK(s.on && s.key == 0x100u);   /* arrival order */
    s = can_catalog_step(&cat, true, s.key, +1);    CHECK(s.on && s.key == 0x200u);
    s = can_catalog_step(&cat, true, s.key, +1);    CHECK(!s.on);                     /* past the end: off */
    s = can_catalog_step(&cat, false, 0x200u, -1);  CHECK(s.on && s.key == 0x200u);   /* off -> last */
    s = can_catalog_step(&cat, true, 0x300u, -1);   CHECK(!s.on);                     /* before the first: off */
    s = can_catalog_step(&cat, true, 0x7EEu, +1);   CHECK(s.on && s.key == 0x300u);   /* a key not seen: as from off */
}

static void match(void)
{
    bus_setup_t s;
    bus_match_t m;
    bus_setup_defaults(&s);
    s.line[0] = BUS_LINE_CANL;                                             /* the match is CAN's: on a CAN bus */
    bus_setup_match(&s, &m);
    CHECK(m.err == BUS_MATCH_ERR_NEVER);                                   /* off: clean and an error, no frame */
    CHECK(m.wave_trig == (1u << FPGA_BUS_WTRIG_REC));                      /* ... the trace: any record */
    s.match = true; s.mid = 0x123u; s.merr = BUS_MERR_ANY;
    bus_setup_match(&s, &m);
    CHECK(m.wave_trig == (1u << FPGA_BUS_WTRIG_CAN_MATCH));                /* on: the match's frames */
    CHECK(m.word == 0x123u && m.mask == CAN_KEY_MAX && m.err == 0u);        /* IDE compared, RTR not */
    CHECK(!(m.mask & (1u << FPGA_BUS_CAN_MW_RTR)) && (m.mask & (1u << FPGA_BUS_CAN_MW_IDE)));
    for (unsigned i = 0; i < FPGA_BUS_CAN_DATA_MAX; i++) CHECK(m.dm[i] == 0u);
    s.mmask = CAN_KEY_MAX & ~0xFu; s.md[2] = (uint16_t)(0x33u | (0x0Fu << BUS_MD_MASK_SHIFT));   /* 0x12x, d2 low nibble 3 */
    bus_setup_match(&s, &m);
    CHECK(m.mask == (CAN_KEY_MAX & ~0xFu) && m.d[2] == 0x33u && m.dm[2] == 0x0Fu && m.dm[0] == 0u && m.dm[7] == 0u);
    s.mmask = CAN_KEY_MAX; s.md[2] = 0u;
    s.merr = BUS_MERR_CLEAN; bus_setup_match(&s, &m); CHECK(m.err == BUS_MATCH_ERR_CLEAN);
    s.merr = BUS_MERR_ERROR; bus_setup_match(&s, &m); CHECK(m.err == BUS_MATCH_ERR_KINDS);
    s.merr = BUS_MERR_FORM;  bus_setup_match(&s, &m); CHECK(m.err == (1u << FPGA_BUS_F_CAN_FORM));
    s.merr = BUS_MERR_ACK;   bus_setup_match(&s, &m); CHECK(m.err == (1u << FPGA_BUS_F_CAN_ACK));

    /* the writes: ID word and mask low byte first, data and masks, the commit (REG_CAN_M_ERR) last */
    s.mid = CAN_KEY_IDE | 0x18DAF110u; s.merr = BUS_MERR_ANY;
    bus_setup_match(&s, &m);
    m.d[7] = 0xA5; m.dm[7] = 0xFF;
    bus_regw_t w[BUS_MATCH_REGS];
    const unsigned n = bus_cfg_match_regs(&m, w);
    CHECK(n == BUS_MATCH_REGS && w[n - 1].reg == FPGA_BUS_REG_CAN_M_ERR && w[n - 1].val == 0u);
    unsigned seen = 0;
    for (unsigned i = 0; i + 1 < n; i++) {
        CHECK(w[i].reg >= FPGA_BUS_REG_CAN_M_ID && w[i].reg < FPGA_BUS_REG_CAN_M_DM + FPGA_BUS_CAN_DATA_MAX);
        if (w[i].reg == FPGA_BUS_REG_CAN_M_ID)          { seen++; CHECK(w[i].val == 0x10); }
        if (w[i].reg == FPGA_BUS_REG_CAN_M_ID + 3u)     { seen++; CHECK(w[i].val == (uint8_t)((CAN_KEY_IDE | 0x18DAF110u) >> 24)); }
        if (w[i].reg == FPGA_BUS_REG_CAN_M_IDM + 3u)    { seen++; CHECK(w[i].val == 0x3F); }
        if (w[i].reg == FPGA_BUS_REG_CAN_M_D + 7u)      { seen++; CHECK(w[i].val == 0xA5); }
        if (w[i].reg == FPGA_BUS_REG_CAN_M_DM + 7u)     { seen++; CHECK(w[i].val == 0xFF); }
    }
    CHECK(seen == 5);
}

int main(void)
{
    frames();
    catalog();
    bench_records();
    stepping();
    match();
    recent_period();
    printf("catalog: %u bytes of RAM, %u an entry\n", (unsigned)sizeof(can_catalog_t), (unsigned)sizeof(can_cat_entry_t));
    printf("test_can_catalog: %u checks, %u failed\n", checks, fails);
    return fails ? 1 : 0;
}
