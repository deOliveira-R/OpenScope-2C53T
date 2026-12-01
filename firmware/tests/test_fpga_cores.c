/*
 * Host tests for the FPGA core store, src/util/fpga_cores.c: record format,
 * header CRC, sequential chunked upload, commit-last, torn uploads, CRC
 * refusal, the newest valid core of a family (bus, can, capture; a newer
 * firmware's family listed only), where AUTO uploads go (never over a family's
 * last good core), a full
 * store, the boot flag on one entry, the claim (no write without it, reads
 * without it), every status string, where a bus-family load takes its core from. Real region layer over a NOR model; an
 * upload must not change one byte outside its entry.
 * The payloads here are synthetic bytes, not FPGA designs.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "flash_regions.h"
#include "fpga_cores.h"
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

static uint32_t region_start(void) { return flash_region_table[FCORE_REGION].start; }
static uint32_t entry_addr(uint8_t e) { return region_start() + fcore_entry_offset(e); }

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
        if (i == FCORE_REGION && blank_store) continue;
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
           memcmp(s + a + FCORE_ENTRY_SPAN, mem + a + FCORE_ENTRY_SPAN, MODEL_SIZE - a - FCORE_ENTRY_SPAN) == 0;
}

/* ── fixtures ─────────────────────────────────────────────────────────── */

#define LEN_A 115638u          /* the size of a GW1N-2 stream with block RAM frames */
#define LEN_B 74678u
#define LEN_SMALL 1000u        /* the tests that fill the store: small payloads */
static uint8_t img[FCORE_MAX_LEN];
static void make_img(uint32_t seed)
{
    for (uint32_t i = 0; i < FCORE_MAX_LEN; i++) img[i] = (uint8_t)((i * 131u) ^ (i >> 8) ^ seed);
}
static uint32_t ticks;
static void tick(void) { ticks++; }

static bool send(fcore_upload_t *up, uint8_t entry, fcore_family_t fam, uint32_t len, uint32_t crc,
                 const char *name, uint32_t chunk)
{
    if (fcore_put_begin(up, entry, fam, len, crc, name, tick) != FCORE_OK) return false;
    for (uint32_t off = 0; off < len; off += chunk) {
        uint32_t n = len - off; if (n > chunk) n = chunk;
        if (fcore_put_data(up, off, img + off, n) != FCORE_OK) return false;
    }
    return true;
}

/* A whole upload of img[0..len) committed; the entry it went to, or -1. */
static int store(uint8_t entry, fcore_family_t fam, uint32_t len, const char *name)
{
    fcore_upload_t up; fcore_info_t info;
    if (!send(&up, entry, fam, len, cal_backup_crc32(img, len), name, 48)) return -1;
    if (fcore_put_end(&up, &info, tick) != FCORE_OK) return -1;
    return info.entry;
}

static void test_layout(void)
{
    fresh();
    const flash_region_t *r = flash_region_get(FCORE_REGION);
    CHECK(r != NULL && r->kind == FLASH_REGION_KIND_CLAIMED, "the store is not in a claimed region");
    CHECK(r != NULL && r->length == FCORE_REGION_LEN, "FCORE_REGION_LEN is not the region's length");
    CHECK(FCORE_ENTRIES == 8u, "entries: %u", (unsigned)FCORE_ENTRIES);
    CHECK(FCORE_ENTRIES * FCORE_ENTRY_SPAN <= r->length, "entries leave the region");
    CHECK(FCORE_MAX_LEN >= LEN_A, "a full GW1N-2 stream does not fit");
    CHECK(FCORE_FAMILY_BUS == 0 && FCORE_FAMILY_CAN == 1 && FCORE_FAMILY_CAPTURE == 0x80, "family values");
    CHECK(FCORE_FAMILY_CAN == FPGA_CAN_ID_FAM_CAN, "CAN family is not the CAN core's E2 byte");
    CHECK(FCORE_KEEP_PER_FAMILY >= 1u && FCORE_KEEP_PER_FAMILY < FCORE_ENTRIES, "keep count");
}

