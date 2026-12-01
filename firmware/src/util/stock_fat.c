/*
 * stock_fat.c — see stock_fat.h. Plain C over the region layer.
 */
#include "stock_fat.h"

#include <stddef.h>
#include <string.h>

/* FAT bytes are read in chunks of whole 12-bit entry pairs (3 bytes = 2
 * entries), so an entry never straddles two reads; 85 pairs fit a page. */
#define SFAT_PAIR_BYTES     3u
#define SFAT_CHUNK          (85u * SFAT_PAIR_BYTES)   /* 255 */
#define SFAT_ERASED         0xFFu

_Static_assert(SFAT_CHUNK <= FLASH_REGION_PAGE_SIZE, "chunk larger than the page buffers");
_Static_assert(SFAT_BYTES_PER_SECTOR == FLASH_REGION_SECTOR_SIZE,
               "a FAT sector must be one erase sector");
_Static_assert(SFAT_CLUSTERS < 4085u, "not FAT12 by cluster count");

/* Static, not on the stack: the shell task that runs the install has 2 KB. */
static uint8_t s_one[FLASH_REGION_PAGE_SIZE];
static uint8_t s_two[FLASH_REGION_PAGE_SIZE];

const char *stock_fat_strstate(stock_fat_state_t s)
{
    switch (s) {
    case STOCK_FAT_CLAIMED:      return "claimed";
    case STOCK_FAT_FREE:         return "free (not claimed yet)";
    case STOCK_FAT_INTERRUPTED:  return "install interrupted";
    case STOCK_FAT_UNRECORDED:   return "marked, but our record is missing or open";
    case STOCK_FAT_IN_USE:       return "a stock file holds a cluster of the span";
    case STOCK_FAT_NOT_BLANK:    return "free in the FAT but not blank";
    case STOCK_FAT_FOREIGN:      return "boot sector is not stock's 2: geometry";
    case STOCK_FAT_INCONSISTENT: return "the FAT copies disagree";
    case STOCK_FAT_IO:           return "flash io error";
    }
    return "unknown";
}

uint32_t stock_fat_claim_start(void)
{
    const flash_region_t *r = flash_region_get(SFAT_CLAIM_FIRST_REGION);
    return (r != NULL) ? r->start : 0u;
}

static uint32_t data_base(void)
{
    const flash_region_t *r = flash_region_get(SFAT_REGION);
    return (r != NULL) ? r->start + SFAT_DATA_OFFSET : 0u;
}

uint32_t stock_fat_claim_first_cluster(void)
{
    return SFAT_FIRST_CLUSTER + (stock_fat_claim_start() - data_base()) / SFAT_CLUSTER_SIZE;
}

uint32_t stock_fat_claim_last_cluster(void)
{
    return SFAT_FIRST_CLUSTER + SFAT_CLUSTERS - 1u;
}

static bool in_claim(uint32_t n, uint32_t first, uint32_t last)
{
    return n >= first && n <= last;
}

/* Byte idx of a FAT copy with the claimed entries set to value v. Byte 3k
 * holds entry 2k's bits 0-7; byte 3k+1 entry 2k's bits 8-11 (low nibble) and
 * entry 2k+1's bits 0-3 (high nibble); byte 3k+2 entry 2k+1's bits 4-11. */
static uint8_t set_byte(uint8_t b, uint32_t idx, uint32_t first, uint32_t last, uint16_t v)
{
    const uint32_t e0 = (idx / SFAT_PAIR_BYTES) * 2u, e1 = e0 + 1u;
    switch (idx % SFAT_PAIR_BYTES) {
    case 0u:
        return in_claim(e0, first, last) ? (uint8_t)(v & 0xFFu) : b;
    case 1u: {
        uint8_t lo = in_claim(e0, first, last) ? (uint8_t)((v >> 8) & 0x0Fu) : (uint8_t)(b & 0x0Fu);
        uint8_t hi = in_claim(e1, first, last) ? (uint8_t)(v & 0x0Fu) : (uint8_t)(b >> 4);
        return (uint8_t)(lo | (hi << 4));
    }
    default:
        return in_claim(e1, first, last) ? (uint8_t)((v >> 4) & 0xFFu) : b;
    }
}

static uint8_t mark_byte(uint8_t b, uint32_t idx, uint32_t first, uint32_t last)
{
    return set_byte(b, idx, first, last, SFAT_BAD);
}

