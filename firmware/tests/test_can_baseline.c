/* The CAN baseline (dsp/can_baseline.c): a bus learned, then a changed bus compared with it, through a real catalog.
 * make test-can-baseline */
#include <stdio.h>
#include <string.h>
#include "can_baseline.h"

static unsigned checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

#define MS  ((int64_t)CAN_BASE_CYCLES_PER_MS)

/* A whole, error-free CAN data frame as the bus core writes its record: {IDE, RTR, 0, id[28:16]}, id[15:0], word 2
 * (DLC, the count's flag, field EOF, whole bytes), then the data words with the earlier byte high and an odd last byte
 * in its word's low byte. */
static bus_rec_t whole(uint32_t key, const uint8_t *d, uint8_t n, int64_t ts)
{
    bus_rec_t r;
    memset(&r, 0, sizeof r);
    r.type = FPGA_BUS_REC_CAN;
    r.ts_ext = ts;
    const uint32_t id = key & CAN_ID_EXT_MAX;
    r.pay[0] = (uint16_t)((key & CAN_KEY_IDE ? 0x8000u : 0u) | (id >> 16));
    r.pay[1] = (uint16_t)id;
    r.pay[2] = (uint16_t)(((unsigned)n << FPGA_BUS_CAN_W2_DLC) | ((unsigned)FPGA_BUS_CF_EOF << FPGA_BUS_CAN_W2_FIELD)
                          | (1u << FPGA_BUS_CAN_W2_HAS_NWHOLE) | ((unsigned)n << FPGA_BUS_CAN_W2_NWHOLE));
    r.npay = 3;
    for (unsigned i = 0; i < n; i += 2)
        r.pay[r.npay++] = i + 1u < n ? (uint16_t)((d[i] << 8) | d[i + 1]) : (uint16_t)d[i];
    r.words = (uint8_t)(3u + r.npay);
    return r;
}

static can_catalog_t cat;
static can_base_t base, base2;

/* Every bit that differed from the baseline's newest data in any frame fed since the clear, per key: what the
 * compare's moved bits must equal (with the noisy ones taken out). */
#define TRUTH_IDS 8u
static struct { uint32_t key; uint8_t diff[FPGA_BUS_CAN_DATA_MAX]; } truth[TRUTH_IDS];
static unsigned ntruth;
static bool tracking;

static void feed(uint32_t key, const uint8_t *d, uint8_t n, int64_t ts)
{
    const bus_rec_t r = whole(key, d, n, ts);
    can_catalog_feed(&cat, &r);
    const can_base_entry_t *be = tracking ? can_base_find(&base, key) : NULL;
    if (!be) return;
    unsigned k = 0;
    while (k < ntruth && truth[k].key != key) k++;
    if (k == ntruth) { truth[ntruth].key = key; memset(truth[ntruth].diff, 0, FPGA_BUS_CAN_DATA_MAX); ntruth++; }
    for (unsigned i = 0; i < n && i < be->ndata; i++) truth[k].diff[i] |= (uint8_t)(d[i] ^ be->data[i]);
}

static const can_cat_entry_t *live(uint32_t key)
{
    const int i = can_catalog_find(&cat, key);
    return i < 0 ? NULL : &cat.e[i];
}

/* The bench scene (a signal source that alternates phase A and phase B): its messages and rules, the same as the
 * source's, so a baseline learned in A and compared in B has a known answer. */
#define K_ENGINE   0x100u                    /* 10 ms: counter, constant, Rpm (moves), Lamp (B), 0, 0, checksum */
#define K_CLIMATE  0x200u                    /* 20 ms in A, 10 ms in B: Temp (Motorola, moves), Gear */
#define K_ODO      0x300u                    /* 50 ms, A only: a 32-bit counter */
#define K_DIAG     (CAN_KEY_IDE | 0x18DAF110u) /* 100 ms: constant */
#define K_POWER    0x400u                    /* 100 ms, B only: multiplexed */
#define TICK_MS    10
#define ENGINE_MS     10
#define CLIMATE_MS_A  20
#define CLIMATE_MS_B  10
#define ODO_MS        50
#define DIAG_MS       100
#define POWER_MS      100
#define MIN_LEARN_MS  (256 * ENGINE_MS)       /* the 8-bit counter's wrap: every self-moving value has gone round */
#define ENGINE_CONST  0x3Cu
#define RPM_BASE   3200u
#define RPM_STEP   4u
#define RPM_STEPS  64u
#define LAMP_ON    0x04u
#define TEMP_MIN   (-300)
#define TEMP_MAX   300
#define TEMP_STEP  12
#define GEAR_D     3u
#define DIAG_0     0x02u
#define DIAG_1     0x10u
#define DIAG_2     0x03u
#define VOLT_RAW   1250u
#define MODE_ECO   1u

