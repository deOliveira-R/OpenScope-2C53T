#include "blob_store.h"
#include "cal_backup_core.h"   /* the project's one CRC32 */
#include <string.h>

_Static_assert(BLOB_HDR_LEN <= FLASH_REGION_PAGE_SIZE, "the header is one program");
_Static_assert(BLOB_DATA_OFFSET % FLASH_REGION_SECTOR_SIZE == 0, "payloads start on a sector");
_Static_assert(BLOB_DATA_OFFSET >= BLOB_HDR_LEN, "the header sector holds the header");

/* Header field offsets (the layout in blob_store.h). */
enum { H_MAGIC = 0, H_VERSION = 4, H_FLAGS = 6, H_LEN = 8, H_CRC = 12, H_SEQ = 16, H_TAG = 20, H_NAME = 24,
       H_CRC_AT = 60 };
#define READ_BUF 256u                     /* bytes per read when a payload is checked */
#define TICK_EVERY 0x4000u                /* ... and a tick every 16 KB of it (and of a blob_save) */

static void put32(uint8_t *p, uint32_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static void put16(uint8_t *p, uint32_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24; }
static uint32_t get16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1]<<8; }

static void do_tick(void (*tick)(void)) { if (tick) tick(); }

const char *blob_status_str(const blob_store_t *s, blob_status_t st)
{
    switch (st) {
    case BLOB_OK:             return "ok";
    case BLOB_ERR_NOT_READY:  return "flash region layer not ready";
    case BLOB_ERR_UNCLAIMED:  return s->unclaimed_text;
    case BLOB_ERR_IO:         return "flash io error or busy";
    case BLOB_ERR_BAD_ARG:    return "bad argument or no upload in progress";
    case BLOB_ERR_SEQUENCE:   return "chunk offset out of sequence";
    case BLOB_ERR_INCOMPLETE: return "upload incomplete";
    case BLOB_ERR_CRC:        return "CRC mismatch";
    case BLOB_ERR_NONE:       return s->none_text;
    case BLOB_ERR_FULL:       return s->full_text;
    case BLOB_ERR_BUSY:       return "the upload in progress holds that entry";
    case BLOB_STATUS_COUNT:   break;
    }
    return "unknown";
}

void blob_write_header(const blob_store_t *s, uint8_t out[BLOB_HDR_LEN], const blob_info_t *info)
{
    memset(out, 0, BLOB_HDR_LEN);
    put32(out + H_MAGIC, s->magic);
    put16(out + H_VERSION, s->version);
    put16(out + H_FLAGS, s->has_boot && info->boot ? BLOB_FLAG_BOOT : 0u);
    put32(out + H_LEN, info->len);
    put32(out + H_CRC, info->crc);
    put32(out + H_SEQ, info->seq);
    out[H_TAG] = info->tag;
    for (uint32_t i = 0; i < BLOB_NAME_LEN && info->name[i] != '\0'; i++) out[H_NAME + i] = (uint8_t)info->name[i];
    put32(out + H_CRC_AT, cal_backup_crc32(out, H_CRC_AT));
}

void blob_classify_header(const blob_store_t *s, const uint8_t hdr[BLOB_HDR_LEN], uint8_t entry, blob_info_t *info)
{
    memset(info, 0, sizeof *info);
    info->entry = entry;
    bool blank = true;
    for (uint32_t i = 0; i < BLOB_HDR_LEN; i++) if (hdr[i] != 0xFFu) { blank = false; break; }
    if (blank) { info->state = BLOB_EMPTY; return; }
    info->state = BLOB_DAMAGED;
    if (get32(hdr + H_MAGIC) != s->magic) return;
    if (get32(hdr + H_CRC_AT) != cal_backup_crc32(hdr, H_CRC_AT)) return;
    if (get16(hdr + H_VERSION) != s->version) return;
    const uint32_t len = get32(hdr + H_LEN);
    if (len == 0u || len > blob_max_len(s)) return;
    info->state = BLOB_VALID;
    info->len = len;
    info->crc = get32(hdr + H_CRC);
    info->seq = get32(hdr + H_SEQ);
    info->tag = hdr[H_TAG];
    info->boot = s->has_boot && (get16(hdr + H_FLAGS) & BLOB_FLAG_BOOT) != 0u;
    memcpy(info->name, hdr + H_NAME, BLOB_NAME_LEN);
    info->name[BLOB_NAME_LEN] = '\0';
}

