/*
 * blob_store — a store of whole blobs on the W25Q, each tagged with a kind, in
 * one CLAIMED region (flash_regions.h). The engine behind the FPGA core store
 * (fpga_cores.h) and the bus data store (busdata_store.h): each store is a
 * const blob_store_t that says where it lives, how big an entry is, which
 * magic and version mark its headers, which tags it takes and how many blobs
 * of one tag AUTO keeps.
 *
 * Writes need this unit's claim (flash_regions_claimed(); `flash claim
 * install CONFIRM`): every write path checks it first and answers
 * BLOB_ERR_UNCLAIMED. Reads work on any unit, but bytes there are trusted only
 * through the header CRC and the payload CRC, so leftovers of stock files read
 * as DAMAGED entries.
 *
 * Layout: blob_entries() entries of entry_span bytes each, entry e at region
 * offset e * entry_span:
 *
 *   +0      header, 64 B (written LAST: it is the commit record)
 *   +4096   payload, 1..blob_max_len() bytes (its own sectors)
 *
 * Header (little-endian):
 *    0  u32  magic (the store's)
 *    4  u16  version (the store's)
 *    6  u16  flags: bit 0 = boot (stores with a boot flag only; else 0): at
 *            most one entry carries it
 *    8  u32  payload length
 *   12  u32  payload CRC32 (the project's CRC, cal_backup_crc32)
 *   16  u32  sequence: 1 + the highest of every valid entry when committed,
 *            so the newest valid entry of a tag is the one to use
 *   20  u8   tag (the store's kind of blob)
 *   21  u8[3] reserved (0)
 *   24  char name[32], NUL padded
 *   56  u32  reserved (0)
 *   60  u32  CRC32 of bytes 0..59
 *
 * Upload = begin (erase the entry: header sector first), data at strictly
 * sequential offsets, end (re-read the stored payload, compare with the CRC
 * declared, give it the next sequence number, write the header). A power cut
 * or a CRC mismatch before the header leaves that entry EMPTY or DAMAGED; the
 * other entries are not touched, so an older blob of the same tag is still
 * found. blob_save() is the same in one call, from a source of bytes.
 *
 * Where an upload goes when the caller does not name the entry
 * (BLOB_ENTRY_AUTO), so that one tag's re-uploads never fill the store and an
 * upload never destroys a tag's last good blob:
 *   1. when the tag already has keep_per_tag valid entries (header and payload
 *      CRC) or more, its oldest one (lowest sequence), the boot entry last;
 *   2. else the lowest entry that holds no valid blob (EMPTY or DAMAGED, or a
 *      header good over a payload that fails its CRC);
 *   3. else BLOB_ERR_FULL: the store is full of other tags' blobs (clear one,
 *      or name the entry).
 *
 * Plain C over flash_regions.h: host-testable (tests/test_fpga_cores.c,
 * tests/test_busdata_store.c).
 */
#ifndef BLOB_STORE_H
#define BLOB_STORE_H

#include <stdbool.h>
#include <stdint.h>

#include "../drivers/flash_regions.h"

#define BLOB_HDR_LEN      64u
#define BLOB_NAME_LEN     32u
#define BLOB_DATA_OFFSET  4096u          /* own sector: begin erases the header first */
#define BLOB_ENTRY_AUTO   0xFFu          /* put_begin: let the store pick (see above); no entry has this number */
#define BLOB_FLAG_BOOT    0x0001u
#define BLOB_CHUNK_MAX    64u            /* bytes per blob_put_data() call: one shell line's worth (the shell sends 48) */

typedef enum {
    BLOB_EMPTY = 0,   /* header bytes all 0xFF                      */
    BLOB_VALID,       /* magic + version + header CRC + length good */
    BLOB_DAMAGED,     /* anything else: torn upload, foreign data   */
} blob_state_t;