typedef struct { uint32_t n_engine, n_climate, n_odo, n_power; int temp, temp_dir; } scene_t;

static void scene_tick(scene_t *s, bool phase_b, unsigned tick, int64_t ts)
{
    const unsigned ms = tick * TICK_MS;
    uint8_t d[8];
    const uint8_t n = (uint8_t)s->n_engine++;
    const uint16_t rpm = (uint16_t)(RPM_BASE + RPM_STEP * (n % RPM_STEPS));
    d[0] = n; d[1] = ENGINE_CONST; d[2] = (uint8_t)rpm; d[3] = (uint8_t)(rpm >> 8);
    d[4] = phase_b ? LAMP_ON : 0u; d[5] = 0u; d[6] = 0u;
    d[7] = 0u;
    for (unsigned i = 0; i < 7; i++) d[7] ^= d[i];
    if (ms % ENGINE_MS == 0u) feed(K_ENGINE, d, 8, ts);
    if (ms % (phase_b ? CLIMATE_MS_B : CLIMATE_MS_A) == 0u) {
        const uint16_t t = (uint16_t)(int16_t)s->temp;
        d[0] = (uint8_t)(t >> 8); d[1] = (uint8_t)t; d[2] = GEAR_D;
        feed(K_CLIMATE, d, 3, ts + MS / 10);
        s->temp += s->temp_dir * TEMP_STEP;
        if (s->temp >= TEMP_MAX || s->temp <= TEMP_MIN) s->temp_dir = -s->temp_dir;
    }
    if (!phase_b && ms % ODO_MS == 0u) {
        const uint32_t c = s->n_odo++;
        d[0] = (uint8_t)c; d[1] = (uint8_t)(c >> 8); d[2] = (uint8_t)(c >> 16); d[3] = (uint8_t)(c >> 24);
        feed(K_ODO, d, 4, ts + 2 * MS / 10);
    }
    if (ms % DIAG_MS == 0u) {
        d[0] = DIAG_0; d[1] = DIAG_1; d[2] = DIAG_2;
        feed(K_DIAG, d, 3, ts + 3 * MS / 10);
    }
    if (phase_b && ms % POWER_MS == 0u) {
        const uint8_t mux = (uint8_t)(s->n_power++ & 1u);
        d[0] = mux;
        if (mux == 0u) { d[1] = (uint8_t)VOLT_RAW; d[2] = (uint8_t)(VOLT_RAW >> 8); }
        else           { d[1] = MODE_ECO; d[2] = 0u; }
        feed(K_POWER, d, 3, ts + 4 * MS / 10);
    }
}

#define LEARN_MS     30000                 /* a whole phase */
#define COMPARE_MS   10000
#define MID_CYCLE_MS 370                   /* a learn that starts inside every self-moving value's cycle */

