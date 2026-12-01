#include "fpga_cores.h"
#include "cal_backup_core.h"   /* the project's one CRC32 */
#include <string.h>

_Static_assert(FCORE_FAMILY_CAN == 0x01, "the CAN family is the CAN core's E2 family byte");
_Static_assert(FPGA_CAN_ID_FAM_BUS < FCORE_FAMILY_CAPTURE && FPGA_CAN_ID_FAM_CAN < FCORE_FAMILY_CAPTURE,
               "the bus cores' E2 family bytes stay below the capture family");
_Static_assert(FCORE_ENTRIES * FCORE_ENTRY_SPAN <= FCORE_REGION_LEN, "entries leave the region");
_Static_assert(FCORE_ENTRIES < FCORE_ENTRY_AUTO, "an entry number collides with AUTO");
_Static_assert(FCORE_ENTRY_SPAN % FLASH_REGION_SECTOR_SIZE == 0 && FCORE_DATA_OFFSET % FLASH_REGION_SECTOR_SIZE == 0,
               "entries and payloads start on sectors");
_Static_assert(FCORE_HDR_LEN <= FLASH_REGION_PAGE_SIZE, "the header is one program");

/* Header field offsets (the layout in fpga_cores.h). */
enum { H_MAGIC = 0, H_VERSION = 4, H_FLAGS = 6, H_LEN = 8, H_CRC = 12, H_SEQ = 16, H_FAMILY = 20, H_NAME = 24,
       H_CRC_AT = 60 };
#define READ_BUF 256u                     /* bytes per read when a payload is checked */
#define TICK_EVERY 0x4000u                /* ... and a tick every 16 KB of it */

static void put32(uint8_t *p, uint32_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static void put16(uint8_t *p, uint32_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24; }
static uint32_t get16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1]<<8; }

static void do_tick(void (*tick)(void)) { if (tick) tick(); }

static const struct { uint8_t value; const char *name; } families[] = {
    { FCORE_FAMILY_BUS,     "bus"     },
    { FCORE_FAMILY_CAN,     "can"     },
    { FCORE_FAMILY_CAPTURE, "capture" },
};
#define N_FAMILIES (sizeof families / sizeof families[0])
#define FAMILY_NUM_MAX 0xFFu              /* a family number is one header byte */

const char *fcore_status_str(fcore_status_t st)
{
    switch (st) {
    case FCORE_OK:             return "ok";
    case FCORE_ERR_NOT_READY:  return "flash region layer not ready";
    case FCORE_ERR_UNCLAIMED:  return "the fpgacores region is not claimed on this unit (flash claim install CONFIRM)";
    case FCORE_ERR_IO:         return "flash io error or busy";
    case FCORE_ERR_BAD_ARG:    return "bad argument or no upload in progress";
    case FCORE_ERR_SEQUENCE:   return "chunk offset out of sequence";
    case FCORE_ERR_INCOMPLETE: return "upload incomplete";
    case FCORE_ERR_CRC:        return "CRC mismatch";
    case FCORE_ERR_NONE:       return "no valid core stored";
    case FCORE_ERR_FULL:       return "no free entry: the store holds other families' cores (clear one or name the entry)";
    case FCORE_STATUS_COUNT:   break;
    }
    return "unknown";
}

bool fcore_family_known(uint8_t family)
{
    return fcore_family_name(family) != NULL;
}

const char *fcore_family_name(uint8_t family)
{
    for (uint32_t i = 0; i < N_FAMILIES; i++) if (families[i].value == family) return families[i].name;
    return NULL;
}

bool fcore_family_parse(const char *s, fcore_family_t *out)
{
    if (s == NULL || out == NULL || *s == '\0') return false;
    for (uint32_t i = 0; i < N_FAMILIES; i++)
        if (strcmp(s, families[i].name) == 0) { *out = (fcore_family_t)families[i].value; return true; }
    uint32_t v = 0;
    for (const char *p = s; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10u + (uint32_t)(*p - '0');
        if (v > FAMILY_NUM_MAX) return false;
    }
    if (!fcore_family_known((uint8_t)v)) return false;
    *out = (fcore_family_t)v;
    return true;
}