/* NOR only moves a bit 0 -> 1 by erasing and 1 -> 0 by programming, so a byte
 * cut in the middle of either still has every 1 bit of where it came from (an
 * erase) or of where it was going (a program over erased flash). */
static bool has_bits_of(uint8_t now, uint8_t ref) { return (uint8_t)(now & ref) == ref; }

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static stock_fat_state_t check_boot_sector(void)
{
    uint8_t *b = s_one;
    if (flash_region_read(SFAT_REGION, 0u, b, FLASH_REGION_PAGE_SIZE) != FLASH_REGION_OK ||
        flash_region_read(SFAT_REGION, FLASH_REGION_PAGE_SIZE, s_two, FLASH_REGION_PAGE_SIZE) != FLASH_REGION_OK) {
        return STOCK_FAT_IO;
    }
    /* BPB (FAT12/16 layout) at byte 11 */
    const bool ok = rd16(b + 11) == SFAT_BYTES_PER_SECTOR && b[13] == SFAT_SECTORS_PER_CLUSTER &&
                    rd16(b + 14) == SFAT_RESERVED_SECTORS && b[16] == SFAT_NUM_FATS &&
                    rd16(b + 17) == SFAT_ROOT_ENTRIES && rd16(b + 19) == SFAT_TOTAL_SECTORS &&
                    b[21] == SFAT_MEDIA && rd16(b + 22) == SFAT_SECTORS_PER_FAT &&
                    s_two[SFAT_BOOT_SIG_OFFSET - FLASH_REGION_PAGE_SIZE] == 0x55u &&
                    s_two[SFAT_BOOT_SIG_OFFSET - FLASH_REGION_PAGE_SIZE + 1u] == 0xAAu;
    return ok ? STOCK_FAT_CLAIMED : STOCK_FAT_FOREIGN;   /* CLAIMED here = "geometry ok" */
}

/* One pass over both FAT copies. "Span-free" below means: with the claimed
 * entries zeroed, so the span's own bits (0, BAD, or torn between) are left
 * out and only the rest of the FAT is compared. */
typedef struct {
    bool     equal;              /* FAT1 == FAT2                                  */
    bool     one_marked;         /* FAT1's claimed entries are all BAD            */
    bool     one_from_two;       /* each FAT1 byte has the 1 bits of span-free FAT2:
                                  * FAT1 is FAT2, or a rebuild of FAT1 from FAT2
                                  * was cut (an erase or a program in flight)     */
    bool     two_from_one;       /* the same with the copies swapped              */
    bool     two_span_ok;        /* FAT2's claimed entries are all 0 or BAD       */
    uint32_t two_first_in_use;   /* first claimed cluster FAT2 calls used         */
} fat_view_t;

static stock_fat_state_t view_fats(fat_view_t *v)
{
    const uint32_t first = stock_fat_claim_first_cluster(), last = stock_fat_claim_last_cluster();
    memset(v, 0, sizeof *v);
    v->equal = v->one_marked = v->one_from_two = v->two_from_one = v->two_span_ok = true;

    for (uint32_t off = 0; off < SFAT_FAT_BYTES; off += SFAT_CHUNK) {
        uint32_t n = SFAT_FAT_BYTES - off;
        if (n > SFAT_CHUNK) n = SFAT_CHUNK;
        if (flash_region_read(SFAT_REGION, SFAT_FAT_OFFSET(0) + off, s_one, n) != FLASH_REGION_OK ||
            flash_region_read(SFAT_REGION, SFAT_FAT_OFFSET(1) + off, s_two, n) != FLASH_REGION_OK) {
            return STOCK_FAT_IO;
        }
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t a = s_one[i], b = s_two[i];
            if (a != b)                                               v->equal = false;
            if (a != mark_byte(a, off + i, first, last))              v->one_marked = false;
            if (!has_bits_of(a, set_byte(b, off + i, first, last, 0u))) v->one_from_two = false;
            if (!has_bits_of(b, set_byte(a, off + i, first, last, 0u))) v->two_from_one = false;
        }
        for (uint32_t p = 0; p + SFAT_PAIR_BYTES <= n; p += SFAT_PAIR_BYTES) {
            const uint32_t e0 = ((off + p) / SFAT_PAIR_BYTES) * 2u;
            const uint16_t ent[2] = {
                (uint16_t)((s_two[p] | (s_two[p + 1] << 8)) & SFAT_ENTRY_MASK),
                (uint16_t)(((s_two[p + 1] >> 4) | (s_two[p + 2] << 4)) & SFAT_ENTRY_MASK),
            };
            for (uint32_t k = 0; k < 2u; k++) {
                if (in_claim(e0 + k, first, last) && ent[k] != 0u && ent[k] != SFAT_BAD &&
                    v->two_span_ok) {
                    v->two_span_ok = false;
                    v->two_first_in_use = e0 + k;
                }
            }
        }
    }
    return STOCK_FAT_CLAIMED;   /* = "read ok" */
}

