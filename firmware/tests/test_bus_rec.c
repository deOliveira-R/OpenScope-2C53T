/* dsp/bus_rec.c: the bus core's FIFO words -> records, against the bus core's bench (tests/bus_rec_fixture.h:
 * the words the RTL wrote in a bench run, where each read ended, and the records the bench reads in them), fed in
 * the reads the bench made, all at once, a word at a time, split at every point and as op 11's bytes; then the
 * timestamp's wrap, a header the core cannot write, and REC_LOST. */
#include <stdio.h>
#include <string.h>
#include "bus_rec.h"

typedef struct { uint8_t type, flags, ovr; uint32_t ts; uint8_t npay; uint16_t pay[FPGA_BUS_REC_PAY_MAX]; } fx_rec_t;
typedef struct { const char *name; const uint16_t *w; uint32_t nw; const uint32_t *cut; uint32_t ncut;
                 const fx_rec_t *r; uint32_t nr; } fx_case_t;
#include "bus_rec_fixture.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

#define GOT_MAX 4096u
static bus_rec_t got[GOT_MAX];
static uint32_t ngot;
static void sink(void *ctx, const bus_rec_t *r) { (void)ctx; if (ngot < GOT_MAX) got[ngot] = *r; ngot++; }

/* the records given out equal the bench's, in order */
static int same(const fx_case_t *c, const bus_rec_parser_t *p, const char *how)
{
    int bad = ngot != c->nr || p->bad_words != 0u || p->npart != 0u;
    for (uint32_t i = 0; !bad && i < c->nr; i++) {
        const fx_rec_t *e = &c->r[i]; const bus_rec_t *g = &got[i];
        bad = g->type != e->type || g->flags != e->flags || g->ovr != (e->ovr != 0u) || g->ts != e->ts ||
              g->npay != e->npay || memcmp(g->pay, e->pay, e->npay * sizeof e->pay[0]) != 0 ||
              g->words != e->npay + FPGA_BUS_REC_HDR_W;
        if (bad) printf("  %s %s: record %u differs\n", c->name, how, (unsigned)i);
    }
    if (bad) printf("FAIL %s %s: %u records (bench %u), %u bad words, %u left\n", c->name, how, (unsigned)ngot,
                    (unsigned)c->nr, (unsigned)p->bad_words, (unsigned)p->npart);
    return bad;
}

static void cases(void)
{
    bus_rec_parser_t p;
    uint32_t nrec = 0;
    for (unsigned k = 0; k < sizeof fx_cases / sizeof fx_cases[0]; k++) {
        const fx_case_t *c = &fx_cases[k];
        /* the reads the bench made */
        bus_rec_init(&p); ngot = 0;
        uint32_t at = 0;
        for (uint32_t i = 0; i < c->ncut; i++) { bus_rec_feed(&p, c->w + at, c->cut[i] - at, sink, NULL); at = c->cut[i]; }
        bus_rec_feed(&p, c->w + at, c->nw - at, sink, NULL);
        fails += same(c, &p, "in the bench's reads");
        /* all at once; a word at a time */
        bus_rec_init(&p); ngot = 0; bus_rec_feed(&p, c->w, c->nw, sink, NULL); fails += same(c, &p, "at once");
        bus_rec_init(&p); ngot = 0;
        for (uint32_t i = 0; i < c->nw; i++) bus_rec_feed(&p, c->w + i, 1, sink, NULL);
        fails += same(c, &p, "a word at a time");
        /* two reads, split at every point (the first 64 points of a long case) */
        for (uint32_t s = 1; s < c->nw && s < 64u; s++) {
            bus_rec_init(&p); ngot = 0;
            bus_rec_feed(&p, c->w, s, sink, NULL); bus_rec_feed(&p, c->w + s, c->nw - s, sink, NULL);
            fails += same(c, &p, "split");
        }
        /* op 11's bytes, high byte first */
        static uint8_t b[2u * 8192u];
        CHECK(c->nw <= 8192u);
        for (uint32_t i = 0; i < c->nw; i++) { b[2 * i] = (uint8_t)(c->w[i] >> 8); b[2 * i + 1] = (uint8_t)c->w[i]; }
        bus_rec_init(&p); ngot = 0;
        CHECK(bus_rec_feed_bytes(&p, b, 2u * c->nw, sink, NULL, &nrec) && nrec == c->nr);
        fails += same(c, &p, "as bytes");
        CHECK(!bus_rec_feed_bytes(&p, b, 3u, sink, NULL, &nrec) && nrec == 0u);   /* half a word: refused */
    }
    printf("bench cases: %u\n", (unsigned)(sizeof fx_cases / sizeof fx_cases[0]));
}