/* Learn for learn_ms inside phase A (after pre_ms of it), then compare phase B: the scene's known answer. */
static void scene(unsigned pre_ms, unsigned learn_ms)
{
    scene_t s = { 0, 0, 0, 0, TEMP_MIN, 1 };
    const unsigned ticks_pre = pre_ms / TICK_MS, ticks_learn = learn_ms / TICK_MS, ticks_cmp = COMPARE_MS / TICK_MS;
    tracking = false;
    unsigned t = 0;
    for (; t < ticks_pre; t++) scene_tick(&s, false, t, (int64_t)t * TICK_MS * MS);
    can_catalog_clear(&cat);
    for (unsigned k = 0; k < ticks_learn; k++, t++) scene_tick(&s, false, t, (int64_t)t * TICK_MS * MS);
    can_base_learn(&base, &cat);
    CHECK(base.h.n == 4);
    CHECK(base.h.span > (int64_t)(learn_ms - DIAG_MS) * MS && base.h.span < (int64_t)learn_ms * MS);
    const can_base_entry_t *be = can_base_find(&base, K_ENGINE);
    CHECK(be && be->period == ENGINE_MS * MS && be->dlc == 8 && be->ndata == 8 && be->has_data && !be->dlc_varied);
    CHECK(be && be->frames == ticks_learn && be->periods == ticks_learn - 1u);
    /* the counter, Rpm's low byte and the checksum moved by themselves; the constant, Lamp, 0, 0 did not */
    CHECK(be && be->noisy[0] == 0xFF && be->noisy[1] == 0 && be->noisy[4] == 0 && be->noisy[5] == 0 && be->noisy[7] == 0xFF);
    CHECK(can_base_find(&base, K_POWER) == NULL);

    /* the changed bus: phase B, from a cleared catalog */
    can_catalog_clear(&cat);
    tracking = true;
    ntruth = 0;
    const int64_t since = (int64_t)t * TICK_MS * MS;
    for (unsigned k = 0; k < ticks_cmp; k++, t++) scene_tick(&s, true, t, (int64_t)t * TICK_MS * MS);
    const int64_t now = (int64_t)t * TICK_MS * MS;
    CHECK(ntruth == 3);                                    /* the identity below covers the IDs on both sides */

    can_base_cmp_t c;
    can_base_compare(&base, live(K_ENGINE), now, &c);
    const uint8_t lamp[8] = { 0, 0, 0, 0, LAMP_ON, 0, 0, 0 };
    CHECK(c.flags == CAN_BASE_MOVED && memcmp(c.moved, lamp, sizeof lamp) == 0);   /* Lamp only: the checksum is noisy */
    can_base_compare(&base, live(K_CLIMATE), now, &c);
    CHECK(c.flags == CAN_BASE_RATE);                       /* twice as often; Temp moved only as it does by itself */
    can_base_compare(&base, live(K_DIAG), now, &c);
    CHECK(c.flags == 0u);
    can_base_compare(&base, live(K_POWER), now, &c);
    CHECK(c.flags == (CAN_BASE_NEW | CAN_BASE_MOVED) && c.moved[0] == 0xFF && c.moved[2] == 0xFF && c.moved[3] == 0);
    CHECK(live(K_ODO) == NULL);

    /* the identity: moved = every bit that ever differed from the baseline's data, minus its noisy bits */
    for (unsigned k = 0; k < ntruth; k++) {
        can_base_compare(&base, live(truth[k].key), now, &c);
        const can_base_entry_t *b = can_base_find(&base, truth[k].key);
        for (unsigned i = 0; i < FPGA_BUS_CAN_DATA_MAX; i++)
            CHECK(c.moved[i] == (uint8_t)(truth[k].diff[i] & ~b->noisy[i]));
    }

    uint16_t idx[4];
    const can_base_src_t src = can_base_src_catalog(&cat);
    CHECK(can_base_gone(&base, &src, since, now, idx, 4) == 1 && base.e[idx[0]].key == K_ODO);
    /* just after the comparison began nothing is gone for not having come yet */
    CHECK(can_base_gone(&base, &src, now - 50 * MS, now, idx, 4) == 0);
    can_base_sum_t sum;
    can_base_summary(&base, &src, since, now, &sum);
    CHECK(sum.new_ids == 1 && sum.gone == 1 && sum.rate == 1 && sum.dlc == 0 && sum.moved == 1);
}

/* Small baselines for the edges: each ID's frames at a period, from a start, with given data. */
static void run(uint32_t key, const uint8_t *d, uint8_t n, int64_t t0, int64_t period, unsigned count)
{
    for (unsigned i = 0; i < count; i++) feed(key, d, n, t0 + (int64_t)i * period);
}

