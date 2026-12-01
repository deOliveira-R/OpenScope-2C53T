/*
 * Host tests for util/stock_fat.c: reserving our span of stock's FAT "2:".
 *
 * Runs the real region layer and stock_fat.c over a NOR model (erase sets
 * 0xFF, program only clears bits) holding a synthetic stock volume built from
 * the geometry constants in stock_fat.h (no stock bytes). The power-cut sweep
 * stops the flash at every erase and program of an install, with the op in
 * flight either not started or half done (a random subset of its bits moved),
 * then reboots and requires the next install to finish to the exact image of an
 * uninterrupted one, that no FAT1 entry ever went from used to free and that
 * no byte of the claimed regions changed. The same sweep runs over a re-claim
 * after a reformat (our data in the regions, a DONE record in the log), over
 * writing the record for marks a firmware before the log left, and over an
 * install that starts the full log again.
 *
 * SFAT_IMAGE=path writes the claimed volume (0x200000-0xFFFFFF, with one stock
 * file below the span) for a check with real FAT tools (mtools, fsck_msdos).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "flash_regions.h"
#include "stock_fat.h"

static int tests_run, tests_failed, current_failed;
#define CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL (line %d): ", __LINE__); \
    printf(__VA_ARGS__); printf("\n"); current_failed++; } } while (0)
static void run(const char *name, void (*fn)(void))
{
    current_failed = 0; tests_run++; fn();
    if (current_failed) { tests_failed++; printf("FAIL  %s\n", name); } else printf("ok    %s\n", name);
}

/* ── NOR model with a power cut ─────────────────────────────────────── */
#define CHIP FLASH_REGION_CHIP_SIZE
static uint8_t *mem;
static uint32_t ops, erases, programs;
static int32_t  budget = -1;          /* ops left before the cut; -1 = none   */
static bool     torn;                 /* the op at the cut does half its work */
static uint32_t rng = 0x12345678u;
static uint8_t  rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return (uint8_t)rng; }

static int m_read(void *c, uint32_t a, void *b, uint32_t n) { (void)c; memcpy(b, mem + a, n); return 0; }
static bool cut_now(void)
{
    if (budget == -2) return true;    /* after a torn op: the power is off */
    if (budget < 0) return false;
    if (budget == 0) return true;
    budget--; return false;
}
static int m_erase(void *c, uint32_t a)
{
    (void)c;
    if (cut_now()) {
        if (torn && budget == 0) { for (uint32_t i = 0; i < FLASH_REGION_SECTOR_SIZE; i++) mem[a + i] |= rnd(); budget = -2; }
        return -1;
    }
    ops++; erases++; memset(mem + a, 0xFF, FLASH_REGION_SECTOR_SIZE); return 0;
}
static int m_program(void *c, uint32_t a, const void *d, uint32_t n)
{
    (void)c;
    const uint8_t *s = d;
    if (cut_now()) {
        if (torn && budget == 0) { for (uint32_t i = 0; i < n; i++) mem[a + i] &= (uint8_t)(s[i] | rnd()); budget = -2; }
        return -1;
    }
    ops++; programs++;
    for (uint32_t i = 0; i < n; i++) mem[a + i] &= s[i];
    return 0;
}
static const flash_region_backend_t backend = { m_read, m_erase, m_program, NULL };
static void power_on(void)
{
    budget = -1;
    if (flash_regions_init(&backend) != FLASH_REGION_OK) { printf("FATAL init\n"); exit(2); }
}