static void test_header(void)
{
    uint8_t h[FCORE_HDR_LEN]; fcore_info_t in, info;
    memset(&in, 0, sizeof in);
    in.len = 1234u; in.crc = 0xDEADBEEFu; in.seq = 77u; in.family = FCORE_FAMILY_CAN; in.boot = true;
    strcpy(in.name, "core-x");
    fcore_write_header(h, &in);
    CHECK(h[0] == 'O' && h[1] == 'S' && h[2] == 'F' && h[3] == '1' && h[4] == 2u, "magic/version bytes");
    CHECK(h[20] == 0x01u && h[16] == 77u, "family/seq bytes");
    fcore_classify_header(h, 5, &info);
    CHECK(info.state == FCORE_VALID && info.entry == 5 && info.len == 1234u && info.crc == 0xDEADBEEFu &&
          info.seq == 77u && info.family == FCORE_FAMILY_CAN && info.boot && strcmp(info.name, "core-x") == 0,
          "round trip");
    for (uint32_t i = 0; i < FCORE_HDR_LEN * 8u; i++) {
        uint8_t g[FCORE_HDR_LEN]; memcpy(g, h, sizeof g); g[i / 8u] ^= (uint8_t)(1u << (i % 8u));
        fcore_classify_header(g, 0, &info);
        CHECK(info.state == FCORE_DAMAGED, "bit %u flip accepted", i);
    }
    memset(h, 0xFF, sizeof h); fcore_classify_header(h, 0, &info);
    CHECK(info.state == FCORE_EMPTY, "blank header not EMPTY");
    in.len = 0u; fcore_write_header(h, &in); fcore_classify_header(h, 0, &info);
    CHECK(info.state == FCORE_DAMAGED, "zero length accepted");
    in.len = FCORE_MAX_LEN + 1u; fcore_write_header(h, &in); fcore_classify_header(h, 0, &info);
    CHECK(info.state == FCORE_DAMAGED, "oversize length accepted");
    /* a version 1 header (the old single slot) with a right CRC is not taken */
    in.len = 10u; fcore_write_header(h, &in); h[4] = 1u;
    { uint32_t c = cal_backup_crc32(h, 60u); h[60] = (uint8_t)c; h[61] = (uint8_t)(c >> 8); h[62] = (uint8_t)(c >> 16); h[63] = (uint8_t)(c >> 24); }
    fcore_classify_header(h, 0, &info);
    CHECK(info.state == FCORE_DAMAGED, "version 1 header accepted");
    /* a family this firmware has no name for still classifies (a newer firmware's core) */
    in.family = 0x7Eu; fcore_write_header(h, &in); fcore_classify_header(h, 0, &info);
    CHECK(info.state == FCORE_VALID && info.family == 0x7Eu, "unknown family not kept");
    char longname[64]; memset(longname, 'n', sizeof longname); longname[63] = '\0';
    in.family = 0; strncpy(in.name, longname, FCORE_NAME_LEN); in.name[FCORE_NAME_LEN] = '\0';
    fcore_write_header(h, &in); fcore_classify_header(h, 0, &info);
    CHECK(strlen(info.name) == FCORE_NAME_LEN, "name not cut at %u", (unsigned)FCORE_NAME_LEN);
}

static void test_families(void)
{
    fcore_family_t f;
    CHECK(fcore_family_parse("bus", &f) && f == FCORE_FAMILY_BUS, "bus");
    CHECK(fcore_family_parse("can", &f) && f == FCORE_FAMILY_CAN, "can");
    CHECK(fcore_family_parse("capture", &f) && f == FCORE_FAMILY_CAPTURE, "capture");
    CHECK(fcore_family_parse("1", &f) && f == FCORE_FAMILY_CAN, "1");
    CHECK(fcore_family_parse("128", &f) && f == FCORE_FAMILY_CAPTURE, "128");
    CHECK(!fcore_family_parse("2", &f) && !fcore_family_parse("x", &f) && !fcore_family_parse("", &f) &&
          !fcore_family_parse("1x", &f) && !fcore_family_parse("384", &f) && !fcore_family_parse("126", &f),
          "bad family accepted");
    CHECK(strcmp(fcore_family_name(FCORE_FAMILY_BUS), "bus") == 0 &&
          strcmp(fcore_family_name(FCORE_FAMILY_CAPTURE), "capture") == 0 && fcore_family_name(0x7Eu) == NULL, "names");
    uint32_t known = 0;
    for (uint32_t v = 0; v <= 0xFFu; v++) known += fcore_family_known((uint8_t)v);
    CHECK(known == 3u && fcore_family_known(FCORE_FAMILY_CAPTURE) && !fcore_family_known(2u), "known: %u", (unsigned)known);
}

static void test_status_strings(void)
{
    for (int i = 0; i < FCORE_STATUS_COUNT; i++) {
        const char *s = fcore_status_str((fcore_status_t)i);
        CHECK(s != NULL && s[0] != '\0' && strcmp(s, "unknown") != 0, "status %d has no text", i);
        for (int j = 0; j < i; j++)
            CHECK(strcmp(s, fcore_status_str((fcore_status_t)j)) != 0, "statuses %d and %d read alike", i, j);
    }
    CHECK(strstr(fcore_status_str(FCORE_ERR_UNCLAIMED), "flash claim install") != NULL, "unclaimed says how");
    CHECK(strcmp(fcore_status_str(FCORE_STATUS_COUNT), "unknown") == 0, "out of range");
}

static void test_not_ready(void)
{
    flash_regions_init(NULL);   /* fails: the layer is not ready */
    fcore_info_t info; fcore_upload_t up; uint8_t b[4], e;
    CHECK(fcore_info(0, &info) == FCORE_ERR_NOT_READY, "info");
    CHECK(fcore_verify(0, &info, NULL) == FCORE_ERR_NOT_READY, "verify");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, NULL) == FCORE_ERR_NOT_READY, "find");
    CHECK(fcore_pick(FCORE_FAMILY_BUS, &e, tick) == FCORE_ERR_NOT_READY, "pick");
    CHECK(fcore_put_begin(&up, 0, FCORE_FAMILY_BUS, 100u, 0u, "x", NULL) == FCORE_ERR_NOT_READY, "begin");
    CHECK(fcore_read(0, 0, b, 4) == FCORE_ERR_NOT_READY, "read");
    CHECK(fcore_clear(0) == FCORE_ERR_NOT_READY, "clear");
    CHECK(fcore_set_boot(0, true) == FCORE_ERR_NOT_READY, "boot");
}