/* ── readers ─────────────────────────────────────────────────────────── */

/* The region layer as a reader: ctx is the store. */
static bool region_rd(void *ctx, uint32_t off, void *buf, uint32_t len)
{
    const blob_store_t *s = ctx;
    return flash_region_read(s->region, off, buf, len) == FLASH_REGION_OK;
}

/* A write or erase's outcome: a CLAIMED region refused means the claim. */
static blob_status_t wr_status(flash_region_status_t st)
{
    return st == FLASH_REGION_OK ? BLOB_OK : st == FLASH_REGION_ERR_READ_ONLY ? BLOB_ERR_UNCLAIMED : BLOB_ERR_IO;
}

static bool header_at(const blob_store_t *s, blob_read_fn rd, void *ctx, uint8_t entry, blob_info_t *info)
{
    uint8_t hdr[BLOB_HDR_LEN];
    if (!rd(ctx, blob_entry_offset(s, entry), hdr, sizeof hdr)) return false;
    blob_classify_header(s, hdr, entry, info);
    return true;
}

static blob_status_t crc_payload(const blob_store_t *s, blob_read_fn rd, void *ctx, uint8_t entry, uint32_t len,
                                 uint32_t *crc, void (*tick)(void))
{
    uint8_t buf[READ_BUF];
    uint32_t c = CAL_BACKUP_CRC32_INIT;
    const uint32_t base = blob_entry_offset(s, entry) + BLOB_DATA_OFFSET;
    for (uint32_t off = 0; off < len; off += sizeof buf) {
        uint32_t n = len - off;
        if (n > sizeof buf) n = sizeof buf;
        if (!rd(ctx, base + off, buf, n)) return BLOB_ERR_IO;
        c = cal_backup_crc32_update(c, buf, n);
        if ((off % TICK_EVERY) == 0u) do_tick(tick);
    }
    *crc = cal_backup_crc32_final(c);
    return BLOB_OK;
}

/* Entries ordered by (sequence, entry): the key of an entry. */
static uint64_t order_key(const blob_info_t *i) { return ((uint64_t)i->seq << 8) | i->entry; }

/* Which entries a search takes: those of a tag, or the one with the boot flag. */
typedef struct { bool boot; uint8_t tag; } match_t;
static bool matches(const match_t *m, const blob_info_t *i) { return m->boot ? i->boot : i->tag == m->tag; }

/* The newest VALID entry that matches and whose payload verifies; one entry's
 * header at a time. */
static blob_status_t find_newest(const blob_store_t *s, blob_read_fn rd, void *ctx, match_t m, blob_info_t *out,
                                 void (*tick)(void))
{
    uint64_t below = UINT64_MAX;            /* only entries ordered before this one are left */
    for (;;) {
        blob_info_t best = { 0 }, cur;
        bool have = false;
        for (uint8_t e = 0; e < blob_entries(s); e++) {
            if (!header_at(s, rd, ctx, e, &cur)) return BLOB_ERR_IO;
            if (cur.state != BLOB_VALID || !matches(&m, &cur)) continue;
            if (order_key(&cur) >= below) continue;
            if (!have || order_key(&cur) > order_key(&best)) { best = cur; have = true; }
        }
        if (!have) return BLOB_ERR_NONE;
        uint32_t crc;
        const blob_status_t st = crc_payload(s, rd, ctx, best.entry, best.len, &crc, tick);
        if (st != BLOB_OK) return st;
        if (crc == best.crc) { *out = best; return BLOB_OK; }
        below = order_key(&best);           /* damaged after its commit: the one before it */
    }
}

/* ── the API ─────────────────────────────────────────────────────────── */

blob_status_t blob_info(const blob_store_t *s, uint8_t entry, blob_info_t *info)
{
    if (info == NULL || entry >= blob_entries(s)) return BLOB_ERR_BAD_ARG;
    if (!flash_regions_ready()) return BLOB_ERR_NOT_READY;
    return header_at(s, region_rd, (void *)s, entry, info) ? BLOB_OK : BLOB_ERR_IO;
}

blob_status_t blob_verify(const blob_store_t *s, uint8_t entry, blob_info_t *info, void (*tick)(void))
{
    blob_status_t st = blob_info(s, entry, info);
    if (st != BLOB_OK) return st;
    if (info->state != BLOB_VALID) return BLOB_ERR_NONE;
    uint32_t crc;
    st = crc_payload(s, region_rd, (void *)s, entry, info->len, &crc, tick);
    if (st != BLOB_OK) return st;
    return (crc == info->crc) ? BLOB_OK : BLOB_ERR_CRC;
}