/* ── a synthetic stock "2:" volume ──────────────────────────────────── */
#define VOL 0x200000u
static uint32_t fat_at(uint32_t k) { return VOL + SFAT_FAT_OFFSET(k); }
static uint16_t ent_get(const uint8_t *m, uint32_t k, uint32_t n)
{
    const uint8_t *f = m + fat_at(k) + n * 3u / 2u;
    uint16_t v = (uint16_t)(f[0] | (f[1] << 8));
    return (n & 1u) ? (uint16_t)(v >> 4) : (uint16_t)(v & 0xFFFu);
}
static void ent_set(uint32_t n, uint16_t v)
{
    for (uint32_t k = 0; k < SFAT_NUM_FATS; k++) {
        uint8_t *f = mem + fat_at(k) + n * 3u / 2u;
        if (n & 1u) { f[0] = (uint8_t)((f[0] & 0x0Fu) | ((v & 0xFu) << 4)); f[1] = (uint8_t)(v >> 4); }
        else        { f[0] = (uint8_t)v; f[1] = (uint8_t)((f[1] & 0xF0u) | ((v >> 8) & 0xFu)); }
    }
}
typedef enum { ROOT_ZERO, ROOT_ERASED } root_kind_t;
static void w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void make_volume(root_kind_t root, bool fat_tail_erased)
{
    memset(mem, 0xFF, CHIP);
    uint8_t *b = mem + VOL;
    memset(b, 0, SFAT_BYTES_PER_SECTOR);
    b[0] = 0xEB; b[1] = 0x3C; b[2] = 0x90; memcpy(b + 3, "MSDOS5.0", 8);
    w16(b + 11, SFAT_BYTES_PER_SECTOR); b[13] = SFAT_SECTORS_PER_CLUSTER; w16(b + 14, SFAT_RESERVED_SECTORS);
    b[16] = SFAT_NUM_FATS; w16(b + 17, SFAT_ROOT_ENTRIES); w16(b + 19, SFAT_TOTAL_SECTORS); b[21] = SFAT_MEDIA;
    w16(b + 22, SFAT_SECTORS_PER_FAT); w16(b + 24, 63); w16(b + 26, 255); b[38] = 0x29;
    memcpy(b + 43, "NO NAME    ", 11); memcpy(b + 54, "FAT12   ", 8);
    b[SFAT_BOOT_SIG_OFFSET] = 0x55; b[SFAT_BOOT_SIG_OFFSET + 1] = 0xAA;
    const uint32_t used = ((SFAT_CLUSTERS + 2u) * 3u + 1u) / 2u;   /* bytes holding entries */
    for (uint32_t k = 0; k < SFAT_NUM_FATS; k++) {
        uint8_t *f = mem + fat_at(k);
        memset(f, 0, SFAT_FAT_BYTES);
        if (fat_tail_erased) memset(f + used, 0xFF, SFAT_FAT_BYTES - used);
        f[0] = SFAT_MEDIA; f[1] = 0xFF; f[2] = 0xFF;
    }
    memset(mem + VOL + SFAT_ROOT_OFFSET, root == ROOT_ZERO ? 0x00 : 0xFF, SFAT_ROOT_ENTRIES * SFAT_DIRENT_SIZE);
}
/* one stock file: a root entry (when the root is usable) and a chain */
static void add_file(const char *name83, uint32_t first, uint32_t nclus)
{
    for (uint32_t i = 0; i < nclus; i++) ent_set(first + i, (uint16_t)(i + 1u < nclus ? first + i + 1u : 0xFFFu));
    uint8_t *e = mem + VOL + SFAT_ROOT_OFFSET;
    while (e[0] != 0x00u) e += SFAT_DIRENT_SIZE;
    memset(e, 0, SFAT_DIRENT_SIZE);
    memcpy(e, name83, 11); e[11] = 0x20; w16(e + 26, (uint16_t)first);
    const uint32_t size = nclus * SFAT_CLUSTER_SIZE;
    e[28] = (uint8_t)size; e[29] = (uint8_t)(size >> 8); e[30] = (uint8_t)(size >> 16); e[31] = (uint8_t)(size >> 24);
    for (uint32_t i = 0; i < nclus; i++)
        memset(mem + VOL + SFAT_DATA_OFFSET + (first + i - SFAT_FIRST_CLUSTER) * SFAT_CLUSTER_SIZE, 0x40 + (int)i, SFAT_CLUSTER_SIZE);
}
static uint8_t *snap(void) { uint8_t *s = malloc(CHIP); memcpy(s, mem, CHIP); return s; }
static bool same(const uint8_t *s) { return memcmp(s, mem, CHIP) == 0; }
static void counters_reset(void) { ops = erases = programs = 0; }

static uint32_t FIRST, LAST;
static const flash_region_id_t CLAIMED_IDS[] = { FLASH_REGION_FPGACORES, FLASH_REGION_BUSDATA, FLASH_REGION_GALLERY2 };

/* ── the claimed regions and the claim's log ────────────────────────── */
#define CLAIMED_START 0x600000u   /* fpgacores ..                          */
#define CLAIMED_END   0xD00000u   /* .. the end of gallery2, test_geometry */
#define LOG_AT        0xF6E000u   /* FLASH_REGION_CLAIMLOG, test_geometry  */
#define REC_WORDS     8u          /* the record as stock_fat.h spells it   */
#define REC_BYTES     (REC_WORDS * 4u)
#define LOG_SLOTS     (FLASH_REGION_SECTOR_SIZE / REC_BYTES)
#define REC_DONE      0x00000000u
#define REC_OPEN      0xFFFFFFFFu

/* our data: a pattern over the three claimed regions, no 0xFF run anywhere */
static void fill_regions(void)
{
    for (uint32_t a = CLAIMED_START; a < CLAIMED_END; a++) mem[a] = (uint8_t)((a * 7u + 3u) % 0xFFu);
}
static bool regions_same(const uint8_t *s)
{
    return memcmp(s + CLAIMED_START, mem + CLAIMED_START, CLAIMED_END - CLAIMED_START) == 0;
}
/* a record in slot n, written straight into the model */
static void rec_put(uint32_t n, uint32_t version, uint32_t end, uint32_t state)
{
    const uint32_t rec[REC_WORDS] = { 0x4C434653u, FIRST, LAST, ~0x4C434653u, version, CLAIMED_START, end, state };
    memcpy(mem + LOG_AT + n * REC_BYTES, rec, sizeof rec);
}
static void log_blank(void) { memset(mem + LOG_AT, 0xFF, FLASH_REGION_SECTOR_SIZE); }
/* the log holds exactly ndone DONE records from slot 0, the rest erased */
static bool log_is(uint32_t ndone)
{
    uint8_t want[FLASH_REGION_SECTOR_SIZE];
    memcpy(want, mem + LOG_AT, sizeof want);
    uint8_t *keep = malloc(CHIP); memcpy(keep, mem, CHIP);
    log_blank();
    for (uint32_t n = 0; n < ndone; n++) rec_put(n, 2u, CLAIMED_END, REC_DONE);
    const bool ok = memcmp(want, mem + LOG_AT, sizeof want) == 0;
    memcpy(mem, keep, CHIP); free(keep);
    return ok;
}
/* what a reformat of "2:" does: a new boot sector, FATs and root; the data
 * clusters (our regions and the log among them) keep what they hold */
static void reformat(root_kind_t root, bool tail_erased)
{
    uint8_t *keep = snap();
    make_volume(root, tail_erased);
    memcpy(mem, keep, VOL);
    memcpy(mem + VOL + SFAT_DATA_OFFSET, keep + VOL + SFAT_DATA_OFFSET, CHIP - VOL - SFAT_DATA_OFFSET);
    free(keep);
}