static void test_round_trip(void)
{
    fresh(); make_img(1);
    uint8_t *s = snap(); fcore_info_t info; fcore_upload_t up;
    CHECK(fcore_info(3, &info) == FCORE_OK && info.state == FCORE_EMPTY, "fresh entry not EMPTY");
    CHECK(fcore_verify(3, &info, tick) == FCORE_ERR_NONE, "verify of an empty entry");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_ERR_NONE, "find in an empty store");
    const uint32_t crc = cal_backup_crc32(img, LEN_A);
    CHECK(send(&up, 3, FCORE_FAMILY_BUS, LEN_A, crc, "bus-a", 48), "upload");
    CHECK(up.entry == 3, "entry");
    CHECK(fcore_info(3, &info) == FCORE_OK && info.state == FCORE_EMPTY, "valid before the commit");
    CHECK(fcore_put_end(&up, &info, tick) == FCORE_OK && info.entry == 3 && info.seq == 1u, "end");
    CHECK(fcore_verify(3, &info, tick) == FCORE_OK && info.len == LEN_A && info.crc == crc &&
          info.family == FCORE_FAMILY_BUS && !info.boot && strcmp(info.name, "bus-a") == 0, "verify");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK && info.entry == 3, "find");
    CHECK(fcore_find(FCORE_FAMILY_CAN, &info, tick) == FCORE_ERR_NONE, "a bus core found as CAN");
    static uint8_t back[LEN_A];
    for (uint32_t off = 0; off < LEN_A; off += 200u) {
        uint32_t n = LEN_A - off; if (n > 200u) n = 200u;
        CHECK(fcore_read(3, off, back + off, n) == FCORE_OK, "read @%u", off);
    }
    CHECK(memcmp(back, img, LEN_A) == 0, "payload read back differs");
    CHECK(outside_entry_unchanged(s, 3), "upload touched bytes outside entry 3");
    CHECK(ticks > 0u, "no ticks");
    free(s);
}

static void test_bad_args(void)
{
    fresh(); make_img(2);
    fcore_upload_t up; fcore_info_t info; uint8_t b[8];
    CHECK(fcore_put_begin(&up, 0, FCORE_FAMILY_BUS, 0u, 0u, "x", tick) == FCORE_ERR_BAD_ARG, "zero length");
    CHECK(fcore_put_begin(&up, 0, FCORE_FAMILY_BUS, FCORE_MAX_LEN + 1u, 0u, "x", tick) == FCORE_ERR_BAD_ARG, "oversize");
    CHECK(fcore_put_begin(&up, FCORE_ENTRIES, FCORE_FAMILY_BUS, 100u, 0u, "x", tick) == FCORE_ERR_BAD_ARG, "entry");
    CHECK(fcore_put_begin(&up, 0, (fcore_family_t)2, 100u, 0u, "x", tick) == FCORE_ERR_BAD_ARG, "family");
    CHECK(fcore_put_data(&up, 0, img, 16) == FCORE_ERR_BAD_ARG, "data without a session");
    CHECK(fcore_put_begin(&up, 0, FCORE_FAMILY_BUS, 1000u, 0u, NULL, tick) == FCORE_OK, "begin");
    CHECK(fcore_put_data(&up, 16, img, 16) == FCORE_ERR_SEQUENCE, "out of sequence");
    CHECK(fcore_put_data(&up, 0, img, FCORE_CHUNK_MAX + 1u) == FCORE_ERR_BAD_ARG, "chunk too big");
    CHECK(fcore_put_data(&up, 0, img, 64) == FCORE_OK && up.received == 64u, "first chunk");
    CHECK(fcore_put_data(&up, 0, img, 64) == FCORE_ERR_SEQUENCE, "repeat");
    CHECK(fcore_put_end(&up, NULL, tick) == FCORE_ERR_INCOMPLETE, "incomplete end");
    CHECK(fcore_put_end(&up, NULL, tick) == FCORE_ERR_BAD_ARG, "session still open");
    CHECK(fcore_put_begin(&up, 0, FCORE_FAMILY_BUS, 100u, 0u, "x", tick) == FCORE_OK, "begin 2");
    CHECK(fcore_put_data(&up, 0, img, 64) == FCORE_OK, "chunk");
    CHECK(fcore_put_data(&up, 64, img + 64, 64) == FCORE_ERR_BAD_ARG, "overrun past the declared length");
    CHECK(fcore_put_data(&up, 64, img + 64, 36) == FCORE_OK, "last chunk");
    CHECK(fcore_read(0, FCORE_MAX_LEN - 4u, b, 8) == FCORE_ERR_BAD_ARG, "read past the entry");
    CHECK(fcore_read(FCORE_ENTRIES, 0, b, 8) == FCORE_ERR_BAD_ARG, "read of no entry");
    CHECK(fcore_info(FCORE_ENTRIES, &info) == FCORE_ERR_BAD_ARG, "info of no entry");
    CHECK(fcore_clear(FCORE_ENTRIES) == FCORE_ERR_BAD_ARG, "clear of no entry");
    CHECK(fcore_set_boot(FCORE_ENTRIES, true) == FCORE_ERR_BAD_ARG, "boot of no entry");
    CHECK(fcore_set_boot(1, true) == FCORE_ERR_NONE, "boot flag on an empty entry");
    CHECK(fcore_find((fcore_family_t)0x7E, &info, tick) == FCORE_ERR_BAD_ARG, "find of no family");
}

