/*
 * Host tests for the bus data store, src/util/busdata_store.c over the blob
 * store engine (src/util/blob_store.c): its layout against the region, its
 * header bytes, kind names, every status string, the claim (no write without
 * it, reads without it), a chunked upload round trip, a save from RAM, a blob
 * of the whole span and one over it, CRC refusal (the older blob still found),
 * where AUTO writes go (two of a kind, never over a kind's last good blob) and
 * clear. Real region layer over a NOR model; a write must not change one byte
 * outside its entry. The payloads here are synthetic bytes.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "flash_regions.h"
#include "busdata_store.h"
#include "cal_backup_core.h"

static int tests_run, tests_failed, current_failed;

#define CHECK(cond, ...) do {                                   \
    if (!(cond)) {                                              \
        printf("  FAIL (line %d): ", __LINE__);                 \
        printf(__VA_ARGS__);                                    \
        printf("\n");                                           \
        current_failed++;                                       \
    }                                                           \
} while (0)

static void run(const char *name, void (*fn)(void))
{
    current_failed = 0;
    tests_run++;
    fn();
    if (current_failed) { tests_failed++; printf("FAIL  %s\n", name); }
    else printf("ok    %s\n", name);
}

/* ── NOR model ────────────────────────────────────────────────────────── */

#define MODEL_SIZE FLASH_REGION_CHIP_SIZE
static uint8_t *mem;
static uint32_t n_erases, n_programs;
static bool drop_programs;

static int m_read(void *ctx, uint32_t a, void *b, uint32_t n)
{
    (void)ctx;
    if (a >= MODEL_SIZE || n > MODEL_SIZE - a) { printf("MODEL: bad read\n"); exit(3); }
    memcpy(b, mem + a, n);
    return 0;
}
static int m_erase(void *ctx, uint32_t a)
{
    (void)ctx;
    if (a % FLASH_REGION_SECTOR_SIZE || a >= MODEL_SIZE) { printf("MODEL: bad erase\n"); exit(3); }
    n_erases++;
    memset(mem + a, 0xFF, FLASH_REGION_SECTOR_SIZE);
    return 0;
}
static int m_program(void *ctx, uint32_t a, const void *d, uint32_t n)
{
    (void)ctx;
    if (a >= MODEL_SIZE || n > MODEL_SIZE - a || n > FLASH_REGION_PAGE_SIZE ||
        a / FLASH_REGION_PAGE_SIZE != (a + n - 1) / FLASH_REGION_PAGE_SIZE) {
        printf("MODEL: bad program 0x%X+%u\n", a, n); exit(3);
    }
    n_programs++;
    if (drop_programs) return 0;
    const uint8_t *s = d;
    for (uint32_t i = 0; i < n; i++) mem[a + i] &= s[i];
    return 0;
}
static const flash_region_backend_t backend = { m_read, m_erase, m_program, NULL };

static uint32_t region_start(void) { return flash_region_table[BUSDATA_REGION].start; }
static uint32_t entry_addr(uint8_t e) { return region_start() + (uint32_t)e * BUSDATA_ENTRY_SPAN; }

/* Every byte outside the store gets irreplaceable-looking content, so a stray
 * erase or program anywhere shows up as a changed byte. The store itself is
 * blank (claimed = true) or left with that content too (stock's leftovers). */
static void fresh_with(bool blank_store, bool claimed)
{
    if (!mem) mem = malloc(MODEL_SIZE);
    if (!mem) { printf("FATAL alloc\n"); exit(2); }
    memset(mem, 0xFF, MODEL_SIZE);
    for (uint32_t i = 0; i < FLASH_REGION_COUNT; i++) {
        const flash_region_t *r = &flash_region_table[i];
        if (i == BUSDATA_REGION && blank_store) continue;
        for (uint32_t k = 0; k < r->length; k++) mem[r->start + k] = (uint8_t)(0xA5u ^ (k * 7u) ^ i);
    }
    n_erases = n_programs = 0;
    drop_programs = false;
    if (flash_regions_init(&backend) != FLASH_REGION_OK) { printf("FATAL init\n"); exit(2); }
    flash_regions_set_claimed(claimed);
}
static void fresh(void) { fresh_with(true, true); }

