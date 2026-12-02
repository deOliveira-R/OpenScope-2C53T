/*
 * busdata_store — the bus data kept on the W25Q: whole blobs of what the bus
 * decoders work from, each tagged with its kind:
 *   BUSDATA_KIND_BASE  a CAN baseline, written by the firmware itself from RAM
 *                      (busdata_save(), a part at a time);
 *   BUSDATA_KIND_DBC   a compiled CAN database table, uploaded from the
 *                      computer in chunks (busdata_put_begin/data/end).
 *
 * Where: FLASH_REGION_BUSDATA (flash_regions.h), a CLAIMED region, written
 * only once this unit's claim is in place.
 *
 * A blob store (blob_store.h: its layout, the header written last as the
 * commit record, the upload, where AUTO writes go, the claim on every write)
 * with magic "OSB1" = 0x3142534F, version 1, the tag byte = the kind, no boot
 * flag. BUSDATA_ENTRIES entries of BUSDATA_ENTRY_SPAN bytes; AUTO keeps
 * BUSDATA_KEEP_PER_KIND blobs of a kind.
 *
 * Plain C over flash_regions.h: host-testable (tests/test_busdata_store.c).
 */
#ifndef BUSDATA_STORE_H
#define BUSDATA_STORE_H

#include <stdbool.h>
#include <stdint.h>

#include "../drivers/flash_regions.h"
#include "blob_store.h"

typedef enum {
    BUSDATA_KIND_BASE = 1,   /* a CAN baseline */
    BUSDATA_KIND_DBC  = 2,   /* a compiled CAN database table */
} busdata_kind_t;

#define BUSDATA_REGION        FLASH_REGION_BUSDATA
#define BUSDATA_REGION_LEN    0x400000u        /* FLASH_REGION_BUSDATA's length (flash_regions.c); tested */
#define BUSDATA_ENTRY_SPAN    0x40000u         /* 256 KB: header sector + a compiled database of a whole car
                                                  (under ~200 KB) and room */
#define BUSDATA_MAX_LEN       (BUSDATA_ENTRY_SPAN - BLOB_DATA_OFFSET)   /* 258,048 B */
#define BUSDATA_ENTRIES       (BUSDATA_REGION_LEN / BUSDATA_ENTRY_SPAN) /* 16 */
#define BUSDATA_ENTRY_AUTO    BLOB_ENTRY_AUTO  /* put_begin: let the store pick (blob_store.h) */
#define BUSDATA_KEEP_PER_KIND 2u               /* valid blobs of one kind kept before AUTO replaces its oldest:
                                                  the newest and the one before it, to go back to */
#define BUSDATA_MAGIC         0x3142534Fu      /* "OSB1" */
#define BUSDATA_VERSION       1u
#define BUSDATA_CHUNK_MAX     BLOB_CHUNK_MAX   /* bytes per busdata_put_data() call */

/* "base", "dbc", or NULL for a kind this firmware does not know. */
const char *busdata_kind_name(uint8_t kind);
/* A kind this firmware knows (writes and finds take only these). */
bool busdata_kind_known(uint8_t kind);
/* A known kind by name or decimal number; false if neither. */
bool busdata_kind_parse(const char *s, busdata_kind_t *out);

const char *busdata_status_str(blob_status_t st);

/* One entry's header (no payload check). */
blob_status_t busdata_info(uint8_t entry, blob_info_t *info);
/* Header valid AND the payload's CRC, recomputed from flash, matches it. */
blob_status_t busdata_verify(uint8_t entry, blob_info_t *info, void (*tick)(void));
/* The newest entry of the kind whose payload verifies (one that fails is skipped for the one before it). */
blob_status_t busdata_find(busdata_kind_t kind, blob_info_t *info, void (*tick)(void));

/* An upload from the computer: begin (entry or BUSDATA_ENTRY_AUTO), data chunks of 1..BUSDATA_CHUNK_MAX bytes at
 * sequential offsets, end (CRC checked, header committed). As blob_put_begin/data/end. */
blob_status_t busdata_put_begin(blob_upload_t *up, uint8_t entry, busdata_kind_t kind, uint32_t declared_len,
                                uint32_t declared_crc, const char *name, void (*tick)(void));
blob_status_t busdata_put_data(blob_upload_t *up, uint32_t off, const void *data, uint32_t n);
blob_status_t busdata_put_end(blob_upload_t *up, blob_info_t *info, void (*tick)(void));

/* A whole blob in one call, from a source of its bytes (blob_save), to the AUTO entry of its kind. info (may be
 * NULL): what was committed. */
blob_status_t busdata_save(busdata_kind_t kind, const char *name, blob_src_fn src, const void *ctx, uint32_t len,
                           void (*tick)(void), blob_info_t *info);

/* Remove an entry's blob (it reads EMPTY). */
blob_status_t busdata_clear(uint8_t entry);
/* Read payload bytes [off, off+len) of an entry validated by busdata_verify() or busdata_find(). */
blob_status_t busdata_read(uint8_t entry, uint32_t off, void *buf, uint32_t len);

#endif /* BUSDATA_STORE_H */
