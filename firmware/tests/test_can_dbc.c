/* The CAN database on the unit (dsp/can_dbc.c), against what cantools decodes from tests/fixtures/can_dbc_test.dbc
 * (tests/fixtures/can_dbc_fixture.h, made by scripts/gen_can_dbc_fixture.py).
 * make test-can-dbc */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "can_dbc.h"
#include "can_catalog.h"

typedef struct { uint32_t key; const char *name; uint32_t n_sigs, dlc, first; } fx_msg_t;
typedef struct { const char *name, *unit; uint8_t mask[CAN_DBC_DATA_MAX]; } fx_sig_t;
typedef struct { uint32_t key; uint32_t ndata; uint8_t data[CAN_DBC_DATA_MAX]; uint32_t first; } fx_frame_t;
typedef struct { bool inside, active; uint64_t raw; const char *text; } fx_case_t;
#include "fixtures/can_dbc_fixture.h"

#define N(a) (sizeof (a) / sizeof (a)[0])

static unsigned checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

/* The table in memory, read as the flash store would be: counting reads and the largest. */
typedef struct { const uint8_t *b; uint32_t len, reads, largest; bool fail; } mem_t;

static bool mem_read(void *ctx, uint32_t off, void *buf, uint32_t len)
{
    mem_t *m = ctx;
    if (m->fail || (uint64_t)off + len > m->len) return false;
    memcpy(buf, m->b + off, len);
    m->reads++;
    if (len > m->largest) m->largest = len;
    return true;
}

static mem_t mem;
static can_dbc_t db;

static void open_ok(void)
{
    const char *why = "unset";
    mem = (mem_t){ FX_TABLE, sizeof FX_TABLE, 0, 0, false };
    CHECK(can_dbc_open(&db, mem_read, &mem, sizeof FX_TABLE, &why) && why == NULL);
    CHECK(db.n_msgs == N(FX_MSGS) && db.n_sigs == N(FX_SIGS));
}

static void messages(void)
{
    char s[CAN_DBC_NAME_MAX + 1u];
    for (uint32_t i = 0; i < N(FX_MSGS); i++) {
        const fx_msg_t *x = &FX_MSGS[i];
        can_dbc_msg_t m, f;
        CHECK(can_dbc_msg(&db, i, &m));
        CHECK(m.key == x->key && m.n_sigs == x->n_sigs && m.dlc == x->dlc);
        CHECK(can_dbc_str(&db, m.name, s, sizeof s) && strcmp(s, x->name) == 0);
        CHECK(can_dbc_find(&db, x->key, &f) && f.key == x->key && f.first_sig == m.first_sig);
        for (uint32_t k = 0; k < m.n_sigs; k++) {
            const fx_sig_t *y = &FX_SIGS[x->first + k];
            can_dbc_sig_t g;
            uint8_t mask[CAN_DBC_DATA_MAX];
            CHECK(can_dbc_sig(&db, &m, k, &g));
            CHECK(can_dbc_str(&db, g.name, s, sizeof s) && strcmp(s, y->name) == 0);
            CHECK(can_dbc_str(&db, g.unit, s, sizeof s) && strcmp(s, y->unit) == 0);
            CHECK(can_dbc_mask(&g, mask) && memcmp(mask, y->mask, sizeof mask) == 0);
            if (memcmp(mask, y->mask, sizeof mask) != 0) printf("  mask of %s\n", y->name);
        }
        can_dbc_sig_t g;
        CHECK(!can_dbc_sig(&db, &m, m.n_sigs, &g));                  /* past the message's signals */
    }
    can_dbc_msg_t m;
    CHECK(!can_dbc_msg(&db, N(FX_MSGS), &m));
    for (uint32_t i = 0; i < N(FX_ABSENT); i++) CHECK(!can_dbc_find(&db, FX_ABSENT[i], &m));
    /* a name over CAN_DBC_NAME_MAX was cut by the compiler; a smaller buffer cuts the copy */
    CHECK(can_dbc_msg(&db, 0, &m) && can_dbc_str(&db, m.name, s, 4) && strlen(s) == 3);
    CHECK(!can_dbc_str(&db, db.len_strs, s, sizeof s));
}