uint8_t fcore_sources(fcore_pick_t pick, bool stored, bool builtin, fcore_src_t out[FCORE_SOURCES_MAX])
{
    uint8_t n = 0u;
    if (stored && pick != FCORE_PICK_BUILTIN) out[n++] = FCORE_SRC_STORED;
    if (builtin && pick != FCORE_PICK_STORED) out[n++] = FCORE_SRC_BUILTIN;
    return n;
}

bool fcore_pick_parse(const char *s, fcore_pick_t *out)
{
    static const struct { const char *name; fcore_pick_t pick; } picks[] = {
        { "auto", FCORE_PICK_AUTO }, { "stored", FCORE_PICK_STORED }, { "builtin", FCORE_PICK_BUILTIN },
    };
    if (s == NULL || out == NULL) return false;
    for (uint32_t i = 0; i < sizeof picks / sizeof picks[0]; i++)
        if (strcmp(s, picks[i].name) == 0) { *out = picks[i].pick; return true; }
    return false;
}

void fcore_write_header(uint8_t out[FCORE_HDR_LEN], const fcore_info_t *info)
{
    memset(out, 0, FCORE_HDR_LEN);
    put32(out + H_MAGIC, FCORE_MAGIC);
    put16(out + H_VERSION, FCORE_VERSION);
    put16(out + H_FLAGS, info->boot ? FCORE_FLAG_BOOT : 0u);
    put32(out + H_LEN, info->len);
    put32(out + H_CRC, info->crc);
    put32(out + H_SEQ, info->seq);
    out[H_FAMILY] = info->family;
    for (uint32_t i = 0; i < FCORE_NAME_LEN && info->name[i] != '\0'; i++) out[H_NAME + i] = (uint8_t)info->name[i];
    put32(out + H_CRC_AT, cal_backup_crc32(out, H_CRC_AT));
}

void fcore_classify_header(const uint8_t hdr[FCORE_HDR_LEN], uint8_t entry, fcore_info_t *info)
{
    memset(info, 0, sizeof *info);
    info->entry = entry;
    bool blank = true;
    for (uint32_t i = 0; i < FCORE_HDR_LEN; i++) if (hdr[i] != 0xFFu) { blank = false; break; }
    if (blank) { info->state = FCORE_EMPTY; return; }
    info->state = FCORE_DAMAGED;
    if (get32(hdr + H_MAGIC) != FCORE_MAGIC) return;
    if (get32(hdr + H_CRC_AT) != cal_backup_crc32(hdr, H_CRC_AT)) return;
    if (get16(hdr + H_VERSION) != FCORE_VERSION) return;
    const uint32_t len = get32(hdr + H_LEN);
    if (len == 0u || len > FCORE_MAX_LEN) return;
    info->state = FCORE_VALID;
    info->len = len;
    info->crc = get32(hdr + H_CRC);
    info->seq = get32(hdr + H_SEQ);
    info->family = hdr[H_FAMILY];
    info->boot = (get16(hdr + H_FLAGS) & FCORE_FLAG_BOOT) != 0u;
    memcpy(info->name, hdr + H_NAME, FCORE_NAME_LEN);
    info->name[FCORE_NAME_LEN] = '\0';
}

/* ── readers ─────────────────────────────────────────────────────────── */

static bool region_rd(void *ctx, uint32_t off, void *buf, uint32_t len)
{
    (void)ctx;
    return flash_region_read(FCORE_REGION, off, buf, len) == FLASH_REGION_OK;
}

/* A write or erase's outcome: a CLAIMED region refused means the claim. */
static fcore_status_t wr_status(flash_region_status_t s)
{
    return s == FLASH_REGION_OK ? FCORE_OK : s == FLASH_REGION_ERR_READ_ONLY ? FCORE_ERR_UNCLAIMED : FCORE_ERR_IO;
}

static bool header_at(fcore_read_fn rd, void *ctx, uint8_t entry, fcore_info_t *info)
{
    uint8_t hdr[FCORE_HDR_LEN];
    if (!rd(ctx, fcore_entry_offset(entry), hdr, sizeof hdr)) return false;
    fcore_classify_header(hdr, entry, info);
    return true;
}