static void rates(void)
{
    const uint8_t d[2] = { 1, 2 };
    tracking = false;
    can_catalog_clear(&cat);
    run(0x10u, d, 2, 0, 10 * MS, 50);                      /* 10 ms each */
    run(0x11u, d, 2, 1, 10 * MS, 50);
    run(0x12u, d, 2, 2, 10 * MS, 50);
    run(0x13u, d, 2, 3, 10 * MS, 50);
    run(0x14u, d, 2, 4, 10 * MS, 3);                       /* two periods: too few for a rate */
    run(0x15u, d, 2, 5, 10 * MS, 50);
    can_base_learn(&base, &cat);
    can_catalog_clear(&cat);
    const int64_t t0 = 1000 * MS;
    run(0x10u, d, 2, t0, 25 * MS, 20);                     /* slower: rate down */
    run(0x11u, d, 2, t0, 13 * MS, 20);                     /* 3 of 13: within the fraction */
    run(0x12u, d, 2, t0, 15 * MS, 20);                     /* 5 of 15: past it */
    for (unsigned i = 0; i < 20; i++) feed(0x13u, d, 2, t0 + (int64_t)i * 10 * MS + (i & 1u ? MS : -MS));   /* jitter */
    run(0x14u, d, 2, t0, 30 * MS, 10);
    run(0x15u, d, 2, t0, 5 * MS, 40);                      /* twice as often */
    const int64_t now = t0 + 20 * 10 * MS;
    can_base_cmp_t c;
    can_base_compare(&base, live(0x10u), now, &c); CHECK(c.flags & CAN_BASE_RATE);
    can_base_compare(&base, live(0x11u), now, &c); CHECK(!(c.flags & CAN_BASE_RATE));
    can_base_compare(&base, live(0x12u), now, &c); CHECK(c.flags & CAN_BASE_RATE);
    can_base_compare(&base, live(0x13u), now, &c); CHECK(c.flags == 0u);
    can_base_compare(&base, live(0x14u), now, &c); CHECK(!(c.flags & CAN_BASE_RATE));
    can_base_compare(&base, live(0x15u), now, &c); CHECK(c.flags == CAN_BASE_RATE);
}

/* A rate change while comparing, as the live bus does it: the flag follows the bus within a few of its frames, from
 * any point in a long compare, and clears when the bus is back (the recent period, not the mean since comparing). */
#define RM_PERIOD_MS    20                  /* the ID's rate, learned */
#define RM_FAST_MS      10                  /* twice as often */
#define RM_LEARN_MS     30000
#define RM_BEFORE_MS    30000               /* compared at the learned rate first */
#define RM_FAST_LONG_MS 60000
#define RM_AFTER_MS     60000
#define RM_SHORT_AT_MS  60000               /* a short change after a long compare */
#define RM_SHORT_MS     5000
#define RM_FRAMES_MAX   8u                  /* the recent period crosses 30 % after 7 frames of a doubled rate */

/* Frames at period_ms for span_ms from *t, compared after each: the frame index (from 1) at which RATE first was
 * want, 0 if never; *wrong counts the frames after that at which it was not want. */
static unsigned rate_run(int64_t *t, int64_t period_ms, int64_t span_ms, bool want, unsigned *wrong)
{
    const uint8_t d[2] = { 1, 2 };
    unsigned at = 0, i = 0;
    for (const int64_t end = *t + span_ms * MS; *t < end; *t += period_ms * MS) {
        feed(0x200u, d, 2, *t);
        i++;
        can_base_cmp_t c;
        can_base_compare(&base, live(0x200u), *t, &c);
        const bool on = (c.flags & CAN_BASE_RATE) != 0u;
        if (on == want && at == 0u) at = i;
        else if (at != 0u && on != want) (*wrong)++;
    }
    return at;
}

static void rate_mid_compare(void)
{
    tracking = false;
    can_catalog_clear(&cat);
    int64_t t = 0;
    unsigned wrong = 0;
    rate_run(&t, RM_PERIOD_MS, RM_LEARN_MS, false, &wrong);
    can_base_learn(&base, &cat);
    /* the rate doubles 30 s into the compare, for 60 s, then comes back */
    can_catalog_clear(&cat);
    rate_run(&t, RM_PERIOD_MS, RM_BEFORE_MS, false, &wrong);
    const unsigned on = rate_run(&t, RM_FAST_MS, RM_FAST_LONG_MS, true, &wrong);
    CHECK(on >= 1u && on <= RM_FRAMES_MAX);
    const unsigned off = rate_run(&t, RM_PERIOD_MS, RM_AFTER_MS, false, &wrong);
    CHECK(off >= 1u && off <= RM_FRAMES_MAX);
    CHECK(wrong == 0u);                                    /* steady in between: no flicker */
    /* 5 s at the doubled rate after 60 s of comparing */
    can_catalog_clear(&cat);
    rate_run(&t, RM_PERIOD_MS, RM_SHORT_AT_MS, false, &wrong);
    const unsigned short_on = rate_run(&t, RM_FAST_MS, RM_SHORT_MS, true, &wrong);
    CHECK(short_on >= 1u && short_on <= RM_FRAMES_MAX);
    CHECK(wrong == 0u);
}