static uint8_t *snap(void)
{
    uint8_t *s = malloc(MODEL_SIZE);
    if (!s) { printf("FATAL alloc\n"); exit(2); }
    memcpy(s, mem, MODEL_SIZE);
    return s;
}

/* Nothing changed outside entry e's span. */
static bool outside_entry_unchanged(const uint8_t *s, uint8_t e)
{
    const uint32_t a = entry_addr(e);
    return memcmp(s, mem, a) == 0 &&
           memcmp(s + a + BUSDATA_ENTRY_SPAN, mem + a + BUSDATA_ENTRY_SPAN, MODEL_SIZE - a - BUSDATA_ENTRY_SPAN) == 0;
}

/* ── fixtures ─────────────────────────────────────────────────────────── */

#define LEN_DBC   150000u      /* a compiled database of a large car: most of an entry */
#define LEN_BASE  5000u        /* a baseline: not a whole number of pages */
#define LEN_SMALL 1000u        /* the tests that fill the store: small payloads */
#define WHOLE_CAR_DBC (200u * 1024u)   /* the span's origin: a whole car's compiled database fits */
static uint8_t img[BUSDATA_MAX_LEN + 1u];
static void make_img(uint32_t seed)
{
    for (uint32_t i = 0; i < sizeof img; i++) img[i] = (uint8_t)((i * 151u) ^ (i >> 9) ^ seed);
}
static uint32_t ticks;
static void tick(void) { ticks++; }

/* A whole chunked upload of img[0..len) committed; the entry it went to, or -1. */
static int upload(uint8_t entry, busdata_kind_t kind, uint32_t len, uint32_t crc, const char *name)
{
    blob_upload_t up; blob_info_t info;
    if (busdata_put_begin(&up, entry, kind, len, crc, name, tick) != BLOB_OK) return -1;
    for (uint32_t off = 0; off < len; off += 48u) {
        uint32_t n = len - off; if (n > 48u) n = 48u;
        if (busdata_put_data(&up, off, img + off, n) != BLOB_OK) return -1;
    }
    if (busdata_put_end(&up, &info, tick) != BLOB_OK) return -1;
    return info.entry;
}
static int store(uint8_t entry, busdata_kind_t kind, uint32_t len, const char *name)
{
    return upload(entry, kind, len, cal_backup_crc32(img, len), name);
}
/* A save from RAM; the entry it went to, or -1. */
static int save(busdata_kind_t kind, uint32_t len, const char *name)
{
    blob_info_t info;
    return busdata_save(kind, name, blob_src_ram, img, len, tick, &info) == BLOB_OK ? info.entry : -1;
}
static uint32_t count_valid(busdata_kind_t kind)
{
    uint32_t n = 0; blob_info_t info;
    for (uint8_t e = 0; e < BUSDATA_ENTRIES; e++)
        if (busdata_verify(e, &info, NULL) == BLOB_OK && info.tag == (uint8_t)kind) n++;
    return n;
}

/* The store's numbers against the region table in flash_regions.c. */
static void test_layout(void)
{
    fresh();
    const flash_region_t *r = flash_region_get(BUSDATA_REGION);
    CHECK(r != NULL && r->kind == FLASH_REGION_KIND_CLAIMED, "the store is not in a claimed region");
    CHECK(r != NULL && r->length == BUSDATA_REGION_LEN, "BUSDATA_REGION_LEN is not the region's length");
    CHECK(r != NULL && BUSDATA_ENTRIES * BUSDATA_ENTRY_SPAN == r->length, "entries do not fill the region exactly");
    CHECK(BUSDATA_ENTRIES == 16u, "entries: %u", (unsigned)BUSDATA_ENTRIES);
    CHECK(BUSDATA_MAX_LEN >= WHOLE_CAR_DBC, "a whole car's database does not fit");
    CHECK(BUSDATA_KIND_BASE == 1 && BUSDATA_KIND_DBC == 2, "kind values");
}