static fcore_status_t crc_payload(fcore_read_fn rd, void *ctx, uint8_t entry, uint32_t len, uint32_t *crc,
                                  void (*tick)(void))
{
    uint8_t buf[READ_BUF];
    uint32_t c = CAL_BACKUP_CRC32_INIT;
    const uint32_t base = fcore_entry_offset(entry) + FCORE_DATA_OFFSET;
    for (uint32_t off = 0; off < len; off += sizeof buf) {
        uint32_t n = len - off;
        if (n > sizeof buf) n = sizeof buf;
        if (!rd(ctx, base + off, buf, n)) return FCORE_ERR_IO;
        c = cal_backup_crc32_update(c, buf, n);
        if ((off % TICK_EVERY) == 0u) do_tick(tick);
    }
    *crc = cal_backup_crc32_final(c);
    return FCORE_OK;
}

/* Entries ordered by (sequence, entry): the key of an entry. */
static uint64_t order_key(const fcore_info_t *i) { return ((uint64_t)i->seq << 8) | i->entry; }

/* The newest VALID entry that matches (family, or the boot flag when family
 * is negative) and whose payload verifies; one entry's header at a time. */
static fcore_status_t find_newest(fcore_read_fn rd, void *ctx, int family, fcore_info_t *out, void (*tick)(void))
{
    uint64_t below = UINT64_MAX;            /* only entries ordered before this one are left */
    for (;;) {
        fcore_info_t best = { 0 }, cur;
        bool have = false;
        for (uint8_t e = 0; e < FCORE_ENTRIES; e++) {
            if (!header_at(rd, ctx, e, &cur)) return FCORE_ERR_IO;
            if (cur.state != FCORE_VALID) continue;
            if (family < 0 ? !cur.boot : cur.family != (uint8_t)family) continue;
            if (order_key(&cur) >= below) continue;
            if (!have || order_key(&cur) > order_key(&best)) { best = cur; have = true; }
        }
        if (!have) return FCORE_ERR_NONE;
        uint32_t crc;
        const fcore_status_t st = crc_payload(rd, ctx, best.entry, best.len, &crc, tick);
        if (st != FCORE_OK) return st;
        if (crc == best.crc) { *out = best; return FCORE_OK; }
        below = order_key(&best);           /* damaged after its commit: the one before it */
    }
}

/* ── the API ─────────────────────────────────────────────────────────── */

fcore_status_t fcore_info(uint8_t entry, fcore_info_t *info)
{
    if (info == NULL || entry >= FCORE_ENTRIES) return FCORE_ERR_BAD_ARG;
    if (!flash_regions_ready()) return FCORE_ERR_NOT_READY;
    return header_at(region_rd, NULL, entry, info) ? FCORE_OK : FCORE_ERR_IO;
}

fcore_status_t fcore_verify(uint8_t entry, fcore_info_t *info, void (*tick)(void))
{
    fcore_status_t st = fcore_info(entry, info);
    if (st != FCORE_OK) return st;
    if (info->state != FCORE_VALID) return FCORE_ERR_NONE;
    uint32_t crc;
    st = crc_payload(region_rd, NULL, entry, info->len, &crc, tick);
    if (st != FCORE_OK) return st;
    return (crc == info->crc) ? FCORE_OK : FCORE_ERR_CRC;
}

fcore_status_t fcore_find(fcore_family_t family, fcore_info_t *info, void (*tick)(void))
{
    if (info == NULL || !fcore_family_known((uint8_t)family)) return FCORE_ERR_BAD_ARG;
    if (!flash_regions_ready()) return FCORE_ERR_NOT_READY;
    return find_newest(region_rd, NULL, (int)family, info, tick);
}

fcore_status_t fcore_boot_find(fcore_read_fn rd, void *ctx, fcore_info_t *info, void (*tick)(void))
{
    if (rd == NULL || info == NULL) return FCORE_ERR_BAD_ARG;
    return find_newest(rd, ctx, -1, info, tick);
}

