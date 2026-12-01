/*
 * fpga_cores — the FPGA cores kept on the W25Q: several raw Gowin SSPI streams,
 * each tagged with its core family, loadable at runtime (fpga_boot.h:
 * fpga_reload()) without a firmware rebuild.
 *
 * Where: FLASH_REGION_FPGACORES (flash_regions.h), a CLAIMED region inside
 * stock's FAT "2:". It is written only once this unit's claim is in place
 * (flash_regions_claimed(); `flash claim install CONFIRM`): every write path
 * here checks that first and answers FCORE_ERR_UNCLAIMED. Reads work on any
 * unit, but bytes there are trusted only through the header CRC and the
 * payload CRC, so leftovers of stock files read as DAMAGED entries.
 *
 * Layout: FCORE_ENTRIES entries of FCORE_ENTRY_SPAN bytes each, entry e at
 * region offset e * FCORE_ENTRY_SPAN:
 *
 *   +0      header, 64 B (written LAST: it is the commit record)
 *   +4096   payload, 1..FCORE_MAX_LEN bytes (its own sectors)
 *
 * Header (little-endian):
 *    0  u32  magic  "OSF1" = 0x3146534F
 *    4  u16  version (2)
 *    6  u16  flags: bit 0 = load this core at power-on instead of the
 *            compiled-in design (at most one entry carries it)
 *    8  u32  payload length
 *   12  u32  payload CRC32 (the project's CRC, cal_backup_crc32)
 *   16  u32  sequence: 1 + the highest of every valid entry when committed,
 *            so the newest valid entry of a family is the one to load
 *   20  u8   family (fcore_family_t)
 *   21  u8[3] reserved (0)
 *   24  char name[32], NUL padded
 *   56  u32  reserved (0)
 *   60  u32  CRC32 of bytes 0..59
 *
 * Upload = begin (erase the entry: header sector first), data chunks at
 * strictly sequential offsets, end (re-read the stored payload, compare with
 * the CRC the host declared, give it the next sequence number, write the
 * header). A power cut or a CRC mismatch before the header leaves that entry
 * EMPTY or DAMAGED; the other entries are not touched, so an older core of the
 * same family still loads.
 *
 * Where an upload goes when the caller does not name the entry
 * (FCORE_ENTRY_AUTO), so that one family's re-uploads never fill the store and
 * an upload never destroys a family's last good core:
 *   1. when the family already has FCORE_KEEP_PER_FAMILY valid entries (header
 *      and payload CRC) or more, its oldest one (lowest sequence), the boot
 *      entry last;
 *   2. else the lowest entry that holds no valid core (EMPTY or DAMAGED);
 *   3. else FCORE_ERR_FULL: the store is full of other families' cores (clear
 *      one, or name the entry).
 *
 * Plain C over flash_regions.h: host-testable (tests/test_fpga_cores.c).
 */
#ifndef FPGA_CORES_H
#define FPGA_CORES_H

#include <stdbool.h>
#include <stdint.h>

#include "../drivers/flash_regions.h"
#include "../drivers/fpga_can_regs.h"   /* the cores' E2 family byte (generated from fpga/bus/rtl/can_pkg.sv) */

/* The core family. For the bus cores it is the byte the core answers in its
 * E2 identity (FPGA_CAN_ID_I_FAMILY), so the store and the core name a family
 * alike. Values need not be dense: fpga_cores.c's table lists the families this
 * firmware knows (fcore_family_known). */
typedef enum {
    FCORE_FAMILY_BUS     = FPGA_CAN_ID_FAM_BUS,   /* the bus core: every decoder */
    FCORE_FAMILY_CAN     = FPGA_CAN_ID_FAM_CAN,   /* the CAN core */
    FCORE_FAMILY_CAPTURE = 0x80,                  /* the capture core (fpga/core): no E2 family byte; the bus
                                                     cores' E2 family bytes stay below 0x80 */
} fcore_family_t;

