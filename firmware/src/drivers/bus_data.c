/*
 * OpenScope 2C53T - the Bus instrument's data on the unit: see bus_data.h.
 */
#include "bus_data.h"
#include <stdio.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"
#include "at32f403a_407.h"   /* __DMB: the baseline's and the table's sequence counts around their writes */
#include "fpga_bus.h"
#include "watchdog.h"
#include "../dsp/bus_setup.h"
#include "../model/model.h"

static bool dbc_opened;               /* the database opened at least once since boot (bus_data_attached) */

/* ---- the baseline */
/* A learn shorter than this is not taken (it would replace a good baseline with one that has not seen the bus's slow
 * IDs): the baseline's own minimum of frames (CAN_BASE_NOISE_MIN_FRAMES) of a 1 Hz ID, the slowest common cyclic
 * period on a car's bus. */
#define BUS_BASE_SLOW_ID_MS    1000u
#define BUS_BASE_LEARN_MIN_MS  (CAN_BASE_NOISE_MIN_FRAMES * BUS_BASE_SLOW_ID_MS)
static volatile uint32_t base_seq;   /* odd while the baseline in the pool is written */
static volatile bool base_have;
static bool base_saved;
static int64_t base_since;
static TickType_t mode_t0;               /* when the mode now in force began */

static void base_begin(void) { base_seq++; __DMB(); }
static void base_end(void)   { __DMB(); base_seq++; }

/* the input task's check-in while the flash is erased and written (its deadline: watchdog.h) */
static void exec_tick(void)
{
    health_checkin_self();
    vTaskDelay(1);
}

static bool store_read(void *ctx, uint32_t off, void *buf, uint32_t len)
{
    return busdata_read(*(const uint8_t *)ctx, off, buf, len) == BLOB_OK;
}

static void base_src(const void *ctx, uint32_t off, uint8_t *buf, uint32_t n)
{
    can_base_blob_read((const can_base_t *)ctx, off, buf, n);
}

static const char *base_save_why = "";   /* why the baseline in memory is not in the store */

/* the catalog as it is into the baseline, and the baseline into the store; *why set when it was not saved */
static bool learn_end(can_base_t *b, const char **why)
{
    base_begin();
    const bool ok = fpga_bus_catalog_learn(b);
    base_end();
    if (!ok) { *why = "no catalog to learn from"; return false; }
    base_have = true;
    char name[BLOB_NAME_LEN + 1];
    snprintf(name, sizeof name, "%lu IDs, %lu s", (unsigned long)b->h.n,
             (unsigned long)(b->h.span / ((int64_t)CAN_BASE_CYCLES_PER_MS * 1000)));
    blob_info_t info;
    const blob_status_t st = busdata_save(BUSDATA_KIND_BASE, name, base_src, b, can_base_blob_len(b), exec_tick, &info);
    base_saved = st == BLOB_OK;
    base_save_why = base_saved ? "" : busdata_status_str(st);
    if (!base_saved) *why = "learned; NOT saved";   /* the reason: `bus base`, `bus data` */
    return true;
}

/* the newest saved baseline into memory */
static bool load_saved(can_base_t *b, const char **why)
{
    blob_info_t info;
    if (busdata_find(BUSDATA_KIND_BASE, &info, exec_tick) != BLOB_OK) { *why = "none saved: learn one"; return false; }
    base_begin();
    const bool ok = can_base_load(store_read, &info.entry, info.len, b);
    base_end();
    if (!ok) { *why = "saved one unreadable"; return false; }
    base_have = true;
    base_saved = true;
    base_save_why = "";
    return true;
}

void bus_data_attached(void)
{
    base_begin(); base_have = false; base_saved = false; base_end();
    if (bus_setup.base != BUS_BASE_OFF) (void)prop_set_local(P(BUS_BASE), BUS_BASE_OFF, ORIGIN_AUTO, NULL);
    /* the table changes only by the store's writes, which open it again themselves (bus_data_store_run): opened once,
     * at the first entry (its CRC is read whole: a whole car's in about a second, too long for every core switch) */
    if (!dbc_opened) bus_data_dbc_reload();
}