/* ── tests ──────────────────────────────────────────────────────────── */
static void test_geometry(void)
{
    power_on();
    const flash_region_t *uf = flash_region_get(FLASH_REGION_USERFAT), *uv = flash_region_get(FLASH_REGION_USERVOL);
    CHECK(uf->start == VOL && uf->length == SFAT_DATA_OFFSET, "userfat must be exactly the FAT metadata");
    CHECK(uv->start == VOL + SFAT_DATA_OFFSET, "uservol must start at the first data cluster");
    CHECK(uv->start + uv->length == stock_fat_claim_start(), "stock's window must end where the claim starts");
    CHECK(SFAT_CLUSTERS == 3575u, "cluster count %u", (unsigned)SFAT_CLUSTERS);
    CHECK(VOL + SFAT_TOTAL_SECTORS * SFAT_BYTES_PER_SECTOR == CHIP, "volume must end at the chip end");
    CHECK(FIRST == 1017u && LAST == 3576u, "span %u..%u", (unsigned)FIRST, (unsigned)LAST);
    CHECK(VOL + SFAT_DATA_OFFSET + (LAST - SFAT_FIRST_CLUSTER) * SFAT_CLUSTER_SIZE == CHIP - SFAT_CLUSTER_SIZE, "last cluster");
    CHECK(VOL + SFAT_DATA_OFFSET + (FIRST - SFAT_FIRST_CLUSTER) * SFAT_CLUSTER_SIZE == stock_fat_claim_start(), "first cluster");
    uint32_t end = stock_fat_claim_start();
    for (unsigned i = 0; i < 3; i++) {
        const flash_region_t *r = flash_region_get(CLAIMED_IDS[i]);
        CHECK(r->kind == FLASH_REGION_KIND_CLAIMED && r->start == end, "%s not contiguous/claimed", r->name);
        end = r->start + r->length;
    }
    CHECK(end == flash_region_get(FLASH_REGION_FWCACHE)->start, "claimed regions must reach fwcache");
    CHECK(flash_region_get(FLASH_REGION_GALLERY2 + 1)->kind != FLASH_REGION_KIND_CLAIMED, "claim ids end at gallery2");
    CHECK(end == CLAIMED_END && stock_fat_claim_start() == CLAIMED_START, "claimed bytes");
    CHECK(flash_region_get(SFAT_LOG_REGION)->start == LOG_AT &&
          flash_region_get(SFAT_LOG_REGION)->length == FLASH_REGION_SECTOR_SIZE &&
          flash_region_get(SFAT_LOG_REGION)->kind == FLASH_REGION_KIND_RW, "log region");
    CHECK(SFAT_RECORD_BYTES == REC_BYTES && SFAT_LOG_SLOTS == LOG_SLOTS &&
          SFAT_RECORD_DONE == REC_DONE && SFAT_RECORD_OPEN == REC_OPEN, "record format");
    CHECK(LOG_AT >= CLAIMED_END && LOG_AT >= stock_fat_claim_start(), "the log must lie in the marked span");
}

static void test_unclaimed_refuses(void)
{
    make_volume(ROOT_ERASED, true); power_on(); counters_reset();
    uint8_t *s = snap(); uint8_t d[16] = { 0 };
    CHECK(!flash_regions_claimed(), "claimed before any check");
    for (unsigned i = 0; i < 3; i++) {
        const flash_region_t *r = flash_region_get(CLAIMED_IDS[i]);
        CHECK(flash_region_write(CLAIMED_IDS[i], 0, d, sizeof d) == FLASH_REGION_ERR_READ_ONLY, "%s write", r->name);
        CHECK(flash_region_erase(CLAIMED_IDS[i], 0, FLASH_REGION_SECTOR_SIZE) == FLASH_REGION_ERR_READ_ONLY, "%s erase", r->name);
        CHECK(flash_regions_write_abs(r->start + r->length - 1u, d, 1) == FLASH_REGION_ERR_READ_ONLY, "%s abs", r->name);
    }
    CHECK(!stock_fat_confirm() && !flash_regions_claimed(), "an unmarked FAT confirmed");
    /* the stock FAT metadata: refused to every general path, at any claim state */
    flash_regions_set_claimed(true);
    CHECK(flash_region_write(FLASH_REGION_USERFAT, SFAT_FAT_OFFSET(0), d, sizeof d) == FLASH_REGION_ERR_READ_ONLY, "userfat write");
    CHECK(flash_region_erase(FLASH_REGION_USERFAT, SFAT_FAT_OFFSET(0), FLASH_REGION_SECTOR_SIZE) == FLASH_REGION_ERR_READ_ONLY, "userfat erase");
    CHECK(flash_regions_write_abs(VOL, d, 1) == FLASH_REGION_ERR_READ_ONLY, "userfat abs write");
    CHECK(flash_regions_erase_abs(VOL, FLASH_REGION_SECTOR_SIZE) == FLASH_REGION_ERR_READ_ONLY, "userfat abs erase");
    CHECK(flash_region_reset(FLASH_REGION_USERFAT) == FLASH_REGION_ERR_READ_ONLY, "userfat reset");
    /* and the stock-FAT path refuses every other region */
    CHECK(flash_region_stock_fat_write(FLASH_REGION_SYSVOL, 0, d, 1) == FLASH_REGION_ERR_READ_ONLY, "stock path on sysvol");
    CHECK(flash_region_stock_fat_write(FLASH_REGION_SCRATCH, 0, d, 1) == FLASH_REGION_ERR_READ_ONLY, "stock path on scratch");
    CHECK(flash_region_stock_fat_erase(FLASH_REGION_BUSDATA, 0) == FLASH_REGION_ERR_READ_ONLY, "stock path on busdata");
    CHECK(flash_region_stock_fat_erase(FLASH_REGION_USERFAT, SFAT_DATA_OFFSET) == FLASH_REGION_ERR_BOUNDS, "stock path past the metadata");
    CHECK(ops == 0 && same(s), "a refused call touched flash (%u ops)", (unsigned)ops);
    power_on();
    CHECK(!flash_regions_claimed(), "init must clear the claim");
    free(s);
}