/* The claim's log (stock_fat.h, THE CLAIM'S LOG): SFAT_LOG_SLOTS slots of one
 * record each in SFAT_LOG_REGION, appended in order. A record is written OPEN
 * (its state word left erased) before the first FAT erase and closed by
 * programming that word to SFAT_RECORD_DONE once the marks are verified, so
 * neither step needs an erase. */
typedef struct {
    int32_t last;        /* slot of the newest valid record, -1 if none          */
    bool    last_done;   /* ... and it is DONE: no install of ours is open        */
    bool    owned;       /* some record is DONE: the span was ours, data and all  */
    int32_t next;        /* first slot after last that takes a new record (erased,
                          * or a cut write of one), -1 if none                    */
    int32_t next2;       /* the second such slot, -1 if none                      */
} claim_log_t;

/* End of the CLAIMED regions (they follow each other from the first). */
static uint32_t claimed_end(void)
{
    uint32_t end = stock_fat_claim_start();
    for (uint32_t id = SFAT_CLAIM_FIRST_REGION; id < FLASH_REGION_COUNT; id++) {
        const flash_region_t *r = flash_region_get((flash_region_id_t)id);
        if (r == NULL || r->kind != FLASH_REGION_KIND_CLAIMED) break;
        end = r->start + r->length;
    }
    return end;
}

/* The record this firmware writes, OPEN. Words 0-3 are the version-1 journal. */
static void record_open(uint32_t rec[SFAT_RECORD_WORDS])
{
    rec[0] = SFAT_RECORD_MAGIC;
    rec[1] = stock_fat_claim_first_cluster();
    rec[2] = stock_fat_claim_last_cluster();
    rec[3] = ~SFAT_RECORD_MAGIC;
    rec[4] = SFAT_RECORD_VERSION;
    rec[5] = stock_fat_claim_start();
    rec[6] = claimed_end();
    rec[SFAT_RECORD_STATE] = SFAT_RECORD_OPEN;
}

static stock_fat_state_t log_scan(claim_log_t *log)
{
    uint32_t want[SFAT_RECORD_WORDS];
    record_open(want);
    const uint8_t *w = (const uint8_t *)want;
    log->last = -1; log->last_done = false; log->owned = false; log->next = -1; log->next2 = -1;
    for (uint32_t pg = 0; pg < FLASH_REGION_SECTOR_SIZE; pg += FLASH_REGION_PAGE_SIZE) {
        if (flash_region_read(SFAT_LOG_REGION, pg, s_one, FLASH_REGION_PAGE_SIZE) != FLASH_REGION_OK) {
            return STOCK_FAT_IO;
        }
        for (uint32_t o = 0; o < FLASH_REGION_PAGE_SIZE; o += SFAT_RECORD_BYTES) {
            const int32_t slot = (int32_t)((pg + o) / SFAT_RECORD_BYTES);
            const uint8_t *p = s_one + o;
            if (memcmp(p, w, SFAT_RECORD_STATE * sizeof want[0]) == 0) {
                uint32_t state;
                memcpy(&state, p + SFAT_RECORD_STATE * sizeof want[0], sizeof state);
                log->last = slot;
                log->last_done = state == SFAT_RECORD_DONE;
                log->owned |= log->last_done;
                log->next = log->next2 = -1;
                continue;
            }
            bool takes = true;
            for (uint32_t i = 0; i < SFAT_RECORD_BYTES && takes; i++) takes = has_bits_of(p[i], w[i]);
            if (takes && log->next < 0) log->next = slot;
            else if (takes && log->next2 < 0) log->next2 = slot;
        }
    }
    return STOCK_FAT_CLAIMED;   /* = "read ok" */
}