blob_status_t blob_find(const blob_store_t *s, uint8_t tag, blob_info_t *info, void (*tick)(void))
{
    if (info == NULL || !s->tag_known(tag)) return BLOB_ERR_BAD_ARG;
    if (!flash_regions_ready()) return BLOB_ERR_NOT_READY;
    return find_newest(s, region_rd, (void *)s, (match_t){ .boot = false, .tag = tag }, info, tick);
}

blob_status_t blob_boot_find(const blob_store_t *s, blob_read_fn rd, void *ctx, blob_info_t *info,
                             void (*tick)(void))
{
    if (!s->has_boot || rd == NULL || info == NULL) return BLOB_ERR_BAD_ARG;
    return find_newest(s, rd, ctx, (match_t){ .boot = true }, info, tick);
}

blob_status_t blob_pick(const blob_store_t *s, uint8_t tag, uint8_t *entry, void (*tick)(void))
{
    if (entry == NULL || !s->tag_known(tag)) return BLOB_ERR_BAD_ARG;
    if (!flash_regions_ready()) return BLOB_ERR_NOT_READY;
    uint32_t same = 0;
    bool have = false, have_free = false;
    uint8_t free_entry = 0;
    blob_info_t oldest = { 0 }, cur;
    for (uint8_t e = 0; e < blob_entries(s); e++) {
        if (e == *s->upload) continue;                                     /* the upload's: not free, not a keep */
        if (!header_at(s, region_rd, (void *)s, e, &cur)) return BLOB_ERR_IO;
        if (cur.state != BLOB_VALID) {                                     /* holds nothing usable */
            if (!have_free) { free_entry = e; have_free = true; }
            continue;
        }
        if (cur.tag != tag) continue;
        uint32_t crc;                                                      /* its payload: a blob to keep? */
        if (crc_payload(s, region_rd, (void *)s, e, cur.len, &crc, tick) != BLOB_OK) return BLOB_ERR_IO;
        if (crc != cur.crc) {                                              /* no: holds nothing usable either */
            if (!have_free) { free_entry = e; have_free = true; }
            continue;
        }
        same++;
        /* the boot entry is taken only when it is the tag's last choice */
        if (!have || (oldest.boot && !cur.boot) ||
            (oldest.boot == cur.boot && order_key(&cur) < order_key(&oldest))) { oldest = cur; have = true; }
    }
    if (same >= s->keep_per_tag) { *entry = oldest.entry; return BLOB_OK; }   /* 1 */
    if (have_free) { *entry = free_entry; return BLOB_OK; }                   /* 2 */
    return BLOB_ERR_FULL;                                                     /* 3 */
}

/* Erase the entry (header sector first) and open the session: a chunked upload's (chunked: the store holds its entry
 * until the end) or a whole-blob save's (it begins and ends inside one call). */
static blob_status_t begin(const blob_store_t *s, blob_upload_t *up, uint8_t entry, uint8_t tag, uint32_t declared_len,
                           uint32_t declared_crc, const char *name, void (*tick)(void), bool chunked);

blob_status_t blob_put_begin(const blob_store_t *s, blob_upload_t *up, uint8_t entry, uint8_t tag,
                             uint32_t declared_len, uint32_t declared_crc, const char *name, void (*tick)(void))
{
    *s->upload = BLOB_ENTRY_AUTO;              /* a new upload replaces one left unfinished */
    return begin(s, up, entry, tag, declared_len, declared_crc, name, tick, true);
}