/* Torn uploads: a cut after begin, in the data, or before the header leaves
 * that entry not valid and the family's older core in force. */
static void test_torn(void)
{
    fresh(); make_img(3);
    CHECK(store(0, FCORE_FAMILY_BUS, LEN_A, "old") == 0, "old core");
    fcore_upload_t up; fcore_info_t info;
    make_img(4);
    const uint32_t crc = cal_backup_crc32(img, LEN_B);
    CHECK(fcore_put_begin(&up, 1, FCORE_FAMILY_BUS, LEN_B, crc, "new", tick) == FCORE_OK, "begin");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK && info.entry == 0, "cut after begin");
    for (uint32_t off = 0; off < LEN_B / 2u; off += 48u) (void)fcore_put_data(&up, off, img + off, 48u);
    CHECK(fcore_info(1, &info) == FCORE_OK && info.state == FCORE_EMPTY, "half an upload reads valid");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK && info.entry == 0 &&
          strcmp(info.name, "old") == 0, "cut in the data");
    /* the same entry re-uploaded whole after the cut */
    CHECK(send(&up, 1, FCORE_FAMILY_BUS, LEN_B, crc, "new", 48) && fcore_put_end(&up, &info, tick) == FCORE_OK,
          "upload after a cut");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK && info.entry == 1, "newest after the cut");
    /* a cut while the header is written: a partial header is DAMAGED */
    make_img(5);
    CHECK(send(&up, 2, FCORE_FAMILY_BUS, LEN_B, cal_backup_crc32(img, LEN_B), "torn", 48), "third");
    drop_programs = true;   /* the header program does not land */
    CHECK(fcore_put_end(&up, &info, tick) == FCORE_ERR_IO, "dropped header program not reported");
    drop_programs = false;
    mem[entry_addr(2)] = 'O'; mem[entry_addr(2) + 1] = 'S';   /* two bytes of it landed */
    CHECK(fcore_info(2, &info) == FCORE_OK && info.state == FCORE_DAMAGED, "partial header not DAMAGED");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK && info.entry == 1, "partial header taken");
}

static void test_crc(void)
{
    fresh(); make_img(6);
    fcore_upload_t up; fcore_info_t info;
    const uint32_t crc = cal_backup_crc32(img, LEN_B);
    CHECK(send(&up, 0, FCORE_FAMILY_CAN, LEN_B, crc ^ 1u, "c", 48), "upload with a wrong CRC");
    CHECK(fcore_put_end(&up, NULL, tick) == FCORE_ERR_CRC, "wrong CRC accepted");
    CHECK(fcore_info(0, &info) == FCORE_OK && info.state == FCORE_EMPTY, "header written after a CRC mismatch");
    CHECK(send(&up, 0, FCORE_FAMILY_CAN, LEN_B, crc, "c", 48), "again");
    mem[entry_addr(0) + FCORE_DATA_OFFSET + 777u] ^= 0x10u;    /* a bit lost before the commit */
    CHECK(fcore_put_end(&up, NULL, tick) == FCORE_ERR_CRC, "corruption before the commit not caught");
    /* two good CAN cores, then the newest damaged after its commit: the older one loads */
    CHECK(store(0, FCORE_FAMILY_CAN, LEN_B, "c1") == 0, "c1");
    CHECK(store(1, FCORE_FAMILY_CAN, LEN_B, "c2") == 1, "c2");
    CHECK(fcore_find(FCORE_FAMILY_CAN, &info, tick) == FCORE_OK && info.entry == 1, "newest");
    mem[entry_addr(1) + FCORE_DATA_OFFSET + LEN_B - 1u] &= 0x7Fu;
    mem[entry_addr(1) + FCORE_DATA_OFFSET + LEN_B - 1u] ^= 0x01u;
    CHECK(fcore_verify(1, &info, tick) == FCORE_ERR_CRC, "corruption after the commit not caught by verify");
    CHECK(fcore_find(FCORE_FAMILY_CAN, &info, tick) == FCORE_OK && info.entry == 0 && strcmp(info.name, "c1") == 0,
          "find did not fall back to the older core");
    mem[entry_addr(0) + FCORE_DATA_OFFSET] ^= 0x01u;
    CHECK(fcore_find(FCORE_FAMILY_CAN, &info, tick) == FCORE_ERR_NONE, "both damaged: still found");
}

