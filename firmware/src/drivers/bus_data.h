/*
 * OpenScope 2C53T - the Bus instrument's data on the unit: the CAN baseline and the CAN database
 *
 * The baseline (dsp/can_baseline.h, bus.base): learning starts the catalog again on the bus left alone; at the step
 * to compare, what the catalog found becomes the baseline (in the pool beside the catalog, drivers/fpga_bus.h) and is
 * saved in the flash store (util/busdata_store.h, kind "base"), and the catalog starts again on the live bus, which
 * the page then shows against it. Compare without a learn since Bus entry takes the newest saved baseline. A learn
 * shorter than BUS_BASE_LEARN_MIN_MS is not taken: comparing goes back to the baseline in memory (a learn begun by
 * mistake undoes nothing), or, with none, learning goes on. A save that
 * fails (no claim on this unit's flash: `flash claim install CONFIRM`) leaves the comparison running on the one in
 * memory and says so.
 *
 * The database (dsp/can_dbc.h): the newest valid compiled table in the store (kind "dbc", scripts/dbc_put.py), read
 * from the flash where it lies (a whole car's is too big for RAM), opened at the first Bus entry and after every write of
 * the store.
 *
 * The steps run in the executor (the input task); the page and the shell read from any task.
 */
#ifndef BUS_DATA_H
#define BUS_DATA_H

#include <stdbool.h>
#include <stdint.h>
#include "../dsp/can_baseline.h"
#include "../dsp/can_dbc.h"
#include "../util/busdata_store.h"

/* Bus is in, the catalog just attached (entry, a core switch): no baseline in memory, bus.base off; the database
 * opened if it never was. Executor. */
void bus_data_attached(void);

/* The op behind bus.base (model.h bus_base): from mode `from` to bus_setup.base. Executor. */
bool bus_data_base_go(uint8_t from, const char **why);

/* What the page shows of the baseline. */
typedef struct {
    uint8_t  mode;                 /* bus_base_mode_t */
    bool     have;                 /* a baseline is in memory (learned, or loaded since entry) */
    uint32_t seq;                  /* moves at every change of the baseline */
    uint32_t mode_ms;              /* learning or comparing: for how long so far */
    int64_t  since;                /* comparing: the bus time it began (the catalog's base, cycles) */
    bool     saved;                /* the baseline in memory is in the store */
    const char *save_why;          /* ... why not, when it is not ("" while none was learned) */
} bus_base_state_t;
void bus_data_base_state(bus_base_state_t *out);

/* The baseline to compare with, or NULL: none, or it is being written. A reader that took it before a change began
 * may see one frame of old and new mixed (in bounds: n never passes CAN_CATALOG_IDS); state.seq moves with every
 * change and the page's epoch holds it, so the next frame is whole. */
const can_base_t *bus_data_base(void);

/* The live catalog for can_base_gone / can_base_summary, read an entry at a time under the driver's lock. */
can_base_src_t bus_data_catalog_src(void);

/* The database: a copy of the opened table's handle (it reads the flash: any task); false: none stored, or not valid
 * (why: what was wrong, may be NULL). name: the stored table's name (BLOB_NAME_LEN + 1, may be NULL). */
bool bus_data_dbc(can_dbc_t *out, char *name, const char **why);
/* Open the newest stored table again. Executor (the store's writer: bus_data_store_run). */
void bus_data_dbc_reload(void);

/* The store's writes from the computer, run on the executor, the store's one writer, so a baseline saved meanwhile
 * never picks the entry an upload holds (util/blob_store.h upload) and the table is opened again in the same task:
 * after a begin (its entry reads EMPTY: the table there is gone), an end of a table, a clear. The shell posts a request
 * with input_call_sync and waits; the chunks between begin and end go straight from the shell (bus_data_put_data: they
 * write only the upload's own entry). */
typedef enum { BUS_DATA_PUT_BEGIN, BUS_DATA_PUT_END, BUS_DATA_CLEAR } bus_data_op_t;
typedef struct {
    bus_data_op_t  op;
    uint8_t        entry;          /* BEGIN: the entry or BUSDATA_ENTRY_AUTO; CLEAR: the entry */
    busdata_kind_t kind;           /* BEGIN */
    uint32_t       len, crc;       /* BEGIN */
    const char    *name;           /* BEGIN */
    blob_status_t  st;             /* out */
    blob_info_t    info;           /* out: END's commit; BEGIN: info.entry is where it goes */
} bus_data_req_t;
void bus_data_store_run(void *req);
blob_status_t bus_data_put_data(uint32_t off, const void *data, uint32_t n);
uint32_t bus_data_put_received(void);   /* the bytes the upload has taken (the next offset) */
uint32_t bus_data_dbc_seq(void);   /* moves at every reload */

#endif