/* IDs sent in bursts (frames 1 ms apart, then a 1 s pause), the same pattern learned and compared: the recent period
 * swings between the in-burst gap and the pause, inside the band the baseline learned, so no rate change is seen. */
#define BURST_GAP_MS    1
#define BURST_PAUSE_MS  1000
#define BURSTS          30u
static void bursts(void)
{
    static const uint8_t sizes[] = { 3, 5, 8, 10 };
    const uint8_t d[2] = { 1, 2 };
    tracking = false;
    for (unsigned k = 0; k < sizeof sizes; k++) {
        int64_t t = 0;
        unsigned flagged = 0;
        can_catalog_clear(&cat);
        for (unsigned pass = 0; pass < 2u; pass++) {
            if (pass == 1u) { can_base_learn(&base, &cat); can_catalog_clear(&cat); }
            for (unsigned b = 0; b < BURSTS; b++)
                for (unsigned i = 0; i < sizes[k]; i++) {
                    feed(0x220u, d, 2, t);
                    t += (i + 1u == sizes[k] ? BURST_PAUSE_MS : BURST_GAP_MS) * MS;
                    can_base_cmp_t c;
                    can_base_compare(&base, live(0x220u), t, &c);
                    if (pass == 1u && (c.flags & CAN_BASE_RATE)) flagged++;
                }
        }
        CHECK(flagged == 0u);
    }
}

static void stopping(void)
{
    const uint8_t d[1] = { 7 };
    tracking = false;
    can_catalog_clear(&cat);
    run(0x20u, d, 1, 0, 10 * MS, 100);                     /* 10 ms: stopped after the floor, 100 ms */
    run(0x21u, d, 1, 0, 100 * MS, 10);                     /* 100 ms: after 5 periods, 500 ms */
    feed(0x22u, d, 1, 500 * MS);                           /* once in the learn (~1 s): no period, the learn's length */
    can_base_learn(&base, &cat);
    CHECK(can_base_find(&base, 0x22u)->periods == 0 && base.h.span == 990 * MS);
    can_catalog_clear(&cat);
    const int64_t t0 = 5000 * MS;
    run(0x20u, d, 1, t0, 10 * MS, 10);
    run(0x21u, d, 1, t0, 100 * MS, 2);
    feed(0x22u, d, 1, t0);
    const int64_t last20 = t0 + 90 * MS, last21 = t0 + 100 * MS;
    can_base_cmp_t c;
    can_base_compare(&base, live(0x20u), last20 + 90 * MS, &c);   CHECK(!(c.flags & CAN_BASE_STOPPED));
    can_base_compare(&base, live(0x20u), last20 + 110 * MS, &c);  CHECK(c.flags & CAN_BASE_STOPPED);
    can_base_compare(&base, live(0x21u), last21 + 450 * MS, &c);  CHECK(!(c.flags & CAN_BASE_STOPPED));
    can_base_compare(&base, live(0x21u), last21 + 550 * MS, &c);  CHECK(c.flags & CAN_BASE_STOPPED);
    can_base_compare(&base, live(0x22u), t0 + 4000 * MS, &c);     CHECK(!(c.flags & CAN_BASE_STOPPED));
    can_base_compare(&base, live(0x22u), t0 + 5000 * MS, &c);     CHECK(c.flags & CAN_BASE_STOPPED);
    /* stopped ones are gone too */
    const can_base_src_t src = can_base_src_catalog(&cat);
    uint16_t idx[4];
    CHECK(can_base_gone(&base, &src, t0, last20 + 110 * MS, idx, 4) == 1 && base.e[idx[0]].key == 0x20u);
    CHECK(can_base_gone(&base, &src, t0, t0 + 5000 * MS, idx, 1) == 3);    /* all three, one index written */
}