static void test_newest_of_family(void)
{
    fresh(); make_img(7);
    fcore_info_t info;
    CHECK(store(5, FCORE_FAMILY_BUS, LEN_SMALL, "b1") == 5, "b1");
    CHECK(store(2, FCORE_FAMILY_CAN, LEN_SMALL, "c1") == 2, "c1");
    CHECK(store(0, FCORE_FAMILY_BUS, LEN_SMALL, "b2") == 0, "b2");   /* a lower entry, a higher sequence */
    CHECK(store(7, FCORE_FAMILY_CAN, LEN_SMALL, "c2") == 7, "c2");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK && info.entry == 0 && info.seq == 3u, "bus newest");
    CHECK(fcore_find(FCORE_FAMILY_CAN, &info, tick) == FCORE_OK && info.entry == 7 && info.seq == 4u, "can newest");
    /* clearing the newest brings the one before it back */
    CHECK(fcore_clear(0) == FCORE_OK, "clear");
    CHECK(fcore_info(0, &info) == FCORE_OK && info.state == FCORE_EMPTY, "not EMPTY after clear");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK && info.entry == 5, "after clear");
    /* sequence numbers keep rising past a cleared newest */
    CHECK(store(0, FCORE_FAMILY_BUS, LEN_SMALL, "b3") == 0, "b3");
    CHECK(fcore_info(0, &info) == FCORE_OK && info.seq == 5u, "sequence after a clear: %u", (unsigned)info.seq);
}

/* AUTO: a family with FCORE_KEEP_PER_FAMILY cores replaces its oldest (the
 * boot entry last), else a free entry (lowest; damaged counts as free), else FULL. */
static void test_auto_and_full(void)
{
    fresh(); make_img(8);
    fcore_info_t info; uint8_t e;
    CHECK(store(FCORE_ENTRY_AUTO, FCORE_FAMILY_BUS, LEN_SMALL, "b0") == 0, "first AUTO not entry 0");
    CHECK(store(FCORE_ENTRY_AUTO, FCORE_FAMILY_BUS, LEN_SMALL, "b1") == 1, "second AUTO not entry 1");
    /* the family has its keep: its oldest goes, not a free entry */
    CHECK(store(FCORE_ENTRY_AUTO, FCORE_FAMILY_BUS, LEN_SMALL, "b2") == 0, "third AUTO took a free entry");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK && info.entry == 0 && strcmp(info.name, "b2") == 0,
          "newest bus after the replace");
    for (int k = 0; k < 6; k++) (void)store(FCORE_ENTRY_AUTO, FCORE_FAMILY_BUS, LEN_SMALL, "bx");
    uint32_t n = 0;
    for (uint8_t k = 0; k < FCORE_ENTRIES; k++)
        if (fcore_info(k, &info) == FCORE_OK && info.state == FCORE_VALID) n++;
    CHECK(n == FCORE_KEEP_PER_FAMILY, "one family's re-uploads filled %u entries", (unsigned)n);
    /* the boot entry is taken last: entry 1 is the oldest, but it boots */
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK, "bus");
    const uint8_t newest = info.entry, oldest = (uint8_t)(1u - newest);
    CHECK(fcore_set_boot(oldest, true) == FCORE_OK, "boot the oldest");
    CHECK(fcore_pick(FCORE_FAMILY_BUS, &e, tick) == FCORE_OK && e == newest, "boot entry not spared: %u", (unsigned)e);
    CHECK(fcore_set_boot(oldest, false) == FCORE_OK, "boot off");
    CHECK(fcore_pick(FCORE_FAMILY_BUS, &e, tick) == FCORE_OK && e == oldest, "oldest: %u", (unsigned)e);
    /* the newest's payload corrupted after its commit: it is what AUTO takes, not the family's last good core */
    mem[entry_addr(newest) + FCORE_DATA_OFFSET] ^= 0xFFu;
    CHECK(fcore_pick(FCORE_FAMILY_BUS, &e, tick) == FCORE_OK && e == newest, "last good core taken: %u", (unsigned)e);
    mem[entry_addr(newest) + FCORE_DATA_OFFSET] ^= 0xFFu;
    memset(mem + entry_addr(2), 0x00, 64);   /* garbage in entry 2: not valid, taken as free */
    CHECK(fcore_info(2, &info) == FCORE_OK && info.state == FCORE_DAMAGED, "garbage not DAMAGED");
    CHECK(store(FCORE_ENTRY_AUTO, FCORE_FAMILY_CAN, LEN_SMALL, "c0") == 2, "damaged entry not reused");
    for (uint8_t k = 3; k < FCORE_ENTRIES; k++)    /* named entries go past the keep */
        CHECK(store(k, FCORE_FAMILY_CAN, LEN_SMALL, "cx") == k, "fill %u", (unsigned)k);
    CHECK(fcore_pick(FCORE_FAMILY_CAN, &e, tick) == FCORE_OK && e == 2, "CAN oldest: %u", (unsigned)e);
    /* one bus core left and no free entry: FULL, and nothing written */
    CHECK(fcore_clear(oldest) == FCORE_OK, "clear");
    CHECK(store(oldest, FCORE_FAMILY_CAN, LEN_SMALL, "c9") == oldest, "CAN into the cleared entry");
    uint8_t *s = snap();
    fcore_upload_t up;
    CHECK(fcore_put_begin(&up, FCORE_ENTRY_AUTO, FCORE_FAMILY_BUS, LEN_SMALL, 0u, "x", tick) == FCORE_ERR_FULL,
          "full store not FULL");
    CHECK(memcmp(s, mem, MODEL_SIZE) == 0, "a refused AUTO wrote");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK && info.entry == newest, "the last bus core lost");
    /* a named entry still works on a full store */
    CHECK(store(4, FCORE_FAMILY_BUS, LEN_SMALL, "named") == 4, "named entry on a full store");
    free(s);
}

