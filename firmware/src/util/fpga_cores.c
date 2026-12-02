#include "fpga_cores.h"
#include <string.h>

_Static_assert(FCORE_FAMILY_CAN == 0x01, "the CAN family is the CAN core's E2 family byte");
_Static_assert(FPGA_CAN_ID_FAM_BUS < FCORE_FAMILY_CAPTURE && FPGA_CAN_ID_FAM_CAN < FCORE_FAMILY_CAPTURE,
               "the bus cores' E2 family bytes stay below the capture family");
_Static_assert(FCORE_ENTRIES * FCORE_ENTRY_SPAN <= FCORE_REGION_LEN, "entries leave the region");
_Static_assert(FCORE_ENTRIES < FCORE_ENTRY_AUTO, "an entry number collides with AUTO");
_Static_assert(FCORE_ENTRY_SPAN % FLASH_REGION_SECTOR_SIZE == 0 && FCORE_DATA_OFFSET % FLASH_REGION_SECTOR_SIZE == 0,
               "entries and payloads start on sectors");

static const struct { uint8_t value; const char *name; } families[] = {
    { FCORE_FAMILY_BUS,     "bus"     },
    { FCORE_FAMILY_CAN,     "can"     },
    { FCORE_FAMILY_CAPTURE, "capture" },
};
#define N_FAMILIES (sizeof families / sizeof families[0])
#define FAMILY_NUM_MAX 0xFFu              /* a family number is one header byte */

static uint8_t cores_upload = BLOB_ENTRY_AUTO;   /* blob_store_t upload: none open */
static const blob_store_t cores = {
    .region       = FCORE_REGION,
    .region_len   = FCORE_REGION_LEN,
    .entry_span   = FCORE_ENTRY_SPAN,
    .magic        = FCORE_MAGIC,
    .version      = FCORE_VERSION,
    .keep_per_tag = FCORE_KEEP_PER_FAMILY,
    .has_boot     = true,
    .tag_known    = fcore_family_known,
    .upload       = &cores_upload,
    .unclaimed_text = "the fpgacores region is not claimed on this unit (flash claim install CONFIRM)",
    .none_text      = "no valid core stored",
    .full_text      = "no free entry: the store holds other families' cores (clear one or name the entry)",
};