typedef enum {
    BLOB_OK = 0,
    BLOB_ERR_NOT_READY,    /* region layer not bound                    */
    BLOB_ERR_UNCLAIMED,    /* this unit's claim is not in place: no writes */
    BLOB_ERR_IO,           /* region layer refused or failed            */
    BLOB_ERR_BAD_ARG,      /* bad entry, unknown tag, bad length, no session, chunk too big */
    BLOB_ERR_SEQUENCE,     /* data offset is not the next expected one  */
    BLOB_ERR_INCOMPLETE,   /* end before all bytes arrived              */
    BLOB_ERR_CRC,          /* stored payload does not match the CRC     */
    BLOB_ERR_NONE,         /* no valid blob (of that entry or tag)      */
    BLOB_ERR_FULL,         /* AUTO found no entry to take               */
    BLOB_ERR_BUSY,         /* the upload in progress holds that entry   */
    BLOB_STATUS_COUNT
} blob_status_t;

/* One store. Its numbers are the store's own named constants; the store's .c
 * checks them at compile time (entries on sectors, in the region, below
 * BLOB_ENTRY_AUTO). */
typedef struct {
    flash_region_id_t region;
    uint32_t region_len;            /* the region's length (flash_regions.c) */
    uint32_t entry_span;            /* bytes per entry, header sector included */
    uint32_t magic;
    uint16_t version;
    uint8_t  keep_per_tag;          /* AUTO rule 1 */
    bool     has_boot;              /* the boot flag means something in this store */
    bool   (*tag_known)(uint8_t tag);   /* tags this firmware writes and looks for */
    uint8_t *upload;                /* the entry the chunked upload in progress holds (begun, not ended: its header
                                       erased, it reads EMPTY), BLOB_ENTRY_AUTO for none: a whole-blob save never picks
                                       it, a clear of it is BUSY. One chunked uploader per store: a new begin replaces
                                       an upload left unfinished. The store's writes run in one task (the caller's
                                       rule: begins, ends, saves and clears; chunks only
                                       write the upload's own entry), so a plain byte holds it. */
    /* the store's own words for the statuses that name what it holds */
    const char *unclaimed_text, *none_text, *full_text;
} blob_store_t;

typedef struct {
    blob_state_t state;
    uint8_t      entry;
    uint8_t      tag;                       /* VALID: one tag_known() takes, or a newer firmware's (listed, never found) */
    bool         boot;                      /* VALID: BLOB_FLAG_BOOT (false in a store without one) */
    uint32_t     seq;                       /* VALID */
    uint32_t     len;                       /* VALID: payload length    */
    uint32_t     crc;                       /* VALID: payload CRC32     */
    char         name[BLOB_NAME_LEN + 1];   /* VALID: NUL terminated    */
} blob_info_t;

/* Upload session; lives with the caller. */
typedef struct {
    bool     active;
    uint8_t  entry;            /* where it goes (picked by begin for AUTO) */
    uint8_t  tag;
    uint32_t declared_len;
    uint32_t declared_crc;
    uint32_t received;
    char     name[BLOB_NAME_LEN + 1];
} blob_upload_t;

/* A reader of the region at region offsets (true = read). blob_boot_find()
 * takes one because at boot the region layer is not bound yet. */
typedef bool (*blob_read_fn)(void *ctx, uint32_t region_off, void *buf, uint32_t len);

static inline uint32_t blob_entries(const blob_store_t *s) { return s->region_len / s->entry_span; }
static inline uint32_t blob_max_len(const blob_store_t *s) { return s->entry_span - BLOB_DATA_OFFSET; }
/* Region offset of an entry's header (its payload: + BLOB_DATA_OFFSET). */
static inline uint32_t blob_entry_offset(const blob_store_t *s, uint8_t entry) { return (uint32_t)entry * s->entry_span; }

const char *blob_status_str(const blob_store_t *s, blob_status_t st);

/* Header serialisation / classification (pure). */
void blob_write_header(const blob_store_t *s, uint8_t out[BLOB_HDR_LEN], const blob_info_t *info);
void blob_classify_header(const blob_store_t *s, const uint8_t hdr[BLOB_HDR_LEN], uint8_t entry, blob_info_t *info);