/* The capture family: uploaded, found and placed like the others, never
 * found for another family; a newer firmware's family byte is listed only. */
static void test_capture_and_unknown(void)
{
    fresh(); make_img(13);
    fcore_info_t info; uint8_t e;
    CHECK(store(FCORE_ENTRY_AUTO, FCORE_FAMILY_CAPTURE, LEN_A, "cap0") == 0, "capture AUTO");
    CHECK(store(FCORE_ENTRY_AUTO, FCORE_FAMILY_BUS, LEN_SMALL, "b0") == 1, "bus AUTO");
    CHECK(store(FCORE_ENTRY_AUTO, FCORE_FAMILY_CAPTURE, LEN_SMALL, "cap1") == 2, "capture AUTO 2");
    CHECK(fcore_verify(0, &info, tick) == FCORE_OK && info.family == FCORE_FAMILY_CAPTURE && info.len == LEN_A, "verify");
    CHECK(fcore_find(FCORE_FAMILY_CAPTURE, &info, tick) == FCORE_OK && info.entry == 2, "capture newest");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK && info.entry == 1, "bus beside capture");
    CHECK(fcore_find(FCORE_FAMILY_CAN, &info, tick) == FCORE_ERR_NONE, "a CAN core out of nothing");
    /* capture has its keep: its own oldest; bus has one: a free entry */
    CHECK(fcore_pick(FCORE_FAMILY_CAPTURE, &e, tick) == FCORE_OK && e == 0, "capture oldest: %u", (unsigned)e);
    CHECK(fcore_pick(FCORE_FAMILY_BUS, &e, tick) == FCORE_OK && e == 3, "bus free: %u", (unsigned)e);
    CHECK(store(FCORE_ENTRY_AUTO, FCORE_FAMILY_CAPTURE, LEN_SMALL, "cap2") == 0, "capture replaces its oldest");
    CHECK(fcore_set_boot(0, true) == FCORE_OK, "capture boots");

    /* a valid entry of a family this firmware does not know, as a newer firmware writes it */
    const uint8_t newer = 0x7Eu, at = 5;
    fcore_info_t h; uint8_t hdr[FCORE_HDR_LEN];
    memset(&h, 0, sizeof h);
    h.len = LEN_SMALL; h.crc = cal_backup_crc32(img, LEN_SMALL); h.seq = 100u; h.family = newer;
    strcpy(h.name, "future");
    fcore_write_header(hdr, &h);
    CHECK(flash_region_erase(FCORE_REGION, fcore_entry_offset(at), 2u * FLASH_REGION_SECTOR_SIZE) == FLASH_REGION_OK &&
          flash_region_write(FCORE_REGION, fcore_entry_offset(at) + FCORE_DATA_OFFSET, img, 200u) == FLASH_REGION_OK,
          "plant the payload");
    for (uint32_t off = 200u; off < LEN_SMALL; off += 200u)
        (void)flash_region_write(FCORE_REGION, fcore_entry_offset(at) + FCORE_DATA_OFFSET + off, img + off, 200u);
    CHECK(flash_region_write(FCORE_REGION, fcore_entry_offset(at), hdr, sizeof hdr) == FLASH_REGION_OK, "plant");
    CHECK(fcore_verify(at, &info, tick) == FCORE_OK && info.family == newer && info.seq == 100u &&
          strcmp(info.name, "future") == 0, "the newer firmware's entry not listed");
    CHECK(fcore_family_name(info.family) == NULL, "named");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK && info.entry == 1, "found as bus");
    CHECK(fcore_find(FCORE_FAMILY_CAN, &info, tick) == FCORE_ERR_NONE, "found as can");
    CHECK(fcore_find(FCORE_FAMILY_CAPTURE, &info, tick) == FCORE_OK && info.entry == 0, "found as capture");
    CHECK(fcore_find((fcore_family_t)newer, &info, tick) == FCORE_ERR_BAD_ARG, "its own family looked for");
    fcore_upload_t up;
    CHECK(fcore_put_begin(&up, 0, (fcore_family_t)newer, LEN_SMALL, 0u, "x", tick) == FCORE_ERR_BAD_ARG,
          "upload of an unknown family");
    CHECK(fcore_pick(FCORE_FAMILY_CAN, &e, tick) == FCORE_OK && e == 3, "unknown entry taken as free: %u", (unsigned)e);
    /* the next sequence counts it: newer than everything */
    CHECK(store(FCORE_ENTRY_AUTO, FCORE_FAMILY_CAN, LEN_SMALL, "c") == 3 && fcore_info(3, &info) == FCORE_OK &&
          info.seq == 101u, "sequence after the newer entry: %u", (unsigned)info.seq);
}