static void test_header_bytes(void)
{
    fresh(); make_img(1);
    CHECK(save(BUSDATA_KIND_DBC, LEN_SMALL, "car") == 0, "save");
    const uint8_t *h = mem + entry_addr(0);
    CHECK(h[0] == 'O' && h[1] == 'S' && h[2] == 'B' && h[3] == '1' && h[4] == 1u && h[5] == 0u, "magic/version bytes");
    CHECK(h[6] == 0u && h[7] == 0u, "flags not 0 in a store without a boot flag");
    CHECK(h[20] == BUSDATA_KIND_DBC && h[16] == 1u, "kind/seq bytes");
    CHECK(memcmp(h + 24, "car", 4) == 0, "name");
    /* a core store header (magic OSF1) in this region is not bus data */
    mem[entry_addr(0) + 2] = 'F';
    blob_info_t info;
    CHECK(busdata_info(0, &info) == BLOB_OK && info.state == BLOB_DAMAGED, "a foreign magic taken");
}

static void test_kinds(void)
{
    busdata_kind_t k;
    CHECK(busdata_kind_parse("base", &k) && k == BUSDATA_KIND_BASE, "base");
    CHECK(busdata_kind_parse("dbc", &k) && k == BUSDATA_KIND_DBC, "dbc");
    CHECK(busdata_kind_parse("1", &k) && k == BUSDATA_KIND_BASE && busdata_kind_parse("2", &k) && k == BUSDATA_KIND_DBC,
          "numbers");
    CHECK(!busdata_kind_parse("0", &k) && !busdata_kind_parse("3", &k) && !busdata_kind_parse("", &k) &&
          !busdata_kind_parse("dbcx", &k) && !busdata_kind_parse("300", &k) && !busdata_kind_parse(NULL, &k),
          "bad kind accepted");
    CHECK(strcmp(busdata_kind_name(BUSDATA_KIND_BASE), "base") == 0 && strcmp(busdata_kind_name(BUSDATA_KIND_DBC), "dbc") == 0 &&
          busdata_kind_name(3u) == NULL, "names");
    uint32_t known = 0;
    for (uint32_t v = 0; v <= 0xFFu; v++) known += busdata_kind_known((uint8_t)v);
    CHECK(known == 2u, "known: %u", (unsigned)known);
}

static void test_status_strings(void)
{
    for (int i = 0; i < BLOB_STATUS_COUNT; i++) {
        const char *s = busdata_status_str((blob_status_t)i);
        CHECK(s != NULL && s[0] != '\0' && strcmp(s, "unknown") != 0, "status %d has no text", i);
        for (int j = 0; j < i; j++)
            CHECK(strcmp(s, busdata_status_str((blob_status_t)j)) != 0, "statuses %d and %d read alike", i, j);
    }
    CHECK(strstr(busdata_status_str(BLOB_ERR_UNCLAIMED), "busdata") != NULL &&
          strstr(busdata_status_str(BLOB_ERR_UNCLAIMED), "flash claim install") != NULL, "unclaimed says which and how");
    CHECK(strcmp(busdata_status_str(BLOB_STATUS_COUNT), "unknown") == 0, "out of range");
}