static uint16_t hdr(unsigned type, unsigned words, unsigned flags) { return (uint16_t)((type << 12) | (words << 8) | flags); }

static void wrap_and_order(void)
{
    /* a UART record just before the 32-bit wrap, one after it, then a CAN record whose SOF is older */
    const uint16_t w[] = { hdr(FPGA_BUS_REC_UART_A, FPGA_BUS_LEN_UART, 0), 0xFFF0, 0xFFFF, 0x0041,
                           hdr(FPGA_BUS_REC_UART_A, FPGA_BUS_LEN_UART, 0), 0x0010, 0x0000, 0x0042,
                           hdr(FPGA_BUS_REC_CAN, FPGA_BUS_LEN_CAN_BASE, 0), 0xFF00, 0xFFFF, 0x0000, 0x0123, 0x0000 };
    bus_rec_parser_t p; bus_rec_init(&p); ngot = 0;
    CHECK(bus_rec_feed(&p, w, sizeof w / sizeof w[0], sink, NULL) == 3u && ngot == 3u);
    CHECK(got[1].ts_ext - got[0].ts_ext == 0x20);                    /* 0xFFFFFFF0 -> 0x00000010: 32 cycles on */
    CHECK(got[2].ts_ext - got[1].ts_ext == -0x110);                  /* the CAN SOF before both */
    CHECK(got[2].npay == 3u && got[2].pay[1] == 0x0123u);
    /* many wraps, a record every quarter of the wrap */
    bus_rec_init(&p); ngot = 0;
    uint32_t ts = 0x12345678u;
    for (unsigned i = 0; i < 40u; i++) {
        const uint16_t r[] = { hdr(FPGA_BUS_REC_SPI_END, FPGA_BUS_LEN_SPI_END, 0), (uint16_t)ts, (uint16_t)(ts >> 16) };
        bus_rec_feed(&p, r, 3, sink, NULL);
        ts += 0x40000000u;
    }
    CHECK(ngot == 40u && got[39].ts_ext - got[0].ts_ext == 39ll * 0x40000000ll);
}

static void bad_headers_and_lost(void)
{
    bus_rec_parser_t p; bus_rec_init(&p); ngot = 0;
    /* every type the core writes takes only its own length */
    for (unsigned t = 0; t < 16u; t++)
        for (unsigned n = 0; n < 16u; n++) {
            const int ok = bus_rec_header_ok(hdr(t, n, 0));
            int want = 0;
            if (t == FPGA_BUS_REC_UART_A || t == FPGA_BUS_REC_UART_B) want = n == FPGA_BUS_LEN_UART;
            else if (t == FPGA_BUS_REC_KL_WAKE)  want = n == FPGA_BUS_LEN_KL_WAKE;
            else if (t == FPGA_BUS_REC_SPI_WORD) want = n == FPGA_BUS_LEN_SPI_WORD;
            else if (t == FPGA_BUS_REC_SPI_END)  want = n == FPGA_BUS_LEN_SPI_END;
            else if (t == FPGA_BUS_REC_I2C_BYTE) want = n == FPGA_BUS_LEN_I2C_BYTE;
            else if (t == FPGA_BUS_REC_I2C_STOP) want = n == FPGA_BUS_LEN_I2C_STOP;
            else if (t == FPGA_BUS_REC_CAN)      want = n >= FPGA_BUS_LEN_CAN_BASE && n <= FPGA_BUS_REC_WORDS_MAX;
            else if (t == FPGA_BUS_REC_LOST)     want = n == FPGA_BUS_LEN_LOST;
            CHECK(ok == want);
        }
    /* two words no header can be (an empty FIFO's 0000, a floating line's FFFF), then a record: skipped, counted */
    const uint16_t w[] = { 0x0000, 0xFFFF, hdr(FPGA_BUS_REC_LOST, FPGA_BUS_LEN_LOST, 0), 0x0001, 0x0000, 7,
                           hdr(FPGA_BUS_REC_LOST, FPGA_BUS_LEN_LOST, 0), 0x0002, 0x0000, 5 };
    CHECK(bus_rec_feed(&p, w, sizeof w / sizeof w[0], sink, NULL) == 2u);
    CHECK(p.bad_words == 2u && p.lost == 12u && p.records == 2u && ngot == 2u);
}