fcore_status_t fcore_pick(fcore_family_t family, uint8_t *entry, void (*tick)(void))
{
    if (entry == NULL || !fcore_family_known((uint8_t)family)) return FCORE_ERR_BAD_ARG;
    if (!flash_regions_ready()) return FCORE_ERR_NOT_READY;
    uint32_t same = 0;
    bool have = false, have_free = false;
    uint8_t free_entry = 0;
    fcore_info_t oldest = { 0 }, cur;
    for (uint8_t e = 0; e < FCORE_ENTRIES; e++) {
        if (!header_at(region_rd, NULL, e, &cur)) return FCORE_ERR_IO;
        if (cur.state != FCORE_VALID) {                                    /* holds nothing usable */
            if (!have_free) { free_entry = e; have_free = true; }
            continue;
        }
        if (cur.family != (uint8_t)family) continue;
        uint32_t crc;                                                      /* its payload: a core to keep? */
        if (crc_payload(region_rd, NULL, e, cur.len, &crc, tick) != FCORE_OK) return FCORE_ERR_IO;
        if (crc != cur.crc) {                                              /* no: holds nothing usable either */
            if (!have_free) { free_entry = e; have_free = true; }
            continue;
        }
        same++;
        /* the boot entry is taken only when it is the family's last choice */
        if (!have || (oldest.boot && !cur.boot) ||
            (oldest.boot == cur.boot && order_key(&cur) < order_key(&oldest))) { oldest = cur; have = true; }
    }
    if (same >= FCORE_KEEP_PER_FAMILY) { *entry = oldest.entry; return FCORE_OK; }   /* 1 */
    if (have_free) { *entry = free_entry; return FCORE_OK; }                         /* 2 */
    return FCORE_ERR_FULL;                                                           /* 3 */
}

fcore_status_t fcore_put_begin(fcore_upload_t *up, uint8_t entry, fcore_family_t family, uint32_t declared_len,
                               uint32_t declared_crc, const char *name, void (*tick)(void))
{
    if (up == NULL) return FCORE_ERR_BAD_ARG;
    up->active = false;
    if (declared_len == 0u || declared_len > FCORE_MAX_LEN || !fcore_family_known((uint8_t)family) ||
        (entry != FCORE_ENTRY_AUTO && entry >= FCORE_ENTRIES))
        return FCORE_ERR_BAD_ARG;
    if (!flash_regions_ready()) return FCORE_ERR_NOT_READY;
    if (!flash_regions_claimed()) return FCORE_ERR_UNCLAIMED;
    if (entry == FCORE_ENTRY_AUTO) {
        const fcore_status_t st = fcore_pick(family, &entry, tick);
        if (st != FCORE_OK) return st;
    }
    /* Header sector first: from here on this entry's old core is gone, a power
     * cut leaves it EMPTY, never a header over a half-replaced payload. */
    const uint32_t sectors = (FCORE_DATA_OFFSET + declared_len + FLASH_REGION_SECTOR_SIZE - 1u)
                             / FLASH_REGION_SECTOR_SIZE;
    for (uint32_t i = 0; i < sectors; i++) {
        const fcore_status_t st = wr_status(flash_region_erase(FCORE_REGION,
                                                               fcore_entry_offset(entry) + i * FLASH_REGION_SECTOR_SIZE,
                                                               FLASH_REGION_SECTOR_SIZE));
        if (st != FCORE_OK) return st;
        do_tick(tick);
    }
    up->entry = entry;
    up->family = (uint8_t)family;
    up->declared_len = declared_len;
    up->declared_crc = declared_crc;
    up->received = 0;
    memset(up->name, 0, sizeof up->name);
    if (name != NULL) strncpy(up->name, name, FCORE_NAME_LEN);
    up->active = true;
    return FCORE_OK;
}

fcore_status_t fcore_put_data(fcore_upload_t *up, uint32_t off, const void *data, uint32_t n)
{
    if (up == NULL || !up->active || data == NULL || n == 0u || n > FCORE_CHUNK_MAX)
        return FCORE_ERR_BAD_ARG;
    if (off != up->received) return FCORE_ERR_SEQUENCE;
    if (n > up->declared_len - off) return FCORE_ERR_BAD_ARG;
    const fcore_status_t st = wr_status(flash_region_write(FCORE_REGION,
                                                           fcore_entry_offset(up->entry) + FCORE_DATA_OFFSET + off,
                                                           data, n));
    if (st != FCORE_OK) return st;
    up->received += n;
    return FCORE_OK;
}