/* Open a record in the next free slot. When none is left the log is erased
 * first, but only when the caller says what it holds may go (may_erase). */
static stock_fat_state_t log_open(claim_log_t *log, bool may_erase)
{
    uint32_t rec[SFAT_RECORD_WORDS];
    record_open(rec);
    if (log->next < 0) {
        if (!may_erase || flash_region_reset(SFAT_LOG_REGION) != FLASH_REGION_OK) return STOCK_FAT_IO;
        log->next = 0;
    }
    if (flash_region_write(SFAT_LOG_REGION, (uint32_t)log->next * SFAT_RECORD_BYTES, rec,
                           sizeof rec) != FLASH_REGION_OK) {
        return STOCK_FAT_IO;
    }
    log->last = log->next;
    log->last_done = false;
    log->next = log->next2;
    log->next2 = -1;   /* unknown until the next scan, and not needed before it */
    return STOCK_FAT_CLAIMED;
}

/* The marks are verified on both copies: close the newest record, so that it
 * is DONE with a free slot after it for the next claim (a reformat must always
 * find room). Without one, this claim's record starts the log again: the marks
 * make the span ours whatever the log says, so here, and only here, a log
 * holding a DONE record may be erased; a cut after the erase reads UNRECORDED
 * and the next install writes the record again. */
static stock_fat_state_t log_close(claim_log_t *log)
{
    const uint32_t done = SFAT_RECORD_DONE;
    if (log->last >= 0 && log->next >= 0) {
        /* the newest record (open or DONE) can stay where it is */
    } else if (log->last < 0 && log->next2 >= 0) {
        /* no record (marks written by a firmware before the log): open one */
        if (log_open(log, false) != STOCK_FAT_CLAIMED) return STOCK_FAT_IO;
    } else {
        if (flash_region_reset(SFAT_LOG_REGION) != FLASH_REGION_OK) return STOCK_FAT_IO;
        log->last = -1; log->last_done = false; log->next = 0; log->next2 = 1;
        if (log_open(log, false) != STOCK_FAT_CLAIMED) return STOCK_FAT_IO;
    }
    if (log->last_done) return STOCK_FAT_CLAIMED;
    if (flash_region_write(SFAT_LOG_REGION, (uint32_t)log->last * SFAT_RECORD_BYTES +
                           SFAT_RECORD_STATE * sizeof done, &done, sizeof done) != FLASH_REGION_OK) {
        return STOCK_FAT_IO;
    }
    log->last_done = log->owned = true;
    return STOCK_FAT_CLAIMED;
}

typedef enum { PLAN_NONE, PLAN_BOTH, PLAN_SECOND } plan_t;

static stock_fat_state_t classify(plan_t *plan, claim_log_t *log, uint32_t *detail)
{
    fat_view_t v;
    stock_fat_state_t st = check_boot_sector();
    *plan = PLAN_NONE;
    if (st != STOCK_FAT_CLAIMED) return st;
    st = view_fats(&v);
    if (st != STOCK_FAT_CLAIMED) return st;
    st = log_scan(log);
    if (st != STOCK_FAT_CLAIMED) return st;

    if (v.equal && v.one_marked) return log->last_done ? STOCK_FAT_CLAIMED : STOCK_FAT_UNRECORDED;
    if (v.equal) {
        if (!v.two_span_ok) {
            if (detail != NULL) *detail = v.two_first_in_use;
            return STOCK_FAT_IN_USE;
        }
        *plan = PLAN_BOTH;
        return STOCK_FAT_FREE;
    }
    /* Copies that differ are finished only as an install of ours: its record
     * open. A DONE record is never a journal. */
    if (log->last < 0 || log->last_done) return STOCK_FAT_INCONSISTENT;
    /* Interrupted installs. FAT1 is rebuilt first and in ascending pages, so
     * once its claimed entries are all BAD everything before them is written
     * too, and only FAT2 is left (its copy from FAT1 may have been cut). */
    if (v.one_marked && v.two_from_one) {
        *plan = PLAN_SECOND;
        return STOCK_FAT_INTERRUPTED;
    }
    /* FAT1 cut while being rebuilt from FAT2, which is still the original. */
    if (v.two_span_ok && v.one_from_two) {
        *plan = PLAN_BOTH;
        return STOCK_FAT_INTERRUPTED;
    }
    return STOCK_FAT_INCONSISTENT;
}