/* Counts held at their maximum: still at least every minimum, so the rate rule still works. */
#define MANY  (CAN_BASE_COUNT_MAX + 1000u)
static void held_counts(void)
{
    const uint8_t d[1] = { 0 };
    tracking = false;
    can_catalog_clear(&cat);
    run(0x40u, d, 1, 0, MS, MANY);
    can_base_learn(&base, &cat);
    CHECK(base.e[0].frames == CAN_BASE_COUNT_MAX && base.e[0].periods == CAN_BASE_COUNT_MAX && base.e[0].period == MS);
    can_catalog_clear(&cat);
    const int64_t t0 = (int64_t)MANY * MS;
    run(0x40u, d, 1, t0, MS, 10);
    can_base_cmp_t c;
    can_base_compare(&base, live(0x40u), t0 + 10 * MS, &c);   CHECK(c.flags == 0u);
    can_catalog_clear(&cat);
    run(0x40u, d, 1, t0, 2 * MS, 10);
    can_base_compare(&base, live(0x40u), t0 + 20 * MS, &c);   CHECK(c.flags == CAN_BASE_RATE);
}

static void lengths_and_confidence(void)
{
    const uint8_t d2[2] = { 0xA0, 0x0B }, d3[3] = { 0xA0, 0x0B, 0 };
    tracking = false;
    can_catalog_clear(&cat);
    run(0x30u, d2, 2, 0, 10 * MS, 10);
    run(0x31u, d2, 2, 1, 10 * MS, 10);
    run(0x32u, d2, 2, 2, 10 * MS, 2);                      /* two frames: its noisy bits are not known */
    for (unsigned i = 0; i < 10; i++) feed(0x33u, d3, i & 1u ? 3 : 2, 3 + (int64_t)i * 10 * MS);  /* varies itself */
    can_base_learn(&base, &cat);
    CHECK(can_base_find(&base, 0x33u)->dlc_varied);
    can_catalog_clear(&cat);
    run(0x30u, d3, 3, 200 * MS, 10 * MS, 10);              /* another length */
    feed(0x31u, d2, 2, 200 * MS);
    feed(0x31u, d3, 3, 210 * MS);                          /* varying now, not then */
    feed(0x31u, d2, 2, 220 * MS);
    run(0x32u, d2, 2, 200 * MS, 10 * MS, 10);
    run(0x33u, d3, 3, 200 * MS, 10 * MS, 10);
    can_base_cmp_t c;
    can_base_compare(&base, live(0x30u), 300 * MS, &c);    CHECK(c.flags == CAN_BASE_DLC);
    can_base_compare(&base, live(0x31u), 230 * MS, &c);    CHECK(c.flags == CAN_BASE_DLC);
    can_base_compare(&base, live(0x32u), 300 * MS, &c);    CHECK(c.flags == CAN_BASE_LOW_CONF);
    can_base_compare(&base, live(0x33u), 300 * MS, &c);    CHECK(c.flags == 0u);   /* its length is no news */
}


/* The blob through the streaming calls: whole, then again in odd pieces (both must give the same bytes). */
static uint32_t save(const can_base_t *b, uint8_t *buf)
{
    const uint32_t len = can_base_blob_len(b);
    can_base_blob_read(b, 0, buf, len);
    static uint8_t again[CAN_BASE_BLOB_MAX];
    for (uint32_t off = 0, k = 1; off < len; off += k, k = k % 61u + 7u)
        can_base_blob_read(b, off, again + off, off + k > len ? len - off : k);
    CHECK(memcmp(buf, again, len) == 0);
    return len;
}

typedef struct { const uint8_t *buf; uint32_t len; } mem_t;
static bool mem_read(void *ctx, uint32_t off, void *out, uint32_t n)
{
    const mem_t *m = ctx;
    if (off > m->len || n > m->len - off) return false;
    memcpy(out, m->buf + off, n);
    return true;
}
static bool load(const uint8_t *buf, uint32_t len, can_base_t *b)
{
    mem_t m = { buf, len };
    return can_base_load(mem_read, &m, len, b);
}