fcore_status_t fcore_put_end(fcore_upload_t *up, fcore_info_t *info, void (*tick)(void))
{
    if (up == NULL || !up->active) return FCORE_ERR_BAD_ARG;
    up->active = false;
    if (up->received != up->declared_len) return FCORE_ERR_INCOMPLETE;
    uint32_t crc;
    fcore_status_t st = crc_payload(region_rd, NULL, up->entry, up->declared_len, &crc, tick);
    if (st != FCORE_OK) return st;
    if (crc != up->declared_crc) return FCORE_ERR_CRC;
    fcore_info_t c, other;
    memset(&c, 0, sizeof c);
    for (uint8_t e = 0; e < FCORE_ENTRIES; e++) {           /* the next sequence number */
        if (!header_at(region_rd, NULL, e, &other)) return FCORE_ERR_IO;
        if (other.state == FCORE_VALID && other.seq > c.seq) c.seq = other.seq;
    }
    c.seq++;
    c.state = FCORE_VALID;
    c.entry = up->entry;
    c.family = up->family;
    c.len = up->declared_len;
    c.crc = crc;
    memcpy(c.name, up->name, sizeof c.name);
    uint8_t hdr[FCORE_HDR_LEN];
    fcore_write_header(hdr, &c);
    st = wr_status(flash_region_write(FCORE_REGION, fcore_entry_offset(up->entry), hdr, sizeof hdr));
    if (st != FCORE_OK) return st;
    if (info != NULL) *info = c;
    return FCORE_OK;
}

/* Rewrite a VALID entry's header with the boot flag given. */
static fcore_status_t rewrite_boot(fcore_info_t *info, bool boot)
{
    if (info->boot == boot) return FCORE_OK;
    info->boot = boot;
    uint8_t hdr[FCORE_HDR_LEN];
    fcore_write_header(hdr, info);
    const uint32_t at = fcore_entry_offset(info->entry);
    fcore_status_t st = wr_status(flash_region_erase(FCORE_REGION, at, FLASH_REGION_SECTOR_SIZE));
    if (st != FCORE_OK) return st;
    return wr_status(flash_region_write(FCORE_REGION, at, hdr, sizeof hdr));
}

fcore_status_t fcore_set_boot(uint8_t entry, bool boot)
{
    if (entry >= FCORE_ENTRIES) return FCORE_ERR_BAD_ARG;
    if (!flash_regions_ready()) return FCORE_ERR_NOT_READY;
    if (!flash_regions_claimed()) return FCORE_ERR_UNCLAIMED;
    fcore_info_t info;
    if (!header_at(region_rd, NULL, entry, &info)) return FCORE_ERR_IO;
    if (info.state != FCORE_VALID) return FCORE_ERR_NONE;
    if (boot) {
        /* the others first: a cut in between leaves no boot entry, never two */
        for (uint8_t e = 0; e < FCORE_ENTRIES; e++) {
            fcore_info_t o;
            if (e == entry) continue;
            if (!header_at(region_rd, NULL, e, &o)) return FCORE_ERR_IO;
            if (o.state != FCORE_VALID || !o.boot) continue;
            const fcore_status_t st = rewrite_boot(&o, false);
            if (st != FCORE_OK) return st;
        }
    }
    return rewrite_boot(&info, boot);
}

fcore_status_t fcore_clear(uint8_t entry)
{
    if (entry >= FCORE_ENTRIES) return FCORE_ERR_BAD_ARG;
    if (!flash_regions_ready()) return FCORE_ERR_NOT_READY;
    if (!flash_regions_claimed()) return FCORE_ERR_UNCLAIMED;
    return wr_status(flash_region_erase(FCORE_REGION, fcore_entry_offset(entry), FLASH_REGION_SECTOR_SIZE));
}

fcore_status_t fcore_read(uint8_t entry, uint32_t off, void *buf, uint32_t len)
{
    if (buf == NULL || entry >= FCORE_ENTRIES || off > FCORE_MAX_LEN || len > FCORE_MAX_LEN - off)
        return FCORE_ERR_BAD_ARG;
    if (!flash_regions_ready()) return FCORE_ERR_NOT_READY;
    return region_rd(NULL, fcore_entry_offset(entry) + FCORE_DATA_OFFSET + off, buf, len) ? FCORE_OK : FCORE_ERR_IO;
}

bool fcore_payload(void *ctx, uint32_t off, uint8_t *buf, uint32_t n)
{
    const fcore_info_t *core = ctx;
    return core != NULL && fcore_read(core->entry, off, buf, n) == FCORE_OK;
}