/* One entry's header (no payload check). */
blob_status_t blob_info(const blob_store_t *s, uint8_t entry, blob_info_t *info);

/* Header valid AND the payload's CRC, recomputed from flash, matches it. */
blob_status_t blob_verify(const blob_store_t *s, uint8_t entry, blob_info_t *info, void (*tick)(void));

/* The newest (highest sequence) entry of the tag whose payload verifies; an
 * entry that fails its CRC is skipped for the one before it. */
blob_status_t blob_find(const blob_store_t *s, uint8_t tag, blob_info_t *info, void (*tick)(void));

/* The entry an upload of this tag would take with BLOB_ENTRY_AUTO. */
blob_status_t blob_pick(const blob_store_t *s, uint8_t tag, uint8_t *entry, void (*tick)(void));

/* Start an upload to entry (or BLOB_ENTRY_AUTO: up->entry says which):
 * invalidates that entry FIRST (header sector erased before anything else),
 * then erases the sectors the payload needs. */
blob_status_t blob_put_begin(const blob_store_t *s, blob_upload_t *up, uint8_t entry, uint8_t tag,
                             uint32_t declared_len, uint32_t declared_crc, const char *name, void (*tick)(void));

/* Append n (1..BLOB_CHUNK_MAX) bytes; off must equal up->received. */
blob_status_t blob_put_data(const blob_store_t *s, blob_upload_t *up, uint32_t off, const void *data, uint32_t n);

/* Verify the stored payload against the declared CRC and commit the header,
 * with the next sequence number. info (may be NULL): what was committed. */
blob_status_t blob_put_end(const blob_store_t *s, blob_upload_t *up, blob_info_t *info, void (*tick)(void));

/* A whole blob in one call: an AUTO entry, begin, the data, end (the CRC is the
 * data's, so the commit also proves what reached the flash). The data comes
 * from src, bytes [off, off + n) at a time (twice: once for the CRC, once to
 * write), so the caller never holds the blob whole: a structure serialised a
 * part at a time. info (may be NULL): what was committed. */
typedef void (*blob_src_fn)(const void *ctx, uint32_t off, uint8_t *buf, uint32_t n);
/* A source over bytes in RAM: ctx is the bytes. */
void blob_src_ram(const void *ctx, uint32_t off, uint8_t *buf, uint32_t n);
blob_status_t blob_save(const blob_store_t *s, uint8_t tag, const char *name, blob_src_fn src, const void *ctx,
                        uint32_t len, void (*tick)(void), blob_info_t *info);

/* Set or clear the boot flag of a VALID entry (header sector erased and
 * rewritten, tag and sequence kept; the payload is not touched). Setting it
 * first clears it on every other entry, so at most one entry carries it. A
 * new upload always starts with the flag clear. Stores without one: BAD_ARG. */
blob_status_t blob_set_boot(const blob_store_t *s, uint8_t entry, bool boot);

/* The boot blob: the newest VALID entry with the boot flag whose payload
 * verifies, read through rd. BLOB_ERR_NONE when there is none. */
blob_status_t blob_boot_find(const blob_store_t *s, blob_read_fn rd, void *ctx, blob_info_t *info,
                             void (*tick)(void));

/* Remove an entry's blob (header sector erased: the entry reads EMPTY). */
blob_status_t blob_clear(const blob_store_t *s, uint8_t entry);

/* Read payload bytes [off, off+len) of an entry (no state check: the caller
 * validated it with blob_verify() or blob_find() first). */
blob_status_t blob_read(const blob_store_t *s, uint8_t entry, uint32_t off, void *buf, uint32_t len);

/* A validated entry's payload as a byte source (the shape of fpga_boot.h's fpga_payload_fn): ctx is a
 * blob_payload_t naming the store and the entry. */
typedef struct { const blob_store_t *store; uint8_t entry; } blob_payload_t;
bool blob_payload(void *ctx, uint32_t off, uint8_t *buf, uint32_t n);

#endif /* BLOB_STORE_H */