static uint8_t *reference[2];   /* installed images: [root zero + file, root erased] */

static void check_installed(const uint8_t *before, uint32_t ndone)
{
    CHECK(log_is(ndone), "the log is not %u DONE records", (unsigned)ndone);
    for (uint32_t k = 0; k < SFAT_NUM_FATS; k++)
        for (uint32_t n = 0; n < SFAT_CLUSTERS + SFAT_FIRST_CLUSTER; n++) {
            uint16_t want = (n >= FIRST && n <= LAST) ? SFAT_BAD : ent_get(before, k, n);
            if (ent_get(mem, k, n) != want) { CHECK(0, "FAT%u entry %u = %03X, want %03X", (unsigned)k + 1, (unsigned)n, ent_get(mem, k, n), want); return; }
        }
    /* every byte outside the FATs' entries is untouched, FAT tail included */
    const uint32_t ent_end = ((SFAT_CLUSTERS + 2u) * 3u + 1u) / 2u;
    for (uint32_t a = 0; a < CHIP; a++) {
        bool in_fat = false;
        for (uint32_t k = 0; k < SFAT_NUM_FATS; k++) in_fat |= a >= fat_at(k) && a < fat_at(k) + ent_end;
        if (a >= LOG_AT && a < LOG_AT + FLASH_REGION_SECTOR_SIZE) continue;
        if (!in_fat && mem[a] != before[a]) { CHECK(0, "byte 0x%06X changed", (unsigned)a); return; }
    }
}

static void install_case(root_kind_t root, bool tail_erased, bool with_file, int ref)
{
    make_volume(root, tail_erased);
    if (with_file) add_file("SHOT1   BMP", 40, 10);   /* below the span: stays */
    power_on(); counters_reset();
    uint8_t *s = snap(); uint32_t det = 0;
    CHECK(stock_fat_check(&det) == STOCK_FAT_FREE, "fresh volume not FREE");
    CHECK(ops == 0 && same(s), "check wrote");
    CHECK(stock_fat_install(&det) == STOCK_FAT_CLAIMED, "install failed");
    CHECK(flash_regions_claimed(), "install did not confirm");
    CHECK(erases == SFAT_NUM_FATS * SFAT_SECTORS_PER_FAT,
          "%u erases, want one per FAT sector", (unsigned)erases);
    check_installed(s, 1u);
    uint8_t d[16]; memset(d, 0xA5, sizeof d);
    for (unsigned i = 0; i < 3; i++)
        CHECK(flash_region_write(CLAIMED_IDS[i], 0, d, sizeof d) == FLASH_REGION_OK, "claimed region still refused");
    for (unsigned i = 0; i < 3; i++)   /* back to blank for the reference image */
        CHECK(flash_region_erase(CLAIMED_IDS[i], 0, FLASH_REGION_SECTOR_SIZE) == FLASH_REGION_OK, "erase back");
    counters_reset();
    CHECK(stock_fat_install(&det) == STOCK_FAT_CLAIMED && ops == 0, "second install wrote (%u ops)", (unsigned)ops);
    power_on();
    CHECK(!flash_regions_claimed() && stock_fat_confirm() && flash_regions_claimed(), "confirm after reboot");
    CHECK(stock_fat_check(&det) == STOCK_FAT_CLAIMED, "check after install");
    if (ref >= 0) reference[ref] = snap();
    free(s);
}
static void test_install_mkfs_volume(void)   { install_case(ROOT_ZERO, false, true, 0); }
static void test_install_unit2_volume(void)  { install_case(ROOT_ERASED, true, false, 1); }