const char *fcore_status_str(fcore_status_t st)
{
    return blob_status_str(&cores, (blob_status_t)st);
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

/* ── the engine's records under this store's names ─────────────────────── */

static void info_out(fcore_info_t *o, const blob_info_t *b)
{
    o->state = (fcore_state_t)b->state;
    o->entry = b->entry;
    o->family = b->tag;
    o->boot = b->boot;
    o->seq = b->seq;
    o->len = b->len;
    o->crc = b->crc;
    memcpy(o->name, b->name, sizeof o->name);
}

static void info_in(blob_info_t *b, const fcore_info_t *o)
{
    b->state = (blob_state_t)o->state;
    b->entry = o->entry;
    b->tag = o->family;
    b->boot = o->boot;
    b->seq = o->seq;
    b->len = o->len;
    b->crc = o->crc;
    memcpy(b->name, o->name, sizeof b->name);
}

static void upload_out(fcore_upload_t *o, const blob_upload_t *b)
{
    o->active = b->active;
    o->entry = b->entry;
    o->family = b->tag;
    o->declared_len = b->declared_len;
    o->declared_crc = b->declared_crc;
    o->received = b->received;
    memcpy(o->name, b->name, sizeof o->name);
}

static void upload_in(blob_upload_t *b, const fcore_upload_t *o)
{
    b->active = o->active;
    b->entry = o->entry;
    b->tag = o->family;
    b->declared_len = o->declared_len;
    b->declared_crc = o->declared_crc;
    b->received = o->received;
    memcpy(b->name, o->name, sizeof b->name);
}

/* ── the API ─────────────────────────────────────────────────────────── */

void fcore_write_header(uint8_t out[FCORE_HDR_LEN], const fcore_info_t *info)
{
    blob_info_t b;
    info_in(&b, info);
    blob_write_header(&cores, out, &b);
}

void fcore_classify_header(const uint8_t hdr[FCORE_HDR_LEN], uint8_t entry, fcore_info_t *info)
{
    blob_info_t b;
    blob_classify_header(&cores, hdr, entry, &b);
    info_out(info, &b);
}

/* An engine call's outcome, with the record it read given back as the caller's when it read one: an entry's
 * header (ok, none, a CRC mismatch) or the entry found or committed (ok). */
static fcore_status_t with_info(blob_status_t st, const blob_info_t *b, fcore_info_t *info)
{
    if (info != NULL && (st == BLOB_OK || st == BLOB_ERR_NONE || st == BLOB_ERR_CRC)) info_out(info, b);
    return (fcore_status_t)st;
}

fcore_status_t fcore_info(uint8_t entry, fcore_info_t *info)
{
    if (info == NULL) return FCORE_ERR_BAD_ARG;
    blob_info_t b = { 0 };
    return with_info(blob_info(&cores, entry, &b), &b, info);
}

fcore_status_t fcore_verify(uint8_t entry, fcore_info_t *info, void (*tick)(void))
{
    if (info == NULL) return FCORE_ERR_BAD_ARG;
    blob_info_t b = { 0 };
    return with_info(blob_verify(&cores, entry, &b, tick), &b, info);
}

fcore_status_t fcore_find(fcore_family_t family, fcore_info_t *info, void (*tick)(void))
{
    if (info == NULL) return FCORE_ERR_BAD_ARG;
    blob_info_t b = { 0 };
    const blob_status_t st = blob_find(&cores, (uint8_t)family, &b, tick);
    return st == BLOB_OK ? with_info(st, &b, info) : (fcore_status_t)st;
}

fcore_status_t fcore_boot_find(fcore_read_fn rd, void *ctx, fcore_info_t *info, void (*tick)(void))
{
    if (info == NULL) return FCORE_ERR_BAD_ARG;
    blob_info_t b = { 0 };
    const blob_status_t st = blob_boot_find(&cores, rd, ctx, &b, tick);
    return st == BLOB_OK ? with_info(st, &b, info) : (fcore_status_t)st;
}

fcore_status_t fcore_pick(fcore_family_t family, uint8_t *entry, void (*tick)(void))
{
    return (fcore_status_t)blob_pick(&cores, (uint8_t)family, entry, tick);
}

fcore_status_t fcore_put_begin(fcore_upload_t *up, uint8_t entry, fcore_family_t family, uint32_t declared_len,
                               uint32_t declared_crc, const char *name, void (*tick)(void))
{
    if (up == NULL) return FCORE_ERR_BAD_ARG;
    blob_upload_t b = { 0 };
    const blob_status_t st = blob_put_begin(&cores, &b, entry, (uint8_t)family, declared_len, declared_crc, name, tick);
    upload_out(up, &b);
    return (fcore_status_t)st;
}

fcore_status_t fcore_put_data(fcore_upload_t *up, uint32_t off, const void *data, uint32_t n)
{
    if (up == NULL) return FCORE_ERR_BAD_ARG;
    blob_upload_t b;
    upload_in(&b, up);
    const blob_status_t st = blob_put_data(&cores, &b, off, data, n);
    upload_out(up, &b);
    return (fcore_status_t)st;
}

fcore_status_t fcore_put_end(fcore_upload_t *up, fcore_info_t *info, void (*tick)(void))
{
    if (up == NULL) return FCORE_ERR_BAD_ARG;
    blob_upload_t b;
    blob_info_t committed = { 0 };
    upload_in(&b, up);
    const blob_status_t st = blob_put_end(&cores, &b, &committed, tick);
    upload_out(up, &b);
    return st == BLOB_OK ? with_info(st, &committed, info) : (fcore_status_t)st;
}

fcore_status_t fcore_set_boot(uint8_t entry, bool boot)
{
    return (fcore_status_t)blob_set_boot(&cores, entry, boot);
}

fcore_status_t fcore_clear(uint8_t entry)
{
    return (fcore_status_t)blob_clear(&cores, entry);
}

fcore_status_t fcore_read(uint8_t entry, uint32_t off, void *buf, uint32_t len)
{
    return (fcore_status_t)blob_read(&cores, entry, off, buf, len);
}

bool fcore_payload(void *ctx, uint32_t off, uint8_t *buf, uint32_t n)
{
    const fcore_info_t *core = ctx;
    if (core == NULL) return false;
    blob_payload_t p = { &cores, core->entry };
    return blob_payload(&p, off, buf, n);
}