static void test_not_ready(void)
{
    flash_regions_init(NULL);   /* fails: the layer is not ready */
    blob_info_t info; blob_upload_t up; uint8_t b[4];
    CHECK(busdata_info(0, &info) == BLOB_ERR_NOT_READY, "info");
    CHECK(busdata_verify(0, &info, NULL) == BLOB_ERR_NOT_READY, "verify");
    CHECK(busdata_find(BUSDATA_KIND_DBC, &info, NULL) == BLOB_ERR_NOT_READY, "find");
    CHECK(busdata_put_begin(&up, 0, BUSDATA_KIND_DBC, 100u, 0u, "x", NULL) == BLOB_ERR_NOT_READY, "begin");
    CHECK(busdata_save(BUSDATA_KIND_BASE, "x", blob_src_ram, img, 100u, NULL, NULL) == BLOB_ERR_NOT_READY, "save");
    CHECK(busdata_read(0, 0, b, 4) == BLOB_ERR_NOT_READY, "read");
    CHECK(busdata_clear(0) == BLOB_ERR_NOT_READY, "clear");
}

/* No claim: every write refused with its own status and nothing written;
 * reads still work, and stock's leftovers there never read as bus data. */
static void test_unclaimed(void)
{
    fresh_with(false, false); make_img(2);
    uint8_t *s = snap(); blob_upload_t up; blob_info_t info;
    const uint32_t erases = n_erases, programs = n_programs;
    CHECK(busdata_put_begin(&up, 0, BUSDATA_KIND_DBC, LEN_SMALL, 0u, "x", tick) == BLOB_ERR_UNCLAIMED, "begin");
    CHECK(busdata_put_begin(&up, BUSDATA_ENTRY_AUTO, BUSDATA_KIND_DBC, LEN_SMALL, 0u, "x", tick) == BLOB_ERR_UNCLAIMED,
          "begin AUTO");
    CHECK(!up.active && busdata_put_data(&up, 0, img, 16) == BLOB_ERR_BAD_ARG, "a session after a refusal");
    CHECK(busdata_save(BUSDATA_KIND_BASE, "x", blob_src_ram, img, LEN_SMALL, tick, &info) == BLOB_ERR_UNCLAIMED, "save");
    CHECK(busdata_clear(0) == BLOB_ERR_UNCLAIMED, "clear");
    CHECK(n_erases == erases && n_programs == programs && memcmp(s, mem, MODEL_SIZE) == 0, "an unclaimed store written");
    for (uint8_t k = 0; k < BUSDATA_ENTRIES; k++)
        CHECK(busdata_info(k, &info) == BLOB_OK && info.state == BLOB_DAMAGED, "leftovers in %u not DAMAGED", (unsigned)k);
    CHECK(busdata_find(BUSDATA_KIND_BASE, &info, tick) == BLOB_ERR_NONE, "bus data found in leftovers");
    free(s);
}

static void test_upload_round_trip(void)
{
    fresh(); make_img(3);
    uint8_t *s = snap(); blob_info_t info;
    CHECK(busdata_info(5, &info) == BLOB_OK && info.state == BLOB_EMPTY, "fresh entry not EMPTY");
    CHECK(busdata_find(BUSDATA_KIND_DBC, &info, tick) == BLOB_ERR_NONE, "find in an empty store");
    const uint32_t crc = cal_backup_crc32(img, LEN_DBC);
    CHECK(upload(5, BUSDATA_KIND_DBC, LEN_DBC, crc, "car-a") == 5, "upload");
    CHECK(busdata_verify(5, &info, tick) == BLOB_OK && info.len == LEN_DBC && info.crc == crc && info.seq == 1u &&
          info.tag == BUSDATA_KIND_DBC && !info.boot && strcmp(info.name, "car-a") == 0, "verify");
    CHECK(busdata_find(BUSDATA_KIND_DBC, &info, tick) == BLOB_OK && info.entry == 5, "find");
    CHECK(busdata_find(BUSDATA_KIND_BASE, &info, tick) == BLOB_ERR_NONE, "a database found as a baseline");
    static uint8_t back[LEN_DBC];
    for (uint32_t off = 0; off < LEN_DBC; off += 1000u) {
        uint32_t n = LEN_DBC - off; if (n > 1000u) n = 1000u;
        CHECK(busdata_read(5, off, back + off, n) == BLOB_OK, "read @%u", off);
    }
    CHECK(memcmp(back, img, LEN_DBC) == 0, "payload read back differs");
    CHECK(outside_entry_unchanged(s, 5), "upload touched bytes outside entry 5");
    free(s);
}