static void test_refusals(void)
{
    uint32_t det = 0; uint8_t *s;
    /* a stock file in the span */
    make_volume(ROOT_ZERO, false); add_file("SHOT2   BMP", 1500, 3); power_on(); counters_reset(); s = snap();
    CHECK(stock_fat_install(&det) == STOCK_FAT_IN_USE && det == 1500u, "in use not refused (det %u)", (unsigned)det);
    CHECK(ops == 0 && same(s) && !flash_regions_claimed(), "in-use refusal wrote"); free(s);
    /* the file straddling the claim's first cluster */
    make_volume(ROOT_ZERO, false); add_file("SHOT3   BMP", FIRST - 2u, 4); power_on(); counters_reset(); s = snap();
    CHECK(stock_fat_install(&det) == STOCK_FAT_IN_USE && det == FIRST, "straddling file (det %u)", (unsigned)det);
    CHECK(ops == 0 && same(s), "straddle refusal wrote"); free(s);
    /* the very last cluster */
    make_volume(ROOT_ZERO, false); ent_set(LAST, 0xFFFu); power_on(); counters_reset(); s = snap();
    CHECK(stock_fat_install(&det) == STOCK_FAT_IN_USE && det == LAST, "last cluster (det %u)", (unsigned)det);
    CHECK(ops == 0 && same(s), "last-cluster refusal wrote"); free(s);
    /* free in the FAT, but data in a claimed region */
    make_volume(ROOT_ERASED, true); mem[0xA12345u] = 0x00; power_on(); counters_reset(); s = snap();
    CHECK(stock_fat_install(&det) == STOCK_FAT_NOT_BLANK && det == 0xA12345u, "not blank (det %06X)", (unsigned)det);
    CHECK(ops == 0 && same(s), "not-blank refusal wrote"); free(s);
    /* a deleted file's remains are refused even when they start mid-cluster */
    make_volume(ROOT_ERASED, true); mem[0x700000u + 0x800u] = 0x42; power_on();
    CHECK(stock_fat_install(&det) == STOCK_FAT_NOT_BLANK && det == 0x700800u, "mid-cluster data (det %06X)", (unsigned)det);
    /* an empty directory's cluster (a failed f_mkdir) does not block; it stays */
    {
        const uint32_t cl = 2731u, at = VOL + SFAT_DATA_OFFSET + (cl - SFAT_FIRST_CLUSTER) * SFAT_CLUSTER_SIZE;
        for (int variant = 0; variant < 4; variant++) {
            make_volume(ROOT_ERASED, true);
            uint8_t *e = mem + at;
            memset(e, 0, SFAT_CLUSTER_SIZE);
            memcpy(e, ".          ", 11); e[11] = SFAT_ATTR_DIR; w16(e + 26, (uint16_t)cl);
            memcpy(e + 32, "..         ", 11); e[32 + 11] = SFAT_ATTR_DIR;
            if (variant == 1) memcpy(e + 64, "SHOT1   BMP", 11);       /* not empty  */
            if (variant == 2) w16(e + 26, (uint16_t)(cl + 1u));         /* not itself */
            if (variant == 3) e[SFAT_CLUSTER_SIZE - 1u] = 0x01;          /* a stray byte */
            power_on(); s = snap();
            stock_fat_state_t st = stock_fat_install(&det);
            if (variant == 0) {
                CHECK(st == STOCK_FAT_CLAIMED && det == 1u, "empty directory cluster blocked the claim (%s)", stock_fat_strstate(st));
                CHECK(memcmp(mem + at, s + at, SFAT_CLUSTER_SIZE) == 0, "the stub was changed");
            } else {
                CHECK(st == STOCK_FAT_NOT_BLANK && det >= at && det < at + SFAT_CLUSTER_SIZE,
                      "variant %d: %s at %06X", variant, stock_fat_strstate(st), (unsigned)det);
                CHECK(same(s), "variant %d wrote", variant);
            }
            free(s);
        }
    }
    /* data outside the claimed regions (fwcache, ours already) does not block */
    make_volume(ROOT_ERASED, true); mem[0xD00010u] = 0x12; power_on();
    CHECK(stock_fat_install(&det) == STOCK_FAT_CLAIMED, "fwcache content blocked the claim");
    /* other geometries, an unformatted chip */
    make_volume(ROOT_ZERO, false); w16(mem + VOL + 19, SFAT_TOTAL_SECTORS - 1u); power_on(); counters_reset(); s = snap();
    CHECK(stock_fat_install(&det) == STOCK_FAT_FOREIGN && ops == 0 && same(s), "foreign geometry"); free(s);
    make_volume(ROOT_ZERO, false); mem[VOL + 13] = 2; power_on();
    CHECK(stock_fat_install(&det) == STOCK_FAT_FOREIGN, "cluster size");
    make_volume(ROOT_ZERO, false); mem[VOL + SFAT_BOOT_SIG_OFFSET] = 0; power_on();
    CHECK(stock_fat_install(&det) == STOCK_FAT_FOREIGN, "boot signature");
    memset(mem, 0xFF, CHIP); power_on(); counters_reset();
    CHECK(stock_fat_install(&det) == STOCK_FAT_FOREIGN && ops == 0, "blank chip");
    /* copies that disagree in a way no install leaves: FAT1 frees a cluster FAT2 holds */
    make_volume(ROOT_ZERO, false); add_file("SHOT4   BMP", 40, 2);
    mem[fat_at(0) + 40u * 3u / 2u] = 0; mem[fat_at(0) + 40u * 3u / 2u + 1u] &= 0xF0u;
    power_on(); counters_reset(); s = snap();
    CHECK(stock_fat_install(&det) == STOCK_FAT_INCONSISTENT && ops == 0 && same(s), "inconsistent copies"); free(s);
    CHECK(!stock_fat_confirm(), "confirmed an inconsistent FAT");
    /* stock cut between its own two FAT writes: FAT1 alone records a file. In
     * the span (its data there too) or below it, no journal of ours: refused,
     * never "finished" from FAT2 (which would free the file's clusters). */
    const uint32_t tear_at[2] = { 1500u, 40u };
    for (unsigned k = 0; k < 2; k++) {
        make_volume(ROOT_ZERO, false);
        add_file("SHOT5   BMP", tear_at[k], 3);
        memcpy(mem + fat_at(1), mem + fat_at(0), SFAT_FAT_BYTES);           /* both have it  */
        for (uint32_t n = tear_at[k]; n < tear_at[k] + 3u; n++) {           /* FAT2 loses it */
            uint8_t *f = mem + fat_at(1) + n * 3u / 2u;
            if (n & 1u) { f[0] &= 0x0Fu; f[1] = 0; } else { f[0] = 0; f[1] &= 0xF0u; }
        }
        power_on(); counters_reset(); s = snap();
        stock_fat_state_t st = stock_fat_install(&det);
        CHECK(st == STOCK_FAT_INCONSISTENT && ops == 0 && same(s), "stock tear at %u: %s, %u ops",
              (unsigned)tear_at[k], stock_fat_strstate(st), (unsigned)ops);
        free(s);
    }
    /* a marked unit whose record was cut before DONE: locked until the
     * install closes it (in the same slot, nothing else written) */
    make_volume(ROOT_ERASED, true); power_on();
    CHECK(stock_fat_install(&det) == STOCK_FAT_CLAIMED, "claim for the open-record case");
    s = snap();
    rec_put(0, 2u, CLAIMED_END, 0x00FF00FFu);   /* DONE cut half way */
    power_on(); counters_reset();
    CHECK(!stock_fat_confirm() && !flash_regions_claimed(), "an open record unlocked the regions");
    CHECK(stock_fat_check(&det) == STOCK_FAT_UNRECORDED && ops == 0, "open record: %s", stock_fat_strstate(stock_fat_check(&det)));
    CHECK(stock_fat_install(&det) == STOCK_FAT_CLAIMED && det == 0u && same(s) && erases == 0u && programs == 1u,
          "open record not closed in place (%u erases, %u programs)", (unsigned)erases, (unsigned)programs);
    free(s);
}