static void blob(void)
{
    static uint8_t buf[CAN_BASE_BLOB_MAX + 1];
    const uint8_t d[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    tracking = false;
    can_catalog_clear(&cat);
    run(0x7FFu, d, 8, 0, 10 * MS, 5);
    run(CAN_KEY_IDE | 0x1FFFFFFFu, d, 3, 1, 7 * MS, 4);
    feed(0x5u, d, 0, 2);
    can_base_learn(&base, &cat);
    base.e[0].noisy[3] = 0x5A; base.e[0].dlc_varied = true; base.e[0].frames = CAN_BASE_COUNT_MAX;
    const uint32_t len = save(&base, buf);
    CHECK(len == CAN_BASE_BLOB_HEAD + 3u * CAN_BASE_BLOB_ENTRY);
    CHECK(buf[0] == 'O' && buf[1] == 'B' && buf[2] == 'L' && buf[3] == '1');
    memset(&base2, 0xAA, sizeof base2);
    CHECK(load(buf, len, &base2));
    CHECK(base2.h.n == base.h.n && base2.h.span == base.h.span);
    for (uint32_t i = 0; i < base.h.n; i++) {
        const can_base_entry_t *a = &base.e[i], *b = &base2.e[i];
        CHECK(a->key == b->key && a->period == b->period && a->period_min == b->period_min && a->period_max == b->period_max && a->frames == b->frames
              && a->periods == b->periods && a->dlc == b->dlc && a->ndata == b->ndata && a->dlc_varied == b->dlc_varied
              && a->has_data == b->has_data && memcmp(a->data, b->data, 8) == 0 && memcmp(a->noisy, b->noisy, 8) == 0);
    }

    /* refused: short, long, another magic or version, a count past the catalog, bytes no entry can hold; a refused
     * blob leaves the baseline as it was */
    CHECK(!load(buf, len - 1u, &base2) && !load(buf, len + 1u, &base2));
    CHECK(!load(buf, CAN_BASE_BLOB_HEAD - 1u, &base2));
    const uint8_t *e0 = buf + CAN_BASE_BLOB_HEAD;
    const unsigned at[] = { 0, 4, 6, (unsigned)(e0 - buf) + 21u, (unsigned)(e0 - buf) + 22u, (unsigned)(e0 - buf) + 1u,
                            (unsigned)(e0 - buf) + 20u };
    const uint8_t to[] = { 'X', 1, 4, 9, 0x04, 0x08, 0x10 };   /* magic, version 1, count, ndata 9, a flag, key 0x8FF,
                                                                * DLC 16 */
    for (unsigned k = 0; k < sizeof at / sizeof at[0]; k++) {
        const uint8_t was = buf[at[k]];
        buf[at[k]] = to[k];
        CHECK(!load(buf, len, &base2));
        buf[at[k]] = was;
    }
    CHECK(base2.h.n == 3 && base2.e[0].noisy[3] == 0x5A);
    buf[6] = (uint8_t)(CAN_CATALOG_IDS + 1u); buf[7] = (uint8_t)((CAN_CATALOG_IDS + 1u) >> 8);
    CHECK(!load(buf, CAN_BASE_BLOB_HEAD + (CAN_CATALOG_IDS + 1u) * CAN_BASE_BLOB_ENTRY, &base2));

    can_catalog_clear(&cat);                                /* an empty baseline */
    can_base_learn(&base, &cat);
    CHECK(save(&base, buf) == CAN_BASE_BLOB_HEAD && load(buf, CAN_BASE_BLOB_HEAD, &base2)
          && base2.h.n == 0 && base2.h.span == 0);
}

int main(void)
{
    scene(0, LEARN_MS);
    scene(MID_CYCLE_MS, MIN_LEARN_MS);                     /* the shortest learn that gives the known answer */
    rates();
    held_counts();
    rate_mid_compare();
    bursts();
    stopping();
    lengths_and_confidence();
    blob();
    printf("baseline: %u bytes of RAM (at most %u), a blob of %u bytes at most\n",
           (unsigned)sizeof(can_base_t), (unsigned)CAN_BASE_RAM_MAX, (unsigned)CAN_BASE_BLOB_MAX);
    printf("test_can_baseline: %u checks, %u failed\n", checks, fails);
    return fails ? 1 : 0;
}