static void test_boot_flag(void)
{
    fresh(); make_img(9);
    fcore_info_t info;
    CHECK(store(0, FCORE_FAMILY_BUS, LEN_SMALL, "b") == 0 && store(1, FCORE_FAMILY_CAN, LEN_SMALL, "c") == 1, "two");
    CHECK(fcore_set_boot(0, true) == FCORE_OK, "boot 0");
    CHECK(fcore_set_boot(1, true) == FCORE_OK, "boot 1");
    uint32_t n = 0;
    for (uint8_t e = 0; e < FCORE_ENTRIES; e++)
        if (fcore_info(e, &info) == FCORE_OK && info.state == FCORE_VALID && info.boot) n++;
    CHECK(n == 1u, "%u entries carry the boot flag", (unsigned)n);
    CHECK(fcore_verify(1, &info, tick) == FCORE_OK && info.boot && info.seq == 2u && info.family == FCORE_FAMILY_CAN,
          "boot flag rewrite changed the entry");
    CHECK(fcore_verify(0, &info, tick) == FCORE_OK && !info.boot && info.seq == 1u, "entry 0 after the move");
    CHECK(fcore_set_boot(1, false) == FCORE_OK && fcore_verify(1, &info, tick) == FCORE_OK && !info.boot, "off");
    /* a new upload starts with the flag clear */
    CHECK(fcore_set_boot(0, true) == FCORE_OK, "boot 0 again");
    CHECK(store(0, FCORE_FAMILY_BUS, LEN_SMALL, "b2") == 0 && fcore_info(0, &info) == FCORE_OK && !info.boot,
          "upload kept the boot flag");
}

/* The boot reader: the region read through a callback, as fpga_boot.c does it. */
static bool raw_rd(void *ctx, uint32_t off, void *buf, uint32_t len)
{
    (void)ctx;
    if (off > FCORE_REGION_LEN || len > FCORE_REGION_LEN - off) return false;
    memcpy(buf, mem + region_start() + off, len);
    return true;
}
static bool fail_rd(void *ctx, uint32_t off, void *buf, uint32_t len) { (void)ctx; (void)off; (void)buf; (void)len; return false; }

static void test_boot_find(void)
{
    fresh(); make_img(10);
    fcore_info_t info;
    CHECK(fcore_boot_find(raw_rd, NULL, &info, tick) == FCORE_ERR_NONE, "a boot core in an empty store");
    CHECK(store(3, FCORE_FAMILY_CAN, LEN_A, "dev") == 3 && store(4, FCORE_FAMILY_CAN, LEN_SMALL, "other") == 4, "two");
    CHECK(fcore_boot_find(raw_rd, NULL, &info, tick) == FCORE_ERR_NONE, "a boot core without the flag");
    CHECK(fcore_set_boot(3, true) == FCORE_OK, "boot");
    CHECK(fcore_boot_find(raw_rd, NULL, &info, tick) == FCORE_OK && info.entry == 3 && info.len == LEN_A, "found");
    CHECK(fcore_boot_find(fail_rd, NULL, &info, tick) == FCORE_ERR_IO, "a failing reader");
    CHECK(fcore_boot_find(NULL, NULL, &info, tick) == FCORE_ERR_BAD_ARG, "no reader");
    mem[entry_addr(3) + FCORE_DATA_OFFSET + 5u] ^= 0x40u;
    CHECK(fcore_boot_find(raw_rd, NULL, &info, tick) == FCORE_ERR_NONE, "a damaged boot core taken");
    /* the boot reader also works with the region layer not bound (it is not, at boot) */
    flash_regions_init(NULL);
    mem[entry_addr(3) + FCORE_DATA_OFFSET + 5u] ^= 0x40u;
    CHECK(fcore_boot_find(raw_rd, NULL, &info, tick) == FCORE_OK && info.entry == 3, "needs the region layer");
}

/* No claim: every write refused with its own status and nothing written;
 * reads still work, and stock's leftovers there never read as a core. */