static void test_bad_args(void)
{
    fresh(); make_img(4);
    blob_upload_t up; blob_info_t info; uint8_t b[8];
    CHECK(busdata_put_begin(&up, 0, BUSDATA_KIND_DBC, 0u, 0u, "x", tick) == BLOB_ERR_BAD_ARG, "zero length");
    CHECK(busdata_put_begin(&up, BUSDATA_ENTRIES, BUSDATA_KIND_DBC, 100u, 0u, "x", tick) == BLOB_ERR_BAD_ARG, "entry");
    CHECK(busdata_put_begin(&up, 0, (busdata_kind_t)3, 100u, 0u, "x", tick) == BLOB_ERR_BAD_ARG, "kind");
    CHECK(busdata_find((busdata_kind_t)3, &info, tick) == BLOB_ERR_BAD_ARG, "find of an unknown kind");
    CHECK(busdata_save((busdata_kind_t)0, "x", blob_src_ram, img, 100u, tick, NULL) == BLOB_ERR_BAD_ARG, "save of an unknown kind");
    CHECK(busdata_save(BUSDATA_KIND_BASE, "x", NULL, NULL, 100u, tick, NULL) == BLOB_ERR_BAD_ARG, "save of nothing");
    CHECK(busdata_save(BUSDATA_KIND_BASE, "x", blob_src_ram, img, 0u, tick, NULL) == BLOB_ERR_BAD_ARG, "save of no bytes");
    CHECK(busdata_put_begin(&up, 0, BUSDATA_KIND_DBC, 1000u, 0u, NULL, tick) == BLOB_OK, "begin");
    CHECK(busdata_put_data(&up, 16, img, 16) == BLOB_ERR_SEQUENCE, "out of sequence");
    CHECK(busdata_put_data(&up, 0, img, BUSDATA_CHUNK_MAX + 1u) == BLOB_ERR_BAD_ARG, "chunk too big");
    CHECK(busdata_put_data(&up, 0, img, BUSDATA_CHUNK_MAX) == BLOB_OK, "a whole chunk");
    CHECK(busdata_put_end(&up, NULL, tick) == BLOB_ERR_INCOMPLETE, "incomplete end");
    CHECK(busdata_put_end(&up, NULL, tick) == BLOB_ERR_BAD_ARG, "session still open");
    CHECK(busdata_read(0, BUSDATA_MAX_LEN - 4u, b, 8) == BLOB_ERR_BAD_ARG, "read past the entry");
    CHECK(busdata_read(BUSDATA_ENTRIES, 0, b, 8) == BLOB_ERR_BAD_ARG, "read of no entry");
    CHECK(busdata_clear(BUSDATA_ENTRIES) == BLOB_ERR_BAD_ARG, "clear of no entry");
}

/* A wrong CRC leaves the entry it went to without a blob; the older blob of
 * the kind is still the one found. Damage after a commit: the one before it. */
static void test_crc(void)
{
    fresh(); make_img(5);
    blob_info_t info;
    CHECK(store(BUSDATA_ENTRY_AUTO, BUSDATA_KIND_DBC, LEN_SMALL, "d1") == 0, "d1");
    CHECK(store(BUSDATA_ENTRY_AUTO, BUSDATA_KIND_DBC, LEN_SMALL, "d2") == 1, "d2");
    /* the third goes over the oldest (entry 0) and fails its CRC */
    CHECK(upload(BUSDATA_ENTRY_AUTO, BUSDATA_KIND_DBC, LEN_SMALL, cal_backup_crc32(img, LEN_SMALL) ^ 1u, "d3") == -1,
          "wrong CRC accepted");
    CHECK(busdata_info(0, &info) == BLOB_OK && info.state != BLOB_VALID, "the failed entry reads valid");
    CHECK(busdata_find(BUSDATA_KIND_DBC, &info, tick) == BLOB_OK && info.entry == 1 && strcmp(info.name, "d2") == 0,
          "the older database lost");
    mem[entry_addr(1) + BLOB_DATA_OFFSET + 3u] ^= 0x01u;   /* d2 damaged after its commit */
    CHECK(busdata_verify(1, &info, tick) == BLOB_ERR_CRC, "damage not caught by verify");
    CHECK(busdata_find(BUSDATA_KIND_DBC, &info, tick) == BLOB_ERR_NONE, "a damaged database found");
    CHECK(store(BUSDATA_ENTRY_AUTO, BUSDATA_KIND_DBC, LEN_SMALL, "d4") == 0, "d4 into the free entry");
    CHECK(busdata_find(BUSDATA_KIND_DBC, &info, tick) == BLOB_OK && info.entry == 0, "d4 not found");
}

