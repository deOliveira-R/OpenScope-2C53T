/*
 * OpenScope 2C53T - the Bus instrument's data on the unit: the CAN baseline and the CAN database
 *
 * The baseline (dsp/can_baseline.h, bus.base): learning starts the catalog again on the bus left alone; at the step
 * to compare, what the catalog found becomes the baseline (in the pool beside the catalog, drivers/fpga_bus.h) and is
 * saved in the flash store (util/busdata_store.h, kind "base"), and the catalog starts again on the live bus, which
 * the page then shows against it. Compare without a learn since Bus entry takes the newest saved baseline. A save that
 * fails (no claim on this unit's flash: `flash claim install CONFIRM`) leaves the comparison running on the one in
 * memory and says so.
 *
 * The database (dsp/can_dbc.h): the newest valid compiled table in the store (kind "dbc", scripts/dbc_put.py), read
 * from the flash where it lies (a whole car's is too big for RAM), opened at Bus entry and after an upload or a clear.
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
 * opened again. Executor. */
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

/* The baseline to compare with, or NULL: none, or it is being written (state.seq moves then). */
const can_base_t *bus_data_base(void);

/* The live catalog for can_base_gone / can_base_summary, read an entry at a time under the driver's lock. */
can_base_src_t bus_data_catalog_src(void);

/* The database: a copy of the opened table's handle (it reads the flash: any task); false: none stored, or not valid
 * (why: what was wrong, may be NULL). name: the stored table's name (BLOB_NAME_LEN + 1, may be NULL). */
bool bus_data_dbc(can_dbc_t *out, char *name, const char **why);
/* Open the newest stored table again (after an upload or a clear). Any task but the display's (it checks the CRC). */
void bus_data_dbc_reload(void);
uint32_t bus_data_dbc_seq(void);   /* moves at every reload */

#endif