/* The time base: a quiet bus longer than half the wrap needs the hint; a resync keeps the base. */
static void long_gaps_and_resync(void)
{
    const int64_t W = 1ll << FPGA_BUS_TS_W;
    bus_ts_ext_t t = { false, 0u, 0 };
    CHECK(bus_ts_extend(&t, 0xFFFFFF00u, BUS_TS_HINT_NONE) == 0xFFFFFF00ll);
    CHECK(bus_ts_extend(&t, 0x00000100u, BUS_TS_HINT_NONE) == W + 0x100);           /* the near way round */
    /* 40 s later (5e9 cycles), the counter at 0x00000100 + 5e9 mod 2^32: without the hint 1 wrap would be lost */
    const int64_t later = W + 0x100 + 5000000000ll;
    bus_ts_ext_t u = t;
    CHECK(bus_ts_extend(&t, (uint32_t)later, 5000000000ll) == later);
    CHECK(bus_ts_extend(&u, (uint32_t)later, BUS_TS_HINT_NONE) != later);
    /* a hint a few ms off still lands on the right wrap */
    t.prev = 0x100u; t.ext = W + 0x100;
    CHECK(bus_ts_extend(&t, (uint32_t)later, 5000000000ll - 375000) == later);
    /* right at half the wrap (17.18 s) the hint decides both ways; a short hint changes nothing; a CAN SOF a little
     * before the previous record with a hint of ~0 stays just before it */
    for (int64_t gap = W / 2 - 250000; gap <= W / 2 + 250000; gap += 125000) {
        bus_ts_ext_t h = { true, 0x1000u, 0x1000 };
        CHECK(bus_ts_extend(&h, (uint32_t)(0x1000 + gap), gap + 125000) == 0x1000 + gap);
    }
    { bus_ts_ext_t h = { true, 0x1000u, 0x1000 }; CHECK(bus_ts_extend(&h, 0x0F00u, 0) == 0x0F00); }
    { bus_ts_ext_t h = { true, 0x1000u, 0x1000 }; CHECK(bus_ts_extend(&h, 0x2000u, 375000) == 0x2000); }
    /* the parser: a resync keeps the base, init does not */
    bus_rec_parser_t p;
    bus_rec_init(&p);
    const uint16_t rec[] = { (uint16_t)((FPGA_BUS_REC_UART_A << 12) | (FPGA_BUS_LEN_UART << 8)), 0x0000, 0x0001, 0x0041 };
    ngot = 0;
    bus_rec_feed(&p, rec, 4, sink, NULL);
    p.hint = 3ll * W;                                                     /* three wraps of quiet */
    bus_rec_resync(&p);
    CHECK(p.ts.any && p.ts.ext == 0x10000 && p.hint == BUS_TS_HINT_NONE && p.npart == 0 && p.records == 0);
    p.hint = 3ll * W;
    bus_rec_feed(&p, rec, 4, sink, NULL);
    CHECK(ngot == 2 && got[1].ts_ext == 0x10000 + 3ll * W);
    bus_rec_init(&p);
    CHECK(!p.ts.any);
}

int main(void)
{
    cases();
    wrap_and_order();
    long_gaps_and_resync();
    bad_headers_and_lost();
    if (fails) { printf("test_bus_rec: %d FAILED\n", fails); return 1; }
    printf("test_bus_rec: all passed\n");
    return 0;
}