static blob_status_t begin(const blob_store_t *s, blob_upload_t *up, uint8_t entry, uint8_t tag, uint32_t declared_len,
                           uint32_t declared_crc, const char *name, void (*tick)(void), bool chunked)
{
    if (up == NULL) return BLOB_ERR_BAD_ARG;
    up->active = false;
    if (declared_len == 0u || declared_len > blob_max_len(s) || !s->tag_known(tag) ||
        (entry != BLOB_ENTRY_AUTO && entry >= blob_entries(s)))
        return BLOB_ERR_BAD_ARG;
    if (!flash_regions_ready()) return BLOB_ERR_NOT_READY;
    if (!flash_regions_claimed()) return BLOB_ERR_UNCLAIMED;
    if (entry == BLOB_ENTRY_AUTO) {
        const blob_status_t st = blob_pick(s, tag, &entry, tick);
        if (st != BLOB_OK) return st;
    } else if (!chunked && entry == *s->upload) return BLOB_ERR_BUSY;
    if (chunked) *s->upload = entry;           /* held from the first erase: a save never picks it meanwhile */
    /* Header sector first: from here on this entry's old blob is gone, a power
     * cut leaves it EMPTY, never a header over a half-replaced payload. */
    const uint32_t sectors = (BLOB_DATA_OFFSET + declared_len + FLASH_REGION_SECTOR_SIZE - 1u)
                             / FLASH_REGION_SECTOR_SIZE;
    for (uint32_t i = 0; i < sectors; i++) {
        const blob_status_t st = wr_status(flash_region_erase(s->region,
                                                              blob_entry_offset(s, entry) + i * FLASH_REGION_SECTOR_SIZE,
                                                              FLASH_REGION_SECTOR_SIZE));
        if (st != BLOB_OK) { if (chunked) *s->upload = BLOB_ENTRY_AUTO; return st; }
        do_tick(tick);
    }
    up->entry = entry;
    up->tag = tag;
    up->declared_len = declared_len;
    up->declared_crc = declared_crc;
    up->received = 0;
    memset(up->name, 0, sizeof up->name);
    if (name != NULL) strncpy(up->name, name, BLOB_NAME_LEN);
    up->active = true;
    return BLOB_OK;
}

/* Append n bytes at up->received, any size the session still has room for. */
static blob_status_t append(const blob_store_t *s, blob_upload_t *up, const void *data, uint32_t n)
{
    if (n > up->declared_len - up->received) return BLOB_ERR_BAD_ARG;
    const blob_status_t st = wr_status(flash_region_write(s->region,
                                                          blob_entry_offset(s, up->entry) + BLOB_DATA_OFFSET +
                                                          up->received, data, n));
    if (st != BLOB_OK) return st;
    up->received += n;
    return BLOB_OK;
}

blob_status_t blob_put_data(const blob_store_t *s, blob_upload_t *up, uint32_t off, const void *data, uint32_t n)
{
    if (up == NULL || !up->active || data == NULL || n == 0u || n > BLOB_CHUNK_MAX) return BLOB_ERR_BAD_ARG;
    if (off != up->received) return BLOB_ERR_SEQUENCE;
    return append(s, up, data, n);
}

blob_status_t blob_put_end(const blob_store_t *s, blob_upload_t *up, blob_info_t *info, void (*tick)(void))
{
    if (up == NULL || !up->active) return BLOB_ERR_BAD_ARG;
    up->active = false;
    if (up->entry == *s->upload) *s->upload = BLOB_ENTRY_AUTO;   /* committed or not, the upload ends here */
    if (up->received != up->declared_len) return BLOB_ERR_INCOMPLETE;
    uint32_t crc;
    blob_status_t st = crc_payload(s, region_rd, (void *)s, up->entry, up->declared_len, &crc, tick);
    if (st != BLOB_OK) return st;
    if (crc != up->declared_crc) return BLOB_ERR_CRC;
    blob_info_t c, other;
    memset(&c, 0, sizeof c);
    for (uint8_t e = 0; e < blob_entries(s); e++) {          /* the next sequence number */
        if (!header_at(s, region_rd, (void *)s, e, &other)) return BLOB_ERR_IO;
        if (other.state == BLOB_VALID && other.seq > c.seq) c.seq = other.seq;
    }
    c.seq++;
    c.state = BLOB_VALID;
    c.entry = up->entry;
    c.tag = up->tag;
    c.len = up->declared_len;
    c.crc = crc;
    memcpy(c.name, up->name, sizeof c.name);
    uint8_t hdr[BLOB_HDR_LEN];
    blob_write_header(s, hdr, &c);
    st = wr_status(flash_region_write(s->region, blob_entry_offset(s, up->entry), hdr, sizeof hdr));
    if (st != BLOB_OK) return st;
    if (info != NULL) *info = c;
    return BLOB_OK;
}

void blob_src_ram(const void *ctx, uint32_t off, uint8_t *buf, uint32_t n) { memcpy(buf, (const uint8_t *)ctx + off, n); }