/* AUTO keeps BUSDATA_KEEP_PER_KIND of each kind, each kind on its own, and
 * never takes a kind's last good blob: a full store answers FULL. */
static void test_auto(void)
{
    fresh(); make_img(6);
    blob_info_t info;
    for (int k = 0; k < 5; k++) (void)save(BUSDATA_KIND_BASE, LEN_SMALL, "b");
    for (int k = 0; k < 4; k++) (void)store(BUSDATA_ENTRY_AUTO, BUSDATA_KIND_DBC, LEN_SMALL, "d");
    CHECK(count_valid(BUSDATA_KIND_BASE) == BUSDATA_KEEP_PER_KIND, "baselines kept: %u", (unsigned)count_valid(BUSDATA_KIND_BASE));
    CHECK(count_valid(BUSDATA_KIND_DBC) == BUSDATA_KEEP_PER_KIND, "databases kept: %u", (unsigned)count_valid(BUSDATA_KIND_DBC));
    /* the newest baseline is the last one saved; the one before it is kept to go back to */
    CHECK(save(BUSDATA_KIND_BASE, LEN_SMALL, "new") >= 0 && busdata_find(BUSDATA_KIND_BASE, &info, tick) == BLOB_OK &&
          strcmp(info.name, "new") == 0, "newest baseline");
    const uint8_t newest = info.entry;
    CHECK(busdata_clear(newest) == BLOB_OK && busdata_find(BUSDATA_KIND_BASE, &info, tick) == BLOB_OK &&
          strcmp(info.name, "b") == 0, "the one before it");

    /* one baseline left, every other entry a database: a baseline save is FULL and nothing written */
    fresh(); make_img(7);
    CHECK(save(BUSDATA_KIND_BASE, LEN_SMALL, "only") == 0, "only baseline");
    for (uint8_t e = 1; e < BUSDATA_ENTRIES; e++)
        CHECK(store(e, BUSDATA_KIND_DBC, LEN_SMALL, "d") == e, "fill %u", (unsigned)e);
    uint8_t *s = snap();
    CHECK(busdata_save(BUSDATA_KIND_BASE, "x", blob_src_ram, img, LEN_SMALL, tick, NULL) == BLOB_ERR_FULL, "full store not FULL");
    CHECK(memcmp(s, mem, MODEL_SIZE) == 0, "a refused save wrote");
    CHECK(busdata_find(BUSDATA_KIND_BASE, &info, tick) == BLOB_OK && info.entry == 0, "the last baseline lost");
    /* a database save replaces its oldest, not the baseline */
    CHECK(save(BUSDATA_KIND_DBC, LEN_SMALL, "d") == 1, "database oldest");
    free(s);

    /* the newest baseline damaged after its commit: it is what AUTO takes, not the last good one */
    fresh(); make_img(8);
    CHECK(save(BUSDATA_KIND_BASE, LEN_SMALL, "b0") == 0 && save(BUSDATA_KIND_BASE, LEN_SMALL, "b1") == 1, "two");
    mem[entry_addr(1) + BLOB_DATA_OFFSET] ^= 0xFFu;
    CHECK(save(BUSDATA_KIND_BASE, LEN_SMALL, "b2") == 1, "the last good baseline taken");
    CHECK(busdata_verify(0, &info, tick) == BLOB_OK && strcmp(info.name, "b0") == 0, "b0 lost");
}