static void frames(void)
{
    unsigned cases = 0, texts = 0;
    for (uint32_t i = 0; i < N(FX_FRAMES); i++) {
        const fx_frame_t *fr = &FX_FRAMES[i];
        can_dbc_msg_t m;
        CHECK(can_dbc_find(&db, fr->key, &m));
        for (uint32_t k = 0; k < m.n_sigs; k++) {
            const fx_case_t *c = &FX_CASES[fr->first + k];
            can_dbc_sig_t g;
            uint64_t raw = 0;
            char text[CAN_DBC_TEXT_MAX];
            cases++;
            CHECK(can_dbc_sig(&db, &m, k, &g));
            const bool inside = can_dbc_raw(&g, fr->data, fr->ndata, &raw);
            const bool active = can_dbc_active(&db, &m, &g, fr->data, fr->ndata);
            CHECK(inside == c->inside);
            CHECK(active == c->active);
            if (inside != c->inside || active != c->active) printf("  frame %u signal %u\n", (unsigned)i, (unsigned)k);
            if (!c->text) continue;
            texts++;
            CHECK(raw == c->raw);
            CHECK(can_dbc_value_text(&db, &g, raw, text, sizeof text));
            CHECK(strcmp(text, c->text) == 0);
            if (raw != c->raw || strcmp(text, c->text) != 0)
                printf("  frame %u signal %u: raw %016llx text '%s', cantools %016llx '%s'\n", (unsigned)i, (unsigned)k,
                       (unsigned long long)raw, text, (unsigned long long)c->raw, c->text);
            CHECK(!can_dbc_value_text(&db, &g, raw, text, (uint32_t)strlen(c->text)));   /* one byte short */
        }
    }
    CHECK(cases > 0u && texts > 0u);
    printf("  %u frames, %u signal cases, %u texts\n", (unsigned)N(FX_FRAMES), cases, texts);
}

/* Reads stay small: the header once, then a record (or a string) per call. */
static void reads(void)
{
    CHECK(mem.largest <= CAN_DBC_TEXT_MAX);
    open_ok();
    CHECK(mem.reads == 1u && mem.largest == CAN_DBC_HDR_SIZE);
    can_dbc_msg_t m;
    mem.reads = 0;
    CHECK(can_dbc_find(&db, FX_MSGS[N(FX_MSGS) - 1u].key, &m));
    unsigned log2 = 0;
    for (uint32_t n = N(FX_MSGS); n; n >>= 1) log2++;
    CHECK(mem.reads <= log2);
}