blob_status_t blob_save(const blob_store_t *s, uint8_t tag, const char *name, blob_src_fn src, const void *ctx,
                        uint32_t len, void (*tick)(void), blob_info_t *info)
{
    if (src == NULL) return BLOB_ERR_BAD_ARG;
    uint8_t page[BLOB_CHUNK_MAX];             /* a chunk at a time, as an upload's: the caller's stack is small
                                                 (the executor's: drivers/bus_data.c) */
    uint32_t crc = CAL_BACKUP_CRC32_INIT;
    for (uint32_t off = 0; off < len; off += sizeof page) {
        const uint32_t n = len - off < sizeof page ? len - off : (uint32_t)sizeof page;
        src(ctx, off, page, n);
        crc = cal_backup_crc32_update(crc, page, n);
    }
    blob_upload_t up;
    blob_status_t st = begin(s, &up, BLOB_ENTRY_AUTO, tag, len, cal_backup_crc32_final(crc), name, tick, false);
    if (st != BLOB_OK) return st;
    while (up.received < len) {
        uint32_t n = len - up.received;
        if (n > sizeof page) n = sizeof page;
        src(ctx, up.received, page, n);
        st = append(s, &up, page, n);
        if (st != BLOB_OK) return st;
        if ((up.received % TICK_EVERY) == 0u) do_tick(tick);
    }
    return blob_put_end(s, &up, info, tick);
}

/* Rewrite a VALID entry's header with the boot flag given. */
static blob_status_t rewrite_boot(const blob_store_t *s, blob_info_t *info, bool boot)
{
    if (info->boot == boot) return BLOB_OK;
    info->boot = boot;
    uint8_t hdr[BLOB_HDR_LEN];
    blob_write_header(s, hdr, info);
    const uint32_t at = blob_entry_offset(s, info->entry);
    blob_status_t st = wr_status(flash_region_erase(s->region, at, FLASH_REGION_SECTOR_SIZE));
    if (st != BLOB_OK) return st;
    return wr_status(flash_region_write(s->region, at, hdr, sizeof hdr));
}

blob_status_t blob_set_boot(const blob_store_t *s, uint8_t entry, bool boot)
{
    if (!s->has_boot || entry >= blob_entries(s)) return BLOB_ERR_BAD_ARG;
    if (!flash_regions_ready()) return BLOB_ERR_NOT_READY;
    if (!flash_regions_claimed()) return BLOB_ERR_UNCLAIMED;
    blob_info_t info;
    if (!header_at(s, region_rd, (void *)s, entry, &info)) return BLOB_ERR_IO;
    if (info.state != BLOB_VALID) return BLOB_ERR_NONE;
    if (boot) {
        /* the others first: a cut in between leaves no boot entry, never two */
        for (uint8_t e = 0; e < blob_entries(s); e++) {
            blob_info_t o;
            if (e == entry) continue;
            if (!header_at(s, region_rd, (void *)s, e, &o)) return BLOB_ERR_IO;
            if (o.state != BLOB_VALID || !o.boot) continue;
            const blob_status_t st = rewrite_boot(s, &o, false);
            if (st != BLOB_OK) return st;
        }
    }
    return rewrite_boot(s, &info, boot);
}

blob_status_t blob_clear(const blob_store_t *s, uint8_t entry)
{
    if (entry >= blob_entries(s)) return BLOB_ERR_BAD_ARG;
    if (!flash_regions_ready()) return BLOB_ERR_NOT_READY;
    if (!flash_regions_claimed()) return BLOB_ERR_UNCLAIMED;
    if (entry == *s->upload) return BLOB_ERR_BUSY;
    return wr_status(flash_region_erase(s->region, blob_entry_offset(s, entry), FLASH_REGION_SECTOR_SIZE));
}

blob_status_t blob_read(const blob_store_t *s, uint8_t entry, uint32_t off, void *buf, uint32_t len)
{
    if (buf == NULL || entry >= blob_entries(s) || off > blob_max_len(s) || len > blob_max_len(s) - off)
        return BLOB_ERR_BAD_ARG;
    if (!flash_regions_ready()) return BLOB_ERR_NOT_READY;
    return region_rd((void *)s, blob_entry_offset(s, entry) + BLOB_DATA_OFFSET + off, buf, len) ? BLOB_OK : BLOB_ERR_IO;
}

bool blob_payload(void *ctx, uint32_t off, uint8_t *buf, uint32_t n)
{
    const blob_payload_t *p = ctx;
    return p != NULL && blob_read(p->store, p->entry, off, buf, n) == BLOB_OK;
}