#define FCORE_REGION         FLASH_REGION_FPGACORES
#define FCORE_REGION_LEN     0x100000u        /* FLASH_REGION_FPGACORES' length (flash_regions.c); tested */
#define FCORE_HDR_LEN        64u
#define FCORE_NAME_LEN       32u
#define FCORE_DATA_OFFSET    4096u            /* own sector: begin erases the header first */
#define FCORE_ENTRY_SPAN     0x20000u         /* 128 KB: header sector + one GW1N-2 stream (115,638 B) and room */
#define FCORE_MAX_LEN        (FCORE_ENTRY_SPAN - FCORE_DATA_OFFSET)   /* 126,976 B */
#define FCORE_ENTRIES        (FCORE_REGION_LEN / FCORE_ENTRY_SPAN)    /* 8 */
#define FCORE_ENTRY_AUTO     0xFFu            /* put_begin: let the store pick (see above) */
#define FCORE_KEEP_PER_FAMILY 2u              /* valid cores of one family kept before AUTO replaces its oldest:
                                                 the newest and the one before it, to go back to */
#define FCORE_MAGIC          0x3146534Fu      /* "OSF1" */
#define FCORE_VERSION        2u               /* 1 was the single slot of the modules region, with no family */
#define FCORE_FLAG_BOOT      0x0001u
#define FCORE_CHUNK_MAX      64u              /* bytes per fcore_put_data() call (shell: 48) */

typedef enum {
    FCORE_EMPTY = 0,   /* header bytes all 0xFF                    */
    FCORE_VALID,       /* magic + version + header CRC + length good */
    FCORE_DAMAGED,     /* anything else: torn upload, foreign data  */
} fcore_state_t;

typedef enum {
    FCORE_OK = 0,
    FCORE_ERR_NOT_READY,    /* region layer not bound                    */
    FCORE_ERR_UNCLAIMED,    /* this unit's claim is not in place: no writes */
    FCORE_ERR_IO,           /* region layer refused or failed            */
    FCORE_ERR_BAD_ARG,      /* bad entry, unknown family, bad length, no session, chunk too big */
    FCORE_ERR_SEQUENCE,     /* data offset is not the next expected one  */
    FCORE_ERR_INCOMPLETE,   /* end before all bytes arrived              */
    FCORE_ERR_CRC,          /* stored payload does not match the CRC     */
    FCORE_ERR_NONE,         /* no valid core (of that entry or family)   */
    FCORE_ERR_FULL,         /* AUTO found no entry to take               */
    FCORE_STATUS_COUNT
} fcore_status_t;

typedef struct {
    fcore_state_t state;
    uint8_t       entry;
    uint8_t       family;                    /* VALID: fcore_family_t, or a newer firmware's (listed, never found) */
    bool          boot;                      /* VALID: FCORE_FLAG_BOOT   */
    uint32_t      seq;                       /* VALID */
    uint32_t      len;                       /* VALID: payload length    */
    uint32_t      crc;                       /* VALID: payload CRC32     */
    char          name[FCORE_NAME_LEN + 1];  /* VALID: NUL terminated    */
} fcore_info_t;

/* Upload session; lives with the caller. */
typedef struct {
    bool     active;
    uint8_t  entry;            /* where it goes (picked by begin for AUTO) */
    uint8_t  family;
    uint32_t declared_len;
    uint32_t declared_crc;
    uint32_t received;
    char     name[FCORE_NAME_LEN + 1];
} fcore_upload_t;

/* A reader of the region at region offsets (true = read). fcore_boot_find()
 * takes one because at boot the region layer is not bound yet. */
typedef bool (*fcore_read_fn)(void *ctx, uint32_t region_off, void *buf, uint32_t len);

const char *fcore_status_str(fcore_status_t st);
/* A family this firmware knows (uploads take only these). */
bool fcore_family_known(uint8_t family);
/* Where a bus-family load takes its core from (fpga_bus_load): AUTO tries the store's newest valid core of the family
 * first (a development core put there wins), then the one built into the image (the release,
 * drivers/fpga_builtin_cores.h), so a stored core that does not load or does not identify falls through to the
 * release instead of shadowing it; STORED or BUILTIN tries only that one (`fpga reload <family> stored|builtin`). */