#define SECTOR_OPS (1u + FLASH_REGION_SECTOR_SIZE / FLASH_REGION_PAGE_SIZE)   /* erase + its pages */

/* every FAT1 entry that was in use still is (a cut never frees anything) */
static bool none_freed(const uint8_t *before)
{
    for (uint32_t n = SFAT_FIRST_CLUSTER; n < SFAT_CLUSTERS + SFAT_FIRST_CLUSTER; n++)
        if (ent_get(before, 0, n) != 0u && ent_get(mem, 0, n) == 0u) return false;
    return true;
}

/* start: the image before the install; ref: what an uncut install leaves */
static void sweep(const uint8_t *start, const uint8_t *ref, bool nested)
{
    memcpy(mem, start, CHIP);
    power_on(); counters_reset();
    (void)stock_fat_install(NULL);
    const uint32_t total = ops;
    CHECK(total > 0u && same(ref), "uncut install differs from the reference");
    unsigned cuts = 0, bad = 0;
    for (uint32_t k = 0; k < total && bad < 5u; k++)
        for (int t = 0; t < 2; t++) {
            memcpy(mem, start, CHIP);
            power_on(); budget = (int32_t)k; torn = t;
            stock_fat_install(NULL);
            cuts++;
            if (!none_freed(start)) { CHECK(0, "cut %u/%d freed a used cluster", (unsigned)k, t); bad++; }
            if (!regions_same(start)) { CHECK(0, "cut %u/%d changed the claimed regions", (unsigned)k, t); bad++; }
            power_on();
            if (stock_fat_confirm() && !same(ref)) { CHECK(0, "cut %u/%d: confirmed a partial install", (unsigned)k, t); bad++; }
            if (nested && (k % 3u) == 0u) {     /* a second cut in the recovery */
                counters_reset(); stock_fat_install(NULL); uint32_t rec = ops;
                for (uint32_t k2 = 0; k2 < rec; k2 += 2u) {
                    /* rebuild the same first-cut state */
                    memcpy(mem, start, CHIP); power_on(); budget = (int32_t)k; torn = t; rng = 0x12345678u + k;
                    stock_fat_install(NULL);
                    power_on(); budget = (int32_t)k2; torn = !t;
                    stock_fat_install(NULL);
                    power_on();
                    if (!none_freed(start)) { CHECK(0, "cut %u then %u freed a cluster", (unsigned)k, (unsigned)k2); bad++; }
                    stock_fat_state_t st = stock_fat_install(NULL);
                    if (st != STOCK_FAT_CLAIMED || !same(ref)) { CHECK(0, "cut %u then %u: %s", (unsigned)k, (unsigned)k2, stock_fat_strstate(st)); bad++; }
                    cuts++;
                }
                memcpy(mem, start, CHIP); power_on(); budget = (int32_t)k; torn = t; rng = 0x12345678u + k;
                stock_fat_install(NULL); power_on();
            }
            counters_reset();
            stock_fat_state_t st = stock_fat_install(NULL);
            if (st != STOCK_FAT_CLAIMED || !same(ref)) {
                CHECK(0, "cut at op %u (%s): recovery %s, image %s", (unsigned)k, t ? "torn" : "clean",
                      stock_fat_strstate(st), same(ref) ? "same" : "differs");
                bad++;
            }
            /* the recovery redoes at most the sector that was cut, never the
             * sectors already finished (each is one more erase of stock's FAT) */
            if (!nested && k + ops > total + SECTOR_OPS) {
                CHECK(0, "cut at op %u: recovery took %u ops", (unsigned)k, (unsigned)ops); bad++;
            }
        }
    printf("      %u ops per install, %u cuts\n", (unsigned)total, cuts);
}
static uint8_t *fresh_image(root_kind_t root, bool tail_erased, bool with_file)
{
    make_volume(root, tail_erased);
    if (with_file) add_file("SHOT1   BMP", 40, 10);
    return snap();
}
static void test_power_cut_mkfs(void)
{
    uint8_t *s = fresh_image(ROOT_ZERO, false, true); sweep(s, reference[0], true); free(s);
}
static void test_power_cut_unit2(void)
{
    uint8_t *s = fresh_image(ROOT_ERASED, true, false); sweep(s, reference[1], false); free(s);
}

/* ── after a reformat: the log lets the install take our data back ──── */
static uint8_t *reclaim_start, *reclaim_ref;   /* unit #2's volume, data in, reformatted */