/* A table that does not hold together is refused, with a reason; a record that does not is not read. */
static void broken(void)
{
    static uint8_t t[sizeof FX_TABLE];
    const char *why;
    mem_t bm = { t, sizeof t, 0, 0, false };
    can_dbc_t b;

    memcpy(t, FX_TABLE, sizeof t);
    t[0] ^= 1u;
    CHECK(!can_dbc_open(&b, mem_read, &bm, sizeof t, &why) && why != NULL);
    memcpy(t, FX_TABLE, sizeof t);
    t[4] = 2u;                                                          /* version */
    CHECK(!can_dbc_open(&b, mem_read, &bm, sizeof t, &why) && why != NULL);
    memcpy(t, FX_TABLE, sizeof t);
    CHECK(!can_dbc_open(&b, mem_read, &bm, CAN_DBC_HDR_SIZE - 1u, &why) && why != NULL);
    CHECK(!can_dbc_open(&b, mem_read, &bm, sizeof t - 1u, &why) && why != NULL);   /* the strings cut */
    t[6] = 0xFFu; t[7] = 0xFFu;                                         /* n_msgs past the table */
    CHECK(!can_dbc_open(&b, mem_read, &bm, sizeof t, &why) && why != NULL);
    memcpy(t, FX_TABLE, sizeof t);
    for (unsigned k = 8; k < 12; k++) t[k] = 0xFFu;                     /* n_sigs: n * size wraps 32 bits */
    CHECK(!can_dbc_open(&b, mem_read, &bm, sizeof t, &why) && why != NULL);
    bm.fail = true;
    CHECK(!can_dbc_open(&b, mem_read, &bm, sizeof FX_TABLE, &why) && why != NULL);
    bm.fail = false;

    /* records: a message whose signals run past the table's, a signal of length 0, a string outside */
    memcpy(t, FX_TABLE, sizeof t);
    CHECK(can_dbc_open(&b, mem_read, &bm, sizeof t, &why));
    can_dbc_msg_t m;
    can_dbc_sig_t g;
    CHECK(can_dbc_msg(&b, 0, &m));
    const uint32_t msg0 = b.off_msgs, sig0 = b.off_sigs + (uint32_t)m.first_sig * CAN_DBC_SIG_SIZE;
    t[msg0 + 10] = 0xFFu;                                               /* n_sigs */
    CHECK(!can_dbc_msg(&b, 0, &m));
    memcpy(t, FX_TABLE, sizeof t);
    CHECK(can_dbc_msg(&b, 0, &m));
    t[sig0 + 18] = 0u;                                                  /* len */
    CHECK(!can_dbc_sig(&b, &m, 0, &g));
    memcpy(t, FX_TABLE, sizeof t);
    t[sig0 + 3] = 0x7Fu;                                                /* name: far outside the strings */
    CHECK(!can_dbc_sig(&b, &m, 0, &g));

    /* a signal past the frame's 8 bytes has no mask and no raw value */
    g = (can_dbc_sig_t){ .start = 60, .len = 8 };
    uint8_t mask[CAN_DBC_DATA_MAX], data[CAN_DBC_DATA_MAX] = { 0 };
    uint64_t raw;
    CHECK(!can_dbc_mask(&g, mask) && !can_dbc_raw(&g, data, sizeof data, &raw));
    g = (can_dbc_sig_t){ .start = 7, .len = 64, .flags = CAN_DBC_SIG_BIG_ENDIAN };
    CHECK(can_dbc_mask(&g, mask) && mask[0] == 0xFFu && mask[7] == 0xFFu);
    g.start = 6;                                                        /* one bit later: its last bit past byte 7 */
    CHECK(!can_dbc_mask(&g, mask));
}

/* The longest numbers fit CAN_DBC_TEXT_MAX: the double path rounding up to CAN_DBC_PRINT_MAX reads "big", the
 * largest value below it (in either path) is CAN_DBC_PRINT_DIGITS digits. */
static void limits(void)
{
    char s[CAN_DBC_TEXT_MAX + 8u];
    snprintf(s, sizeof s, "%lld", CAN_DBC_PRINT_MAX - 1);
    CHECK(strlen(s) == CAN_DBC_PRINT_DIGITS);
    can_dbc_msg_t m;
    can_dbc_sig_t g;
    CHECK(can_dbc_find(&db, FX_MSGS[0].key, &m) && can_dbc_sig(&db, &m, 0, &g));
    /* a step of 2^-16 (finer than CAN_DBC_DECIMALS_MAX: the double path), signed 64 bits */
    g.factor = 1.0f / 65536.0f;
    g.offset = 0.0f;
    g.len = 64;
    g.flags = CAN_DBC_SIG_SIGNED;
    g.val_n = 0;
    const int64_t edge = -(65536LL * CAN_DBC_PRINT_MAX - 1);            /* -999999999.99998: rounds to -10^9 */
    CHECK(can_dbc_value_text(&db, &g, (uint64_t)edge, s, sizeof s) && strncmp(s, "big", 3) == 0);
    const int64_t below = -(65536LL * CAN_DBC_PRINT_MAX - 65536LL / 2);  /* -999999999.5 */
    CHECK(can_dbc_value_text(&db, &g, (uint64_t)below, s, sizeof s) && strncmp(s, "-999999999.5000", 15) == 0);
    CHECK(strlen(s) < CAN_DBC_TEXT_MAX);
    /* the integer path at the same edge: factor 1, 64 bits */
    g.factor = 1.0f;
    CHECK(can_dbc_value_text(&db, &g, (uint64_t)(CAN_DBC_PRINT_MAX - 1), s, sizeof s) && strncmp(s, "999999999", 9) == 0);
    CHECK(can_dbc_value_text(&db, &g, (uint64_t)CAN_DBC_PRINT_MAX, s, sizeof s) && strncmp(s, "big", 3) == 0);
    CHECK(can_dbc_value_text(&db, &g, (uint64_t)-CAN_DBC_PRINT_MAX, s, sizeof s) && strncmp(s, "big", 3) == 0);
}