/* A save from RAM: a length that is not whole pages, read back, ticks, nothing outside its entry. */
static void test_save(void)
{
    fresh(); make_img(9);
    uint8_t *s = snap(); blob_info_t info;
    ticks = 0;
    CHECK(busdata_save(BUSDATA_KIND_BASE, "idle", blob_src_ram, img, LEN_BASE, tick, &info) == BLOB_OK && info.entry == 0 &&
          info.len == LEN_BASE && info.crc == cal_backup_crc32(img, LEN_BASE) && info.tag == BUSDATA_KIND_BASE, "save");
    CHECK(ticks > 0u, "no ticks");
    CHECK(busdata_find(BUSDATA_KIND_BASE, &info, tick) == BLOB_OK && info.entry == 0 && strcmp(info.name, "idle") == 0,
          "find");
    static uint8_t back[LEN_BASE];
    CHECK(busdata_read(0, 0, back, LEN_BASE) == BLOB_OK && memcmp(back, img, LEN_BASE) == 0, "read back differs");
    CHECK(outside_entry_unchanged(s, 0), "save touched bytes outside entry 0");
    /* a program that does not land: the region layer's verified write reports it, no header is written */
    drop_programs = true;
    CHECK(busdata_save(BUSDATA_KIND_BASE, "x", blob_src_ram, img, LEN_BASE, tick, NULL) == BLOB_ERR_IO, "dropped program not reported");
    drop_programs = false;
    CHECK(busdata_find(BUSDATA_KIND_BASE, &info, tick) == BLOB_OK && info.entry == 0, "the good baseline lost");
    free(s);
}

/* A blob of the whole span fits and touches nothing outside its entry; one byte more is refused. */
static void test_span(void)
{
    fresh(); make_img(10);
    blob_info_t info; blob_upload_t up;
    uint8_t *s = snap();
    CHECK(busdata_save(BUSDATA_KIND_DBC, "full", blob_src_ram, img, BUSDATA_MAX_LEN, tick, &info) == BLOB_OK && info.entry == 0,
          "a span-sized save");
    CHECK(busdata_verify(0, &info, tick) == BLOB_OK && info.len == BUSDATA_MAX_LEN, "verify");
    CHECK(outside_entry_unchanged(s, 0), "a span-sized save left its entry");
    CHECK(store(BUSDATA_ENTRIES - 1u, BUSDATA_KIND_DBC, BUSDATA_MAX_LEN, "last") == (int)BUSDATA_ENTRIES - 1,
          "a span-sized upload to the last entry");
    CHECK(busdata_verify(0, &info, tick) == BLOB_OK, "the first entry damaged");
    free(s);
    s = snap();
    CHECK(busdata_save(BUSDATA_KIND_DBC, "over", blob_src_ram, img, BUSDATA_MAX_LEN + 1u, tick, NULL) == BLOB_ERR_BAD_ARG, "save over");
    CHECK(busdata_put_begin(&up, 1, BUSDATA_KIND_DBC, BUSDATA_MAX_LEN + 1u, 0u, "over", tick) == BLOB_ERR_BAD_ARG,
          "upload over");
    CHECK(memcmp(s, mem, MODEL_SIZE) == 0, "a refused blob wrote");
    free(s);
}