/* An empty directory's cluster: "." pointing at this cluster, "..", and
 * nothing else (zeros), the FAT calling it free (stock_fat.h): no file's data,
 * so it does not block the claim. */
static stock_fat_state_t empty_dir_cluster(flash_region_id_t id, uint32_t off, uint32_t cluster,
                                           bool *empty)
{
    static const char DOT[11] = { '.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' };
    static const char DOTDOT[11] = { '.', '.', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' };
    *empty = false;
    for (uint32_t pg = 0; pg < SFAT_CLUSTER_SIZE; pg += FLASH_REGION_PAGE_SIZE) {
        if (flash_region_read(id, off + pg, s_two, FLASH_REGION_PAGE_SIZE) != FLASH_REGION_OK) {
            return STOCK_FAT_IO;
        }
        uint32_t i = 0;
        if (pg == 0u) {
            const uint8_t *dot = s_two, *up = s_two + SFAT_DIRENT_SIZE;
            if (memcmp(dot, DOT, sizeof DOT) != 0 || memcmp(up, DOTDOT, sizeof DOTDOT) != 0 ||
                dot[SFAT_DIRENT_ATTR] != SFAT_ATTR_DIR || up[SFAT_DIRENT_ATTR] != SFAT_ATTR_DIR ||
                rd16(dot + SFAT_DIRENT_CLUSTER) != cluster) {
                return STOCK_FAT_FREE;
            }
            i = 2u * SFAT_DIRENT_SIZE;
        }
        for (; i < FLASH_REGION_PAGE_SIZE; i++) {
            if (s_two[i] != 0u) return STOCK_FAT_FREE;
        }
    }
    *empty = true;
    return STOCK_FAT_FREE;
}

/* The claimed regions hold nothing: erased, or an empty directory's cluster.
 * *stubs counts the latter. */
static stock_fat_state_t check_blank(uint32_t *detail, uint32_t *stubs)
{
    *stubs = 0u;
    for (uint32_t id = SFAT_CLAIM_FIRST_REGION; id < FLASH_REGION_COUNT; id++) {
        const flash_region_t *r = flash_region_get((flash_region_id_t)id);
        if (r == NULL || r->kind != FLASH_REGION_KIND_CLAIMED) break;
        for (uint32_t cl = 0; cl < r->length; cl += SFAT_CLUSTER_SIZE) {
            for (uint32_t pg = 0; pg < SFAT_CLUSTER_SIZE; pg += FLASH_REGION_PAGE_SIZE) {
                if (flash_region_read((flash_region_id_t)id, cl + pg, s_one, FLASH_REGION_PAGE_SIZE) != FLASH_REGION_OK) {
                    return STOCK_FAT_IO;
                }
                uint32_t i = 0;
                while (i < FLASH_REGION_PAGE_SIZE && s_one[i] == SFAT_ERASED) i++;
                if (i == FLASH_REGION_PAGE_SIZE) continue;
                const uint32_t addr = r->start + cl;
                bool empty = false;
                stock_fat_state_t st = empty_dir_cluster((flash_region_id_t)id, cl,
                    SFAT_FIRST_CLUSTER + (addr - data_base()) / SFAT_CLUSTER_SIZE, &empty);
                if (st != STOCK_FAT_FREE) return st;
                if (!empty) {
                    if (detail != NULL) *detail = addr + pg + i;
                    return STOCK_FAT_NOT_BLANK;
                }
                (*stubs)++;
                break;
            }
        }
    }
    return STOCK_FAT_FREE;
}

stock_fat_state_t stock_fat_check(uint32_t *detail)
{
    plan_t plan;
    claim_log_t log;
    return classify(&plan, &log, detail);
}

bool stock_fat_confirm(void)
{
    plan_t plan;
    claim_log_t log;
    const bool ok = classify(&plan, &log, NULL) == STOCK_FAT_CLAIMED;
    flash_regions_set_claimed(ok);
    return ok;
}

/* Rebuild FAT copy dst as mark(FAT copy src), a sector at a time; a sector that
 * already holds its target is left alone. */
static stock_fat_state_t rebuild(uint32_t dst, uint32_t src)
{
    const uint32_t first = stock_fat_claim_first_cluster(), last = stock_fat_claim_last_cluster();
    for (uint32_t sec = 0; sec < SFAT_SECTORS_PER_FAT; sec++) {
        const uint32_t base = sec * SFAT_BYTES_PER_SECTOR;
        bool same = true;
        for (uint32_t pg = 0; pg < SFAT_BYTES_PER_SECTOR && same; pg += FLASH_REGION_PAGE_SIZE) {
            if (flash_region_read(SFAT_REGION, SFAT_FAT_OFFSET(src) + base + pg, s_one, FLASH_REGION_PAGE_SIZE) != FLASH_REGION_OK ||
                flash_region_read(SFAT_REGION, SFAT_FAT_OFFSET(dst) + base + pg, s_two, FLASH_REGION_PAGE_SIZE) != FLASH_REGION_OK) {
                return STOCK_FAT_IO;
            }
            for (uint32_t i = 0; i < FLASH_REGION_PAGE_SIZE; i++) {
                if (s_two[i] != mark_byte(s_one[i], base + pg + i, first, last)) { same = false; break; }
            }
        }
        if (same) continue;
        if (flash_region_stock_fat_erase(SFAT_REGION, SFAT_FAT_OFFSET(dst) + base) != FLASH_REGION_OK) {
            return STOCK_FAT_IO;
        }
        for (uint32_t pg = 0; pg < SFAT_BYTES_PER_SECTOR; pg += FLASH_REGION_PAGE_SIZE) {
            if (flash_region_read(SFAT_REGION, SFAT_FAT_OFFSET(src) + base + pg, s_one, FLASH_REGION_PAGE_SIZE) != FLASH_REGION_OK) {
                return STOCK_FAT_IO;
            }
            for (uint32_t i = 0; i < FLASH_REGION_PAGE_SIZE; i++) {
                s_one[i] = mark_byte(s_one[i], base + pg + i, first, last);
            }
            if (flash_region_stock_fat_write(SFAT_REGION, SFAT_FAT_OFFSET(dst) + base + pg, s_one,
                                             FLASH_REGION_PAGE_SIZE) != FLASH_REGION_OK) {
                return STOCK_FAT_IO;
            }
        }
    }
    return STOCK_FAT_CLAIMED;   /* = "done" */
}

stock_fat_state_t stock_fat_install(uint32_t *detail)
{
    plan_t plan;
    claim_log_t log;
    uint32_t stubs = 0u;
    stock_fat_state_t st = classify(&plan, &log, detail);
    if (st == STOCK_FAT_CLAIMED || st == STOCK_FAT_UNRECORDED) {
        /* marked: ours already; what is left is the record (none, or open) */
        if (log_close(&log) != STOCK_FAT_CLAIMED) return STOCK_FAT_IO;
        if (detail != NULL) *detail = 0u;
        return stock_fat_confirm() ? STOCK_FAT_CLAIMED : STOCK_FAT_INCONSISTENT;
    }
    if (st != STOCK_FAT_FREE && st != STOCK_FAT_INTERRUPTED) return st;
    /* Every path that writes: the regions hold nothing, or a record says they
     * were ours (a reformat dropped the marks, not our data). They stay locked
     * until the claim is confirmed, so an interrupted install of ours finds
     * them as it left them. */
    if (!log.owned) {
        st = check_blank(detail, &stubs);
        if (st != STOCK_FAT_FREE) return st;
    }
    /* The record is open before the first FAT erase: reuse the one a cut left
     * open, or open one (a full log may go only if no record in it is DONE). */
    if (log.last < 0 || log.last_done) {
        if (log_open(&log, !log.owned) != STOCK_FAT_CLAIMED) return STOCK_FAT_IO;
    }
    if (plan == PLAN_BOTH) {
        st = rebuild(0u, 1u);
        if (st != STOCK_FAT_CLAIMED) return st;
    }
    st = rebuild(1u, 0u);
    if (st != STOCK_FAT_CLAIMED) return st;
    if (classify(&plan, &log, NULL) != STOCK_FAT_UNRECORDED) return STOCK_FAT_INCONSISTENT;
    if (log_close(&log) != STOCK_FAT_CLAIMED) return STOCK_FAT_IO;
    if (!stock_fat_confirm()) return STOCK_FAT_INCONSISTENT;
    if (detail != NULL) *detail = stubs;
    return STOCK_FAT_CLAIMED;
}