static void test_reclaim_after_reformat(void)
{
    uint32_t det = 1;
    memcpy(mem, reference[1], CHIP); fill_regions(); power_on();
    CHECK(stock_fat_confirm(), "claimed unit not confirmed");
    uint8_t d[16]; memset(d, 0x5A, sizeof d);   /* and a write through the layer */
    CHECK(flash_region_erase(FLASH_REGION_BUSDATA, 0x10000u, FLASH_REGION_SECTOR_SIZE) == FLASH_REGION_OK &&
          flash_region_write(FLASH_REGION_BUSDATA, 0x10000u, d, sizeof d) == FLASH_REGION_OK, "write busdata");
    reformat(ROOT_ERASED, true);
    power_on(); counters_reset();
    uint8_t *s = snap();
    CHECK(!stock_fat_confirm() && !flash_regions_claimed(), "a reformatted volume unlocked the regions");
    CHECK(flash_region_write(FLASH_REGION_BUSDATA, 0x20000u, d, sizeof d) == FLASH_REGION_ERR_READ_ONLY, "locked");
    CHECK(stock_fat_check(&det) == STOCK_FAT_FREE && ops == 0u, "reformatted: %s", stock_fat_strstate(stock_fat_check(&det)));
    stock_fat_state_t st = stock_fat_install(&det);
    CHECK(st == STOCK_FAT_CLAIMED && det == 0u, "re-claim: %s (det %u)", stock_fat_strstate(st), (unsigned)det);
    CHECK(erases == SFAT_NUM_FATS * SFAT_SECTORS_PER_FAT,
          "re-claim took %u erases: one per FAT sector, none in the log", (unsigned)erases);
    CHECK(regions_same(s), "the re-claim changed our data");
    check_installed(s, 2u);
    counters_reset();
    CHECK(stock_fat_install(&det) == STOCK_FAT_CLAIMED && ops == 0u, "second install wrote (%u ops)", (unsigned)ops);
    power_on();
    CHECK(stock_fat_confirm() && flash_region_write(FLASH_REGION_BUSDATA, 0x10000u, d, sizeof d) == FLASH_REGION_OK,
          "re-claimed regions not writable after a reboot");
    reclaim_start = s; reclaim_ref = snap();
}

/* what the log does not vouch for is refused, writing nothing */
static void refuse_case(const char *what, stock_fat_state_t want, uint32_t want_det)
{
    uint32_t det = 0;
    power_on(); counters_reset();
    uint8_t *s = snap();
    stock_fat_state_t st = stock_fat_install(&det);
    CHECK(st == want && det == want_det && ops == 0u && same(s) && !flash_regions_claimed(),
          "%s: %s (det 0x%X), %u ops", what, stock_fat_strstate(st), (unsigned)det, (unsigned)ops);
    free(s);
}
static void test_reclaim_refusals(void)
{
    memcpy(mem, reclaim_start, CHIP); log_blank();
    refuse_case("no record", STOCK_FAT_NOT_BLANK, CLAIMED_START);
    memcpy(mem, reclaim_start, CHIP); log_blank(); rec_put(0, 2u, CLAIMED_END, REC_OPEN);
    refuse_case("an open record only", STOCK_FAT_NOT_BLANK, CLAIMED_START);
    memcpy(mem, reclaim_start, CHIP); log_blank(); rec_put(0, 2u, CLAIMED_END, 0x0000FF00u);
    refuse_case("a DONE cut half way", STOCK_FAT_NOT_BLANK, CLAIMED_START);
    memcpy(mem, reclaim_start, CHIP); log_blank(); rec_put(0, 1u, CLAIMED_END, REC_DONE);
    refuse_case("a record of another version", STOCK_FAT_NOT_BLANK, CLAIMED_START);
    memcpy(mem, reclaim_start, CHIP); log_blank(); rec_put(0, 2u, CLAIMED_END - FLASH_REGION_SECTOR_SIZE, REC_DONE);
    refuse_case("a record of another span", STOCK_FAT_NOT_BLANK, CLAIMED_START);
    memcpy(mem, reclaim_start, CHIP); log_blank(); memset(mem + LOG_AT, 0x00, FLASH_REGION_SECTOR_SIZE);
    refuse_case("a log of zeros", STOCK_FAT_NOT_BLANK, CLAIMED_START);
    /* a DONE record, but stock saved a file in the span since the reformat */
    memcpy(mem, reclaim_start, CHIP); add_file("SHOT6   BMP", 1500, 3);
    refuse_case("a stock file over our data", STOCK_FAT_IN_USE, 1500u);
    /* a DONE record is no journal: stock cut between its own two FAT writes */
    memcpy(mem, reclaim_start, CHIP); add_file("SHOT7   BMP", 40, 3);
    for (uint32_t n = 40u; n < 43u; n++) {
        uint8_t *f = mem + fat_at(1) + n * 3u / 2u;
        if (n & 1u) { f[0] &= 0x0Fu; f[1] = 0; } else { f[0] = 0; f[1] &= 0xF0u; }
    }
    refuse_case("stock's tear with a DONE record", STOCK_FAT_INCONSISTENT, 0u);
    /* a full log with a DONE record and no free slot: not reached by our own
     * writes (every install leaves a slot), refused rather than erased */
    memcpy(mem, reclaim_start, CHIP); log_blank(); rec_put(0, 2u, CLAIMED_END, REC_DONE);
    memset(mem + LOG_AT + REC_BYTES, 0x00, FLASH_REGION_SECTOR_SIZE - REC_BYTES);
    refuse_case("a DONE record and a full log", STOCK_FAT_IO, 0u);
}

/* marks a firmware before the log wrote, our data in the regions: the install
 * writes the record alone */