static void test_clear(void)
{
    fresh(); make_img(11);
    blob_info_t info;
    CHECK(save(BUSDATA_KIND_DBC, LEN_SMALL, "d1") == 0 && save(BUSDATA_KIND_DBC, LEN_SMALL, "d2") == 1, "two");
    uint8_t *s = snap();
    CHECK(busdata_clear(1) == BLOB_OK && busdata_info(1, &info) == BLOB_OK && info.state == BLOB_EMPTY, "clear");
    CHECK(memcmp(s, mem, entry_addr(1)) == 0 &&
          memcmp(s + entry_addr(1) + FLASH_REGION_SECTOR_SIZE, mem + entry_addr(1) + FLASH_REGION_SECTOR_SIZE,
                 MODEL_SIZE - entry_addr(1) - FLASH_REGION_SECTOR_SIZE) == 0, "clear erased more than the header sector");
    CHECK(busdata_find(BUSDATA_KIND_DBC, &info, tick) == BLOB_OK && info.entry == 0, "the one before it");
    /* the next sequence is one above the highest valid entry's: the cleared one no longer counts */
    CHECK(save(BUSDATA_KIND_DBC, LEN_SMALL, "d3") == 1 && busdata_info(1, &info) == BLOB_OK && info.seq == 2u,
          "sequence after a clear: %u", (unsigned)info.seq);
    free(s);
}

/* A save while an upload is open (between its begin and end the upload's entry reads EMPTY): the save takes another
 * entry, the upload still commits, a clear of the upload's entry is BUSY; a new begin replaces an upload left
 * unfinished, whose entry is free again. */
static void test_save_during_upload(void)
{
    fresh(); make_img(7);
    blob_upload_t up; blob_info_t info;
    CHECK(busdata_put_begin(&up, BUSDATA_ENTRY_AUTO, BUSDATA_KIND_DBC, LEN_SMALL, cal_backup_crc32(img, LEN_SMALL),
                            "car", tick) == BLOB_OK && up.entry == 0, "upload begin");
    CHECK(busdata_put_data(&up, 0, img, 48u) == BLOB_OK, "first chunk");
    const int e = save(BUSDATA_KIND_BASE, LEN_BASE, "base");
    CHECK(e >= 0 && e != (int)up.entry, "the save took the upload's entry: %d", e);
    CHECK(busdata_clear(up.entry) == BLOB_ERR_BUSY, "a clear of the upload's entry");
    for (uint32_t off = 48u; off < LEN_SMALL; off += 48u) {
        const uint32_t n = LEN_SMALL - off > 48u ? 48u : LEN_SMALL - off;
        CHECK(busdata_put_data(&up, off, img + off, n) == BLOB_OK, "chunk at %u", (unsigned)off);
    }
    CHECK(busdata_put_end(&up, &info, tick) == BLOB_OK && info.entry == 0, "the upload commits");
    CHECK(count_valid(BUSDATA_KIND_BASE) == 1 && count_valid(BUSDATA_KIND_DBC) == 1, "both kept");
    CHECK(busdata_put_begin(&up, BUSDATA_ENTRY_AUTO, BUSDATA_KIND_DBC, LEN_SMALL, 0u, "lost", tick) == BLOB_OK, "begin");
    const uint8_t lost = up.entry;
    CHECK(store(BUSDATA_ENTRY_AUTO, BUSDATA_KIND_DBC, LEN_SMALL, "again") == (int)lost, "the new upload takes the entry");
    CHECK(busdata_clear(lost) == BLOB_OK, "the abandoned upload still holds its entry");
}

int main(void)
{
    printf("=== bus data store tests ===\n");
    run("layout", test_layout);
    run("header bytes", test_header_bytes);
    run("kinds", test_kinds);
    run("status strings", test_status_strings);
    run("not ready", test_not_ready);
    run("unclaimed region", test_unclaimed);
    run("upload round trip", test_upload_round_trip);
    run("bad arguments", test_bad_args);
    run("CRC errors", test_crc);
    run("AUTO", test_auto);
    run("save from RAM", test_save);
    run("span-sized and over", test_span);
    run("clear", test_clear);
    run("save during an upload", test_save_during_upload);
    printf("%d tests, %d failed\n", tests_run, tests_failed);
    free(mem);
    return tests_failed ? 1 : 0;
}