/* The formatter on its own: a decimal step the float still holds is never taken as whole, and every conversion
 * stays in range (a step rescaled past int64, a NaN or infinite factor, int64's ends: the double path or "big"). */
static void formatter(void)
{
    static const struct { float factor, offset; uint8_t len, flags; uint64_t raw; const char *want; } C[] = {
        { 1.0f, 600000.5f, 16, 0, 0, "600000.5" },
        { 1.0f, 200000.1f, 16, 0, 0, "200000.1" },
        { 600000.5f, 0.0f, 16, 0, 1, "600000.5" },
        { 12345.67891f, 0.0f, 16, 0, 1, "12345.679" },      /* the float holds 7 digits: 12345.679 reads back */
        { 0.5f, 0.0f, 16, 0, 3, "1.5" },
        { 1e15f, 0.0001f, 16, 0, 0, "0.0001" },             /* the factor at 4 decimals leaves int64 */
        { -1e15f, 0.0001f, 16, 0, 0, "0.0001" },
        { 1e15f, 0.0001f, 16, 0, 1, "big" },
        { 1e16f, 0.0f, 16, 0, 0, "0.0000" },                /* past 2^53: no step to tell, the double path */
        { NAN, 0.0f, 16, 0, 1, "nan" },
        { 1.0f, NAN, 16, 0, 1, "nan" },
        { INFINITY, 0.0f, 16, 0, 1, "big" },
        { -INFINITY, 0.0f, 16, 0, 1, "big" },
        { 1.0f, 0.0f, 64, CAN_DBC_SIG_SIGNED, (uint64_t)INT64_MIN, "big" },
        { -1.0f, 0.0f, 64, CAN_DBC_SIG_SIGNED, (uint64_t)INT64_MIN, "big" },
        { 1.0f, -1.0f, 64, CAN_DBC_SIG_SIGNED, (uint64_t)INT64_MIN, "big" },
        { 1.0f, 0.0f, 64, 0, UINT64_MAX, "big" },
        { 0.1f, 0.0f, 64, 0, UINT64_MAX, "big" },
        { 1.0f / 65536.0f, 0.0f, 64, CAN_DBC_SIG_SIGNED, (uint64_t)INT64_MIN, "big" },
    };
    for (unsigned i = 0; i < N(C); i++) {
        const can_dbc_sig_t g = { .factor = C[i].factor, .offset = C[i].offset, .len = C[i].len, .flags = C[i].flags };
        char s[CAN_DBC_TEXT_MAX];
        CHECK(can_dbc_value_text(&db, &g, C[i].raw, s, sizeof s) && strcmp(s, C[i].want) == 0);
        if (strcmp(s, C[i].want) != 0) printf("  case %u: '%s', want '%s'\n", i, s, C[i].want);
    }
}

int main(void)
{
    open_ok();
    messages();
    frames();
    limits();
    formatter();
    reads();
    broken();
    printf("test_can_dbc: %u checks, %u failed\n", checks, fails);
    return fails ? 1 : 0;
}