typedef enum { FCORE_PICK_AUTO = 0, FCORE_PICK_STORED, FCORE_PICK_BUILTIN } fcore_pick_t;
typedef enum { FCORE_SRC_STORED = 0, FCORE_SRC_BUILTIN } fcore_src_t;
#define FCORE_SOURCES_MAX 2u
/* The sources to try, in order, into out; stored / builtin: whether the family has one there. Returns how many. */
uint8_t fcore_sources(fcore_pick_t pick, bool stored, bool builtin, fcore_src_t out[FCORE_SOURCES_MAX]);
/* "auto", "stored", "builtin"; false if none. */
bool fcore_pick_parse(const char *s, fcore_pick_t *out);

/* "bus", "can", "capture", or NULL for a family this firmware does not know. */
const char *fcore_family_name(uint8_t family);
/* A known family by name or decimal number; false if neither. */
bool fcore_family_parse(const char *s, fcore_family_t *out);

/* Region offset of an entry's header / payload. */
static inline uint32_t fcore_entry_offset(uint8_t entry) { return (uint32_t)entry * FCORE_ENTRY_SPAN; }

/* Header serialisation / classification (pure). */
void fcore_write_header(uint8_t out[FCORE_HDR_LEN], const fcore_info_t *info);
void fcore_classify_header(const uint8_t hdr[FCORE_HDR_LEN], uint8_t entry, fcore_info_t *info);

/* One entry's header (no payload check). */
fcore_status_t fcore_info(uint8_t entry, fcore_info_t *info);

/* Header valid AND the payload's CRC, recomputed from flash, matches it. */
fcore_status_t fcore_verify(uint8_t entry, fcore_info_t *info, void (*tick)(void));

/* The newest (highest sequence) entry of the family whose payload verifies;
 * an entry that fails its CRC is skipped for the one before it. */
fcore_status_t fcore_find(fcore_family_t family, fcore_info_t *info, void (*tick)(void));

/* The entry an upload of this family would take with FCORE_ENTRY_AUTO. A family's entry whose payload fails its CRC
 * counts as holding nothing (rule 2's free entry), not as one of its FCORE_KEEP_PER_FAMILY. */
fcore_status_t fcore_pick(fcore_family_t family, uint8_t *entry, void (*tick)(void));

/* Start an upload to entry (or FCORE_ENTRY_AUTO: up->entry says which):
 * invalidates that entry FIRST (header sector erased before anything else),
 * then erases the sectors the payload needs. */
fcore_status_t fcore_put_begin(fcore_upload_t *up, uint8_t entry, fcore_family_t family, uint32_t declared_len,
                               uint32_t declared_crc, const char *name, void (*tick)(void));

/* Append n (1..FCORE_CHUNK_MAX) bytes; off must equal up->received. */
fcore_status_t fcore_put_data(fcore_upload_t *up, uint32_t off, const void *data, uint32_t n);

/* Verify the stored payload against the declared CRC and commit the header,
 * with the next sequence number. info (may be NULL): what was committed. */
fcore_status_t fcore_put_end(fcore_upload_t *up, fcore_info_t *info, void (*tick)(void));

/* Set or clear the boot flag of a VALID entry (header sector erased and
 * rewritten, family and sequence kept; the payload is not touched). Setting it
 * first clears it on every other entry, so at most one entry carries it. A new
 * upload always starts with the flag clear. */
fcore_status_t fcore_set_boot(uint8_t entry, bool boot);

/* Remove an entry's core (header sector erased: the entry reads EMPTY). */
fcore_status_t fcore_clear(uint8_t entry);

/* Read payload bytes [off, off+len) of an entry (no state check: the caller
 * validated it with fcore_verify() or fcore_find() first). */
fcore_status_t fcore_read(uint8_t entry, uint32_t off, void *buf, uint32_t len);
/* The same as an FPGA upload's source (fpga_boot.h fpga_payload_fn): ctx is the fcore_info_t of a validated entry. */
bool fcore_payload(void *ctx, uint32_t off, uint8_t *buf, uint32_t n);

/* The boot core: the newest VALID entry with the boot flag whose payload
 * verifies, read through rd. FCORE_ERR_NONE when there is none. */
fcore_status_t fcore_boot_find(fcore_read_fn rd, void *ctx, fcore_info_t *info, void (*tick)(void));

#endif /* FPGA_CORES_H */