static uint8_t *migrate_start, *migrate_ref;
static void test_marks_without_record(void)
{
    uint32_t det = 1;
    memcpy(mem, reference[1], CHIP); fill_regions(); log_blank();
    power_on(); counters_reset();
    uint8_t *s = snap();
    CHECK(!stock_fat_confirm() && !flash_regions_claimed(), "marks without a record unlocked");
    CHECK(stock_fat_check(&det) == STOCK_FAT_UNRECORDED && ops == 0u, "check: %s", stock_fat_strstate(stock_fat_check(&det)));
    stock_fat_state_t st = stock_fat_install(&det);
    CHECK(st == STOCK_FAT_CLAIMED && det == 0u && erases == 0u && programs == 2u,
          "record: %s, %u erases, %u programs", stock_fat_strstate(st), (unsigned)erases, (unsigned)programs);
    CHECK(regions_same(s) && log_is(1u), "data or log");
    check_installed(s, 1u);
    power_on();
    CHECK(stock_fat_confirm(), "not confirmed after the record");
    migrate_start = s; migrate_ref = snap();
}

/* a full log starts again after the claim that filled it */
static uint8_t *full_start, *full_ref;
static void test_full_log(void)
{
    uint32_t det = 1;
    /* re-claim with one free slot left: the record takes it, then the log
     * starts again with that claim's record alone */
    memcpy(mem, reclaim_start, CHIP);
    for (uint32_t n = 0; n + 1u < LOG_SLOTS; n++) rec_put(n, 2u, CLAIMED_END, REC_DONE);
    power_on(); counters_reset();
    uint8_t *s = snap();
    stock_fat_state_t st = stock_fat_install(&det);
    CHECK(st == STOCK_FAT_CLAIMED && erases == SFAT_NUM_FATS * SFAT_SECTORS_PER_FAT + 1u,
          "re-claim into the last slot: %s, %u erases", stock_fat_strstate(st), (unsigned)erases);
    CHECK(regions_same(s) && log_is(1u), "the log did not start again");
    full_start = s; full_ref = snap();
    /* marked, every slot DONE (a firmware that let it fill): the install starts it again */
    memcpy(mem, full_ref, CHIP);
    for (uint32_t n = 0; n < LOG_SLOTS; n++) rec_put(n, 2u, CLAIMED_END, REC_DONE);
    power_on(); counters_reset();
    CHECK(stock_fat_confirm(), "a full log of DONE records is still ours");
    CHECK(stock_fat_install(&det) == STOCK_FAT_CLAIMED && erases == 1u && same(full_ref), "full DONE log");
    /* marked, no record, one free slot left at the very end: the record must
     * not take it (the next claim would find no room); the log starts again */
    memcpy(mem, full_ref, CHIP);
    memset(mem + LOG_AT, 0x00, FLASH_REGION_SECTOR_SIZE - REC_BYTES);
    memset(mem + LOG_AT + FLASH_REGION_SECTOR_SIZE - REC_BYTES, 0xFF, REC_BYTES);
    power_on(); counters_reset();
    CHECK(stock_fat_check(&det) == STOCK_FAT_UNRECORDED, "one free slot: not UNRECORDED");
    CHECK(stock_fat_install(&det) == STOCK_FAT_CLAIMED && erases == 1u && same(full_ref),
          "record into the last free slot (%u erases)", (unsigned)erases);
    /* a log of something else and blank regions: nothing of ours to keep, erased */
    make_volume(ROOT_ERASED, true); memset(mem + LOG_AT, 0x00, FLASH_REGION_SECTOR_SIZE);
    power_on(); counters_reset();
    CHECK(stock_fat_install(&det) == STOCK_FAT_CLAIMED && same(reference[1]),
          "a foreign log over blank regions not started again");
}

static void test_power_cut_reclaim(void)  { sweep(reclaim_start, reclaim_ref, true); }
static void test_power_cut_migrate(void)  { sweep(migrate_start, migrate_ref, true); }
static void test_power_cut_full_log(void) { sweep(full_start, full_ref, false); }

int main(void)
{
    mem = malloc(CHIP);
    if (mem == NULL) return 2;
    power_on();
    FIRST = stock_fat_claim_first_cluster(); LAST = stock_fat_claim_last_cluster();
    run("geometry: regions, span, clusters", test_geometry);
    run("unclaimed regions and the stock FAT refuse every general path", test_unclaimed_refuses);
    run("install on a formatted volume with a stock file below the span", test_install_mkfs_volume);
    run("install on unit #2's volume (erased root, erased FAT tail)", test_install_unit2_volume);
    run("refusals write nothing: in use, not blank, foreign, inconsistent", test_refusals);
    run("power cut at every op (and a second cut in the recovery)", test_power_cut_mkfs);
    run("power cut at every op, unit #2's volume", test_power_cut_unit2);
    run("re-claim after a reformat keeps our data", test_reclaim_after_reformat);
    run("re-claim refusals write nothing: no record, open, other span, stock file", test_reclaim_refusals);
    run("marks without a record: the install writes the record alone", test_marks_without_record);
    run("a full log starts again after the claim that filled it", test_full_log);
    run("power cut at every op of a re-claim (and a second cut)", test_power_cut_reclaim);
    run("power cut at every op of the record alone (and a second cut)", test_power_cut_migrate);
    run("power cut at every op of a claim that starts the log again", test_power_cut_full_log);
    const char *img = getenv("SFAT_IMAGE");
    if (img != NULL && reference[0] != NULL) {
        FILE *f = fopen(img, "wb");
        if (f == NULL || fwrite(reference[0] + VOL, 1, CHIP - VOL, f) != CHIP - VOL) { printf("cannot write %s\n", img); return 2; }
        fclose(f); printf("wrote %s\n", img);
    }
    printf("\n%d tests, %d failed\n", tests_run, tests_failed);
    return tests_failed ? 1 : 0;
}
