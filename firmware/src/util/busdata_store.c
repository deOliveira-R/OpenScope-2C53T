#include "busdata_store.h"
#include <string.h>

_Static_assert(BUSDATA_ENTRIES * BUSDATA_ENTRY_SPAN <= BUSDATA_REGION_LEN, "entries leave the region");
_Static_assert(BUSDATA_ENTRIES < BUSDATA_ENTRY_AUTO, "an entry number collides with AUTO");
_Static_assert(BUSDATA_ENTRY_SPAN % FLASH_REGION_SECTOR_SIZE == 0, "entries start on sectors");
_Static_assert(BUSDATA_KEEP_PER_KIND >= 1u && BUSDATA_KEEP_PER_KIND < BUSDATA_ENTRIES, "keep count");

static const struct { uint8_t value; const char *name; } kinds[] = {
    { BUSDATA_KIND_BASE, "base" },
    { BUSDATA_KIND_DBC,  "dbc"  },
};
#define N_KINDS (sizeof kinds / sizeof kinds[0])
#define KIND_NUM_MAX 0xFFu                /* a kind number is one header byte */

static uint8_t busdata_upload = BLOB_ENTRY_AUTO;   /* blob_store_t upload: none open */
static const blob_store_t busdata = {
    .region       = BUSDATA_REGION,
    .region_len   = BUSDATA_REGION_LEN,
    .entry_span   = BUSDATA_ENTRY_SPAN,
    .magic        = BUSDATA_MAGIC,
    .version      = BUSDATA_VERSION,
    .keep_per_tag = BUSDATA_KEEP_PER_KIND,
    .has_boot     = false,
    .tag_known    = busdata_kind_known,
    .upload       = &busdata_upload,
    .unclaimed_text = "the busdata region is not claimed on this unit (flash claim install CONFIRM)",
    .none_text      = "no valid bus data stored",
    .full_text      = "no free entry: the store holds other kinds' bus data (clear one or name the entry)",
};

const char *busdata_kind_name(uint8_t kind)
{
    for (uint32_t i = 0; i < N_KINDS; i++) if (kinds[i].value == kind) return kinds[i].name;
    return NULL;
}

bool busdata_kind_known(uint8_t kind)
{
    return busdata_kind_name(kind) != NULL;
}

bool busdata_kind_parse(const char *s, busdata_kind_t *out)
{
    if (s == NULL || out == NULL || *s == '\0') return false;
    for (uint32_t i = 0; i < N_KINDS; i++)
        if (strcmp(s, kinds[i].name) == 0) { *out = (busdata_kind_t)kinds[i].value; return true; }
    uint32_t v = 0;
    for (const char *p = s; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10u + (uint32_t)(*p - '0');
        if (v > KIND_NUM_MAX) return false;
    }
    if (!busdata_kind_known((uint8_t)v)) return false;
    *out = (busdata_kind_t)v;
    return true;
}

const char *busdata_status_str(blob_status_t st)
{
    return blob_status_str(&busdata, st);
}

blob_status_t busdata_info(uint8_t entry, blob_info_t *info)
{
    return blob_info(&busdata, entry, info);
}

blob_status_t busdata_verify(uint8_t entry, blob_info_t *info, void (*tick)(void))
{
    return blob_verify(&busdata, entry, info, tick);
}

blob_status_t busdata_find(busdata_kind_t kind, blob_info_t *info, void (*tick)(void))
{
    return blob_find(&busdata, (uint8_t)kind, info, tick);
}

blob_status_t busdata_put_begin(blob_upload_t *up, uint8_t entry, busdata_kind_t kind, uint32_t declared_len,
                                uint32_t declared_crc, const char *name, void (*tick)(void))
{
    return blob_put_begin(&busdata, up, entry, (uint8_t)kind, declared_len, declared_crc, name, tick);
}

blob_status_t busdata_put_data(blob_upload_t *up, uint32_t off, const void *data, uint32_t n)
{
    return blob_put_data(&busdata, up, off, data, n);
}

blob_status_t busdata_put_end(blob_upload_t *up, blob_info_t *info, void (*tick)(void))
{
    return blob_put_end(&busdata, up, info, tick);
}

blob_status_t busdata_save(busdata_kind_t kind, const char *name, blob_src_fn src, const void *ctx, uint32_t len,
                           void (*tick)(void), blob_info_t *info)
{
    return blob_save(&busdata, (uint8_t)kind, name, src, ctx, len, tick, info);
}

blob_status_t busdata_clear(uint8_t entry)
{
    return blob_clear(&busdata, entry);
}

blob_status_t busdata_read(uint8_t entry, uint32_t off, void *buf, uint32_t len)
{
    return blob_read(&busdata, entry, off, buf, len);
}