static void test_unclaimed(void)
{
    fresh_with(false, false); make_img(11);
    uint8_t *s = snap(); fcore_upload_t up; fcore_info_t info; uint8_t e;
    const uint32_t erases = n_erases, programs = n_programs;
    CHECK(fcore_put_begin(&up, 0, FCORE_FAMILY_BUS, LEN_SMALL, 0u, "x", tick) == FCORE_ERR_UNCLAIMED, "begin");
    CHECK(fcore_put_begin(&up, FCORE_ENTRY_AUTO, FCORE_FAMILY_BUS, LEN_SMALL, 0u, "x", tick) == FCORE_ERR_UNCLAIMED,
          "begin AUTO");
    CHECK(!up.active && fcore_put_data(&up, 0, img, 16) == FCORE_ERR_BAD_ARG, "a session after a refusal");
    CHECK(fcore_clear(0) == FCORE_ERR_UNCLAIMED, "clear");
    CHECK(fcore_set_boot(0, true) == FCORE_ERR_UNCLAIMED, "boot");
    CHECK(n_erases == erases && n_programs == programs && memcmp(s, mem, MODEL_SIZE) == 0, "an unclaimed store written");
    for (uint8_t k = 0; k < FCORE_ENTRIES; k++)
        CHECK(fcore_info(k, &info) == FCORE_OK && info.state == FCORE_DAMAGED, "leftovers in %u not DAMAGED", (unsigned)k);
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_ERR_NONE, "a core found in leftovers");
    CHECK(fcore_pick(FCORE_FAMILY_BUS, &e, tick) == FCORE_OK && e == 0, "pick reads");
    free(s);

    /* claimed, an upload over leftovers; the claim dropped again (a re-init):
     * the core still loads, and a write through the layer itself is refused as unclaimed */
    flash_regions_set_claimed(true);
    CHECK(store(FCORE_ENTRY_AUTO, FCORE_FAMILY_BUS, LEN_A, "over") == 0, "upload over leftovers");
    if (flash_regions_init(&backend) != FLASH_REGION_OK) { printf("FATAL init\n"); exit(2); }
    CHECK(!flash_regions_claimed(), "re-init kept the claim");
    CHECK(fcore_find(FCORE_FAMILY_BUS, &info, tick) == FCORE_OK && info.entry == 0 && info.len == LEN_A,
          "core lost without the claim");
    uint8_t back[64];
    CHECK(fcore_read(0, 0, back, sizeof back) == FCORE_OK && memcmp(back, img, sizeof back) == 0, "read");
    /* a session begun while claimed, its data after the claim went: unclaimed, not io */
    flash_regions_set_claimed(true);
    CHECK(fcore_put_begin(&up, 1, FCORE_FAMILY_BUS, LEN_SMALL, 0u, "x", tick) == FCORE_OK, "begin claimed");
    flash_regions_set_claimed(false);
    CHECK(fcore_put_data(&up, 0, img, 48) == FCORE_ERR_UNCLAIMED, "data after the claim went");
}

static void test_dropped_program(void)
{
    fresh(); make_img(12);
    fcore_upload_t up;
    CHECK(fcore_put_begin(&up, 0, FCORE_FAMILY_BUS, 1000u, 0u, "x", tick) == FCORE_OK, "begin");
    drop_programs = true;
    CHECK(fcore_put_data(&up, 0, img, 48) == FCORE_ERR_IO, "dropped program not reported");
    drop_programs = false;
}

/* Where a bus-family load takes its core from: AUTO the store first, then the built-in one; a pick only that one. */
static void test_sources(void)
{
    fcore_src_t s[FCORE_SOURCES_MAX];
    CHECK(fcore_sources(FCORE_PICK_AUTO, true, true, s) == 2u && s[0] == FCORE_SRC_STORED && s[1] == FCORE_SRC_BUILTIN,
          "auto: stored then built-in");
    CHECK(fcore_sources(FCORE_PICK_AUTO, false, true, s) == 1u && s[0] == FCORE_SRC_BUILTIN, "auto, none stored");
    CHECK(fcore_sources(FCORE_PICK_AUTO, true, false, s) == 1u && s[0] == FCORE_SRC_STORED, "auto, none built in");
    CHECK(fcore_sources(FCORE_PICK_AUTO, false, false, s) == 0u, "auto, nowhere");
    CHECK(fcore_sources(FCORE_PICK_BUILTIN, true, true, s) == 1u && s[0] == FCORE_SRC_BUILTIN, "builtin only");
    CHECK(fcore_sources(FCORE_PICK_BUILTIN, true, false, s) == 0u, "builtin asked, none built in");
    CHECK(fcore_sources(FCORE_PICK_STORED, true, true, s) == 1u && s[0] == FCORE_SRC_STORED, "stored only");
    CHECK(fcore_sources(FCORE_PICK_STORED, false, true, s) == 0u, "stored asked, none stored");
    fcore_pick_t p;
    CHECK(fcore_pick_parse("auto", &p) && p == FCORE_PICK_AUTO, "parse auto");
    CHECK(fcore_pick_parse("stored", &p) && p == FCORE_PICK_STORED, "parse stored");
    CHECK(fcore_pick_parse("builtin", &p) && p == FCORE_PICK_BUILTIN, "parse builtin");
    CHECK(!fcore_pick_parse("store", &p) && !fcore_pick_parse("", &p) && !fcore_pick_parse(NULL, &p), "parse refuses");
}

int main(void)
{
    printf("=== FPGA core store tests ===\n");
    run("layout", test_layout);
    run("header", test_header);
    run("families", test_families);
    run("status strings", test_status_strings);
    run("not ready", test_not_ready);
    run("round trip", test_round_trip);
    run("bad arguments", test_bad_args);
    run("torn uploads", test_torn);
    run("CRC errors", test_crc);
    run("newest of a family", test_newest_of_family);
    run("AUTO and a full store", test_auto_and_full);
    run("capture and unknown families", test_capture_and_unknown);
    run("boot flag", test_boot_flag);
    run("boot find", test_boot_find);
    run("unclaimed region", test_unclaimed);
    run("dropped program", test_dropped_program);
    run("sources of a load", test_sources);
    printf("%d tests, %d failed\n", tests_run, tests_failed);
    free(mem);
    return tests_failed ? 1 : 0;
}