bool bus_data_base_go(uint8_t from, const char **why)
{
    can_base_t *const b = fpga_bus_base_mem();
    const uint8_t to = bus_setup.base;
    if (to == BUS_BASE_OFF) return true;
    if (!b) { *why = "Bus not in"; return false; }
    if (to == BUS_BASE_LEARN) {
        if (!fpga_bus_catalog_clear(why)) return false;
        mode_t0 = xTaskGetTickCount();
        return true;
    }
    const bool short_learn = from == BUS_BASE_LEARN &&
        (uint32_t)((xTaskGetTickCount() - mode_t0) * portTICK_PERIOD_MS) < BUS_BASE_LEARN_MIN_MS;
    if (short_learn && !base_have) {                 /* nothing to go back to: learn on */
        static char short_note[24];
        snprintf(short_note, sizeof short_note, "learn %lu s at least", (unsigned long)(BUS_BASE_LEARN_MIN_MS / BUS_BASE_SLOW_ID_MS));
        *why = short_note;
        return false;
    }
    if (short_learn) *why = "too short: baseline kept";   /* a learn begun by mistake undoes nothing */
    else if (from == BUS_BASE_LEARN) { if (!learn_end(b, why)) return false; }
    else if (!base_have && !load_saved(b, why)) return false;
    const char *note = *why;
    if (!fpga_bus_catalog_clear(why)) return false;
    *why = note;
    if (!fpga_bus_now(&base_since)) base_since = 0;   /* no record yet: the core's clock began at its load */
    mode_t0 = xTaskGetTickCount();
    return true;
}

void bus_data_base_state(bus_base_state_t *out)
{
    out->mode = bus_setup.base;
    out->have = base_have;
    out->seq = base_seq;
    out->mode_ms = out->mode != BUS_BASE_OFF ? (uint32_t)((xTaskGetTickCount() - mode_t0) * portTICK_PERIOD_MS) : 0u;
    out->since = base_since;
    out->saved = base_saved;
    out->save_why = base_save_why;
}

const can_base_t *bus_data_base(void)
{
    const can_base_t *const b = fpga_bus_base_mem();
    return b && base_have && !(base_seq & 1u) ? b : NULL;
}

static bool src_at(void *ctx, uint32_t i, can_cat_entry_t *out) { (void)ctx; return fpga_bus_catalog_entry(i, out); }
static bool src_find(void *ctx, uint32_t key, can_cat_entry_t *out) { (void)ctx; return fpga_bus_catalog_entry_of(key, out); }
can_base_src_t bus_data_catalog_src(void) { return (can_base_src_t){ src_at, src_find, NULL }; }

/* ---- the database */
static volatile uint32_t dbc_seq;     /* odd while it is opened */
static can_dbc_t dbc;
static uint8_t dbc_entry;
static bool dbc_ok;
static const char *dbc_why = "none stored (scripts/dbc_put.py)";
static char dbc_name[BLOB_NAME_LEN + 1];

void bus_data_dbc_reload(void)
{
    dbc_seq++; __DMB();
    dbc_ok = false;
    dbc_opened = true;
    blob_info_t info;
    if (busdata_find(BUSDATA_KIND_DBC, &info, exec_tick) != BLOB_OK) dbc_why = "none stored (scripts/dbc_put.py)";
    else {
        dbc_entry = info.entry;
        memcpy(dbc_name, info.name, sizeof dbc_name);
        dbc_ok = can_dbc_open(&dbc, store_read, &dbc_entry, info.len, &dbc_why);
    }
    __DMB(); dbc_seq++;
}

bool bus_data_dbc(can_dbc_t *out, char *name, const char **why)
{
    const uint32_t s0 = dbc_seq;
    __DMB();
    const bool ok = !(s0 & 1u) && dbc_ok;
    if (ok) { *out = dbc; if (name) memcpy(name, dbc_name, sizeof dbc_name); }
    if (why) *why = (s0 & 1u) ? "being opened" : dbc_why;
    __DMB();
    return ok && dbc_seq == s0;
}

uint32_t bus_data_dbc_seq(void) { return dbc_seq; }

/* ---- the store's writes from the computer (the executor) */
static blob_upload_t upload;

void bus_data_store_run(void *req)
{
    bus_data_req_t *const r = req;
    switch (r->op) {
    case BUS_DATA_PUT_BEGIN:
        r->st = busdata_put_begin(&upload, r->entry, r->kind, r->len, r->crc, r->name, exec_tick);
        r->info.entry = upload.entry;
        bus_data_dbc_reload();               /* the entry erased may have held the table in use */
        break;
    case BUS_DATA_PUT_END:
        r->st = busdata_put_end(&upload, &r->info, exec_tick);
        if (r->st == BLOB_OK && r->info.tag == BUSDATA_KIND_DBC) bus_data_dbc_reload();   /* the newest is the one */
        break;
    case BUS_DATA_CLEAR:
        r->st = busdata_clear(r->entry);
        if (r->st == BLOB_OK) bus_data_dbc_reload();
        break;
    }
}

blob_status_t bus_data_put_data(uint32_t off, const void *data, uint32_t n) { return busdata_put_data(&upload, off, data, n); }
uint32_t bus_data_put_received(void) { return upload.received; }
